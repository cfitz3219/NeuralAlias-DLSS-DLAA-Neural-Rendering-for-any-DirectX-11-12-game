// Game motion. Our
// motion is camera reprojection plus flow; a skinned character that sways ~3.5 px/frame in a
// still menu gets ~0, so DLSS blends its history into mush. Many engines keep their own
// per-pixel motion in a two-channel texture at render size, even with motion blur off.
//
// Generic rule, no game data: every candidate texture (two channels, the scene's extent) is
// read under each of 20 encodings (pixels, UV, NDC, and UV or NDC stored as a square root, which some
// engines do to keep small motion exact; either sign per axis). A frame scores an
// encoding by how well the previous picture, moved by that motion, predicts this one, against
// not moving at all, on textured pixels where the candidate holds motion. Only an encoding that
// predicts clearly better on most measured frames is used, and it is dropped again when it
// stops doing so. An empty, stale or unrelated texture never predicts better, so it is never
// used; nothing changes for a game without one.
//
// A frame with too little to score (nothing moves: the player stands still, a map at rest) says
// nothing for or against an encoding, so it is left out of the remembered frames (Referee part 15,
// 2026-12-03). It used to count against: an encoding in use was dropped after 25 still frames and
// needed 24 good frames to come back, so every stop and go left the first moving frames without the
// game's motion.
//
// Two pictures of one still surface are drawn at two sample positions, up to a pixel apart. The previous
// picture is read where the surface was drawn then (`shift`), or slow motion on fine detail (cloth in the
// wind, seen by a player standing still) would be judged by the samples and not by the motion. An encoding
// in use stays while it predicts better than no motion at all, and goes when it predicts worse.
//
// Some engines leave that difference of sample positions in their motion (their own temporal pass takes it out again). DLSS is
// told the positions apart from the motion and would count it twice, up to a pixel off in every picture. So the encoding in use
// is also scored the other way, and what clearly predicts better over many frames is believed (HeldShift).
//
// While the camera only turns sideways, up and down hardly occur, and two encodings that differ only in the sign of that axis
// predict the same (Twins). Either gives the right motion then, so a tie between them proves both; the one that was best more
// often is used, and as soon as the axis moves and the other one predicts better, that one takes over.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace na::j2::game_motion {

constexpr uint32_t kHypotheses = 20;
constexpr uint32_t kCandidates = 2;
// GPU counters per candidate (uint32 each): warp error per hypothesis, the zero-motion error,
// the scored pixel count, pixels holding motion, non-finite pixels, max |x| and |y| (float bits).
enum Slot : uint32_t {
    kErr0 = 0, kErrZero = kHypotheses, kScored, kMoving, kNonFinite, kMaxX, kMaxY, kErrOther, kErrOwn, kSlots
};
constexpr uint32_t kErrorScale = 1024; // fixed point of a per-pixel error in [0, 1]

// Encoding h: scale kind h / 4 (0 pixels, 1 UV, 2 NDC, 3 UV and 4 NDC stored as a square root), sign of x bit 0, sign of y bit 1.
// Result in the arbiter convention: v = p_previous - p_current in pixels, +y down.
inline void Scale(uint32_t h, uint32_t w, uint32_t hgt, float* sx, float* sy)
{
    const uint32_t kind = h / 4;
    float ax = 1.f, ay = 1.f;
    if (kind == 1 || kind == 3) { ax = static_cast<float>(w); ay = static_cast<float>(hgt); }
    if (kind == 2 || kind == 4) { ax = 0.5f * static_cast<float>(w); ay = 0.5f * static_cast<float>(hgt); }
    *sx = (h & 1u) ? -ax : ax;
    *sy = (h & 2u) ? -ay : ay;
}
inline bool Rooted(uint32_t h) { return h / 4 >= 3; } // the stored value times its own size is the motion
inline bool Twins(uint32_t a, uint32_t b) { return a / 4 == b / 4 && ((a ^ b) == 1u || (a ^ b) == 2u); } // one axis has the other sign, nothing else
inline const char* KindName(uint32_t h) { const char* const names[] = {"px", "uv", "ndc", "uv_root", "ndc_root"}; return h / 4 < 5 ? names[h / 4] : "?"; }

struct Measure {
    uint64_t err[kHypotheses]{};
    uint64_t err_zero = 0, scored = 0, moving = 0, non_finite = 0;
    float max_x = 0, max_y = 0;
    uint64_t err_own = 0, err_other = 0; // of the encoding in use as it is counted, and with the sample positions counted the other way
};

// CPU reference of the GPU score pass (game_motion.cpp mirrors it; the tests use this one).
// cand: 2 floats per pixel as sampled (UNORM already in [0,1]); luma: tonemapped [0,1].
// Every `step`-th pixel in x and y; textured (3x3 luma range >= kTexture) pixels whose
// candidate value is finite and non-zero are scored.
constexpr float kTexture = 0.02f, kZero = 1e-6f;
// A 16-bit value from 0 to 1 cannot hold 0.5 exactly: the two steps beside it mean "still". And 0 in both channels is a
// pixel nothing was written to (the picture was cleared), not motion to the far corner.
constexpr float kZeroUnorm = 4e-5f;
inline float Bilinear(const float* img, uint32_t w, uint32_t h, float x, float y)
{
    // pixel centres at +0.5, clamped (same as a clamp sampler)
    x -= 0.5f; y -= 0.5f;
    const float fx = std::floor(x), fy = std::floor(y);
    const float ax = x - fx, ay = y - fy;
    auto at = [&](int xi, int yi) {
        xi = xi < 0 ? 0 : xi >= static_cast<int>(w) ? static_cast<int>(w) - 1 : xi;
        yi = yi < 0 ? 0 : yi >= static_cast<int>(h) ? static_cast<int>(h) - 1 : yi;
        return img[static_cast<size_t>(yi) * w + static_cast<size_t>(xi)];
    };
    const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
    return (at(x0, y0) * (1 - ax) + at(x0 + 1, y0) * ax) * (1 - ay) + (at(x0, y0 + 1) * (1 - ax) + at(x0 + 1, y0 + 1) * ax) * ay;
}
inline void ScoreCpu(const float* cand, const float* cur, const float* prev, uint32_t w, uint32_t h, bool unorm,
                     uint32_t step, Measure* m, float shift_x = 0.f, float shift_y = 0.f, bool held = false, int judge = -1)
{
    for (uint32_t y = 1; y + 1 < h; y += step)
        for (uint32_t x = 1; x + 1 < w; x += step) {
            float rx = cand[(static_cast<size_t>(y) * w + x) * 2], ry = cand[(static_cast<size_t>(y) * w + x) * 2 + 1];
            if (!std::isfinite(rx) || !std::isfinite(ry)) { ++m->non_finite; continue; }
            if (unorm && rx == 0.f && ry == 0.f) continue;
            if (unorm) { rx = rx * 2 - 1; ry = ry * 2 - 1; }
            const float still = unorm ? kZeroUnorm : kZero;
            if (std::fabs(rx) <= still && std::fabs(ry) <= still) continue;
            ++m->moving;
            m->max_x = std::fmax(m->max_x, std::fabs(rx)); m->max_y = std::fmax(m->max_y, std::fabs(ry));
            float lo = 1, hi = 0;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i) { const float v = cur[(y + j) * w + (x + i)]; lo = std::fmin(lo, v); hi = std::fmax(hi, v); }
            if (hi - lo < kTexture) continue;
            const float c = cur[static_cast<size_t>(y) * w + x];
            const float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
            ++m->scored;
            m->err_zero += static_cast<uint64_t>(std::fmin(std::fabs(c - Bilinear(prev, w, h, px + shift_x, py + shift_y)), 1.f) * kErrorScale);
            for (uint32_t k = 0; k < kHypotheses; ++k) {
                float sx, sy; Scale(k, w, h, &sx, &sy);
                const auto error = [&](bool with) {
                    const float e = std::fabs(c - Bilinear(prev, w, h, px + (with ? 0.f : shift_x) + (Rooted(k) ? rx * std::fabs(rx) : rx) * sx,
                                                             py + (with ? 0.f : shift_y) + (Rooted(k) ? ry * std::fabs(ry) : ry) * sy));
                    return static_cast<uint64_t>(std::fmin(e, 1.f) * kErrorScale);
                };
                m->err[k] += error(held);
                if (static_cast<int>(k) != judge) continue;
                // One pixel on, one off: between two samples such a pattern turns grey, whichever way is right. It has no vote.
                const size_t at = static_cast<size_t>(y) * w + x;
                const float l = cur[at - 1], r = cur[at + 1], u = cur[at - w], d = cur[at + w];
                const float bend = 4 * c - l - r - u - d;
                if ((l - r) * (l - r) + (u - d) * (u - d) < .05f * bend * bend) continue;
                m->err_own += error(held);
                m->err_other += error(!held);
            }
        }
}

constexpr uint64_t kMinScored = 256; // textured pixels with motion for a frame to count
// Whether the motion holds the difference of the two pictures' sample positions already.
class HeldShift {
public:
    static constexpr float kLeast = .25f;       // pixels between the positions for a frame to tell
    static constexpr double kClearly = .9;
    static constexpr uint32_t kFrames = 16;
    bool Held() const { return held_; }
    // `whose`: the texture and encoding; votes for one say nothing of another. `own`: the error as it is believed now. True: believed the other way from now on.
    bool Add(uint64_t whose, uint64_t own, uint64_t other, uint64_t scored, float shift_x, float shift_y)
    {
        if (whose != whose_) { whose_ = whose; lean_ = 0; }
        if (scored < kMinScored || shift_x * shift_x + shift_y * shift_y < kLeast * kLeast) return false;
        if (static_cast<double>(other) < static_cast<double>(own) * kClearly) ++lean_;
        else lean_ = lean_ > 1 ? lean_ - 2 : 0;
        if (lean_ < kFrames) return false;
        lean_ = 0;
        held_ = !held_;
        return true;
    }
    // A frame with enough to score that proved nothing, and no encoding in use: counted the wrong way, slow motion never proves one. So both ways
    // are tried for a few such frames, and the one under which the best encoding predicts better (`ratio`: of its error to that without motion)
    // is kept a while. True: the other way from now on, and the frames remembered so far say nothing.
    bool Unproven(double ratio, float shift_x, float shift_y)
    {
        if (shift_x * shift_x + shift_y * shift_y < kLeast * kLeast) return false;
        if (rest_) { --rest_; return false; }
        sum_[held_] += (std::min)(ratio, 1.0);
        if (++tried_[held_] < kTry) return false;
        bool to = !held_;
        if (tried_[!held_] >= kTry) { // the motion holds nothing unless that is clearly better
            to = sum_[1] * tried_[0] < sum_[0] * tried_[1] * kClearly;
            Proven();
            rest_ = kTurn;
        }
        if (to == held_) return false;
        lean_ = 0;
        held_ = to;
        return true;
    }
    void Proven() { sum_[0] = sum_[1] = 0; tried_[0] = tried_[1] = rest_ = 0; }
    static constexpr uint32_t kTry = 8, kTurn = 48;
private:
    double sum_[2] = {};
    uint32_t tried_[2] = {}, rest_ = 0;
    bool held_ = false;
    uint32_t lean_ = 0;
    uint64_t whose_ = 0;
};
class Decider {
public:
    struct Limits {
        uint64_t min_scored = kMinScored;
        double good_ratio = 0.8;     // best warp error / zero-motion error to call a frame good
        double keep_ratio = 1.0;     // the encoding in use counts against itself only above this (worse than no motion)
        double margin = 0.95;        // best must beat the next encoding by this ratio too
        uint32_t window = 32;        // measured frames remembered
        uint32_t lock_good = 24;     // good frames (same encoding) in the window to start using it
        uint32_t keep_good = 8;      // fewer than this many good frames in the window stops it
        uint32_t swap = 4;           // frames in a row its twin is clearly better before the twin is used instead
    };
    Decider() = default;
    explicit Decider(const Limits& l) : lim_(l) {}

    // One frame's counters for candidate c. Returns true when the used (candidate, encoding)
    // changed.
    // `held`: the motion holds the sample positions, so where nothing moves it predicts just as well as no motion.
    bool Add(uint32_t c, const Measure& m, bool held = false)
    {
        if (c >= kCandidates) return false;
        ++measured_;
        last_ = m; last_c_ = c;
        int best = -1;
        double rb = 0, r2 = 0, unlike = 1e9; // unlike: the best encoding that is no twin of the best
        if (m.scored >= lim_.min_scored && m.err_zero > 0) {
            for (uint32_t h = 0; h < kHypotheses; ++h) {
                const double r = static_cast<double>(m.err[h]) / static_cast<double>(m.err_zero);
                if (best < 0 || r < rb) { r2 = best < 0 ? 1e9 : rb; rb = r; best = static_cast<int>(h); }
                else if (r < r2) r2 = r;
            }
            for (uint32_t h = 0; h < kHypotheses; ++h)
                if (static_cast<int>(h) != best && !Twins(h, static_cast<uint32_t>(best)))
                    unlike = (std::min)(unlike, static_cast<double>(m.err[h]) / static_cast<double>(m.err_zero));
        }
        last_best_ = best; last_ratio_ = best >= 0 ? rb : 0; last_second_ = best >= 0 ? r2 : 0;
        if (m.scored < lim_.min_scored) { ++quiet_; return false; } // nothing to judge by: not a frame against
        const bool good = best >= 0 && rb <= lim_.good_ratio && rb <= lim_.margin * unlike;
        // Slow or fine motion can predict too little better to prove an encoding. The one in use has proven itself: while it
        // beats no motion, such a frame says nothing against it.
        if (used_c_ == static_cast<int>(c) && !(good && best == used_h_)) {
            const double own = static_cast<double>(m.err[used_h_]) / static_cast<double>((std::max)(m.err_zero, uint64_t{1}));
            if (own < lim_.keep_ratio * (held ? 1.05 : 1.0) && !good) { ++quiet_; return false; }
        }
        if (!good) best = -1;
        auto& hist = hist_[c];
        hist[pos_[c]] = static_cast<int8_t>(best);
        uint32_t fits = 0; // the best, and a twin that cannot be told from it here
        for (uint32_t h = 0; best >= 0 && h < kHypotheses; ++h)
            if (static_cast<int>(h) == best || (Twins(h, static_cast<uint32_t>(best)) && rb > lim_.margin * static_cast<double>(m.err[h]) / static_cast<double>(m.err_zero)))
                fits |= 1u << h;
        fits_[c][pos_[c]] = fits;
        pos_[c] = (pos_[c] + 1) % lim_.window;
        if (filled_[c] < lim_.window) ++filled_[c];
        if (good) ++good_frames_;
        const int before_c = used_c_, before_h = used_h_;
        if (used_c_ == static_cast<int>(c)) {
            const bool twin = best >= 0 && Twins(static_cast<uint32_t>(best), static_cast<uint32_t>(used_h_));
            against_ = twin && !(fits >> used_h_ & 1u) ? against_ + 1 : 0;
            if (against_ >= lim_.swap || (twin && best_count(c, best) >= lim_.lock_good)) { used_h_ = best; against_ = 0; }
            else if (count(c, used_h_) < lim_.keep_good && filled_[c] >= lim_.window) { used_c_ = -1; used_h_ = -1; ++dropped_; }
        }
        if (used_c_ < 0) {
            int pick = -1;
            for (uint32_t h = 0; h < kHypotheses; ++h)
                if (count(c, static_cast<int>(h)) >= lim_.lock_good && (pick < 0 || best_count(c, static_cast<int>(h)) > best_count(c, pick))) pick = static_cast<int>(h);
            if (pick >= 0) { used_c_ = static_cast<int>(c); used_h_ = pick; against_ = 0; ++locked_; }
        }
        return before_c != used_c_ || before_h != used_h_;
    }
    void Reset() { *this = Decider(lim_); }
    // Candidate set changed: forget its frames, drop it if it was used.
    void ResetCandidate(uint32_t c)
    {
        if (c >= kCandidates) return;
        hist_[c].fill(-1); fits_[c].fill(0); pos_[c] = 0; filled_[c] = 0;
        if (used_c_ == static_cast<int>(c)) { used_c_ = -1; used_h_ = -1; ++dropped_; }
    }
    int UsedCandidate() const { return used_c_; }
    int UsedEncoding() const { return used_h_; }
    uint64_t Measured() const { return measured_; }
    uint64_t GoodFrames() const { return good_frames_; }
    uint64_t Locked() const { return locked_; }
    uint64_t Dropped() const { return dropped_; }
    uint64_t Quiet() const { return quiet_; } // frames with too little to score, left out
    const Measure& Last() const { return last_; }
    uint32_t LastCandidate() const { return last_c_; }
    int LastBest() const { return last_best_; }
    double LastRatio() const { return last_ratio_; }
    double LastSecond() const { return last_second_; }

private:
    uint32_t count(uint32_t c, int h) const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < filled_[c]; ++i) n += fits_[c][i] >> h & 1u;
        return n;
    }
    uint32_t best_count(uint32_t c, int h) const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < filled_[c]; ++i) n += hist_[c][i] == h ? 1u : 0u;
        return n;
    }
    Limits lim_;
    std::array<std::array<int8_t, 64>, kCandidates> hist_{};
    std::array<std::array<uint32_t, 64>, kCandidates> fits_{}; // the encodings each remembered frame speaks for, one bit each
    uint32_t against_ = 0;
    uint32_t pos_[kCandidates]{}, filled_[kCandidates]{};
    int used_c_ = -1, used_h_ = -1;
    uint64_t measured_ = 0, good_frames_ = 0, locked_ = 0, dropped_ = 0, quiet_ = 0;
    Measure last_{};
    uint32_t last_c_ = 0;
    int last_best_ = -1;
    double last_ratio_ = 0, last_second_ = 0;
};

} // namespace na::j2::game_motion
