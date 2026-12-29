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
// wind, seen by a player standing still) would be judged by the samples and not by the motion.
//
// An encoding in use stays while it predicts better than no motion at all, and goes when it predicts worse most of the time. Its
// small wins count for it, or a few bad pictures among very many good ones would add up over minutes and take it out of use.
//
// A picture shaded in blocks (core/fold_shading.hpp) is compared block by block: within one, nothing moves.
//
// Some engines leave that difference of sample positions in their motion (their own temporal pass takes it out again). DLSS is
// told the positions apart from the motion and would count it twice, up to a pixel off in every picture. So every encoding is
// scored under both readings, on the same pixels of the same pictures, and encoding and reading are proven together ("way").
//
// Ways that differ in one point only are partners. Where that point makes no difference, both predict the same, and a tie between
// them speaks for both: the sign of an axis that hardly moves (the camera turning only sideways; a tie on an axis that does move
// means the picture has no detail along it, and proves nothing), and the reading where the two positions are close or the picture is
// coarse. The one that was best most often is used, and its partner takes over once it is clearly better several times.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace na::j2::game_motion {

constexpr uint32_t kHypotheses = 20;
constexpr uint32_t kCandidates = 2;
constexpr uint32_t kWays = 2 * kHypotheses; // encoding + kHypotheses where the motion holds the difference of the sample positions
// GPU counters per candidate (uint32 each): warp error per way, the zero-motion error, the scored pixel count, pixels holding
// motion, non-finite pixels, max |x| and |y| (float bits), scored pixels that move along x and along y (kAlong).
enum Slot : uint32_t {
    kErr0 = 0, kErrZero = kWays, kScored, kMoving, kNonFinite, kMaxX, kMaxY, kAlongX, kAlongY, kSlots
};
constexpr float kAlong = 0.1f; // pixels a picture: below it the sign of an axis makes no difference worth telling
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
inline const char* KindName(uint32_t h) { const char* const names[] = {"px", "uv", "ndc", "uv_root", "ndc_root"}; return h / 4 < 5 ? names[h / 4] : "?"; }

struct Measure {
    uint64_t err[kWays]{};
    uint64_t err_zero = 0, scored = 0, moving = 0, non_finite = 0;
    float max_x = 0, max_y = 0;
    uint64_t along_x = 0, along_y = 0; // of the scored pixels, as an encoding of the kind `along_kind` reads them
    int along_kind = -1;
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
// Where to read a picture whose blocks of `b` pixels hold one value each, so that a linear sampler answers between two of its
// blocks as it does between two pixels of a picture without blocks.
inline float BetweenBlocks(float at, uint32_t b)
{
    const float n = at / static_cast<float>(b) - .5f, whole = std::floor(n);
    return (whole + 1.f) * static_cast<float>(b) - .5f + (n - whole);
}
// bx, by: the blocks both pictures are shaded in (`step` a multiple of them).
inline void ScoreCpu(const float* cand, const float* cur, const float* prev, uint32_t w, uint32_t h, bool unorm,
                     uint32_t step, Measure* m, float shift_x = 0.f, float shift_y = 0.f, int along_kind = -1, uint32_t bx = 1, uint32_t by = 1)
{
    m->along_kind = along_kind;
    const auto before = [&](float x, float y) { return Bilinear(prev, w, h, BetweenBlocks(x, bx), BetweenBlocks(y, by)); };
    for (uint32_t y = by; y + by < h; y += step)
        for (uint32_t x = bx; x + bx < w; x += step) {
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
                for (int i = -1; i <= 1; ++i) { const float v = cur[(y + j * int(by)) * w + (x + i * int(bx))]; lo = std::fmin(lo, v); hi = std::fmax(hi, v); }
            if (hi - lo < kTexture) continue;
            const float c = cur[static_cast<size_t>(y) * w + x];
            // One pixel on, one off: between two samples such a pattern turns grey, whichever way is right. It has no vote.
            const size_t at = static_cast<size_t>(y) * w + x;
            const float l = cur[at - bx], r = cur[at + bx], u = cur[at - size_t(by) * w], d = cur[at + size_t(by) * w];
            const float bend = 4 * c - l - r - u - d;
            if ((l - r) * (l - r) + (u - d) * (u - d) < .05f * bend * bend) continue;
            const float px = static_cast<float>(x) + 0.5f * static_cast<float>(bx), py = static_cast<float>(y) + 0.5f * static_cast<float>(by);
            ++m->scored;
            m->err_zero += static_cast<uint64_t>(std::fmin(std::fabs(c - before(px + shift_x, py + shift_y)), 1.f) * kErrorScale);
            for (uint32_t k = 0; k < kHypotheses; ++k) {
                float sx, sy; Scale(k, w, h, &sx, &sy);
                const float mx = (Rooted(k) ? rx * std::fabs(rx) : rx) * sx, my = (Rooted(k) ? ry * std::fabs(ry) : ry) * sy;
                const auto error = [&](float ox, float oy) {
                    return static_cast<uint64_t>(std::fmin(std::fabs(c - before(px + ox + mx, py + oy + my)), 1.f) * kErrorScale);
                };
                m->err[k] += error(shift_x, shift_y);
                m->err[k + kHypotheses] += error(0.f, 0.f);
                if (static_cast<int>(k) != along_kind * 4) continue;
                if (std::fabs(mx) > kAlong) ++m->along_x;
                if (std::fabs(my) > kAlong) ++m->along_y;
            }
        }
}

constexpr uint64_t kMinScored = 256; // textured pixels with motion for a frame to count
class Decider {
public:
    struct Limits {
        uint64_t min_scored = kMinScored;
        double good_ratio = 0.8;     // best warp error / zero-motion error to call a frame good
        double keep_ratio = 1.02;    // the way in use counts against itself above this (worse than no motion),
        double keep_win = 0.97;      // and for itself up to this
        uint32_t keep_doubt = 240;   // pictures in a row no better than no motion, before those count against it as well
        double margin = 0.95;        // the best must beat every other way by this ratio too, but for partners that make no difference
        double still_axis = 0.05;    // part of the scored pixels that may move along an axis that "hardly moves"
        uint32_t window = 32;        // measured frames remembered
        uint32_t lock_good = 24;     // frames in the window that speak for a way to start using it
        uint32_t lock_best = 6;      // of those, frames where it was the best itself
        uint32_t keep_good = 8;      // of the last `window` times it was clearly right or wrong, right fewer times than this stops it
        uint32_t swap_sign = 4;      // clear losses to the same partner, with no clear win between, before the partner is used instead
        uint32_t swap_shift = 8;
        uint32_t swap_proven = 16;   // where the way in use has won clearly this often against that partner itself: a repeating pattern
                                     // (a fence, bricks, cloth) seen half a repeat further on looks like motion the other way for a while
    };
    Decider() = default;
    explicit Decider(const Limits& l) : lim_(l) {}

    // One frame's counters for candidate c. Returns true when the used (candidate, way) changed.
    bool Add(uint32_t c, const Measure& m)
    {
        if (c >= kCandidates) return false;
        ++measured_;
        last_ = m; last_c_ = c;
        int best = -1;
        // Ways told apart from the best only by points that make no difference (1 sign of x, 2 sign of y, 4 the shift): bit k for the way that
        // differs in the points k. Two points that make none alone can still make one together, so each way counts for itself.
        uint32_t ties = 1;
        double rb = 0, rival = 0;
        if (m.scored >= lim_.min_scored && m.err_zero > 0) {
            for (uint32_t h = 0; h < kWays; ++h)
                if (best < 0 || m.err[h] < m.err[best]) best = static_cast<int>(h);
            // That the motion holds the shift is believed only where it clearly predicts better.
            if (best >= static_cast<int>(kHypotheses) && !Clear(m, best, Partner(best, 2))) best -= static_cast<int>(kHypotheses);
            const bool kind_seen = m.along_kind == best % static_cast<int>(kHypotheses) / 4;
            const auto still = [&](uint64_t along) { return kind_seen && static_cast<double>(along) <= lim_.still_axis * static_cast<double>(m.scored); };
            const bool may[3] = {still(m.along_x), still(m.along_y), true};
            for (uint32_t apart = 1; apart < 8; ++apart) {
                bool same = true;
                int h = best;
                for (int point = 0; point < 3; ++point)
                    if (apart >> point & 1u) { same = same && may[point] && !Clear(m, best, Partner(best, point)); h = Partner(h, point); }
                if (same && !Clear(m, best, h)) ties |= 1u << apart;
            }
            uint64_t other = UINT64_MAX;
            for (int h = 0; h < static_cast<int>(kWays); ++h)
                if (!Among(best, ties, h)) other = (std::min)(other, m.err[h]);
            rb = static_cast<double>(m.err[best]) / static_cast<double>(m.err_zero);
            rival = static_cast<double>(other) / static_cast<double>(m.err_zero);
        }
        if (best >= 0) best_of_[c] = best;
        last_best_ = best; last_ratio_ = rb; last_second_ = rival;
        if (m.scored < lim_.min_scored) { ++quiet_; return false; } // nothing to judge by: not a frame against
        const bool good = best >= 0 && rb <= lim_.good_ratio && rb < rival && rb <= lim_.margin * rival;
        // Slow or fine motion can predict too little better to prove a way. The one in use has proven itself: while it
        // beats no motion, such a frame speaks for it. Motion that holds the shift predicts a still picture just as well as none.
        if (used_c_ == static_cast<int>(c)) {
            if (good) keep(Among(best, ties, used_h_));
            else {
                const double own = static_cast<double>(m.err[used_h_]) / static_cast<double>((std::max)(m.err_zero, uint64_t{1}));
                const double held = UsedHeld() ? 1.05 : 1.0;
                doubts_ = own >= held ? doubts_ + 1 : 0;
                if (own < lim_.keep_ratio * held && doubts_ <= lim_.keep_doubt) {
                    if (own <= lim_.keep_win && m.err_zero) keep(true);
                    ++quiet_;
                    return false;
                }
                keep(false);
            }
        }
        if (!good) best = -1;
        votes_[c][pos_[c]] = Vote{static_cast<int8_t>(best), static_cast<uint8_t>(ties)};
        const uint32_t newest = pos_[c];
        pos_[c] = (pos_[c] + 1) % lim_.window;
        if (filled_[c] < lim_.window) ++filled_[c];
        if (good) ++good_frames_;
        const int before_c = used_c_, before_h = used_h_;
        if (used_c_ == static_cast<int>(c)) {
            if (good) challenge(c, m, best, ties, votes_[c][newest].beat);
            if (used_h_ == before_h && kept_for_ < lim_.keep_good) stop_using();
        }
        if (used_c_ < 0) {
            int pick = -1;
            uint32_t most = 0;
            for (int h = 0; h < static_cast<int>(kWays); ++h) {
                const uint32_t n = was_best(c, h);
                if (n >= lim_.lock_best && n > most && speak_for(c, h) >= lim_.lock_good) { pick = h; most = n; }
            }
            if (pick >= 0) { used_c_ = static_cast<int>(c); used_h_ = pick; begin_use(); ++locked_; }
        }
        return before_c != used_c_ || before_h != used_h_;
    }
    void Reset() { *this = Decider(lim_); }
    // Candidate set changed: forget its frames, drop it if it was used.
    void ResetCandidate(uint32_t c)
    {
        if (c >= kCandidates) return;
        forget(c);
        best_of_[c] = -1;
        if (used_c_ == static_cast<int>(c)) stop_using();
    }
    int UsedCandidate() const { return used_c_; }
    int UsedEncoding() const { return used_h_ < 0 ? -1 : used_h_ % static_cast<int>(kHypotheses); }
    bool UsedHeld() const { return used_h_ >= static_cast<int>(kHypotheses); } // its motion holds the difference of the sample positions
    // The kind the next picture's kAlongX and kAlongY are counted for in candidate c; -1: none yet.
    int AlongKind(uint32_t c = 0) const { const int h = best_of_[c]; return h < 0 ? -1 : h % static_cast<int>(kHypotheses) / 4; }
    uint64_t Measured() const { return measured_; }
    uint64_t GoodFrames() const { return good_frames_; }
    uint64_t Locked() const { return locked_; }
    uint64_t Dropped() const { return dropped_; }
    uint64_t Swapped() const { return swapped_; }
    uint64_t Quiet() const { return quiet_; } // frames with too little to score, left out
    const Measure& Last() const { return last_; }
    uint32_t LastCandidate() const { return last_c_; }
    int LastBest() const { return last_best_; } // a way: LastBest() % kHypotheses is the encoding
    double LastRatio() const { return last_ratio_; }
    double LastSecond() const { return last_second_; }

private:
    struct Vote { int8_t best = -1; uint8_t ties = 0; int8_t beat = -1; }; // beat: the partner that clearly beat the way in use
    static int Partner(int h, int point)
    {
        const int half = static_cast<int>(kHypotheses);
        return point == 2 ? (h + half) % (2 * half) : h / half * half + (h % half ^ (1 << point));
    }
    // h is `best`, or differs from it only in points that make no difference.
    static bool Among(int best, uint32_t ties, int h)
    {
        const int half = static_cast<int>(kHypotheses), a = best % half, b = h % half;
        if (a / 4 != b / 4) return false;
        const uint32_t apart = static_cast<uint32_t>(a ^ b) | (best / half != h / half ? 4u : 0u);
        return (ties >> apart & 1u) != 0;
    }
    bool Clear(const Measure& m, int a, int b) const
    {
        return m.err[a] < m.err[b] && static_cast<double>(m.err[a]) <= lim_.margin * static_cast<double>(m.err[b]);
    }
    void challenge(uint32_t c, const Measure& m, int best, uint32_t ties, int8_t& beat)
    {
        if (challenger_ >= 0 && Clear(m, used_h_, challenger_)) challenger_ = -1;
        for (int point = 0; point < 3; ++point)
            if (Among(best, ties, used_h_) && Clear(m, used_h_, Partner(used_h_, point)) && wins_[point] < lim_.swap_proven) ++wins_[point];
        for (int point = 0; point < 3; ++point) {
            const int p = Partner(used_h_, point);
            if (!Among(best, ties, p) || !Clear(m, p, used_h_)) continue;
            losses_ = challenger_ == p ? losses_ + 1 : 1;
            challenger_ = p;
            beat = static_cast<int8_t>(p);
            uint32_t lost = 0; // of the frames remembered, for one that wins most of them but never enough in a row
            for (uint32_t i = 0; i < filled_[c]; ++i) lost += votes_[c][i].beat == p ? 1u : 0u;
            if (lost < lim_.lock_good && losses_ < (wins_[point] >= lim_.swap_proven ? lim_.swap_proven : point == 2 ? lim_.swap_shift : lim_.swap_sign)) return;
            used_h_ = p;
            begin_use();
            ++swapped_;
            forget(c); // the frames remembered spoke for the other one
            return;
        }
    }
    void forget(uint32_t c) { votes_[c].fill(Vote{}); pos_[c] = 0; filled_[c] = 0; }
    void begin_use()
    {
        challenger_ = -1;
        losses_ = doubts_ = keep_at_ = 0;
        for (auto& w : wins_) w = 0;
        kept_.fill(true); // it has just been proven
        kept_for_ = lim_.window;
    }
    void keep(bool speaks_for)
    {
        if (speaks_for) doubts_ = 0;
        bool& oldest = kept_[keep_at_];
        kept_for_ += uint32_t(speaks_for) - uint32_t(oldest);
        oldest = speaks_for;
        keep_at_ = (keep_at_ + 1) % lim_.window;
    }
    void stop_using() { used_c_ = -1; used_h_ = -1; challenger_ = -1; ++dropped_; }
    uint32_t speak_for(uint32_t c, int h) const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < filled_[c]; ++i) n += votes_[c][i].best >= 0 && Among(votes_[c][i].best, votes_[c][i].ties, h) ? 1u : 0u;
        return n;
    }
    uint32_t was_best(uint32_t c, int h) const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < filled_[c]; ++i) n += votes_[c][i].best == h ? 1u : 0u;
        return n;
    }
    Limits lim_;
    std::array<std::array<Vote, 64>, kCandidates> votes_{};
    uint32_t pos_[kCandidates]{}, filled_[kCandidates]{};
    int used_c_ = -1, used_h_ = -1, challenger_ = -1;
    std::array<bool, 64> kept_{}; // the last times the way in use was clearly right or wrong
    uint32_t kept_for_ = 0, keep_at_ = 0, doubts_ = 0;
    uint32_t losses_ = 0, wins_[3]{}; // wins_: of the way in use against its partner in each point
    int best_of_[kCandidates] = {-1, -1};
    uint64_t measured_ = 0, good_frames_ = 0, locked_ = 0, dropped_ = 0, swapped_ = 0, quiet_ = 0;
    Measure last_{};
    uint32_t last_c_ = 0;
    int last_best_ = -1;
    double last_ratio_ = 0, last_second_ = 0;
};

} // namespace na::j2::game_motion
