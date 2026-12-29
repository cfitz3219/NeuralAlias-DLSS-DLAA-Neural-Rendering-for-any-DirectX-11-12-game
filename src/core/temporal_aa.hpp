// A game's own temporal anti-aliasing: what the frames show of it, and the rules and books for DLAA working with it
// (in the place of its temporal pass, over it or before it; the game keeps its own history and sample shift).
//
// Two facts are learned from what the game does, never from its name:
//  1. Its own sample shift ("jitter"). It is read from a jittered camera matrix and an unjittered matrix of
//     the same camera that the game uploads in the same frame (engines with temporal AA need the unjittered
//     one for their motion vectors). The unjittered matrix is the anchor: two pictures alone only give how the
//     shift changed between frames, never where it sits.
//  2. A temporal pass: a draw or dispatch that reads this frame's picture together with a picture that the
//     same pass made in the frame before (its history), followed across consecutive frames, with where its
//     output goes (the screen or somewhere else) and how its history is kept (the pass's own earlier output,
//     or a copy of it).
// From both comes one verdict per observation window: what kind of anti-aliasing the frames show, which
// replacement route would qualify, and in plain words why not when none does.
// While DLAA does so, both APIs keep the same books with RouteLedger: what each engaged frame did, whether it runs on
// the coming frames, the five-FPS limit and what the menu says.
//
// Pure CPU logic: no graphics API, no clocks. The API layers feed traced frames and camera constant bytes.
//
// Shift conventions: render-pixel content displacement, +x right, +y down; clip = M * X (column vectors,
// rows of M as stored here). Adding k * row_w to row_x moves every point by k * W / 2 pixels; adding
// k * row_w to row_y moves it by -k * H / 2 pixels (the D3D viewport flips y).
#pragma once
#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace na::taa {

// --------------------------------------------------------------------------------------------------------
// 1. The game's sample shift
// --------------------------------------------------------------------------------------------------------
using Mat = std::array<double, 16>;

inline double Dot3(const Mat& a, int ra, const Mat& b, int rb)
{
    return a[ra * 4] * b[rb * 4] + a[ra * 4 + 1] * b[rb * 4 + 1] + a[ra * 4 + 2] * b[rb * 4 + 2];
}

// The off-axis share of rows x and y along row w (first three entries). For a perspective projection, alone
// or times a rigid view, it does not change when the camera moves; a sample shift adds to it exactly.
inline bool OffAxis(const Mat& m, double q[2])
{
    const double rr = Dot3(m, 3, m, 3);
    if (!(rr > 1e-12) || !std::isfinite(rr)) return false;
    q[0] = Dot3(m, 0, m, 3) / rr;
    q[1] = Dot3(m, 1, m, 3) / rr;
    return std::isfinite(q[0]) && std::isfinite(q[1]);
}

// a = b + k0 * row_w (row x) and b + k1 * row_w (row y), rows z and w equal: one camera, with a shift between the two
// (Shifted) or none (Same: a frame whose sample sits on the pixel centre, or a game that has stopped shifting).
enum class PairKind : uint8_t { No, Same, Shifted };
inline PairKind ComparePair(const Mat& a, const Mat& b, double k[2])
{
    for (int i = 8; i < 16; ++i)
        if (a[i] != b[i] && std::fabs(a[i] - b[i]) > 1e-6 * (std::fabs(a[i]) + std::fabs(b[i])) + 1e-12) return PairKind::No;
    // The shift from the matrices' rotation part alone. Their last column holds the camera's distance from the middle of
    // the game's world, in numbers so large out there that a float rounds away far more than a sample's shift.
    const double rr = Dot3(b, 3, b, 3);
    if (!(rr > 1e-12) || !std::isfinite(rr)) return PairKind::No;
    bool any = false;
    for (int axis = 0; axis < 2; ++axis) {
        double d[4], dr = 0, scale = 0;
        for (int c = 0; c < 4; ++c) {
            d[c] = a[axis * 4 + c] - b[axis * 4 + c];
            if (c < 3) dr += d[c] * b[12 + c];
            scale += std::fabs(a[axis * 4 + c]) + std::fabs(b[axis * 4 + c]);
        }
        k[axis] = dr / rr;
        double e2 = 0;
        for (int c = 0; c < 4; ++c) {
            const double e = d[c] - k[axis] * b[12 + c];
            e2 += e * e;
        }
        if (!std::isfinite(k[axis]) || std::sqrt(e2) > 1e-5 * scale + 1e-6 * std::fabs(b[15]) + 1e-9) return PairKind::No;
        if (std::fabs(k[axis]) > 1e-9) any = true;
    }
    return any ? PairKind::Shifted : PairKind::Same;
}
// False when the two are not one camera with a shift between them, or when they are identical.
inline bool PairShift(const Mat& a, const Mat& b, double k[2]) { return ComparePair(a, b, k) == PairKind::Shifted; }

// Whether row z runs along row w, or holds nothing but its last number. `rr`: Dot3 of row w with itself.
inline bool DepthAlongView(const Mat& m, double rr)
{
    const double zz = Dot3(m, 2, m, 2), zw = Dot3(m, 2, m, 3);
    return zz <= 1e-10 * rr || zw * zw >= (1.0 - 1e-4) * zz * rr;
}

// A perspective camera for a w x h picture, alone or times a rigid view: rows x and y without their share along row w
// stand square to each other with the picture's own proportions, and row z runs along row w. An inverse matrix read the
// other way round, a shadow or cube camera, or noise is none of that.
inline bool PlausibleCamera(const Mat& m, uint32_t w, uint32_t h, double q[2])
{
    if (!w || !h || !OffAxis(m, q)) return false;
    double xx = 0, yy = 0, xy = 0;
    for (int c = 0; c < 3; ++c) {
        const double x = m[c] - q[0] * m[12 + c], y = m[4 + c] - q[1] * m[12 + c];
        xx += x * x;
        yy += y * y;
        xy += x * y;
    }
    if (!(xx > 1e-12) || !(yy > 1e-12) || std::fabs(xy) > 2e-3 * std::sqrt(xx * yy)) return false;
    const double proportion = std::sqrt(xx / yy) * double(w) / double(h);
    if (proportion < 0.96 || proportion > 1.04) return false;
    return DepthAlongView(m, Dot3(m, 3, m, 3));
}

// What a camera shows of itself without its sample shift: how far it is zoomed on each axis, and where it looks.
struct Look { double fx = 0, fy = 0, dir[3] = {0, 0, 0}; };
inline bool LookOf(const Mat& m, Look& out)
{
    double q[2];
    if (!OffAxis(m, q)) return false;
    const double rr = std::sqrt(Dot3(m, 3, m, 3));
    double xx = 0, yy = 0;
    for (int c = 0; c < 3; ++c) {
        const double x = m[c] - q[0] * m[12 + c], y = m[4 + c] - q[1] * m[12 + c];
        xx += x * x;
        yy += y * y;
        out.dir[c] = m[12 + c] / rr;
    }
    out.fx = std::sqrt(xx) / rr;
    out.fy = std::sqrt(yy) / rr;
    return out.fx > 1e-9 && out.fy > 1e-9;
}
inline double ZoomApart(const Look& a, const Look& b) { return std::fabs(std::log(a.fx / b.fx)) + std::fabs(std::log(a.fy / b.fy)); }
// How unlike two pictures of what may be one camera are: another lens counts most, then another direction.
inline double Unlike(const Look& a, const Look& b)
{
    return ZoomApart(a, b) + 0.25 * (1.0 - (a.dir[0] * b.dir[0] + a.dir[1] * b.dir[1] + a.dir[2] * b.dir[2]));
}

struct MatrixSpot {
    uint64_t place = 0;   // where the bytes came from, stable across frames (binding place, not the buffer object)
    uint32_t offset = 0;  // byte offset in those bytes
    bool transposed = false;
    uint32_t weight = 0;  // draws of the scene those bytes stayed bound for (0: not known)
    Mat m{};
};

// Possible perspective matrices at 16-byte steps, read as stored and transposed (the storage order alone does
// not say which convention the game multiplies with). Row z of one runs along row w, or is nothing but its last number,
// whatever view and object it was multiplied with: nearly all other constants fail that. The pair test removes the rest.
inline void FindSpots(const uint8_t* bytes, size_t size, uint64_t place, std::vector<MatrixSpot>& out, uint64_t weight = 0)
{
    if (!bytes) return;
    for (size_t off = 0; off + 64 <= size; off += 16) {
        float f[16];
        std::memcpy(f, bytes + off, 64);
        bool ok = true;
        float mag = 0;
        for (float v : f) {
            if (!std::isfinite(v) || std::fabs(v) > 1e7f) { ok = false; break; }
            mag = (std::max)(mag, std::fabs(v));
        }
        if (!ok || mag < 1e-6f) continue;
        for (int t = 0; t < 2; ++t) {
            MatrixSpot s;
            s.place = place;
            s.offset = uint32_t(off);
            s.transposed = t == 1;
            s.weight = uint32_t((std::min)(weight, uint64_t(0xffffffffu)));
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) s.m[r * 4 + c] = t ? f[c * 4 + r] : f[r * 4 + c];
            const double rr = Dot3(s.m, 3, s.m, 3);
            if (rr < 1e-8 || Dot3(s.m, 0, s.m, 0) < 1e-8 || Dot3(s.m, 1, s.m, 1) < 1e-8 || !DepthAlongView(s.m, rr)) continue;
            out.push_back(s);
        }
    }
}

struct ShiftSample { uint64_t frame = 0; double x = 0, y = 0; };

// What a run of shifts looks like (oldest first).
namespace pattern {
// Frames until the shift repeats, from the newest run of consecutive frames; 0 = not seen to repeat. `few_odd`: a few of
// them may be odd readings (an old block, another camera's), each of which breaks the comparison twice.
inline uint32_t Cycle(const std::vector<ShiftSample>& s, bool few_odd = false)
{
    if (s.size() < 8) return 0;
    size_t start = s.size() - 1;
    while (start > 0 && s[start - 1].frame + 1 == s[start].frame && s.size() - start < 96) --start;
    const size_t n = s.size() - start;
    for (uint32_t p = 2; p <= 32 && 2 * p <= n; ++p) {
        size_t may = few_odd ? 2 + (n - p) / 8 : 0;
        bool same = true;
        for (size_t i = start + p; i < s.size() && same; ++i)
            if (!(std::fabs(s[i].x - s[i - p].x) < 3e-3 && std::fabs(s[i].y - s[i - p].y) < 3e-3)) same = may-- > 0;
        if (same) return p;
    }
    return 0;
}
inline uint32_t Distinct(const std::vector<ShiftSample>& v, size_t from, size_t to, bool x_axis)
{
    std::vector<double> seen;
    for (size_t i = from; i < to && seen.size() < 8; ++i) {
        const double val = x_axis ? v[i].x : v[i].y;
        if (std::none_of(seen.begin(), seen.end(), [&](double s) { return std::fabs(s - val) < 0.01; })) seen.push_back(val);
    }
    return uint32_t(seen.size());
}
inline void Range(const std::vector<ShiftSample>& v, double lo[2], double hi[2])
{
    lo[0] = lo[1] = hi[0] = hi[1] = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        const double c[2] = {v[i].x, v[i].y};
        for (int k = 0; k < 2; ++k) {
            lo[k] = i ? (std::min)(lo[k], c[k]) : c[k];
            hi[k] = i ? (std::max)(hi[k], c[k]) : c[k];
        }
    }
}
// How a value steps from frame to frame beside how far it spreads: about 2 or more for any sample pattern (each sample
// lands somewhere else), near 0 for a value that moves smoothly (a lens, a sway).
inline double Jumpiness(const std::vector<ShiftSample>& v)
{
    double mx = 0, my = 0;
    for (const auto& s : v) { mx += s.x; my += s.y; }
    if (v.empty()) return 0;
    mx /= double(v.size());
    my /= double(v.size());
    double var = 0, step = 0;
    size_t steps = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        var += (v[i].x - mx) * (v[i].x - mx) + (v[i].y - my) * (v[i].y - my);
        if (i && v[i - 1].frame + 1 == v[i].frame) {
            step += (v[i].x - v[i - 1].x) * (v[i].x - v[i - 1].x) + (v[i].y - v[i - 1].y) * (v[i].y - v[i - 1].y);
            ++steps;
        }
    }
    return steps && var > 1e-12 ? (step / double(steps)) / (var / double(v.size())) : 0;
}
// One and the same value on more than half of the frames: no sample pattern (two samples in turn have each on half).
inline bool MostlyOne(const std::vector<ShiftSample>& v)
{
    const ShiftSample* one = nullptr; // the only value that can be
    size_t n = 0;
    const auto same = [](const ShiftSample& a, const ShiftSample& b) { return std::fabs(a.x - b.x) < 3e-3 && std::fabs(a.y - b.y) < 3e-3; };
    for (const auto& s : v) {
        if (!n) one = &s;
        n = !n || same(s, *one) ? n + 1 : n - 1;
    }
    return one && size_t(std::count_if(v.begin(), v.end(), [&](const ShiftSample& s) { return same(s, *one); })) * 2 > v.size() + 2;
}
// Astra's starting counts: at least 12 informative frames in each of two disjoint windows, different samples on each
// axis, every shift inside a pixel. A short pattern (two samples in turn, or samples along one axis only) has fewer
// different values: it counts when it repeats exactly over the whole run and really moves.
// Returns nullptr when `s` is a sample pattern, else why not; `*learning`: more frames may still decide. `proven`: it was
// one until now. One odd reading then proves nothing against it: a pattern of two samples was lost for 96 frames by it.
inline const char* Judge(const std::vector<ShiftSample>& s, bool* learning, bool proven = false)
{
    *learning = false;
    for (const auto& x : s)
        if (std::fabs(x.x) > 1.0 || std::fabs(x.y) > 1.0) return "a shift larger than one pixel was read: not a sample pattern";
    if (s.size() < 24) { *learning = true; return "fewer than 24 frames read from the camera"; }
    // Window one: the first 12 samples; window two: samples at least 16 frames after window one ends.
    const size_t w1_end = 12;
    const uint64_t gap_frame = s[w1_end - 1].frame + 16;
    size_t w2 = w1_end;
    while (w2 < s.size() && s[w2].frame < gap_frame) ++w2;
    if (s.size() - w2 < 12) { *learning = true; return "waiting for a second, separate window of frames"; }
    if (Distinct(s, 0, w1_end, true) >= 3 && Distinct(s, 0, w1_end, false) >= 3 &&
        Distinct(s, w2, s.size(), true) >= 3 && Distinct(s, w2, s.size(), false) >= 3) return nullptr;
    double lo[2], hi[2];
    Range(s, lo, hi);
    if ((std::max)(hi[0] - lo[0], hi[1] - lo[1]) > 0.02 && Cycle(s, proven)) return nullptr;
    return "the shift neither takes three different values on each axis nor repeats exactly";
}
} // namespace pattern

// Learns the game's sample shift from its cameras and reads it every frame their bytes are seen: from a jittered and an
// unjittered matrix of the same camera (a pair), or, for a game that uploads no unjittered copy, from the jittered
// matrix alone (its off-axis share does not change when the camera moves, so what moves in it is the sample).
class ShiftTracker {
public:
    enum class State : uint8_t { NoPair, Learning, Undecided, Proven };
    struct Report {
        State state = State::NoPair;
        bool solo = false;          // read from one matrix alone
        bool numbers = false;       // read from two plain numbers in the game's constants (temporal_aa_pictures.hpp)
        bool still = false;         // measured: the picture does not shift from frame to frame at all
        bool live = true;           // it still moves (false: the game stopped shifting, its TAA is off)
        uint32_t pairs_seen = 0;    // distinct place pairs ever matched
        uint32_t samples = 0;       // shifts read from the chosen camera (ours not in the matrices)
        uint32_t contaminated = 0;  // frames whose matrices also held our own shift (taken out again)
        uint32_t cycle = 0;         // frames until the shift repeats, 0 = not seen
        double min_x = 0, max_x = 0, min_y = 0, max_y = 0;
        double last_x = 0, last_y = 0;
        uint64_t last_frame = 0;
        uint64_t jittered_place = 0, neutral_place = 0;
        uint32_t jittered_offset = 0, neutral_offset = 0;
        bool transposed = false;
        const char* why = "no camera of the game has been seen to shift from frame to frame";
    };
    static constexpr double kNoShift = 5e-3;      // pixels; what is left of a float's rounding stays well below, any sample far above
    static constexpr uint32_t kStillFrames = 48;  // frames in a row with no shift at all: the game stopped shifting
    static constexpr uint32_t kIdleFrames = 1200; // frames of looking without an answer: the search rests in between
    static constexpr uint32_t kSettledFrames = 240; // frames in a row the shift was known: nothing to look for
    static constexpr uint32_t kUnreadFrames = 96; // frames in a row without the camera: it is no longer uploaded
    static constexpr uint32_t kQuietFrames = 8;   // frames in a row without a shift: enough where the temporal pass went as well
    // Frames, close together, on which a camera known to shift showed more than a pixel. One or two come with a change of
    // the picture's size (the game's numbers are still the old size's): they are left out. More: it is another camera now.
    static constexpr uint32_t kWildFrames = 8;
    static constexpr int kTrusted = 16; // of its last 32 frames (Fits)
    static constexpr int kClearly = 8;  // more of them than another camera

    // Places worth reading this frame: all of them on a learning frame (one of 8, or fewer: every()), otherwise only the
    // places of cameras already followed, every frame (a cycle of 8 samples read every 8th frame would look constant).
    bool WantPlace(uint64_t place, uint64_t frame) const
    {
        return learning_frame(frame) || Follows(place);
    }
    bool Follows(uint64_t place) const
    {
        for (const auto& t : tracks_) if (t.place_a == place || t.place_b == place) return true;
        for (const auto& s : solos_) if (s.place == place) return true;
        return std::any_of(homes_.begin(), homes_.end(), [&](const Home& o) { return o.place == place; });
    }
    bool WantAny(uint64_t frame) const { return learning_frame(frame) || !tracks_.empty() || !solos_.empty(); }
    bool LearningFrame(uint64_t frame) const { return learning_frame(frame); }
    // The places followed: what a frame that is not a learning frame reads.
    void Followed(std::vector<uint64_t>& out) const
    {
        const auto add = [&](uint64_t p) { if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p); };
        for (const auto& t : tracks_) { add(t.place_a); add(t.place_b); }
        for (const auto& s : solos_) add(s.place);
        for (const Home& o : homes_) add(o.place);
    }
    // At the end of every frame: whether the frames show a pass that blends them (every() goes by it). A pass that comes
    // into sight is looked at in earnest.
    void Needed(bool pass_seen)
    {
        if (Live()) {
            idle_ = 0;
            if (settled_ < kSettledFrames) ++settled_;
        } else {
            settled_ = 0;
            if (pass_seen && !needed_) idle_ = 0;
            else if (idle_ < kIdleFrames) ++idle_;
        }
        needed_ = pass_seen;
    }
    // A camera that seems to shift was only ever seen with our own sample written into the game's matrices: the layer
    // leaves ours out for some frames, so that what still moves is the game's alone.
    bool WantQuiet() const { return quiet_left_ != 0; }

    // One frame's spots. `w`, `h`: the size of the picture the scene is drawn at. `ours_in_matrix`: our own
    // shift (`ours_x`, `ours_y`, pixels) was written into the game's jittered camera upload this frame, so its
    // bytes hold both shifts; ours is taken out again. `foretold`: the shift this frame should have, where that is known.
    void Frame(uint64_t frame, const std::vector<MatrixSpot>& spots, uint32_t w, uint32_t h, bool ours_in_matrix,
               double ours_x = 0, double ours_y = 0, const double* foretold = nullptr)
    {
        if (!w || !h) return;
        expects_ = foretold != nullptr;
        for (int k = 0; k < 2; ++k) expected_[k] = foretold ? foretold[k] : 0;
        now_ = frame;
        ++tick_;
        if (!ours_in_matrix) ours_x = ours_y = 0;
        past_.Forget(frame);
        if (spots.size() >= 2) pairs(frame, spots, w, h, ours_in_matrix, ours_x, ours_y);
        for (auto& t : tracks_) {
            if (t.decided && t.last_frame != frame) still_pair(t, frame, spots);
            if (t.last_frame == frame || t.still_frame == frame) t.tick = tick_;
        }
        forget_pairs();
        // Also while a pair tells the shift: it may be another view's, proven before the scene's own camera was.
        solos(frame, spots, w, h, ours_in_matrix, ours_x, ours_y);
        copies(frame);
        score(tracks_);
        score(solos_);
        look_elsewhere(spots, w, h, ours_x, ours_y);
        if (const Solo* one = solo_in_use()) in_use_ = key_of(*one);
        else if (const Track* two = best()) in_use_ = key_of(*two);
        for (const auto& s : spots)
            if (std::any_of(solos_.begin(), solos_.end(), [&](const Solo& x) { return x.face.tick && x.At(s); }) ||
                std::any_of(tracks_.begin(), tracks_.end(), [&](const Track& x) { return x.face.tick && x.Holds(s); })) past_.Add(frame, s.m);
        // Whether the camera in use still shifts.
        double x = 0, y = 0;
        if (chosen_state() == State::Proven) {
            if (!read(frame, &x, &y)) ++unread_;
            else {
                unread_ = 0;
                if (std::fabs(x) < kNoShift && std::fabs(y) < kNoShift) ++still_;
                else still_ = 0;
            }
        }
        // Ours out of the way for a while, a few times at most.
        if (quiet_left_) --quiet_left_;
        else if (ours_in_matrix && quiet_asks_ < 3 && chosen_state() != State::Proven &&
                 std::any_of(solos_.begin(), solos_.end(), [](const Solo& s) { return s.with_ours >= 8 && s.raw.size() < 24; })) {
            ++quiet_asks_;
            quiet_left_ = 80;
        }
    }

    Report GetReport() const
    {
        Report r;
        r.pairs_seen = uint32_t(tracks_.size());
        r.live = live();
        const Track* t = best();
        if (const Solo* s = solo_in_use()) {
            r.solo = true;
            r.state = s->state;
            r.why = s->why;
            r.contaminated = s->with_ours;
            r.jittered_place = s->place;
            r.jittered_offset = s->offset;
            r.transposed = s->transposed;
            describe(r, s->shifts);
            return r;
        }
        if (!t) {
            // Nothing decided yet: say how far the most advanced one got.
            for (const auto& x : tracks_)
                if (!t || x.raw.size() > t->raw.size()) t = &x;
            if (t) {
                r.state = t->state;
                r.why = t->why;
                r.contaminated = t->contaminated;
            } else if (const Solo* s = best_solo()) {
                r.solo = true;
                r.state = s->state;
                r.why = s->why;
                r.contaminated = s->with_ours;
            } else if (given_up_) {
                r.state = State::Undecided;
                r.why = given_up_;
            }
            return r;
        }
        r.jittered_place = t->jittered_is_a ? t->place_a : t->place_b;
        r.neutral_place = t->jittered_is_a ? t->place_b : t->place_a;
        r.jittered_offset = t->jittered_is_a ? t->offset_a : t->offset_b;
        r.neutral_offset = t->jittered_is_a ? t->offset_b : t->offset_a;
        r.transposed = t->transposed;
        r.contaminated = t->contaminated;
        describe(r, t->shifts);
        r.state = t->state;
        r.why = t->why;
        return r;
    }

    // The game's shift for `frame`, only once proven and only when read for that very frame (zero when its sample sat
    // on the pixel centre).
    bool Current(uint64_t frame, double* x, double* y) const { return chosen_state() == State::Proven && read(frame, x, y); }
    // Of what Current says of the last frame given: the camera read is the one followed, not some other one at its place, its
    // shifts have been right lately, and no block at another place holds it with the shift that was foretold.
    bool Itself() const
    {
        if (elsewhere_ == now_) return false;
        if (const Solo* s = solo_in_use()) return s->face.tick == tick_ && s->fits.Score() >= kTrusted;
        const Track* t = best();
        return t && t->state == State::Proven && t->face.tick == tick_ && t->fits.Score() >= kTrusted;
    }
    // The game still shifts its cameras (its TAA is on). False again once they stand still, or are gone, for a while.
    bool Live() const { return chosen_state() == State::Proven && live(); }
    bool Proven() const { return chosen_state() == State::Proven; }
    // The camera was read on the last few frames and did not shift: the TAA may just have been turned off.
    bool Stands() const { return still_ >= kQuietFrames; }
    // On `frame` a camera without a shift stood at the place of the one in use, and looked unlike it: it was not taken for it.
    bool Another(uint64_t frame) const { return another_ == frame && frame; }
    // The same, or it was not read at all.
    bool Quiet() const { return Stands() || unread_ >= kQuietFrames; }

    void Reset() { *this = ShiftTracker{}; }

private:
    struct Copies { // how often this camera was the other one's from the frame before (a "previous camera" kept for motion)
        std::array<uint16_t, 12> same{}, other{};
        Mat now{}, before{};
        uint64_t now_frame = 0, before_frame = 0;
        void Take(uint64_t frame, const Mat& m)
        {
            if (now_frame == frame) return;
            before = now;
            before_frame = now_frame;
            now = m;
            now_frame = frame;
        }
        // Not every frame has to say so: one drawn with an old block, or whose block was not read, is followed by a "previous
        // camera" that was never the current one.
        bool Late(size_t k) const { return same[k] >= 8 && other[k] * 2u <= same[k]; }
    };
    // The matrices that stood at the followed places on the last few frames. One of them again, beside another that is new,
    // is a camera of a frame before that the game kept (a camera that stands still is new with every sample of its shift).
    struct Past {
        static constexpr uint64_t kFrames = 3;
        struct One { uint64_t hash, frame; };
        std::vector<One> all;
        static uint64_t Hash(const Mat& m)
        {
            uint64_t h = 0xcbf29ce484222325ull;
            for (const double v : m) {
                uint64_t bits;
                std::memcpy(&bits, &v, 8);
                h = (h ^ bits) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 29;
            }
            return h;
        }
        void Add(uint64_t frame, const Mat& m) { all.push_back({Hash(m), frame}); }
        // How many frames ago it stood there last, 0: it did not.
        uint32_t Age(uint64_t frame, const Mat& m) const
        {
            const uint64_t h = Hash(m);
            uint32_t age = 0;
            for (const One& o : all)
                if (o.hash == h && o.frame < frame && (!age || frame - o.frame < age)) age = uint32_t(frame - o.frame);
            return age;
        }
        void Forget(uint64_t frame)
        {
            all.erase(std::remove_if(all.begin(), all.end(), [&](const One& o) { return o.frame + kFrames < frame || o.frame > frame; }), all.end());
        }
    };
    // Several cameras may stand at one place in turn, or on one frame: a mirror's, another view's, the scene's without the
    // shift, the one of a frame before. The one that is followed is known again by its lens and where it looks. After a cut
    // it looks like none of them: one that is shifted has the game's shift whoever it is; one that is not says nothing. And
    // where the shift of the frame is foretold, the one that has it comes before all others.
    struct Face {
        static constexpr double kAlike = 0.03, kNever = 1e9;
        static constexpr uint64_t kGone = 20; // frames without it: whoever stands there now is the scene's camera
        static constexpr uint32_t kStrange = 3; // frames in a row another one is read: the same (a cut)
        Look look;
        uint64_t tick = 0; // when it was last read, 0: never
        uint32_t strange = 0;
        // How little `now` is it. kNever: it is not, or can't be told. `old`: see Past.
        double Apart(const Look& now, bool shifted, uint32_t old, bool foretold, uint64_t at) const
        {
            const double unlike = Unlike(look, now) - (foretold ? 100.0 : 0.0);
            if (!shifted && unlike > kAlike && at <= tick + kGone) return kNever;
            return unlike + (shifted ? 0.0 : 0.01) + (old ? 0.05 + 0.001 * old : 0.0);
        }
        // `m` was read for it, `foretold` as Apart has it. False: it is another camera's, and nothing is to be learned from it
        // about this one (on a frame without its own block some other one's is all there is).
        bool Take(const Mat& m, uint64_t at, bool foretold)
        {
            Look now;
            if (!LookOf(m, now)) return false;
            if (tick && at <= tick + kGone && !foretold && Unlike(look, now) > kAlike && ++strange < kStrange) return false;
            look = now;
            tick = at;
            strange = 0;
            return true;
        }
    };
    // Over the last frames, whether a camera's shift was the one foretold, or at least another one than on the frame before
    // while none is foretold. Places that hold the scene's camera now and then, and mostly another one whose lens is off
    // centre, can pass for a sample pattern: this tells them from the scene's own.
    struct Fits {
        uint32_t bits = 0;
        double x = 0, y = 0;
        void Add(bool read, double nx, double ny, bool foretold, bool fits)
        {
            const bool moved = std::fabs(nx - x) > kNoShift || std::fabs(ny - y) > kNoShift;
            bits = bits << 1 | uint32_t(read && (foretold ? fits : moved));
            if (read) { x = nx; y = ny; }
        }
        int Score() const { return int(std::bitset<32>(bits).count()); }
    };
    // On how many of the last 64 frames it was read.
    struct Seen {
        uint64_t bits = 0;
        void Add(bool read) { bits = bits << 1 | uint64_t(read); }
        int Frames() const
        {
            int n = 0;
            for (uint64_t b = bits; b; b &= b - 1) ++n;
            return n;
        }
    };
    // The draws its block stayed bound for, over about the last 16 frames it was read on.
    struct Weight {
        double draws = 0;
        void Add(uint32_t n) { draws = draws > 0 ? draws + (double(n) - draws) / 16 : double(n); }
    };
    struct Track {
        uint64_t place_a = 0, place_b = 0;
        uint32_t offset_a = 0, offset_b = 0;
        bool transposed = false;
        uint64_t first_frame = 0, last_frame = 0, still_frame = 0;
        uint64_t tick = 0;             // tick_ when it was last read
        uint32_t looks = 0;            // frames it was looked at without telling which of the two is shifted
        // Off-axis share of each matrix and the raw a-minus-b shift, before the jittered one is known.
        struct Raw { uint64_t frame; double qa[2], qb[2], px, py, ox, oy; };
        std::vector<Raw> raw;          // up to 64
        bool decided = false, jittered_is_a = true;
        std::vector<ShiftSample> shifts; // the game's shift, newest last (up to 256)
        double neutral_q[2] = {0, 0};
        uint32_t contaminated = 0;
        State state = State::Learning;
        bool told = false;             // it was proven once
        const char* why = "learning the pair";
        uint32_t wild = 0;             // see Wild
        Copies copies;
        Face face;
        Fits fits;
        Seen seen;
        Weight weight;
        bool Holds(const MatrixSpot& s) const // the shifted one of the two
        {
            return (jittered_is_a ? place_a : place_b) == s.place && (jittered_is_a ? offset_a : offset_b) == s.offset && transposed == s.transposed;
        }
        bool At(const MatrixSpot& a, const MatrixSpot& b) const
        {
            return place_a == a.place && offset_a == a.offset && place_b == b.place && offset_b == b.offset && transposed == a.transposed;
        }
    };
    // One jittered matrix alone.
    struct Solo {
        uint64_t place = 0;
        uint32_t offset = 0;
        bool transposed = false;
        bool At(const MatrixSpot& a) const { return place == a.place && offset == a.offset && transposed == a.transposed; }
        uint64_t last_frame = 0;
        uint64_t tick = 0;               // tick_ when it was last read
        std::vector<ShiftSample> raw;    // its off-axis share in pixels on frames without our own sample (up to 256)
        std::vector<ShiftSample> shifts; // the game's shift once proven, newest last (up to 256)
        double centre[2] = {0, 0};       // an off-centre camera's own share
        uint32_t with_ours = 0;          // frames seen with our own sample in the matrices
        State state = State::Learning;
        const char* why = "learning one camera's shift on its own";
        uint32_t wild = 0;               // see Wild
        Copies copies;
        Face face;
        Fits fits;
        Seen seen;
        Weight weight;
    };

    // How often all places are read. One frame in eight at the start, and once a pass is seen to blend the game's frames.
    // Fewer once the shift is known, or was not found in a good while, and fewest in a game that shows no such pass: there
    // it only serves a pass that was not recognised, or a TAA turned on later. A camera found is read on every frame.
    uint64_t every() const { return settled_ >= kSettledFrames ? 64 : idle_ < kIdleFrames ? 8 : needed_ ? 64 : 1024; }
    // Another one of eight frames each time: always the same one would always meet the same sample of a pattern that
    // repeats after 4, 8 or 16 frames, and never learn from it when that sample is the pixel centre.
    bool learning_frame(uint64_t frame) const
    {
        const uint64_t n = every();
        return frame % n == (frame / n) % 8;
    }
    template<class V>
    static void forget(V& v, size_t i)
    {
        v.erase(v.begin() + std::ptrdiff_t(i));
        for (auto& o : v) { // the others' books are kept by index
            for (size_t k = i; k + 1 < 12; ++k) {
                o.copies.same[k] = o.copies.same[k + 1];
                o.copies.other[k] = o.copies.other[k + 1];
            }
            o.copies.same[11] = o.copies.other[11] = 0;
        }
    }
    static uint64_t refused_key(uint64_t place, uint32_t offset, bool transposed)
    {
        return place * 0x9E3779B97F4A7C15ull ^ (uint64_t(offset) << 1) ^ uint64_t(transposed);
    }
    static uint64_t refused_key(uint64_t a, uint32_t oa, uint64_t b, uint32_t ob, bool transposed)
    {
        return refused_key(refused_key(a, oa, false), ob, transposed) ^ (b * 0xff51afd7ed558ccdull);
    }
    void refuse(uint64_t key) { if (refused_.size() < 256) refused_.insert(key); }
    // The few pairs followed are for cameras that are still there and may still tell something. One not read for a while
    // (another level, another way of drawing) would outrank the camera that took its place, and one that never tells its
    // shifted half (an off-centre lens) would keep a slot the right one needs. Counted in frames with a scene: a menu or
    // a loading screen in between changes nothing.
    void forget_pairs()
    {
        for (size_t i = tracks_.size(); i-- > 0;) {
            const Track& t = tracks_[i];
            const bool gone = t.tick + kGoneTicks < tick_, hopeless = !t.decided && t.looks >= 96;
            if (!gone && !hopeless) continue;
            if (hopeless) {
                refuse(refused_key(t.place_a, t.offset_a, t.place_b, t.offset_b, t.transposed));
                given_up_ = t.why;
            }
            forget(tracks_, i);
        }
        if (tick_ >= refused_tick_ + kRefusedTicks) { // the player may have turned on a TAA since
            refused_.clear();
            refused_tick_ = tick_;
        }
    }
    static constexpr uint64_t kGoneTicks = 240, kRefusedTicks = 7200;
    static uint64_t zw_key(const MatrixSpot& s)
    {
        uint64_t h = s.transposed ? 0x9E3779B97F4A7C15ull : 0x85EBCA77C2B2AE63ull;
        for (int i = 8; i < 16; ++i) {
            const float f = float(s.m[i]);
            uint32_t bits;
            std::memcpy(&bits, &f, 4);
            h = (h ^ bits) * 0x100000001B3ull;
        }
        return h;
    }
    static double range(const std::vector<Track::Raw>& raw, int which, int axis)
    {
        double lo = 1e300, hi = -1e300;
        for (const auto& r : raw) {
            const double v = which ? r.qb[axis] : r.qa[axis];
            lo = (std::min)(lo, v); hi = (std::max)(hi, v);
        }
        return raw.empty() ? 0 : hi - lo;
    }
    static void describe(Report& r, const std::vector<ShiftSample>& v)
    {
        r.samples = uint32_t(v.size());
        r.cycle = pattern::Cycle(v);
        if (v.empty()) return;
        r.last_x = v.back().x;
        r.last_y = v.back().y;
        r.last_frame = v.back().frame;
        double lo[2], hi[2];
        pattern::Range(v, lo, hi);
        r.min_x = lo[0]; r.max_x = hi[0];
        r.min_y = lo[1]; r.max_y = hi[1];
    }
    // A camera that is another followed one's from the frame before gives last frame's sample: never the one to read.
    // Two that follow each other alike (two samples in turn, a still camera) are told apart by the first one kept.
    template<class V>
    static bool late(const V& v, size_t i)
    {
        for (size_t k = 0; k < v.size() && k < 12; ++k)
            if (k != i && v[i].copies.Late(k) && !(v[k].copies.Late(i) && i < k)) return true;
        return false;
    }
    template<class V>
    static void follow_copies(V& v, uint64_t frame)
    {
        for (size_t i = 0; i < v.size() && i < 12; ++i) {
            if (v[i].copies.now_frame != frame) continue;
            for (size_t k = 0; k < v.size() && k < 12; ++k) {
                if (k == i) continue;
                const auto& o = v[k].copies;
                const bool has = o.now_frame == frame ? o.before_frame + 1 == frame : o.now_frame + 1 == frame;
                if (!has) continue;
                const Mat& was = o.now_frame == frame ? o.before : o.now;
                bool same = true;
                for (int e = 0; e < 16 && same; ++e)
                    same = std::fabs(v[i].copies.now[e] - was[e]) <= 1e-6 * (std::fabs(v[i].copies.now[e]) + std::fabs(was[e])) + 1e-9;
                auto& n = same ? v[i].copies.same[k] : v[i].copies.other[k];
                if (n < 0xffff) ++n;
            }
        }
    }
    void copies(uint64_t frame) { follow_copies(tracks_, frame); follow_copies(solos_, frame); }
    const Track* best() const
    {
        const Track* pick = nullptr;
        for (size_t i = 0; i < tracks_.size(); ++i) {
            const Track& t = tracks_[i];
            if (!t.decided || late(tracks_, i)) continue;
            if (!pick || better(t, *pick, t.shifts.size(), pick->shifts.size())) pick = &t;
        }
        return pick;
    }
    // Whether the scene is plainly drawn with `a` and not with `b`: a mirror or a second view may shift its samples as well,
    // be there on every picture and be found first, but the scene's own camera is the one most of the scene is drawn with.
    template<class A, class B>
    static bool heavier(const A& a, const B& b)
    {
        return b.weight.draws > 0 && a.weight.draws >= 1.5 * b.weight.draws && a.seen.Frames() >= 32;
    }
    // The camera alone is the pair's of the frame before (kept for motion vectors, in a block of its own).
    static bool of_before(const Track& t, const Solo& s)
    {
        int same = 0, of = 0;
        for (size_t i = t.shifts.size(); i-- > 0 && of < 8;) {
            const ShiftSample& a = t.shifts[i];
            const auto b = std::find_if(s.shifts.rbegin(), s.shifts.rend(), [&](const ShiftSample& x) { return x.frame <= a.frame + 1; });
            if (b == s.shifts.rend() || b->frame != a.frame + 1) continue;
            ++of;
            same += std::fabs(a.x - b->x) < 5e-3 && std::fabs(a.y - b->y) < 5e-3;
        }
        return of && same * 4 >= of * 3;
    }
    // Of two, the one decided further, then the one the scene is plainly drawn with, then the one whose shifts were right more often, then the one still being read, then
    // the one in use, then the one with more shifts read.
    template<class T>
    bool better(const T& a, const T& b, size_t na, size_t nb) const
    {
        if (a.state != b.state) return int(a.state) > int(b.state);
        if (a.state == State::Proven) {
            if (heavier(a, b)) return true;
            if (heavier(b, a)) return false;
            const int sa = a.fits.Score(), sb = b.fits.Score();
            if (sa != sb) return sa > sb;
        }
        const bool fa = a.tick + 8 >= tick_, fb = b.tick + 8 >= tick_;
        if (fa != fb) return fa;
        const uint64_t ka = key_of(a), kb = key_of(b);
        if (in_use_ && ka != kb && (ka == in_use_ || kb == in_use_)) return ka == in_use_;
        return na > nb;
    }
    static uint64_t key_of(const Track& t) { return refused_key(t.place_a, t.offset_a, t.place_b, t.offset_b, t.transposed) | 1; }
    static uint64_t key_of(const Solo& s) { return refused_key(s.place, s.offset, s.transposed) | 1; }
    template<class V>
    void score(V& v)
    {
        for (auto& t : v) {
            const bool read = t.tick == tick_ && !t.shifts.empty();
            const double x = read && !still(t) ? t.shifts.back().x : 0, y = read && !still(t) ? t.shifts.back().y : 0;
            t.seen.Add(read);
            t.fits.Add(read && (still(t) || t.shifts.back().frame == now_), x, y, expects_, expected(x, y));
        }
    }
    // A game may bind this picture's camera at another place now and then and leave an old block at the usual one, which then
    // looks like a picture drawn with the old block. So where the camera in use does not say what was foretold, all blocks
    // read are searched for the same camera with the foretold shift. The place it is found at is read on every frame from
    // then on, for as long as it is found there now and then.
    void look_elsewhere(const std::vector<MatrixSpot>& spots, uint32_t w, uint32_t h, double ours_x, double ours_y)
    {
        homes_.erase(std::remove_if(homes_.begin(), homes_.end(), [&](const Home& o) { return o.tick + kRefusedTicks < tick_; }), homes_.end());
        double x, y;
        if (!expects_ || chosen_state() != State::Proven || (read(now_, &x, &y) && expected(x, y))) return;
        const Track* pair = best();
        const Solo* one = solo_in_use();
        const Face* face = one ? &one->face : pair ? &pair->face : nullptr;
        if (!face || !face->tick || (std::fabs(expected_[0]) < 0.02 && std::fabs(expected_[1]) < 0.02)) return; // any camera has none
        const double centre[2] = {one ? one->centre[0] : 0, one ? one->centre[1] : 0};
        for (const auto& s : spots) {
            double q[2];
            Look now;
            if (!PlausibleCamera(s.m, w, h, q) || !LookOf(s.m, now) || Unlike(face->look, now) > Face::kAlike) continue;
            const double sx = q[0] * double(w) * 0.5 - centre[0] - ours_x, sy = -q[1] * double(h) * 0.5 - centre[1] - ours_y;
            if (!expected(sx, sy)) continue;
            elsewhere_ = now_;
            const auto at = std::find_if(homes_.begin(), homes_.end(), [&](const Home& o) { return o.place == s.place; });
            if (at != homes_.end()) at->tick = tick_;
            else if (homes_.size() < 4) homes_.push_back({s.place, tick_});
            return;
        }
    }
    bool still(const Track& t) const { return t.still_frame == now_; }
    static bool still(const Solo&) { return false; }
    const Solo* best_solo() const
    {
        const Solo* pick = nullptr;
        for (size_t i = 0; i < solos_.size(); ++i) {
            const Solo& s = solos_[i];
            if (late(solos_, i)) continue;
            const auto count = [](const Solo& x) { return x.state == State::Proven ? x.shifts.size() : x.raw.size(); };
            if (!pick || better(s, *pick, count(s), count(*pick))) pick = &s;
        }
        return pick;
    }
    // The camera read alone is one half of the pair.
    static bool of_one(const Track& t, const Solo& s)
    {
        return t.transposed == s.transposed && ((t.place_a == s.place && t.offset_a == s.offset) || (t.place_b == s.place && t.offset_b == s.offset));
    }
    // The camera alone is used only when no pair can tell: a pair knows an off-centre lens exactly, also one being learned
    // again that did tell the game's shift before. But a frame holds pairs of other cameras too (a mirror, a second view,
    // buffers used in turn), which come and go. None of them takes the place of a camera whose shifts keep coming out
    // right, unless its own come out as well.
    const Solo* solo_in_use() const
    {
        const Solo* s = best_solo();
        if (!s || s->state != State::Proven) return nullptr;
        const int right = s->fits.Score();
        const bool trusted = right >= kTrusted;
        const Track* t = best();
        if (t && t->state == State::Proven) {
            if (of_one(*t, *s)) return nullptr;
            if (heavier(*s, *t) && !of_before(*t, *s)) return s;
            if (heavier(*t, *s) && !trusted) return nullptr;
            const bool steadier = s->seen.Frames() >= t->seen.Frames() + kClearly; // the scene's camera is there on every picture
            return steadier || (trusted && right >= t->fits.Score() + kClearly) ? s : nullptr;
        }
        for (const auto& x : tracks_)
            if ((!trusted || of_one(x, *s)) && x.told && x.state == State::Learning && x.last_frame + 8 >= now_) return nullptr;
        return s;
    }
    State chosen_state() const
    {
        const Track* t = best();
        return (t && t->state == State::Proven) || solo_in_use() ? State::Proven : State::Learning;
    }
    bool read(uint64_t frame, double* x, double* y) const
    {
        const Solo* s = solo_in_use();
        const Track* t = s ? nullptr : best();
        if (t && t->state == State::Proven) {
            if (t->still_frame == frame && frame) { *x = *y = 0; return true; }
            if (t->shifts.empty() || t->shifts.back().frame != frame) return false;
            *x = t->shifts.back().x;
            *y = t->shifts.back().y;
            return true;
        }
        if (!s || s->shifts.empty() || s->shifts.back().frame != frame) return false;
        *x = s->shifts.back().x;
        *y = s->shifts.back().y;
        return true;
    }
    bool live() const { return still_ < kStillFrames && unread_ < kUnreadFrames; }
    bool expected(double x, double y) const { return expects_ && std::fabs(x - expected_[0]) < 0.02 && std::fabs(y - expected_[1]) < 0.02; }

    void pairs(uint64_t frame, const std::vector<MatrixSpot>& spots, uint32_t w, uint32_t h, bool ours_in_matrix, double ours_x, double ours_y)
    {
        // Bucket by rows z and w (one camera shares them exactly).
        std::unordered_map<uint64_t, std::vector<uint32_t>> buckets;
        for (uint32_t i = 0; i < spots.size(); ++i) buckets[zw_key(spots[i])].push_back(i);
        struct Found { uint32_t a, b; double px, py, qa[2], qb[2]; };
        std::vector<Found> found;
        for (const auto& kv : buckets) {
            const auto& v = kv.second;
            if (v.size() < 2 || v.size() > 16) continue; // a huge bucket is a repeated pattern, not a camera
            for (size_t i = 0; i < v.size(); ++i)
                for (size_t j = i + 1; j < v.size(); ++j) {
                    const MatrixSpot& a = spots[v[i]];
                    const MatrixSpot& b = spots[v[j]];
                    if (a.transposed != b.transposed || (a.place == b.place && a.offset == b.offset)) continue;
                    double k[2];
                    if (!PairShift(a.m, b.m, k)) continue;
                    const double px = k[0] * double(w) * 0.5, py = -k[1] * double(h) * 0.5;
                    if (std::fabs(px) > 2.0 || std::fabs(py) > 2.0) continue; // larger than any sample shift
                    Found f{v[i], v[j], px, py, {}, {}};
                    if (OffAxis(a.m, f.qa) && OffAxis(b.m, f.qb)) found.push_back(f);
                }
        }
        // As the blocks came: those the scene is drawn with for longest first.
        std::sort(found.begin(), found.end(), [](const Found& x, const Found& y) { return x.a != y.a ? x.a < y.a : x.b < y.b; });
        const auto read = [&](const Found& f) { add(frame, spots[f.a], spots[f.b], f.qa, f.qb, f.px, f.py, w, h, ours_x, ours_y, ours_in_matrix); };
        for (const auto& t : tracks_) {
            if (!t.decided || !t.face.tick) continue;
            const Found* pick = nullptr;
            double least = Face::kNever;
            for (const auto& f : found) {
                if (!t.At(spots[f.a], spots[f.b])) continue;
                const Mat& m = spots[t.jittered_is_a ? f.a : f.b].m;
                Look now;
                if (!LookOf(m, now)) continue;
                const double way = t.jittered_is_a ? 1.0 : -1.0;
                const double apart = t.face.Apart(now, true, past_.Age(frame, m), expected(way * f.px - ours_x, way * f.py - ours_y), tick_);
                if (apart < least) { least = apart; pick = &f; }
            }
            if (pick) read(*pick);
        }
        for (const auto& f : found) read(f);
    }
    // A pair already decided whose two matrices are the same this frame: the game's sample is zero, if it is that camera.
    void still_pair(Track& t, uint64_t frame, const std::vector<MatrixSpot>& spots)
    {
        const MatrixSpot* pick = nullptr;
        double least = Face::kNever;
        bool another = false;
        for (const auto& a : spots) {
            if (a.transposed != t.transposed || a.place != t.place_a || a.offset != t.offset_a) continue;
            for (const auto& b : spots) {
                double k[2];
                Look now;
                if (!t.At(a, b) || ComparePair(a.m, b.m, k) != PairKind::Same || !LookOf(a.m, now)) continue;
                const double apart = t.face.tick ? t.face.Apart(now, false, 0, expected(0, 0), tick_) : 0;
                another = true;
                if (apart < least) { least = apart; pick = &a; }
            }
        }
        if (!pick) {
            if (another) another_ = frame;
            return;
        }
        // One such frame inside a pattern is a sample like any other; a long run is a game that stopped shifting.
        if (t.still_frame + 1 != frame) t.shifts.push_back({frame, 0, 0});
        if (t.shifts.size() > 256) t.shifts.erase(t.shifts.begin(), t.shifts.begin() + 64);
        t.still_frame = frame;
        if (t.face.Take(pick->m, tick_, expected(0, 0))) t.copies.Take(frame, pick->m);
    }
    void solos(uint64_t frame, const std::vector<MatrixSpot>& all, uint32_t w, uint32_t h, bool ours_in_matrix, double ours_x, double ours_y)
    {
        struct Spot { const MatrixSpot* at; double px, py; };
        std::vector<Spot> spots;
        for (const auto& a : all) {
            double q[2];
            if (PlausibleCamera(a.m, w, h, q)) spots.push_back({&a, q[0] * double(w) * 0.5, -q[1] * double(h) * 0.5});
        }
        // Which one a camera known to shift is on this frame, before anything is read: that one comes first.
        for (auto& s : solos_) {
            if (s.state != State::Proven || !s.face.tick) continue;
            size_t pick = spots.size();
            double least = Face::kNever;
            bool another = false;
            for (size_t i = 0; i < spots.size(); ++i) {
                Look now;
                if (!s.At(*spots[i].at) || !LookOf(spots[i].at->m, now)) continue;
                const double x = spots[i].px - s.centre[0], y = spots[i].py - s.centre[1];
                const bool shifted = ours_in_matrix || (std::max)(std::fabs(x), std::fabs(y)) >= kNoShift;
                const bool foretold = expected(x - ours_x, y - ours_y) || (ours_in_matrix && expected(x, y));
                const double apart = s.face.Apart(now, shifted, past_.Age(frame, spots[i].at->m), foretold, tick_);
                another = true;
                if (apart < least) { least = apart; pick = i; }
            }
            if (pick < spots.size()) std::rotate(spots.begin(), spots.begin() + std::ptrdiff_t(pick), spots.begin() + std::ptrdiff_t(pick) + 1);
            else if (another) s.last_frame = another_ = frame; // not read on this frame
        }
        for (const auto& at : spots) {
            const MatrixSpot& spot = *at.at;
            const double px = at.px, py = at.py;
            Solo* s = nullptr;
            for (auto& x : solos_) if (x.At(spot)) { s = &x; break; }
            if (!s) {
                // Followed from the first frame its share sits off the centre by a sample's size, ours not explaining it.
                const auto off = [](double x, double y) { return (std::max)(std::fabs(x), std::fabs(y)) > 0.01; };
                if (!off(px, py) || !off(px - ours_x, py - ours_y) || std::fabs(px) > 1.5 || std::fabs(py) > 1.5) continue;
                if (solos_.size() >= 12 || refused_.count(refused_key(spot.place, spot.offset, spot.transposed))) continue;
                solos_.push_back({});
                s = &solos_.back();
                s->place = spot.place;
                s->offset = spot.offset;
                s->transposed = spot.transposed;
            }
            if (s->last_frame == frame) continue;
            s->last_frame = frame;
            s->tick = tick_;
            s->weight.Add(spot.weight);
            const double off[2] = {px - s->centre[0], py - s->centre[1]};
            if (s->face.Take(spot.m, tick_, expected(off[0] - ours_x, off[1] - ours_y) || (ours_in_matrix && expected(off[0], off[1]))))
                s->copies.Take(frame, spot.m);
            if (ours_in_matrix) ++s->with_ours;
            if (s->state == State::Proven) {
                double x = px - s->centre[0], y = py - s->centre[1];
                if (ours_in_matrix && !explained(*s, frame, x, y)) { x -= ours_x; y -= ours_y; }
                if (std::fabs(x) > 1.0 || std::fabs(y) > 1.0) {
                    if (!Wild(s->wild, true)) continue; // not read on this frame
                    s->wild = 0; // another lens at this place: learned again
                    s->state = State::Learning;
                    s->why = "the camera moved off centre (a lens or view change): learning again";
                    s->raw.clear();
                    s->shifts.clear();
                    continue;
                }
                Wild(s->wild, false);
                s->shifts.push_back({frame, x, y});
                if (s->shifts.size() > 256) s->shifts.erase(s->shifts.begin(), s->shifts.begin() + 64);
                continue;
            }
            if (ours_in_matrix) continue; // only frames without our own sample prove a camera on its own
            s->raw.push_back({frame, px, py});
            if (s->raw.size() > 256) s->raw.erase(s->raw.begin(), s->raw.begin() + 64);
            prove(*s);
            if (s->state == State::Proven) quiet_asks_ = 0; // asking helped: after another lens it may be asked again
        }
        // Gone, or not a sample pattern after a good look (its place is then not followed again).
        for (size_t i = solos_.size(); i-- > 0;) {
            const Solo& s = solos_[i];
            const bool gone = s.tick + kGoneTicks < tick_, hopeless = s.state == State::Undecided && s.raw.size() >= 48;
            if (!gone && !hopeless) continue;
            if (hopeless) {
                refuse(refused_key(s.place, s.offset, s.transposed));
                given_up_ = s.why;
            }
            forget(solos_, i);
        }
    }
    // With our own sample possibly in the matrix: whether the value as read is the pattern's own sample for this frame.
    static bool explained(const Solo& s, uint64_t frame, double x, double y)
    {
        const uint32_t cycle = pattern::Cycle(s.raw);
        if (!cycle || s.raw.empty()) return false;
        for (size_t i = s.raw.size(); i-- > 0;)
            if ((frame - s.raw[i].frame) % cycle == 0)
                return std::fabs(s.raw[i].x - s.centre[0] - x) < 5e-3 && std::fabs(s.raw[i].y - s.centre[1] - y) < 5e-3;
        return false;
    }
    static void prove(Solo& s)
    {
        if (s.raw.size() < 24) { s.why = "fewer than 24 frames read from the camera"; return; }
        // The centre: zero, or an off-centre camera's own share (its mean over whole cycles).
        const uint32_t cycle = pattern::Cycle(s.raw);
        const size_t n = cycle ? (s.raw.size() / cycle) * cycle : s.raw.size();
        double mx = 0, my = 0;
        for (size_t i = s.raw.size() - n; i < s.raw.size(); ++i) { mx += s.raw[i].x; my += s.raw[i].y; }
        mx /= double(n);
        my /= double(n);
        s.centre[0] = std::fabs(mx) > 0.15 ? mx : 0.0;
        s.centre[1] = std::fabs(my) > 0.15 ? my : 0.0;
        std::vector<ShiftSample> v = s.raw;
        for (auto& x : v) { x.x -= s.centre[0]; x.y -= s.centre[1]; }
        bool learning = false;
        const char* why = pattern::Judge(v, &learning);
        if (!why && pattern::MostlyOne(v)) why = "the same shift on more than half of the frames: another camera's lens, with the scene's now and then";
        if (!why && pattern::Jumpiness(v) < 1.0) why = "the camera's off-axis share moves smoothly: a lens moving, not a sample shift";
        if (why) {
            s.state = learning ? State::Learning : State::Undecided;
            s.why = why;
            return;
        }
        s.state = State::Proven;
        s.why = "the game's own sample shift, measured on its camera alone (its off-axis share stays put when the camera moves)";
        s.shifts = std::move(v);
    }
    void add(uint64_t frame, const MatrixSpot& a, const MatrixSpot& b, const double qa[2], const double qb[2],
             double px, double py, uint32_t w, uint32_t h, double ox, double oy, bool ours_in_matrix)
    {
        Track* t = nullptr;
        for (auto& x : tracks_)
            if (x.At(a, b)) { t = &x; break; }
        if (!t) {
            if (tracks_.size() >= 8 || refused_.count(refused_key(a.place, a.offset, b.place, b.offset, a.transposed))) return;
            tracks_.push_back({});
            t = &tracks_.back();
            t->place_a = a.place; t->offset_a = a.offset; t->place_b = b.place; t->offset_b = b.offset;
            t->transposed = a.transposed;
            t->first_frame = frame;
            t->tick = tick_;
        }
        if (t->last_frame == frame) return; // the same pair seen twice in one frame (bound in two places)
        t->last_frame = frame;
        t->weight.Add((std::max)(a.weight, b.weight)); // the other half may be bound for one pass alone
        if (ours_in_matrix) ++t->contaminated;
        if (!t->decided) {
            ++t->looks;
            if (t->raw.size() < 64) t->raw.push_back({frame, {qa[0], qa[1]}, {qb[0], qb[1]}, px, py, ox, oy});
            if (t->raw.size() < 8) return;
            // The unjittered matrix keeps its off-axis share; the jittered one moves with the samples.
            const double ra = (std::max)(range(t->raw, 0, 0) * w * 0.5, range(t->raw, 0, 1) * h * 0.5);
            const double rb = (std::max)(range(t->raw, 1, 0) * w * 0.5, range(t->raw, 1, 1) * h * 0.5);
            if (ra > 0.02 && rb < 0.002) t->jittered_is_a = true;
            else if (rb > 0.02 && ra < 0.002) t->jittered_is_a = false;
            else {
                t->state = State::Undecided;
                t->why = ra < 0.02 && rb < 0.02
                    ? "the two matrices keep a constant offset: an off-centre camera, not a sample shift"
                    : "both matrices move from frame to frame: neither is an unjittered copy";
                if (t->raw.size() >= 64) t->raw.erase(t->raw.begin(), t->raw.begin() + 32); // keep looking at newer frames
                return;
            }
            t->decided = true;
            t->looks = 0;
            t->neutral_q[0] = t->jittered_is_a ? t->raw[0].qb[0] : t->raw[0].qa[0];
            t->neutral_q[1] = t->jittered_is_a ? t->raw[0].qb[1] : t->raw[0].qa[1];
            for (const auto& r : t->raw)
                t->shifts.push_back({r.frame, (t->jittered_is_a ? r.px : -r.px) - r.ox, (t->jittered_is_a ? r.py : -r.py) - r.oy});
            t->raw.clear();
            t->raw.shrink_to_fit();
            if (t->face.Take(t->jittered_is_a ? a.m : b.m, tick_, false)) t->copies.Take(frame, t->jittered_is_a ? a.m : b.m);
            judge(*t);
            return;
        }
        // Held-out check: the unjittered matrix must still sit where it did.
        const double* nq = t->jittered_is_a ? qb : qa;
        if (std::fabs(nq[0] - t->neutral_q[0]) * w * 0.5 > 0.002 || std::fabs(nq[1] - t->neutral_q[1]) * h * 0.5 > 0.002) {
            // The view changed (zoom, other lens): the reference moved with it. Start this pair over.
            t->decided = false;
            t->shifts.clear();
            t->state = State::Learning;
            t->why = "the unjittered matrix changed (lens or view change): learning again";
            return;
        }
        const double x = (t->jittered_is_a ? px : -px) - ox, y = (t->jittered_is_a ? py : -py) - oy;
        const bool over = std::fabs(x) > 1.0 || std::fabs(y) > 1.0;
        const bool lens = Wild(t->wild, over);
        if (t->state == State::Proven && over && !lens) return; // not read on this frame
        if (lens) t->wild = 0;
        t->shifts.push_back({frame, x, y});
        if (t->shifts.size() > 256) t->shifts.erase(t->shifts.begin(), t->shifts.begin() + 64);
        if (t->face.Take(t->jittered_is_a ? a.m : b.m, tick_, expected(x, y))) t->copies.Take(frame, t->jittered_is_a ? a.m : b.m);
        judge(*t);
    }
    // Counts frames whose shift was no sample's: two up for each, one down for a good one. True once it is no odd frame
    // any more but another lens (some of whose frames can still look like samples).
    static bool Wild(uint32_t& n, bool over)
    {
        if (!over) { n -= n != 0; return false; }
        n += 2;
        return n >= 2 * kWildFrames;
    }
    static void judge(Track& t)
    {
        bool learning = false;
        const char* why = pattern::Judge(t.shifts, &learning, t.state == State::Proven);
        if (!why && pattern::Jumpiness(t.shifts) < 1.0) why = "the distance of the two matrices moves smoothly: another view's lens, not a sample shift";
        t.state = !why ? State::Proven : learning ? State::Learning : State::Undecided;
        t.told = t.told || !why;
        t.why = why ? why : "the game's own sample shift, measured against its unjittered camera";
    }

    std::vector<Track> tracks_;
    std::vector<Solo> solos_;
    struct Home { uint64_t place = 0, tick = 0; };
    std::vector<Home> homes_; // other places the camera in use was found at (look_elsewhere)
    uint64_t elsewhere_ = 0;  // the last frame it was
    Past past_;
    double expected_[2] = {0, 0};
    bool expects_ = false;
    std::unordered_set<uint64_t> refused_; // pairs and single cameras that never were a sample pattern
    uint64_t in_use_ = 0;                  // key_of the pair or camera chosen last
    uint64_t now_ = 0, another_ = 0;       // the frame last given; the last one with another camera in its place
    uint64_t tick_ = 0, refused_tick_ = 0; // frames given so far
    uint32_t still_ = 0, unread_ = 0, idle_ = 0, settled_ = 0;
    bool needed_ = false;
    const char* given_up_ = nullptr;       // why the last camera refused was (static text)
    uint32_t quiet_left_ = 0, quiet_asks_ = 0;
};

// --------------------------------------------------------------------------------------------------------
// 2. The temporal pass
// --------------------------------------------------------------------------------------------------------
enum class Family : uint8_t { Unknown, Rgba16f, R11g11b10f, Rgba8, Rgb10a2, Rgba32f, Depth, Motion, Other };
inline Family FamilyOf(uint32_t f)
{
    switch (f) {
    case 9: case 10: return Family::Rgba16f;
    case 26: return Family::R11g11b10f;
    case 27: case 28: case 29: case 87: case 88: case 90: case 91: case 92: case 93: return Family::Rgba8;
    case 23: case 24: case 25: return Family::Rgb10a2;
    case 1: case 2: return Family::Rgba32f;
    case 19: case 20: case 21: case 22: case 39: case 40: case 44: case 45: case 46: case 47: case 53: case 55: return Family::Depth;
    case 15: case 16: case 33: case 34: case 35: case 37: return Family::Motion;
    case 0: return Family::Unknown;
    default: return Family::Other;
    }
}
// The colour formats DLAA's picture can be written in for the pass's place (native_d3d11/live_dlaa.cpp carries sRGB as stored).
inline bool DlssWrites(uint32_t f) { return f == 10 || f == 24 || f == 26 || f == 28 || f == 29; }
inline bool ColourFamily(Family f)
{
    return f == Family::Rgba16f || f == Family::R11g11b10f || f == Family::Rgba8 || f == Family::Rgb10a2 || f == Family::Rgba32f;
}

struct Surface {
    uint64_t id = 0;
    uint32_t w = 0, h = 0, format = 0;
    char binding = 0; // 's' shader read, 'u' unordered access, 'r' render target, 'c' copy
};
enum class OpKind : uint8_t { Draw, Dispatch, Copy, TargetOnly };
struct Op {
    OpKind kind = OpKind::Draw;
    uint64_t shader = 0;  // pipeline/shader identity, stable across frames; 0 = unknown (never a candidate)
    bool after_handover = false;
    uint32_t first = 0;   // into the recorder's surfaces
    uint8_t reads = 0, writes = 0;
    uint8_t other_writes = 0; // writes the layer saw but could not describe as pictures (buffers written by the shader)
    // The pictures it writes were bound after it was recorded (DX12: its descriptor table was filled between recording
    // and submission, so at the operation itself the table named other pictures).
    bool late_bound = false;
    uint32_t vertices = 0;    // a draw's, 0 = not known (an indirect draw)
    uint32_t list = 0;        // the recording it came in (DX11: made on a deferred context, run as one), 0: drawn directly
};

// The most operations of one frame that are taken as the pieces of one pass (tiles). A pass in more is left to the game.
constexpr uint32_t kMostParts = 64;
// Whether a draw can be a pass over the screen: a triangle or two, or, with no depth picture to test, the pieces some
// games cut it into. `vertices` 0: not known (an indirect draw).
inline bool MayBePass(uint64_t vertices, bool depth) { return (vertices && vertices <= 6) || (!depth && vertices <= 6 * 1024); }

// Which draws of a traced frame are looked at closely, for a list or context that records them one after another. A
// frame may hold ten thousand draws: grass, text and icons are as small as a pass over the screen, and reading what each
// one binds would cost more than the frame, and fill the record before the frame's last passes. Scene draws count only
// by the pictures they write, a run of them into the same ones as one write. Of small draws in a row into the same
// pictures the first kMostParts + 1 are read: a pass in more pieces than that is not taken over anyway.
class DrawRun {
public:
    struct At { // where a draw goes; `frame` (or window) keeps runs of different frames apart
        uint64_t frame = 0, list = 0, recording = 0, target = 0, depth = 0;
        uint32_t targets = 0;
        bool operator==(const At& o) const
        {
            return frame == o.frame && list == o.list && recording == o.recording && target == o.target && depth == o.depth && targets == o.targets;
        }
    };
    enum class Take : uint8_t { Skip, Target, Read }; // nothing new; that its target is written; everything it binds
    Take Draw(const At& at, bool may_be_pass)
    {
        if (!on_ || !(at == at_)) { at_ = at; on_ = true; reads_ = 0; written_ = false; }
        if (may_be_pass && reads_ <= kMostParts) {
            ++reads_;
            written_ = false; // what comes after it writes over its result
            return Take::Read;
        }
        if (written_) return Take::Skip;
        written_ = true;
        return Take::Target;
    }
    // Any other operation: what is drawn next is a new write.
    void End() { on_ = false; }
private:
    At at_;
    uint32_t reads_ = 0;
    bool on_ = false, written_ = false;
};

// One traced frame, in submission order.
class FrameRecord {
public:
    explicit FrameRecord(size_t ops_cap = 8192) : cap_(ops_cap) { ops_.reserve(256); io_.reserve(1024); }
    void Clear()
    {
        ops_.clear(); io_.clear();
        dropped = unseen = lists_ = 0;
    }
    // A recording made elsewhere, run now as a whole.
    void Append(const FrameRecord& list, bool after_handover)
    {
        const uint32_t in = lists_ + 1;
        for (Op o : list.ops_) {
            if (ops_.size() >= cap_) { ++dropped; continue; }
            const Surface* io = list.io_.data() + o.first;
            o.first = uint32_t(io_.size());
            o.list = in + o.list;
            o.after_handover = after_handover;
            lists_ = (std::max)(lists_, o.list);
            io_.insert(io_.end(), io, io + o.reads + o.writes);
            ops_.push_back(o);
        }
        dropped += list.dropped;
        unseen += list.unseen;
        open_ = false;
    }
    // A draw, dispatch or copy: reads then writes.
    bool Begin(OpKind kind, uint64_t shader, bool after_handover)
    {
        if (ops_.size() >= cap_) { ++dropped; open_ = false; return false; }
        Op o;
        o.kind = kind; o.shader = shader; o.after_handover = after_handover; o.first = uint32_t(io_.size());
        ops_.push_back(o);
        open_ = true;
        phase_writes_ = false;
        return true;
    }
    void Read(const Surface& s)
    {
        if (!open_ || !s.id || phase_writes_ || ops_.back().reads >= 24) return;
        io_.push_back(s);
        ++ops_.back().reads;
    }
    void Write(const Surface& s)
    {
        if (!open_ || !s.id || ops_.back().writes >= 8) return;
        phase_writes_ = true;
        io_.push_back(s);
        ++ops_.back().writes;
    }
    // Writes of the open operation that are not pictures (a buffer the shader writes): counted only.
    void OtherWrites(uint32_t n)
    {
        if (!open_ || !n) return;
        ops_.back().other_writes = uint8_t((std::min)(255u, uint32_t(ops_.back().other_writes) + n));
    }
    void Vertices(uint64_t n)
    {
        if (open_) ops_.back().vertices = n <= 0xffffffffu ? uint32_t(n) : 0;
    }
    // The open operation's written pictures were bound only after it was recorded.
    void LateBound()
    {
        if (open_) ops_.back().late_bound = true;
    }
    // A write known only by its target (a scene draw), cheap: marks the target as written at this point.
    void TargetWritten(const Surface& s)
    {
        if (!s.id) return;
        if (!ops_.empty() && ops_.back().kind == OpKind::TargetOnly && ops_.back().writes == 1 && io_.back().id == s.id) return;
        if (!Begin(OpKind::TargetOnly, 0, false)) return;
        Write(s);
        open_ = false;
    }
    const std::vector<Op>& Ops() const { return ops_; }
    const Surface* Io(const Op& o) const { return io_.data() + o.first; }
    uint32_t dropped = 0; // operations over the cap
    uint32_t unseen = 0;  // operations the layer knows of but could not read (deferred, indirect, bindless)
private:
    size_t cap_;
    std::vector<Op> ops_;
    std::vector<Surface> io_;
    uint32_t lists_ = 0;
    bool open_ = false, phase_writes_ = false;
};

struct FrameFacts {
    uint64_t frame = 0;
    uint64_t scene_color = 0, scene_depth = 0, presented = 0;
    uint32_t scene_w = 0, scene_h = 0;
};

class TemporalPasses {
public:
    struct Candidate {
        uint64_t shader = 0;
        uint32_t transitions = 0;    // consecutive traced frames where it read its own earlier output
        uint32_t seen = 0;
        uint64_t last_frame = 0;
        Surface input{}, output{}, history{};
        uint32_t colour_outputs = 0; // colour pictures one of its operations writes
        uint32_t other_writes = 0;   // everything else it writes (buffers, pictures that are not colour)
        // Which of its written pictures (in the order recorded) have the output's size: the ones that may hold the picture.
        uint32_t picture_slots = 0;
        bool reaches_screen = false, screen_known = false;
        bool reads_depth = false, reads_motion = false, after_handover = false, compute = false;
        // It was drawn in a recording made on another thread and run as a whole. `list_alone`: nothing else in that recording
        // touches the pictures it writes, so what is written over them after the recording is seen by all that read them.
        bool in_list = false, list_alone = false;
        // In this run of traced frames, the pictures it writes were bound after it was recorded on at least one frame.
        bool late_bound = false;
        bool converts = false;       // its output has another colour layout than its picture input
        bool enlarges = false;       // its output is larger than its picture input (temporal upscaling)
        bool screen_size = false;    // its output is as large as the picture on the screen
        // Where its history comes from: 1 its own earlier output (pictures taking turns), 2 a copy of its output, 3 what
        // another operation drew from its output (a pass in two steps, a sharpening or a copy that is drawn), 4 its earlier
        // output as another operation brought it to this frame's place (a pass that moves its history first). Reflections
        // and fog are built like 3 and 4 too: only the pixels tell (temporal_aa_pictures.hpp).
        uint8_t history_role = 0;
        bool Indirect() const { return history_role >= 3; }
        uint32_t history_readers = 0; // other operations reading its history this frame
        // It is the first operation to read the scene picture after the scene's last write this frame (nothing else
        // read it in between): the picture handed over to DLAA is then exactly the one it blends.
        bool first_scene_reader = false;
        bool input_is_scene = false;   // its picture input is the scene picture itself
        bool input_from_scene = false; // or one made from it this frame (fog, reflections or effects drawn into a new picture)
        uint32_t order = 0;            // where in the frame its first operation stands
        // How many operations of a frame make up the pass (tiles, two halves of a split screen) and whether that
        // number, or the picture they write, differed within one run of traced frames.
        uint32_t parts = 0, parts_before = 0;
        bool parts_vary = false;
        // The vertices of its draw, the same for every part on every frame of the run (0: they differ, or are not known).
        // The layers tell its draw from the game's thousands of others by them.
        uint32_t vertices = 0;
        // The pictures it wrote over its consecutive frames, with its history when that is its own earlier output: a
        // blend taking turns between two, three or more pictures writes each of them in turn.
        static constexpr uint32_t kRing = 8;
        uint64_t ring[kRing] = {};
        uint32_t ring_size = 0;
        // It came back to a picture of the ring: all of them are known. Until then it may write others still.
        bool ring_closed = false;
        // The pictures it blended over the same frames (one made from the scene may be another one each frame).
        uint64_t inputs[4] = {};
        uint32_t input_count = 0;
        // Role 4: the pictures its history was brought in, over the same frames (`history` is the last one).
        uint64_t carriers[4] = {};
        uint32_t carrier_count = 0;
        // False when the picture is already in the ring.
        bool Ring(uint64_t id)
        {
            for (uint32_t i = 0; i < ring_size; ++i) if (ring[i] == id) return false;
            if (ring_size < kRing) ring[ring_size++] = id;
            return true;
        }
    };

    void Frame(const FrameFacts& f, const FrameRecord& rec)
    {
        const bool consecutive = prev_frame_ && f.frame == prev_frame_ + 1;
        ++frames_;
        if (!consecutive) { prev_writes_.clear(); run_start_ = f.frame; }
        std::unordered_map<uint64_t, uint32_t> written; // id -> index of the last op writing it so far this frame
        std::unordered_map<uint64_t, Writer> now;
        // Operations that read a picture of the frame before and not this frame's scene: who had written those pictures.
        Carried carried;
        const auto& ops = rec.Ops();
        std::vector<uint8_t> hit(ops.size(), 0);
        std::unordered_set<uint64_t> made; // the scene picture and the scene-sized colour pictures made from it this frame
        if (f.scene_color) made.insert(f.scene_color);
        bool scene_written = false;      // the scene picture was written this frame
        uint32_t scene_readers = 0;      // operations that read it since its last write
        for (uint32_t i = 0; i < ops.size(); ++i) {
            const Op& o = ops[i];
            const Surface* io = rec.Io(o);
            bool reads_scene = false;
            for (uint32_t k = 0; k < o.reads; ++k) reads_scene = reads_scene || (f.scene_color && io[k].id == f.scene_color);
            if ((o.kind == OpKind::Draw || o.kind == OpKind::Dispatch) && o.shader && consecutive)
                look(f, rec, i, written, now, carried, made, hit, reads_scene && scene_written && scene_readers == 0);
            if (reads_scene) ++scene_readers;
            bool from_scene = false;
            for (uint32_t k = 0; k < o.reads && !from_scene; ++k) from_scene = made.count(io[k].id) != 0;
            Writer wr;
            wr.shader = o.shader;
            if (o.kind == OpKind::Copy && o.reads) {
                const uint64_t src = io[0].id;
                const auto it = now.find(src);
                const auto p = it == now.end() ? prev_writes_.find(src) : prev_writes_.end();
                if (it != now.end()) { wr.from = it->second.from; wr.copy_of = it->second.shader; wr.copy_of_old = it->second.copy_of_old; }
                else if (p != prev_writes_.end()) { wr.from = p->second.from; wr.copy_of = p->second.shader; wr.copy_of_old = true; }
            } else if (o.kind == OpKind::Draw || o.kind == OpKind::Dispatch) {
                uint32_t n = 0;
                for (uint32_t k = 0; k < o.reads && n < wr.from.size(); ++k) {
                    if (!ColourFamily(FamilyOf(io[k].format))) continue;
                    if (const auto it = written.find(io[k].id); it != written.end()) {
                        if (const uint64_t by = ops[it->second].shader) wr.from[n++] = by;
                    } else if (!from_scene && consecutive) {
                        if (const auto p = prev_writes_.find(io[k].id); p != prev_writes_.end()) carried[i].push_back(&p->second);
                    }
                }
            }
            for (uint32_t k = 0; k < o.writes; ++k)
            {
                const Surface& w = io[o.reads + k];
                if (f.scene_color && w.id == f.scene_color) { scene_written = true; scene_readers = 0; }
                if (f.presented && w.id == f.presented && w.w && w.h) { screen_w_ = w.w; screen_h_ = w.h; }
            }
            // This frame's ledger.
            for (uint32_t k = 0; k < o.writes; ++k) {
                const Surface& w = io[o.reads + k];
                now[w.id] = wr;
                written[w.id] = i;
                if (from_scene && ColourFamily(FamilyOf(w.format)) && w.w >= f.scene_w && w.h >= f.scene_h) made.insert(w.id);
            }
        }
        // Where each candidate's output goes this frame.
        for (uint32_t i = 0; i < ops.size(); ++i)
            if (hit[i]) follow(f, rec, i);
        prev_writes_ = std::move(now);
        prev_frame_ = f.frame;
        last_ops_ = uint32_t(ops.size());
        last_dropped_ = rec.dropped;
        last_unseen_ = rec.unseen;
        // Forget candidates gone for a while.
        candidates_.erase(std::remove_if(candidates_.begin(), candidates_.end(),
            [&](const Candidate& c) { return f.frame > c.last_frame + 4000; }), candidates_.end());
    }

    // At a window's end: whether enough of its frames were traced one after another to tell anything. A window can start
    // late or stop early (another trace was running, a size change): a pass the game goes on drawing would then look
    // gone, so what the last whole window saw stands again.
    // `hollow` (Schedule::Hollow): the scene was missing on some of its frames. A pass that was there before and was not met
    // in such a window is not gone either.
    bool EndWindow(bool hollow = false)
    {
        if (prev_frame_ != told_.frame && whole() && !(hollow && lost_a_pass())) {
            told_ = {candidates_, prev_frame_, run_start_};
            return true;
        }
        candidates_ = told_.candidates;
        prev_frame_ = told_.frame;
        run_start_ = told_.run_start;
        prev_writes_.clear();
        return false;
    }

    // The strongest candidate seen on enough consecutive frames, up to the latest traced ones: one the game stopped
    // drawing (another TAA setting, TAA turned off, another blend after a settings change) gives way at once instead of
    // holding its old count until it is forgotten. Asked in the first frames of a window, before they can tell anything
    // (a picture comparison was settled just then), the last whole window answers.
    // The screen first, then one that reads its own history itself, then one that blends the scene picture itself, then the one latest in the frame (reflections and
    // fog keep a history of their own before the scene is anti-aliased), then the most transitions. `skip` leaves out
    // candidates known to be something else.
    template<class Skip>
    const Candidate* Best(bool on_screen_only, Skip&& skip) const
    {
        const Candidate* pick = nullptr;
        const bool now = whole();
        const uint64_t start = now ? run_start_ : told_.run_start, end = now ? prev_frame_ : told_.frame;
        for (const auto& c : now ? candidates_ : told_.candidates) {
            if (!Counts(c, start, end) || (on_screen_only && !c.reaches_screen) || skip(c)) continue;
            if (!pick) { pick = &c; continue; }
            const std::array<uint32_t, 5> a{uint32_t(c.reaches_screen ? 1 : 0), uint32_t(c.Indirect() ? 0 : 1), uint32_t(c.input_is_scene ? 1 : 0), c.order, c.transitions};
            const std::array<uint32_t, 5> b{uint32_t(pick->reaches_screen ? 1 : 0), uint32_t(pick->Indirect() ? 0 : 1), uint32_t(pick->input_is_scene ? 1 : 0), pick->order, pick->transitions};
            if (a > b) pick = &c;
        }
        return pick;
    }
    const Candidate* Best(bool on_screen_only) const { return Best(on_screen_only, [](const Candidate&) { return false; }); }
    const std::vector<Candidate>& Candidates() const { return candidates_; }
    uint32_t frames() const { return frames_; }
    uint32_t last_ops() const { return last_ops_; }
    uint32_t last_dropped() const { return last_dropped_; }
    uint32_t last_unseen() const { return last_unseen_; }
    void Reset() { *this = TemporalPasses{}; }

private:
    static constexpr uint32_t kRun = 4; // traced frames in a row that prove a pass, or that there is none
    struct Writer {
        uint64_t shader = 0, copy_of = 0;
        std::array<uint64_t, 6> from{}; // the shaders whose pictures of the same frame it was made from
        bool copy_of_old = false;       // a copy, made this frame, of a picture of the frame before
        // How `s` had a hand in the picture (Candidate::history_role 1 to 3), 0: not at all.
        uint8_t RoleOf(uint64_t s) const
        {
            return !s ? 0 : shader == s ? 1 : copy_of == s ? 2 : std::find(from.begin(), from.end(), s) != from.end() ? 3 : 0;
        }
    };
    using Carried = std::unordered_map<uint32_t, std::vector<const Writer*>>; // by operation
    struct Told { std::vector<Candidate> candidates; uint64_t frame = 0, run_start = 0; };
    bool whole() const { return prev_frame_ && prev_frame_ + 1 >= run_start_ + kRun; }
    static bool Counts(const Candidate& c, uint64_t start, uint64_t end)
    {
        return c.transitions + 1 >= kRun && c.last_frame >= start && c.last_frame + 1 >= end;
    }
    // Whether a pass the last whole window had is missing in this one.
    bool lost_a_pass() const
    {
        return std::any_of(told_.candidates.begin(), told_.candidates.end(), [&](const Candidate& was) {
            return Counts(was, told_.run_start, told_.frame) && std::none_of(candidates_.begin(), candidates_.end(), [&](const Candidate& c) {
                return c.shader == was.shader && c.output.w == was.output.w && c.output.h == was.output.h && c.output.format == was.output.format &&
                       Counts(c, run_start_, prev_frame_);
            });
        });
    }

    // One pass: its shader and the kind of picture it writes (the same shader resolving reflections at half size is
    // another pass).
    Candidate* find(uint64_t shader, const Surface& out)
    {
        for (auto& c : candidates_)
            if (c.shader == shader && c.output.w == out.w && c.output.h == out.h && c.output.format == out.format) return &c;
        return nullptr;
    }
    Candidate& candidate(uint64_t shader, const Surface& out)
    {
        if (Candidate* c = find(shader, out)) return *c;
        if (candidates_.size() >= 32) {
            auto weakest = std::min_element(candidates_.begin(), candidates_.end(),
                [](const Candidate& a, const Candidate& b) { return a.last_frame < b.last_frame; });
            *weakest = {};
            weakest->shader = shader;
            weakest->output = out;
            return *weakest;
        }
        candidates_.push_back({});
        candidates_.back().shader = shader;
        candidates_.back().output = out;
        return candidates_.back();
    }
    // The picture an operation writes: the one with the history's size when it has a history, else its first colour one.
    static const Surface* output_of(const Op& o, const Surface* io, const Surface* hist)
    {
        const Surface* output = nullptr;
        for (uint32_t k = 0; k < o.writes; ++k) {
            const Surface& w = io[o.reads + k];
            if (!ColourFamily(FamilyOf(w.format))) continue;
            if (!output || (hist && w.w == hist->w && w.h == hist->h && (output->w != hist->w || output->h != hist->h))) output = &w;
        }
        return output;
    }

    void look(const FrameFacts& f, const FrameRecord& rec, uint32_t index,
              const std::unordered_map<uint64_t, uint32_t>& written, const std::unordered_map<uint64_t, Writer>& now_written,
              const Carried& carried, const std::unordered_set<uint64_t>& made,
              std::vector<uint8_t>& hit, bool first_scene_reader)
    {
        const Op& o = rec.Ops()[index];
        const Surface* io = rec.Io(o);
        const Surface* hist = nullptr;
        const Surface* input = nullptr;
        uint8_t role = 0;
        uint32_t input_rank = 0;
        bool depth = false, motion = false;
        // How far this shader's own picture of the frame before is in `r` (Candidate::history_role).
        const auto role_of = [&](const Surface& r) -> uint8_t {
            if (r.id == f.scene_color || !ColourFamily(FamilyOf(r.format))) return 0;
            const auto w = written.find(r.id);
            if (w == written.end()) {
                const auto p = prev_writes_.find(r.id);
                return p == prev_writes_.end() ? 0 : p->second.RoleOf(o.shader);
            }
            const auto n = now_written.find(r.id);
            if (n != now_written.end() && n->second.copy_of_old) { // copied before the pass instead of after it
                const uint8_t by = n->second.RoleOf(o.shader);
                if (by) return by;
            }
            const auto c = made.count(r.id) ? carried.end() : carried.find(w->second);
            if (c == carried.end()) return 0;
            for (const Writer* was : c->second) if (was->RoleOf(o.shader)) return 4;
            return 0;
        };
        uint8_t roles[32] = {};
        for (uint32_t k = 0; k < o.reads && k < 32; ++k) {
            const uint8_t by = roles[k] = role_of(io[k]);
            if (by && (by <= 2 || !role || by < role)) { hist = &io[k]; role = by; }
        }
        for (uint32_t k = 0; k < o.reads; ++k) {
            const Surface& r = io[k];
            const Family fam = FamilyOf(r.format);
            if (r.id == f.scene_depth || fam == Family::Depth) depth = true;
            if (fam == Family::Motion) motion = true;
            if (!ColourFamily(fam) || &r == hist || (k < 32 && roles[k] && roles[k] <= 2)) continue;
            // This frame's picture: the scene colour when it is read, else one made from it, else the largest colour
            // picture made this frame.
            if (!written.count(r.id) && r.id != f.scene_color) continue;
            const uint32_t rank = r.id == f.scene_color ? 3u : made.count(r.id) ? 2u : 1u;
            if (!input || rank > input_rank || (rank == input_rank && uint64_t(r.w) * r.h > uint64_t(input->w) * input->h)) {
                input = &r;
                input_rank = rank;
            }
        }
        const Surface* output = output_of(o, io, hist);
        // Seen only through another operation, the history must at least be of the size of what the pass writes.
        if (role >= 3 && output && (hist->w != output->w || hist->h != output->h)) hist = nullptr;
        if (!hist || !input || !output) {
            // Another part of a pass already met this frame that reads the picture its first part has just written
            // (tiles sampling across their edge) is still a part of it.
            if (output) {
                Candidate* c = find(o.shader, *output);
                if (c && c->last_frame == f.frame && c->output.id == output->id) {
                    ++c->parts;
                    if (c->vertices != o.vertices) c->vertices = 0;
                }
            }
            return;
        }
        hit[index] = 1;
        Candidate& c = candidate(o.shader, *output);
        const auto pictures = [&] {
            uint32_t colour_out = 0;
            for (uint32_t k = 0; k < o.writes && k < 32; ++k) {
                const Surface& w = io[o.reads + k];
                if (!ColourFamily(FamilyOf(w.format))) continue;
                ++colour_out;
                if (w.w != output->w || w.h != output->h) continue;
                c.picture_slots |= 1u << k;
                if (!c.Ring(w.id) && c.parts == 1) c.ring_closed = true;
            }
            c.colour_outputs = (std::max)(c.colour_outputs, colour_out);
            c.other_writes = (std::max)(c.other_writes, uint32_t(o.writes) - colour_out + o.other_writes);
        };
        if (c.last_frame == f.frame && c.transitions) {
            // Another part of the same pass. Parts writing different pictures of one size are not one picture in
            // pieces (two views, two eyes): which one the screen shows is not known.
            ++c.parts;
            if (c.output.id != output->id) c.parts_vary = true;
            pictures();
            c.late_bound = c.late_bound || o.late_bound;
            if (c.vertices != o.vertices) c.vertices = 0;
            return;
        }
        const bool run = c.transitions && c.last_frame + 1 == f.frame;
        c.transitions = run ? c.transitions + 1 : 1;
        if (!run) {
            c.ring_size = 0;
            c.ring_closed = false;
            c.input_count = c.carrier_count = 0;
            c.late_bound = false;
            c.parts_vary = false;
            c.parts_before = 0;
            c.vertices = o.vertices;
        } else {
            if (c.vertices != o.vertices) c.vertices = 0;
            if (c.parts_before && c.parts != c.parts_before) c.parts_vary = true;
            c.parts_before = c.parts;
        }
        c.parts = 1;
        c.picture_slots = c.colour_outputs = c.other_writes = 0;
        c.late_bound = c.late_bound || o.late_bound;
        pictures();
        if (role == 1) c.Ring(hist->id);
        c.last_frame = f.frame;
        ++c.seen;
        c.order = index;
        c.input = *input; c.output = *output; c.history = *hist;
        if (c.input_count < 4 && std::find(c.inputs, c.inputs + c.input_count, input->id) == c.inputs + c.input_count)
            c.inputs[c.input_count++] = input->id;
        if (role == 4 && c.carrier_count < 4 && std::find(c.carriers, c.carriers + c.carrier_count, hist->id) == c.carriers + c.carrier_count)
            c.carriers[c.carrier_count++] = hist->id;
        c.history_role = role;
        c.reads_depth = depth; c.reads_motion = motion;
        c.after_handover = o.after_handover;
        c.first_scene_reader = first_scene_reader;
        c.input_is_scene = input_rank == 3;
        c.input_from_scene = input_rank == 2;
        c.compute = o.kind == OpKind::Dispatch;
        c.enlarges = uint64_t(output->w) * output->h > uint64_t(input->w) * input->h;
        c.converts = FamilyOf(output->format) != FamilyOf(input->format);
    }

    void follow(const FrameFacts& f, const FrameRecord& rec, uint32_t index)
    {
        const auto& ops = rec.Ops();
        const Op& o = ops[index];
        const Surface* io = rec.Io(o);
        const Surface* out = output_of(o, io, nullptr);
        Candidate* c = nullptr;
        for (uint32_t k = 0; k < o.writes && !c; ++k) // the output it was kept under is one of these
            if (ColourFamily(FamilyOf(io[o.reads + k].format))) c = find(o.shader, io[o.reads + k]);
        if (!c || !out || c->order != index) return; // a later part goes where the first one goes
        std::unordered_set<uint64_t> reach;
        for (uint32_t k = 0; k < o.writes; ++k) reach.insert(io[o.reads + k].id);
        uint32_t history_readers = 0;
        c->in_list = o.list != 0;
        c->list_alone = true;
        for (uint32_t i = index + 1; i < ops.size(); ++i) {
            const Op& p = ops[i];
            const Surface* pio = rec.Io(p);
            bool reads = false;
            if (o.list && c->list_alone) {
                bool touches = false;
                for (uint32_t k = 0; k < uint32_t(p.reads) + p.writes; ++k)
                    for (uint32_t j = 0; j < o.writes; ++j) touches = touches || pio[k].id == io[o.reads + j].id;
                const bool part = p.shader == o.shader; // its other pieces belong in the same recording
                if (touches && (part ? p.list != o.list : p.list == o.list)) c->list_alone = false;
            }
            for (uint32_t k = 0; k < p.reads; ++k) {
                if (reach.count(pio[k].id)) reads = true;
                if (pio[k].id == c->history.id && p.shader != o.shader) ++history_readers;
            }
            // A write that does not read it is not taken as the end of it: interface draws blend onto it.
            if (reads)
                for (uint32_t k = 0; k < p.writes; ++k) reach.insert(pio[p.reads + k].id);
        }
        c->screen_known = f.presented != 0;
        c->reaches_screen = f.presented && reach.count(f.presented);
        const auto alike = [](uint32_t a, uint32_t b) { return b && uint64_t(a) * 50 >= uint64_t(b) * 49 && uint64_t(a) * 50 <= uint64_t(b) * 51; };
        c->screen_size = alike(out->w, screen_w_) && alike(out->h, screen_h_);
        c->history_readers = history_readers;
    }

    std::vector<Candidate> candidates_;
    Told told_; // what the last whole window saw
    std::unordered_map<uint64_t, Writer> prev_writes_;
    uint64_t prev_frame_ = 0;
    uint64_t run_start_ = 0; // the first frame of the latest run of consecutive traced frames
    uint32_t screen_w_ = 0, screen_h_ = 0; // of the picture presented, where an operation writing it was read
    uint32_t frames_ = 0, last_ops_ = 0, last_dropped_ = 0, last_unseen_ = 0;
};

// Whether a camera the motion path reads holds the game's sample shift (correct motion once: a shift already in
// the camera is taken out of it, one that is not is never taken out). The camera's off-axis share q is unchanged
// by camera motion (rotation keeps the dot products), so with the shift in it, q in pixels moves exactly with the
// game's shift; without it, q stays. Eight frames with a moving shift decide; until then the answer is unknown.
class CameraShiftCheck {
public:
    enum class Holds : uint8_t { Unknown, Yes, No };
    void Add(const Mat& vp, double sx, double sy, uint32_t w, uint32_t h)
    {
        double q[2];
        if (!w || !h || !OffAxis(vp, q)) return;
        const double qx = q[0] * w * 0.5, qy = -q[1] * h * 0.5;
        Sample& e = s_[n_ % 8];
        e = {qx, qy, sx, sy};
        ++n_;
        w_ = w;
        h_ = h;
        if (n_ >= 8) decide();
    }
    Holds holds() const { return holds_; }
    // The shift in a camera known to hold it, in pixels, where the game's constants did not tell it on this frame.
    bool Read(const Mat& vp, uint32_t w, uint32_t h, double out[2]) const
    {
        double q[2];
        if (holds_ != Holds::Yes || w != w_ || h != h_ || !OffAxis(vp, q)) return false;
        out[0] = q[0] * w * 0.5 - lens_[0];
        out[1] = -q[1] * h * 0.5 - lens_[1];
        return std::fabs(out[0]) <= 1.0 && std::fabs(out[1]) <= 1.0; // else another camera, or another lens
    }
    void Reset() { *this = CameraShiftCheck{}; }
private:
    static constexpr uint32_t kUnsure = 24; // frames in a row that fit neither answer: only then is a given one dropped
    struct Sample { double qx, qy, sx, sy; };
    static constexpr int kFit = 6;          // of the last eight: one or two may be of another picture's block
    void decide()
    {
        double q[2], rest[2]; // the middle values: an odd frame does not move them
        for (int k = 0; k < 2; ++k) {
            q[k] = middle([&](const Sample& e) { return k ? e.qy : e.qx; });
            rest[k] = middle([&](const Sample& e) { return k ? e.qy - e.sy : e.qx - e.sx; });
        }
        // Without the shift the camera stays put (it holds it), or with it (it does not); only where the shift moved.
        const auto stays = [&](bool without, const double at[2]) {
            int n = 0;
            double lo[2] = {1e300, 1e300}, hi[2] = {-1e300, -1e300};
            for (const auto& e : s_) {
                const double x = e.qx - (without ? e.sx : 0) - at[0], y = e.qy - (without ? e.sy : 0) - at[1];
                if (std::fabs(x) > 0.005 || std::fabs(y) > 0.005) continue;
                ++n;
                lo[0] = std::min(lo[0], e.sx); hi[0] = std::max(hi[0], e.sx);
                lo[1] = std::min(lo[1], e.sy); hi[1] = std::max(hi[1], e.sy);
            }
            return n >= kFit && std::max(hi[0] - lo[0], hi[1] - lo[1]) > 0.05;
        };
        double lo[2] = {1e300, 1e300}, hi[2] = {-1e300, -1e300};
        for (const auto& e : s_) {
            lo[0] = std::min(lo[0], e.sx); hi[0] = std::max(hi[0], e.sx);
            lo[1] = std::min(lo[1], e.sy); hi[1] = std::max(hi[1], e.sy);
        }
        if (std::max(hi[0] - lo[0], hi[1] - lo[1]) < 0.05) return; // the shift hardly moved: nothing to tell
        const Holds now = stays(true, rest) ? Holds::Yes : stays(false, q) ? Holds::No : Holds::Unknown;
        // One odd frame (a cut, a zoom, a size change) is among the last eight for eight frames: DLAA does not let go of the
        // game's temporal pass for that.
        if (now != Holds::Unknown) { holds_ = now; unsure_ = 0; }
        else if (++unsure_ >= kUnsure) holds_ = Holds::Unknown;
        if (now == Holds::Yes) { lens_[0] = rest[0]; lens_[1] = rest[1]; }
    }
    template<class Of>
    double middle(Of&& of) const
    {
        double v[8];
        for (int i = 0; i < 8; ++i) v[i] = of(s_[i]);
        std::sort(v, v + 8);
        return 0.5 * (v[3] + v[4]);
    }
    Sample s_[8]{};
    double lens_[2] = {0, 0}; // the camera's off-axis share without the shift, pixels
    uint32_t w_ = 0, h_ = 0;
    uint32_t n_ = 0, unsure_ = 0;
    Holds holds_ = Holds::Unknown;
};

// --------------------------------------------------------------------------------------------------------
// 3. Windows and the verdict
// --------------------------------------------------------------------------------------------------------
// Windows of consecutive traced frames: the first after 120 frames, then every 240 until three windows in a
// row give the same verdict, then every 1800 (a cheap recheck).
class Schedule {
public:
    explicit Schedule(uint32_t window = 4) : window_(window) {}
    bool Trace(uint64_t frame)
    {
        if (!next_) next_ = frame + 120;
        if (frame >= next_ && frame < next_ + window_) return true;
        return false;
    }
    // True once, on the frame after a window's last frame.
    bool WindowEnded(uint64_t frame)
    {
        if (!next_ || frame < next_ + window_) return false; // past it too: a frame not asked about must not end the search
        if (watch_) --watch_;
        next_ = frame + (watch_ ? kWatchGap : stable_ >= 3 && !lost_ ? 1800 : 240);
        return true;
    }
    // The temporal pass DLAA works with stopped being drawn: a window from `frame + lead` on (the layer's own arming delay), unless one
    // runs or starts by then. The game changed something (its TAA setting, its pictures): it is looked at again now.
    void Soon(uint64_t frame, uint32_t lead = 1)
    {
        if (next_ && frame + lead >= next_ && frame < next_ + window_) return;
        next_ = frame + lead;
    }
    // Whether a blend proven before is gone at a window's end (TAA turned off, a pause or loading screen). Just gone:
    // the next kWatchWindows windows come kWatchGap frames apart, so DLAA finds the blend soon after the game draws it
    // again; while it stays gone, windows are never more than 240 frames apart (the player may turn TAA on again).
    void BlendLost(bool lost, uint64_t frame)
    {
        if (lost && !lost_) {
            watch_ = kWatchWindows;
            if (next_ > frame + kWatchGap) next_ = frame + kWatchGap;
        }
        if (!lost) watch_ = 0;
        lost_ = lost;
    }
    bool lost() const { return lost_; }
    // The window that just ended told nothing (TemporalPasses::EndWindow): another one soon, less often each time in a row.
    void Cut(uint64_t frame) { next_ = frame + (kAfterCut << (std::min)(cuts_, 5u)); ++cuts_; }
    // Once a frame: whether it had the scene in it, and whether the game shifts its camera (GameShift::Live). The scene
    // back after a menu or a loading screen, where the windows saw no temporal pass, or the camera shifting again (the
    // player turned TAA on): the frame is looked at now, not at the next scheduled window. `lead` as for Soon.
    void Seen(uint64_t frame, bool scene, bool shifts, uint32_t lead = 1)
    {
        if (!scene) { ++without_; without_at_ = frame; return; }
        if (without_ >= kWithout || (shifts && !shifts_)) Soon(frame, lead);
        without_ = 0;
        shifts_ = shifts;
    }
    // At a window's end: the scene was missing on a frame at or just before it (a menu, a black picture between two scenes).
    // Not again and again: where the scene is never told, the window counts as it is.
    bool Hollow(uint64_t frame) const { return without_at_ && frame - without_at_ <= window_ + 4 && cuts_ < kHollow; }
    // Once a frame while DLAA is switched off: nothing is looked at, and the frame is looked at soon after it is on again
    // (the player may have changed the game's settings meanwhile).
    void Rest(uint64_t frame) { next_ = frame + 1 + kAfterRest; }
    // Everything a window found is void (LookAnew): one from `frame + lead` on, whatever was planned, and no waiting on old cuts.
    void Anew(uint64_t frame, uint32_t lead = 1)
    {
        next_ = frame + lead;
        stable_ = cuts_ = 0;
        last_ = 0;
    }
    void Verdict(uint64_t key) { stable_ = key == last_ ? stable_ + 1 : 1; last_ = key; cuts_ = 0; }
    void Restart(uint64_t frame) { next_ = frame + 120; stable_ = 0; last_ = 0; }
    uint32_t window() const { return window_; }
    uint32_t watching() const { return watch_; }
    static constexpr uint32_t kWatchGap = 60;
    static constexpr uint32_t kWatchWindows = 10;
    static constexpr uint32_t kAfterRest = 30;
    static constexpr uint32_t kAfterCut = 10;
    static constexpr uint32_t kHollow = 3;
    static constexpr uint32_t kWithout = 60; // frames without the scene: shorter gaps are the game's own rhythm
private:
    uint32_t window_;
    uint64_t next_ = 0, last_ = 0, without_at_ = 0;
    uint32_t stable_ = 0, watch_ = 0, cuts_ = 0, without_ = 0;
    bool lost_ = false, shifts_ = false;
};

// How DLAA works together with the game's temporal pass, strongest last. There is always a way in once the game's
// sample shift is known; which one follows from what the pass writes and from the picture itself.
//   Under    DLAA runs on the scene picture before the game's pass and is told the game's shift with ours. The game's
//            pass then blends a picture that is anti-aliased already. Needs nothing of the pass, not even that it is seen.
//   Cover    The game's pass runs as the game drew it, and DLAA's picture is written over the picture (or pictures) it
//            wrote, right after it. Everything else it writes stays the game's.
//   StandIn  DLAA's picture goes into the pass's output and the pass itself is left out.
enum class Way : uint8_t { None, Under, Cover, StandIn };
inline const char* WayName(Way w)
{
    return w == Way::StandIn ? "stand_in" : w == Way::Cover ? "cover" : w == Way::Under ? "under" : "game_picture";
}
inline Way Weaker(Way a, Way b) { return uint8_t(a) < uint8_t(b) ? a : b; }

// What the pictures of a temporal pass say (measured on their pixels, temporal_aa_pictures.hpp): the pass shows the
// picture it was given (anti-aliasing), or something else (reflections or fog history, a tone-mapped picture, a history
// kept in another colour space).
struct PictureAnswer {
    enum class Kind : uint8_t { Unknown, Same, Different };
    Kind kind = Kind::Unknown;
    uint32_t slots = 0; // which of the pictures it writes hold the picture (bits, in the order recorded)
    const char* why = "";
    bool unsure = false; // Different for want of a clear answer in many frames, not because they clearly differed
    // Different only in brightness or colour: the same scene, tone-mapped or kept in another colour space on the way. Its
    // place is never taken, but what it blends is a shifted picture all the same (RouteOne::recolours).
    bool recoloured = false;
};
inline uint64_t PictureKey(uint64_t shader, uint32_t in_format, uint32_t out_format)
{
    uint64_t h = shader ^ (uint64_t(in_format) << 32 | out_format) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 31;
    h *= 0xff51afd7ed558ccdull;
    return (h ^ (h >> 33)) | 1u;
}
inline uint64_t PictureKey(const TemporalPasses::Candidate& c) { return PictureKey(c.shader, c.input.format, c.output.format); }
// No answer stands for good: one given in an unlucky moment (a cut, a fade, a special view) would otherwise keep DLAA out
// of the pass's place for the rest of the session, and a wrong one the other way round would keep a wrong picture on the
// screen. Each is asked about again after a while, longer every time.
class PictureBook {
public:
    static constexpr uint64_t kAgainFrames = 1200;  // twice as long each time, up to sixteen times
    static constexpr uint64_t kSecondLook = 240;    // a pass DLAA took the place of, whose pictures suddenly differ
    static constexpr uint64_t kDueFrames = 600;     // no picture came back in this time: the answer stands until the next time
    PictureAnswer For(uint64_t key) const
    {
        for (const auto& e : entries_) if (e.key == key) return e.answer;
        return {};
    }
    // The answer stands, and is to be confirmed on the pictures now.
    bool Due(uint64_t key) const
    {
        for (const auto& e : entries_) if (e.key == key) return e.due;
        return false;
    }
    // This pass was told to hold something else before and is only being asked again.
    bool AskedBefore(uint64_t key) const
    {
        for (const auto& e : entries_) if (e.key == key) return e.answer.kind == PictureAnswer::Kind::Unknown;
        return false;
    }
    // Found to blend the picture and give it other colours; stands while it is asked again (Refresh).
    bool Recolours(uint64_t key) const
    {
        return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.key == key && e.recoloured; });
    }
    // At a window's end. `holds`: a pass is known to hold the picture; the others are then left alone.
    void Refresh(uint64_t frame, bool holds)
    {
        for (auto& e : entries_) {
            if (frame < e.again) continue;
            if (e.answer.kind == PictureAnswer::Kind::Same) {
                // While it is due the game's pass runs as well. Where its pictures cannot be read any more that must end.
                if (!e.due) { e.due = true; e.asked = frame; }
                else if (frame >= e.asked + kDueFrames) { e.due = false; e.again = frame + wait(e); }
            }
            else if (e.answer.kind == PictureAnswer::Kind::Different && !holds) e.answer = {};
        }
    }
    // True when the route has to be chosen again: a new answer, or one confirmed.
    bool Set(uint64_t key, const PictureAnswer& a, uint64_t frame)
    {
        Entry* e = nullptr;
        for (auto& x : entries_) if (x.key == key) e = &x;
        if (!e) {
            if (entries_.size() >= 32) entries_.erase(entries_.begin());
            entries_.push_back({});
            e = &entries_.back();
            e->key = key;
        }
        const bool was_due = e->due;
        e->due = false;
        if (e->answer.kind == PictureAnswer::Kind::Same && a.kind == PictureAnswer::Kind::Different && (a.unsure || !e->doubted)) {
            // One look that differs does not end a takeover that works (a flash, a fade the game's history lags behind).
            e->doubted = !a.unsure;
            e->again = frame + (a.unsure ? wait(*e) : kSecondLook);
            return was_due;
        }
        const bool changed = e->answer.kind != a.kind || e->recoloured != a.recoloured || e->answer.slots != a.slots;
        e->doubted = false;
        e->answer = a;
        e->recoloured = a.recoloured && a.kind == PictureAnswer::Kind::Different;
        e->again = frame + wait(*e);
        ++e->times;
        return changed || was_due;
    }
    void Reset() { entries_.clear(); }
private:
    struct Entry { uint64_t key = 0; PictureAnswer answer; uint64_t again = 0, asked = 0; uint32_t times = 0; bool due = false, doubted = false, recoloured = false; };
    static uint64_t wait(const Entry& e) { return kAgainFrames << (std::min)(e.times, 4u); }
    std::vector<Entry> entries_;
};

// The size an anti-aliasing pass's output may have beside its picture input: the same, or larger with the same
// proportions, up to three times (what DLSS scales).
inline bool SizesFit(uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh)
{
    if (!iw || !ih || ow < iw || oh < ih) return false;
    const double sx = double(ow) / iw, sy = double(oh) / ih;
    return sx <= 3.0 + 1e-6 && sy <= 3.0 + 1e-6 && std::fabs(sx - sy) <= 0.02 * sx + 1.0 / iw + 1.0 / ih;
}
// ... or smaller with the same proportions, down to half: a game drawn above 100 % whose pass also brings the picture down.
// DLAA then works at the size drawn, and its picture is brought down for the pass's output (host reduce_pass.hpp).
inline bool Shrinks(uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh)
{
    return ow && oh && ow < iw && oh < ih && uint64_t(ow) * 2 + 1 >= iw && uint64_t(oh) * 2 + 1 >= ih && SizesFit(ow, oh, iw, ih);
}
// Why DLAA does not work with a temporal pass, null: it may. One whose way to the screen was not seen counts only when its
// pixels said it holds the picture; one whose history was seen only through other operations counts only beside a game that
// is known to shift its samples (`shifting`), since effects are built the same way in games without any TAA.
inline const char* Refused(const TemporalPasses::Candidate& c, const PictureBook& book, bool shifting)
{
    const bool shrinks = Shrinks(c.input.w, c.input.h, c.output.w, c.output.h);
    if (!shrinks && !SizesFit(c.input.w, c.input.h, c.output.w, c.output.h)) return "its output has another shape than the picture it blends";
    if (shrinks && !c.screen_size) return "it writes a smaller picture that is not the screen's size either (an effect made at a lower size)";
    if (c.Indirect() && !shifting) return "its history comes through another operation, and the game is not known to shift its samples";
    const PictureAnswer a = book.For(PictureKey(c));
    if (a.kind == PictureAnswer::Kind::Different) return a.why;
    if (!c.reaches_screen && !(c.input_is_scene || c.input_from_scene) && a.kind != PictureAnswer::Kind::Same)
        return "neither what it blends nor what it writes was seen to belong to the picture";
    return nullptr;
}
inline const TemporalPasses::Candidate* PickPass(const TemporalPasses& passes, const PictureBook& book, bool shifting = true)
{
    return passes.Best(false, [&](const TemporalPasses::Candidate& c) { return Refused(c, book, shifting) != nullptr; });
}

struct Verdict {
    const char* kind = "no_temporal_aa_seen";
    const char* route = "game_picture";
    const char* why = "";
    uint64_t key = 0; // changes when the verdict changes
};

// What DLAA needs to know from the last window: the pass, the pictures it writes, and the strongest way its shape and
// its pictures allow. Taking turns, the pass writes one of two (or three, or more) pictures, another one each frame;
// with a copy, always the same one.
struct RouteOne {
    static constexpr uint32_t kMaxOutputs = TemporalPasses::Candidate::kRing;
    bool allowed = false;      // the game shifts its samples (or a pass is proven without): DLAA works with its TAA
    Way most = Way::None;      // the strongest way
    uint64_t shader = 0;       // the pass; 0 = none seen (Under needs none)
    uint64_t outputs[kMaxOutputs] = {};
    uint32_t output_count = 0;
    bool any_output = false;   // more pictures in turn than the window showed: known by size and format instead
    uint64_t input = 0;        // the picture it blends, on the last frame of the window
    uint64_t inputs[4] = {};   // and on all of them
    uint32_t input_count = 0;
    bool input_is_scene = false;
    uint32_t in_w = 0, in_h = 0, in_format = 0;
    uint32_t w = 0, h = 0, format = 0;
    uint32_t parts = 1;        // operations a frame that make up the pass
    uint32_t vertices = 0;     // of each of its draws (0: any number)
    uint32_t slots = 1;        // which of its written pictures get DLAA's (bits, in the order recorded)
    bool compute = false;
    bool enlarges = false;     // it scales the picture up: DLSS does both in its place
    bool shrinks = false;      // it brings the picture down to the screen's size: so is DLAA's
    uint8_t role = 0;
    // Role 4: the picture the game brought the pass's history in; its pixels must show the picture too.
    uint64_t carriers[4] = {};
    uint32_t carrier_count = 0, carrier_format = 0;
    bool Carries(uint64_t id) const { return id && std::find(carriers, carriers + carrier_count, id) != carriers + carrier_count; }
    uint64_t picture_key = 0;
    bool in_list = false;      // it is in a recording run as a whole: DLAA's picture goes over what it wrote after that
    // A pass of the game blends the picture but gives it other brightness or colours. DLAA goes before it, never in its
    // place; the game's shift is looked for as thoroughly as with any other TAA (GameShift::EndFrame).
    bool recolours = false;
    bool check = false;        // its pictures still have to be measured
    bool confirm = false;      // they were, and are measured once more while DLAA goes on
    bool asked_before = false; // it was found to hold something else before, and is only being asked again
    bool game_shifts = true;   // the game shifts its samples (false: measured not to, all of the shift is ours)
    const char* why = "no camera of the game has been seen to shift from frame to frame"; // not allowed, or why no stronger way
    bool Blends(uint64_t id) const { return id && std::find(inputs, inputs + input_count, id) != inputs + input_count; }
    bool Writes(uint64_t id) const
    {
        if (!id) return false;
        for (uint32_t i = 0; i < output_count && i < kMaxOutputs; ++i) if (outputs[i] == id) return true;
        return false;
    }
    bool Writes(uint64_t id, uint32_t pw, uint32_t ph, uint32_t pformat) const
    {
        return any_output ? id && pw == w && ph == h && pformat == format : Writes(id);
    }
};
// `still`: measured on the pictures themselves, the game does not shift them from frame to frame at all (a TAA that
// blends unshifted frames): a pass proven to hold the picture is then enough, and all of the sample shift is ours.
inline RouteOne RouteOneOf(const TemporalPasses& passes, const ShiftTracker::Report& shift, const PictureBook& book)
{
    const bool still = shift.still;
    RouteOne r;
    const bool shifting = shift.state == ShiftTracker::State::Proven; // whether it still does is asked every frame (EngageAsk)
    if (shifting || still) { r.allowed = shifting; r.most = Way::Under; }
    else r.why = shift.why;
    r.recolours = passes.Best(false, [&](const TemporalPasses::Candidate& p) { return !book.Recolours(PictureKey(p)); }) != nullptr;
    const auto* c = PickPass(passes, book, shifting);
    if (!c) {
        const auto* seen = passes.Best(false);
        if (shifting)
            r.why = r.recolours ? "the game's temporal pass also changes the picture's brightness or colour: DLAA goes before it, told the game's shift"
                  : seen               ? Refused(*seen, book, shifting) // why the most likely one was not taken
                                       : "the game shifts its camera, but the pass that blends its frames was not seen";
        return r;
    }
    r.shader = c->shader;
    r.output_count = (std::min)(c->ring_size, RouteOne::kMaxOutputs);
    for (uint32_t i = 0; i < r.output_count; ++i) r.outputs[i] = c->ring[i];
    r.any_output = !c->ring_closed;
    r.input = c->input.id;
    r.input_count = c->input_count;
    std::copy(std::begin(c->inputs), std::end(c->inputs), std::begin(r.inputs));
    r.input_is_scene = c->input_is_scene;
    r.in_w = c->input.w; r.in_h = c->input.h; r.in_format = c->input.format;
    r.w = c->output.w; r.h = c->output.h; r.format = c->output.format;
    r.parts = (std::max)(1u, c->parts);
    r.vertices = c->vertices;
    r.compute = c->compute;
    r.enlarges = c->enlarges;
    r.shrinks = Shrinks(r.in_w, r.in_h, r.w, r.h);
    r.role = c->history_role;
    r.carrier_count = c->history_role == 4 ? c->carrier_count : 0;
    std::copy(std::begin(c->carriers), std::end(c->carriers), std::begin(r.carriers));
    r.carrier_format = c->history.format;
    r.picture_key = PictureKey(*c);
    const PictureAnswer a = book.For(r.picture_key);
    r.in_list = c->in_list;
    const bool buried = c->in_list && !c->list_alone;
    const bool too_many = c->parts > kMostParts; // where its last piece is was not read (DrawRun)
    r.check = a.kind == PictureAnswer::Kind::Unknown && !too_many && !buried;
    r.asked_before = r.check && book.AskedBefore(r.picture_key);
    r.confirm = a.kind == PictureAnswer::Kind::Same && !too_many && !buried && book.Due(r.picture_key);
    if (!shifting && !still) return r;
    r.allowed = shifting || a.kind == PictureAnswer::Kind::Same;
    r.game_shifts = shifting;
    if (too_many) { r.why = "the temporal pass is drawn in more pieces than are followed"; return r; }
    if (buried) { r.why = "the temporal pass is in a recording made on another thread that goes on to use its picture: there is no place for DLAA's in between"; return r; }
    if (a.kind != PictureAnswer::Kind::Same) {
        r.why = "the pictures of the game's temporal pass are being compared";
        return r;
    }
    r.slots = a.slots & c->picture_slots;
    // A dispatch writes through bindings the GPU reads when the frame runs. DLAA is put in its place while the game
    // records it, so the picture it writes must be known then.
    if (c->late_bound) { r.why = "the game fills in the temporal pass's bindings after recording it: which picture it writes is not known in time"; return r; }
    if (c->parts_vary) { r.why = "the temporal pass is made of another number of operations, or writes other pictures, from frame to frame"; return r; }
    if (!r.slots) { r.why = "none of the pictures the temporal pass writes holds the picture alone"; return r; }
    r.most = Way::Cover;
    if (r.parts > 1) r.why = "the temporal pass is drawn in several parts: DLAA's picture goes over it after the last one";
    else if (c->colour_outputs != 1) r.why = "the temporal pass writes more than one picture at once: the others stay the game's";
    else if (c->other_writes) r.why = "the temporal pass also writes other data, which stays the game's";
    else if (c->in_list) r.why = "the temporal pass is in a recording made on another thread: DLAA's picture goes over what it writes once that has run";
    else if (c->Indirect()) r.why = "the temporal pass gets its history through another operation: DLAA's picture goes over what it writes";
    else { r.most = Way::StandIn; r.why = ""; }
    return r;
}

inline Verdict Judge(const TemporalPasses& passes, const ShiftTracker::Report& shift, const RouteOne& r)
{
    Verdict v;
    const bool proven = shift.state == ShiftTracker::State::Proven;
    v.route = WayName(r.most);
    v.why = r.why;
    if (!passes.frames() || (!passes.last_ops() && !passes.Best(false))) {
        v.kind = "unknown";
        if (!r.allowed) v.why = "no operations of the game could be read in the traced frames";
    } else if (r.shader) {
        v.kind = !proven ? "taa_shift_unproven" : !shift.live ? "taa_shift_stopped" : r.enlarges ? "taa_upscaling" : r.shrinks ? "taa_downscaling" : "taa";
        if (r.most == Way::StandIn)
            v.why = r.role == 1 ? "the pass's output is next frame's history: DLAA takes its place and the game keeps its turns"
                                : "the game copies the pass's output into its history: DLAA takes its place and the game keeps its copy";
    } else if (passes.Best(false)) {
        v.kind = r.recolours ? "taa_recolouring" : "history_not_the_picture";
        if (!r.allowed && r.recolours) v.why = "a pass blends the picture and changes its colours, but the game's sample shift is not known (yet)";
        else if (!r.allowed) v.why = "a pass reads its own earlier output, but does not hold the picture (reflections, fog or exposure history)";
    } else if (proven) {
        v.kind = "jitter_without_taa";
    } else {
        v.why = "no game shift and no temporal pass: anti-aliasing off, or a spatial filter (these two are not told apart)";
    }
    uint64_t h = 1469598103934665603ull;
    for (const char* s : {v.kind, v.route}) for (; *s; ++s) h = (h ^ uint8_t(*s)) * 1099511628211ull;
    v.key = h;
    return v;
}

// At a window's end, after RouteOneOf (both APIs): a pass that was proven and is gone now is watched for (the game
// may draw it again after a pause screen, or the player may turn TAA on again); a proven pass ends the watch.
inline void WatchAfterWindow(Schedule& s, const RouteOne& before, const RouteOne& now, uint64_t frame)
{
    s.BlendLost(!now.shader && (before.shader || s.lost()), frame);
}

// The size of the scene picture. A game that changes its resolution makes all its pictures anew, and the pass that was
// proven is drawn into others from then on. A size counts from its second picture in a row: two views of different sizes
// taking turns are no change.
class SceneSize {
public:
    // Once for every picture with the scene in it: true once when it has another size than before.
    bool Changed(uint32_t w, uint32_t h)
    {
        if (!w || !h) return false;
        if (w == w_ && h == h_) { next_w_ = next_h_ = 0; return false; }
        const bool stays = w == next_w_ && h == next_h_, first = !w_;
        if (!stays && !first) { next_w_ = w; next_h_ = h; return false; }
        w_ = w; h_ = h;
        next_w_ = next_h_ = 0;
        return !first;
    }
private:
    uint32_t w_ = 0, h_ = 0, next_w_ = 0, next_h_ = 0;
};

// The scene has another size (both APIs): the pass DLAA works with is not waited for in pictures that are gone. The
// frame is looked at again from `now + lead` on, and until then DLAA works before whatever pass the game draws, told the
// game's shift. What the pictures of its passes hold is known by shader and format, and stays known. The route is to be
// chosen again after this.
inline void LookAnew(TemporalPasses& passes, Schedule& schedule, const RouteOne& route, uint64_t now, uint32_t lead)
{
    passes.Reset();
    if (route.shader) schedule.BlendLost(true, now); // not drawn yet in the first window: watched for
    schedule.Anew(now, lead);
}

// --- Our own sample beside the game's -------------------------------------------------------------------------------
// DLAA is always told the sum of what is really in the picture. So all of this only sets how well the samples cover a
// pixel, never whether DLAA is right.

// The game's shift on a frame, foretold. A game's samples come round again: a frame's sample is the one of a whole round
// before it. Rounds of 8 and 16 frames are common, some games take 64 or 128. They are found by the frames' numbers: a frame
// that was not read, or read wrong (another camera's block, one of a picture before), only counts for nothing. Most games
// take the samples of one well known sequence, whose place in it is known from a few of them: the coming ones are then
// known at once, long before a round has come to its end.
//
// Once that is known, a reading that does not fit is an odd one and what was foretold stands, unless:
//  - the odd ones go on from another place of the same samples (the game started them over, or left some out);
//  - they stand still (it shifts no more, for now or for good);
//  - there are too many of them (it shifts in another way now: all is learned anew).
class ShiftForecast {
public:
    static constexpr double kMiss = 0.02;                       // pixels between the shift told and the one read
    static constexpr double kSame = 0.01;                       // between two of the same sample
    static constexpr uint32_t kLongest = 128;                   // frames of the longest round looked for
    static constexpr uint32_t kKept = 256;                      // frames whose shift is remembered
    static constexpr uint32_t kSequence = 1024;                 // samples of the known sequence, the most any game takes
    static constexpr int kLookBack = 48;                        // of the last ones read, so many odd ones:
    static constexpr int kMayBeAnother = 6;                     // whether they are the known sequence's in another place or way
    static constexpr int kMayRest = 20, kMostOdd = 30;          // it stands still, if they do; all is learned anew
    static constexpr uint32_t kGoesOn = 3;                      // odd ones in a row that go on from another place
    static constexpr int64_t kLate = 3;                         // so many samples late is also what an old block says:
    static constexpr uint32_t kGoesOnLate = 8;                  // then it takes this many
    static constexpr uint32_t kRest = 64, kMostDoublings = 6;   // frames without a forecast after a miss, and how often they double
    static constexpr uint64_t kGoodFrames = 600;                // this long without a miss: the earlier ones are forgotten
    static constexpr uint64_t kReach = 3;                       // frames past the last shift read, for the choice of our own sample

    // The shift read on `frame`, once a frame.
    void Seen(uint64_t frame, double x, double y)
    {
        if (last_ && frame <= last_) {
            if (frame == last_) return;
            *this = ShiftForecast{}; // the frame count started over
        }
        const Kept read{frame, x, y};
        still_ = last_ && same(read, kept_[last_ % kKept]) ? still_ + 1 : 0;
        const uint64_t unread = last_ ? frame - last_ - 1 : 0;
        kept_[frame % kKept] = read;
        last_ = frame;
        now_ = read;
        if (resting_) {
            if (!goes_on(read, unread)) {
                if (frame > lost_ + kGoodFrames) { lose(); known_ = 0; }
                return;
            }
            rested_ = rested_ || frame - lost_ >= kRest; // (another camera's block may stand still too, but not for long)
            resting_ = false;
        } else if (known()) {
            double told[2];
            Slot* const own = sequence_.known ? nullptr : &round_[slot(frame, 0)];
            const bool have = value(frame, 0, told), sure = have && !beyond(frame) && (!own || own->agreed);
            if (have && Apart(told, x, y) <= kMiss) {
                fits(true);
                if (own) { own->agreed = true; own->others = 0; }
                else reached_ = (std::max)(reached_, index(frame, 0));
            } else if (have) {
                if (sure) fits(false);
                const int odd = kLookBack - int(std::bitset<kLookBack>(fits_ & ((1ull << kLookBack) - 1)).count());
                if (goes_on(read, unread)) {
                    if (sure) missed(frame, Apart(told, x, y));
                } else if (still_ >= 1 && (rested_ || odd >= kMayRest)) { missed(frame, Apart(told, x, y)); rest(frame); return; }
                else if (odd >= kMayBeAnother && find_sequence(frame)) missed(frame, Apart(told, x, y));
                else if (odd >= kMostOdd) { missed(frame, Apart(told, x, y)); lose(); }
                else if (sure) { now_ = {frame, told[0], told[1]}; odd_ = frame; }
                if (own && !still_ && cycle_ && !sequence_.known) correct(round_[slot(frame, 0)], read);
            } else if (own) own->at = read; // a sample of the round not read so far
        }
        if (cycle_) return;
        count(frame);
        find_round();
        if (!known() && (looks_ < 64 || frame % 256 < 8) && ++looks_ % 4 == 0) find_sequence(frame);
        if (!cycle_ && known_ && frame > lost_ + kGoodFrames) known_ = 0;
    }
    // Whether the coming shifts are known: readings are then measured against them.
    bool Sure() const { return known() && !resting_; }
    // The shift of `frame`, at most `reach` frames past the last one read; of that one itself, what holds of its reading.
    // False: not known.
    bool Foretell(uint64_t frame, double out[2], uint64_t reach) const
    {
        if (!Sure() || !last_ || frame < last_ || frame - last_ > reach) return false;
        if (frame == last_) { out[0] = now_.x; out[1] = now_.y; return true; }
        return !beyond(frame) && value(frame, 0, out);
    }
    // For the choice of our own sample on a coming frame: as above, but not for a while after it did not come out as told.
    bool Next(uint64_t frame, double out[2]) const { return frame >= rest_until_ && Foretell(frame, out, kReach); }
    static double Apart(const double a[2], double x, double y) { return (std::max)(std::fabs(a[0] - x), std::fabs(a[1] - y)); }
    // A picture drawn with a sample chosen by the forecast: how far the two together landed from the place meant. A game that
    // records its frames ahead, or takes its shift out before the hand-over, does not come out as told: ours is then chosen
    // without the forecast for a while, longer with each further miss.
    void Landed(uint64_t frame, double off)
    {
        if (off <= kMiss) ++landed_;
        else if (frame != odd_) missed(frame, off); // (one frame drawn with an old block: the forecast itself still holds)
    }
    // The round's length, also while it is learned anew: what hangs on it does not come and go with that.
    uint32_t cycle() const { return known_; }
    bool in_sequence() const { return sequence_.known; }
    uint64_t landed() const { return landed_; }
    uint64_t misses() const { return misses_; }
    double last_miss() const { return last_off_; }
    // A line for the log when what is known of it has changed. False: nothing new, or said often enough.
    bool Say(char* out, size_t n)
    {
        const uint32_t now = cycle_ << 2 | uint32_t(sequence_.known) << 1 | uint32_t(resting_);
        if (now == said_ || says_ >= 200) return false;
        said_ = now;
        ++says_;
        std::snprintf(out, n, "round=%u known_sequence=%d rests=%d changes=%u misses=%llu last_off_px=%.3f why=\"%s\"", cycle_, int(sequence_.known),
                      int(resting_), says_, static_cast<unsigned long long>(misses_), last_off_,
                      resting_ ? "the readings stand still" : cycle_ ? "its samples come round again after this many frames"
                      : sequence_.known ? "its samples are those of the known sequence; where the round ends is not known yet"
                                        : "the readings do not fit any more: learned anew");
        return true;
    }

private:
    struct Kept { uint64_t frame = 0; double x = 0, y = 0; };
    // A sample of a round, whether it was read twice; another one read in its place since, and how often.
    struct Slot { Kept at, other; uint32_t others = 0; bool agreed = false; };
    // The Halton sequence of 2 and 3 around the pixel's centre; `kind`: x turned (1), y turned (2), the axes exchanged (4).
    // `frame` had its sample `index`; `first`: the one a known round begins with.
    struct Sequence { bool known = false; uint8_t kind = 0; uint64_t frame = 0; int64_t index = 0, first = 0; };

    static const std::array<std::array<float, 2>, kSequence>& table()
    {
        static const auto t = [] {
            std::array<std::array<float, 2>, kSequence> h{};
            for (uint32_t k = 0; k < 2; ++k)
                for (uint32_t i = 0; i < kSequence; ++i) {
                    double f = 1, r = 0;
                    for (uint32_t n = i, base = 2 + k; n; n /= base) { f /= base; r += f * (n % base); }
                    h[i][k] = float(r - 0.5);
                }
            return h;
        }();
        return t;
    }
    static void sample(uint8_t kind, int64_t i, double out[2])
    {
        const auto& h = table()[size_t(i)];
        const bool swap = (kind & 4) != 0;
        out[0] = (kind & 1 ? -1.0 : 1.0) * h[swap ? 1 : 0];
        out[1] = (kind & 2 ? -1.0 : 1.0) * h[swap ? 0 : 1];
    }
    static bool same(const Kept& a, const Kept& b) { return std::fabs(a.x - b.x) < kSame && std::fabs(a.y - b.y) < kSame; }
    static int64_t wrap(int64_t i, int64_t n) { return ((i % n) + n) % n; }
    const Kept* at(uint64_t frame) const
    {
        const Kept& k = kept_[frame % kKept];
        return frame && k.frame == frame ? &k : nullptr;
    }
    bool known() const { return cycle_ || sequence_.known; }

    // The sample of `frame`, `late` samples behind the one it should have.
    int64_t index(uint64_t frame, int64_t late) const
    {
        const int64_t i = sequence_.index + (int64_t(frame) - int64_t(sequence_.frame)) - late;
        return cycle_ ? sequence_.first + wrap(i - sequence_.first, cycle_) : i;
    }
    size_t slot(uint64_t frame, int64_t late) const { return size_t(wrap(int64_t(frame) + phase_ - late, cycle_)); }
    bool value(uint64_t frame, int64_t late, double out[2]) const
    {
        if (sequence_.known) {
            const int64_t i = index(frame, late);
            if (i < 0 || i >= int64_t(kSequence)) return false;
            sample(sequence_.kind, i, out);
            return true;
        }
        const Kept& k = round_[slot(frame, late)].at;
        out[0] = k.x;
        out[1] = k.y;
        return k.frame != 0;
    }
    // The round's length is not known yet, and it may end before `frame`: they are multiples of eight.
    bool beyond(uint64_t frame) const
    {
        if (cycle_ || !sequence_.known) return false;
        for (int64_t i = index(frame, 0), n = 0; i > reached_ && n < 9; --i, ++n)
            if (i % 8 < 2) return true;
        return false;
    }
    void fits(bool yes) { fits_ = fits_ << 1 | uint64_t(yes); if (yes) going_ = 0; }
    // Whether the odd ones go on from another place of the same samples. Then that is where it is now.
    bool goes_on(const Kept& read, uint64_t unread)
    {
        double v[2];
        if (!known()) return false;
        if (!going_) unread_ = unread;
        if (going_ && value(read.frame, late_, v) && Apart(v, read.x, read.y) < kSame) ++going_;
        else {
            going_ = 0;
            const int64_t n = cycle_ ? cycle_ : kSequence, here = sequence_.known ? index(read.frame, 0) : 0;
            for (int64_t k = 0; k < n; ++k) {
                // From the sequence's beginning: that is where a game starts over.
                const int64_t late = sequence_.known ? here - k - (cycle_ ? sequence_.first : 0) : k;
                if (!value(read.frame, late, v) || Apart(v, read.x, read.y) >= kSame) continue;
                late_ = cycle_ ? wrap(late, cycle_) : late;
                going_ = 1;
                break;
            }
        }
        if (!going_ || going_ < (late_ > int64_t(unread_) && late_ <= kLate ? kGoesOnLate : kGoesOn)) return false;
        if (sequence_.known) { sequence_.index = index(read.frame, late_); sequence_.frame = read.frame; }
        else phase_ -= late_;
        going_ = 0;
        fits_ = ~0ull;
        return true;
    }
    // One sample of the round that is always read as another one was learned wrong.
    static void correct(Slot& s, const Kept& read)
    {
        if (same(s.at, read)) return;
        s.others = same(s.other, read) ? s.others + 1 : 1;
        s.other = read;
        if (!s.agreed || s.others >= 4) s = {read, {}, 0, s.others > 1};
    }
    void missed(uint64_t frame, double off)
    {
        if (last_miss_ && frame <= last_miss_) return;
        if (!last_miss_ || frame - last_miss_ > kGoodFrames + (uint64_t(kRest) << doublings_)) doublings_ = 0;
        rest_until_ = frame + (uint64_t(kRest) << doublings_);
        if (doublings_ < kMostDoublings) ++doublings_;
        last_miss_ = frame;
        last_off_ = off;
        ++misses_;
    }
    void rest(uint64_t frame)
    {
        resting_ = true;
        lost_ = frame;
        going_ = 0;
        fits_ = ~0ull;
    }
    void lose()
    {
        lost_ = last_;
        cycle_ = looks_ = 0;
        going_ = 0;
        resting_ = false;
        sequence_ = {};
        fits_ = ~0ull;
        round_ = {};
        agree_ = seen_ = {};
    }
    // For every length of a round: how often two frames that far apart had the same sample. A shift that stands still says
    // nothing.
    void count(uint64_t frame)
    {
        const Kept& now = kept_[frame % kKept];
        if (still_) return;
        for (uint32_t p = 2; p <= kLongest && p < frame; ++p) {
            const Kept* k = at(frame - p);
            if (!k) continue;
            agree_[p] = uint16_t(agree_[p] + same(now, *k));
            if (++seen_[p] >= kKept) { seen_[p] /= 2; agree_[p] /= 2; }
        }
    }
    void find_round()
    {
        for (uint32_t p = 2; p <= kLongest; ++p) {
            if (agree_[p] < (std::max)(12u, p / 2) || agree_[p] * 5u < seen_[p] * 3u) continue;
            if (sequence_.known && reached_ + 1 >= int64_t(p)) sequence_.first = reached_ + 1 - p;
            else {
                sequence_ = {};
                phase_ = 0;
                // Of the frames read, the sample most of them agree on.
                for (uint32_t back = 0; back < kKept && back < last_; ++back)
                    if (const Kept* k = at(last_ - back)) {
                        Slot& s = round_[(last_ - back) % p];
                        if (!s.at.frame) s = {*k, {}, 1, false};
                        else if (same(s.at, *k)) { ++s.others; s.agreed = true; }
                        else if (!--s.others) s = {*k, {}, 1, false};
                    }
                for (Slot& s : round_) s.others = 0;
            }
            cycle_ = known_ = p;
            fits_ = ~0ull;
            going_ = 0;
            return;
        }
    }
    // Whether the last readings are the known sequence's, elsewhere than they were expected.
    bool find_sequence(uint64_t frame)
    {
        const Kept& now = kept_[frame % kKept];
        const auto& h = table();
        for (uint8_t kind = 0; kind < 8; ++kind) {
            const bool swap = (kind & 4) != 0;
            const double a = (swap ? now.y : now.x) * ((swap ? kind & 2 : kind & 1) ? -1.0 : 1.0);
            const double b = (swap ? now.x : now.y) * ((swap ? kind & 1 : kind & 2) ? -1.0 : 1.0);
            for (uint32_t i = 6; i < kSequence; ++i) {
                if (std::fabs(h[i][0] - a) >= kSame || std::fabs(h[i][1] - b) >= kSame) continue;
                uint32_t looked = 0, fit = 0;
                for (uint32_t k = 1; k < 12 && k <= i && k < frame; ++k) {
                    const Kept* was = at(frame - k);
                    if (!was) continue;
                    double s[2];
                    sample(kind, i - k, s);
                    ++looked;
                    fit += Apart(s, was->x, was->y) < kSame;
                }
                // One known gives way only to clear evidence: old readings are the same sequence too, a few samples back.
                if (fit < 6 || (known() ? fit * 5 < looked * 4 : fit * 3 < looked * 2)) continue;
                if (sequence_.known && sequence_.kind == kind && index(frame, 0) == int64_t(i)) continue;
                if (known()) agree_ = seen_ = {};
                cycle_ = 0;
                sequence_ = {true, kind, frame, int64_t(i), 0};
                reached_ = i;
                fits_ = ~0ull;
                going_ = 0;
                return true;
            }
        }
        return false;
    }

    std::array<Kept, kKept> kept_{};                      // as read
    std::array<Slot, kLongest> round_{};                  // the samples of a round that is not of the known sequence
    std::array<uint16_t, kLongest + 1> agree_{}, seen_{};
    Kept now_;                                            // of the last frame read, what holds
    Sequence sequence_{};
    uint32_t cycle_ = 0, known_ = 0, looks_ = 0, still_ = 0, going_ = 0, doublings_ = 0;
    int64_t phase_ = 0, late_ = 0, reached_ = 0;
    uint64_t fits_ = ~0ull, last_ = 0, lost_ = 0, unread_ = 0;
    uint32_t said_ = 0, says_ = 0;
    bool resting_ = false, rested_ = false;              // it stands still now; it has done so before, for a while
    uint64_t rest_until_ = 0, last_miss_ = 0, landed_ = 0, misses_ = 0;
    uint64_t odd_ = 0; // the last frame whose reading did not fit and was left aside
    double last_off_ = 0;
};

// How the game's shift on a frame is known.
enum class ShiftFrom : uint8_t {
    Unknown,
    Middle,    // not known, but for a frame or two: the middle of its samples is told, at most half a pixel off
    Camera,    // from the camera the motion is made with, which holds it
    Foretold,  // its samples come round again (ShiftForecast)
    Constants, // read in the game's constants
};
// Why it was not read on a frame that shifts.
enum class Unread : uint8_t { NotSeen, NotKept, Another, Odd };
inline bool Sure(ShiftFrom f) { return f >= ShiftFrom::Camera; }

// What the coming frame's sample is chosen for.
struct SampleAsk {
    Way way = Way::None;
    bool game_shifts = false;
    uint32_t cycle = 0;                    // frames until the game's shift comes round again, 0 = not known
    uint32_t block[2] = {1, 1};            // pixels shaded together (core/fold_shading.hpp)
    bool small_window = false;             // DLSS makes the screen's picture at Present from a smaller one
    bool small_world = false;              // the game's 3D picture is drawn small (its shift has another scale there)
    bool finished = false;                 // DLAA is given what the game's own pass wrote: its shift is taken out already
    // Whether the game's pattern alone leaves gaps that ours could fill exactly, its next shift being known: with a level
    // on, DLSS wants samples all over a block (or finer than the game's few), and a game with only a few samples leaves
    // gaps at DLAA too. Not where the game's own pass takes its shift out before DLSS.
    bool CouldFill() const
    {
        if (way == Way::None || !game_shifts || small_world || finished) return false;
        return small_window ? way != Way::Under : block[0] > 1 || block[1] > 1 || (cycle >= 2 && cycle <= 4);
    }
};
// How much of our own sample is added to the game's while its next shift is not known (`axis`: 0 or 1). At DLAA the
// game's own pattern covers the pixel: ours stays out. With pixels shaded in blocks the game's pattern covers one pixel
// of the block, ours the rest; that crowds the middle of the block, but keeps the sum inside it, where DLSS takes it. A
// game pattern of only a few samples leaves gaps at DLAA; ours fills them once its next shift is known (OwnSampleOf), and
// not before: added blindly, the two together reach three quarters of a pixel, and DLSS wants them within half a one.
// Without a shift of the game's, all of ours.
inline double OurShare(const SampleAsk& a, int axis)
{
    if (a.way == Way::None || !a.game_shifts) return 1.0;
    const double block = double(a.block[axis]);
    return block > 1.0 ? (block - 1.0) / block : 0.0;
}
// How far beyond half a block our own sample may go to make up for the game's shift, in pixels. The scene's viewport is
// widened by as much more (fold::RasterBorder), and stays so while the sample could need it: the widening may not change
// from frame to frame.
constexpr double kFillReach = 0.5;
inline double FillBorder(const SampleAsk& a) { return a.CouldFill() ? kFillReach : 0.0; }

// Our own sample for one frame, in pixels, both axes at once.
struct OwnSample {
    double px[2] = {0, 0};
    double game[2] = {0, 0}; // the game's shift it was chosen for
    bool fills = false;      // the two together are the place `q` names
};
// `q`: where in the block DLSS's own pattern has this frame's sample, -0.5 to 0.5 of a block on each axis. `next`: the
// game's shift on that frame (ShiftForecast::Next), nullptr: not known.
// Known, ours is what is missing from the game's shift to that place: the sum is then DLSS's own even pattern, whatever
// the game's pattern looks like. (Astra, 2026-12-26: two patterns merely added crowd the middle of the block four times
// over and leave its rim empty. Largest gap between the samples of one round, Performance, a game with 8 samples: 0.49
// to 0.85 of a pixel before, 0.29 now.)
inline OwnSample OwnSampleOf(const SampleAsk& a, const double q[2], const double* next)
{
    OwnSample s;
    s.fills = next && a.CouldFill();
    for (int k = 0; k < 2; ++k) {
        const double place = q[k] * double(a.block[k]);
        if (!s.fills) { s.px[k] = place * OurShare(a, k); continue; }
        // Never further than the viewport was widened for (and than a packed sample holds: two pixels with a block's
        // centring, observe::kSceneViewportJitterUnits); DLSS is told what came of it.
        const double most = 0.5 * double(a.block[k]) + kFillReach - 1.0 / 8192.0;
        s.game[k] = next[k];
        s.px[k] = std::clamp(place - next[k], -most, most);
    }
    return s;
}

// The log's line about it, the same on both APIs: at each change, and what came of the forecasts so far.
class FillReport {
public:
    bool Say(char* out, size_t n, const SampleAsk& a, bool fills, const ShiftForecast& f, uint64_t frame)
    {
        const uint32_t key = 1u | uint32_t(fills) << 1 | uint32_t(a.CouldFill()) << 2 | a.block[0] << 4 | a.block[1] << 8 | uint32_t(a.way) << 12;
        if (key == said_ && f.misses() == misses_) return false;
        if (lines_ >= 40 && frame < next_) return false; // a game whose shift comes and goes: now and then only
        ++lines_;
        next_ = frame + 1800;
        said_ = key;
        misses_ = f.misses();
        std::snprintf(out, n, "ours=%s cycle=%u block=%ux%u small_window=%d way=%s landed=%llu misses=%llu last_miss_px=%.3f",
                      fills ? "made_up_to_the_even_pattern" : a.CouldFill() ? "a_share_while_the_games_next_shift_is_not_known" : "a_share", a.cycle,
                      a.block[0], a.block[1], int(a.small_window), a.way == Way::None ? "none" : WayName(a.way),
                      static_cast<unsigned long long>(f.landed()), static_cast<unsigned long long>(f.misses()), f.last_miss());
        return true;
    }
private:
    uint32_t said_ = 0, lines_ = 0;
    uint64_t misses_ = 0, next_ = 0;
};

// --------------------------------------------------------------------------------------------------------
// 4. DLAA and the game's TAA while they run (both APIs keep the same books and ask the same questions in the same order)
// --------------------------------------------------------------------------------------------------------
constexpr uint64_t kFiveFpsMinFrames = 120;     // real frames on each side before the five-FPS limit is judged

// Astra's five-FPS limit. With a baseline of B real frames a second the candidate must keep C >= B - 5, so the mean
// frame interval may grow by at most 1000/(B - 5) - 1000/B = 5000/[B(B - 5)] ms.
inline double MaxAddedIntervalMs(double base_fps) { return base_fps > 5.0 ? 5000.0 / (base_fps * (base_fps - 5.0)) : 0.0; }

// One window's pair: the game's own TAA alone against DLAA delivering with it. The decision itself needs
// matched scenes in alternating order (her section 4); one window's pair is evidence for it, not the decision.
struct FiveFps {
    bool measured = false;      // both sides have at least kFiveFpsMinFrames frames
    double game_fps = 0, route_fps = 0;
    double loss = 0;            // game_fps - route_fps
    double added_ms = 0;        // DLAA's mean interval minus the game's
    double max_ms = 0;          // MaxAddedIntervalMs(game_fps)
    bool within = false;        // loss <= 5
    uint64_t game_frames = 0, route_frames = 0;
};
inline FiveFps FiveFpsOf(double game_ms, uint64_t game_n, double route_ms, uint64_t route_n, uint64_t min_frames = kFiveFpsMinFrames)
{
    FiveFps f;
    f.game_frames = game_n;
    f.route_frames = route_n;
    if (game_n && game_ms > 0) f.game_fps = 1000.0 * double(game_n) / game_ms;
    if (route_n && route_ms > 0) f.route_fps = 1000.0 * double(route_n) / route_ms;
    f.measured = game_n >= min_frames && route_n >= min_frames && f.game_fps > 0 && f.route_fps > 0;
    if (!f.measured) return f;
    f.loss = f.game_fps - f.route_fps;
    f.added_ms = route_ms / double(route_n) - game_ms / double(game_n);
    f.max_ms = MaxAddedIntervalMs(f.game_fps);
    f.within = f.loss <= 5.0;
    return f;
}

// What the engagement asks besides the route. There is no switch (Cort, Dec 23: "if taa is present, this work
// engages"), and nothing else NeuralAlias does stands in the way (levels, Frame Generation, Neural Rendering, FSR).
struct EngageAsk {
    bool trace_running = true; // the frame trace still sees frames (DX12: it stops when DLAA is not on the scene picture at the screen's size)
    bool shift_live = true;    // the game still shifts its camera (ShiftTracker::Live; its TAA is on)
    bool dlaa_ready = true;    // DLAA has delivered a picture lately: until then it starts up the ordinary way (Under)
    bool dlaa_on = true;       // it is switched on (false: in the menu, or for the picture without it in the Loupe)
    bool shift_quiet = false;  // the game's shift was not seen for a few frames (GameShift::Quiet)
    bool shift_stands = false; // its camera was read on them and did not shift (GameShift::Stands)
};
struct RoutePlan {
    Way way = Way::None;
    const char* why = ""; // why none, or why no stronger way
    bool failed = false;  // the stronger way did not work here (false: the game, the player or DLAA itself changed something)
};
// How an engaged frame ended.
struct RouteFrame {
    Way way = Way::None;    // the way that frame ran
    bool held = false;      // the scene picture was ready for DLAA and kept back for the pass (StandIn, Cover)
    bool written = false;   // DLAA's picture went into the pass's output
    bool delivered = false; // and is the frame's result (Under: DLAA ran, told the game's shift)
    const char* miss_why = nullptr; // why DLAA did not reach the pass (the API's own reason; kept for the window line)
};

// The books of DLAA working with the game's TAA: what each engaged frame did, which way the coming frames take, the
// frame intervals for the five-FPS limit, and what the menu says. One per API, under that API's lock.
class RouteLedger {
public:
    // Refusals of a picture, not of the place: the pass was reached, and the next picture may well do.
    static constexpr const char* kShiftUnread = "the game's sample shift was not read on this frame";
    static constexpr const char* kCameraUnsure = "it is not known yet whether the camera holds the game's shift";
    // And refusals that hold for as long as the game draws this pass into these pictures: no second try.
    static constexpr const char* kPartOfResource = "the temporal pass writes a part of a larger resource";
    static constexpr const char* kComputeQueue = "the temporal pass runs on the game's compute queue: DLAA works before it there";
    static constexpr const char* kNoSuchFormat = "DLSS cannot write the colour format of the temporal pass's picture";
    static bool Lasting(const char* why) { return why == kPartOfResource || why == kComputeQueue || why == kNoSuchFormat; }
    static constexpr uint32_t kPassing = 4;           // so many of them count as one miss, and none ever says that the place does not work
    // Frames in a row on which DLAA's picture did not get into (or over) the pass's place. The first time says little: DLAA
    // may be busy with itself (a level change, another upscaler, a setting that builds it anew). It then works the
    // ordinary way until it has delivered there, and tries once more. Missed again without a success in between, it is the
    // place that does not work: the next weaker way for a while.
    static constexpr uint32_t kStepMisses = 8;
    static constexpr uint64_t kStepFrames = 1800;     // the stronger way is tried again after this (twice as long each time)
    // A game that keeps changing its temporal pass (a new shader, new pictures) gives every one of them a fresh try,
    // and every try that loses its pass costs frames without DLAA. After this many lost in a row, with never two seconds
    // of DLAA in between, DLAA works before the pass for kStepFrames, whichever pass the game draws (twice as long each
    // time, up to sixteen times).
    static constexpr uint32_t kUnsettledTries = 6;
    // DLAA and the game's own TAA draw the same scene with another sharpness. Changing over now and then is not seen;
    // changing back and forth looks like a camera hunting for its focus (Battlefront II, Dec 27: 200 times a minute). Two
    // ways lead there, and both end in staying with one picture for a while.
    // 1. What the game's shift is read from comes and goes. Lost for the third time, each time within kSoon frames of
    //    coming back: the game's TAA keeps the last word (Under) until the shift was there for kSteady frames in a row, twice
    //    as long each time.
    static constexpr uint64_t kSoon = 600, kSteady = 120;
    static constexpr uint32_t kLosses = 3, kMostSteady = 4; // how often it doubles: 1920 frames
    // 2. Single pictures of DLAA's are missing in the pass's place (an overloaded card), and the game's TAA fills in. Each
    //    change to it counts kThinMiss, each picture of DLAA's takes 1 away: more than one in kThinMiss, until kThin.
    static constexpr uint32_t kThinMiss = 16, kThin = 96;
    struct Counts {
        uint64_t engaged = 0;       // engaged frames
        uint64_t delivered = 0;     // of those, frames on which DLAA's picture was the frame's result
        uint64_t stood_in = 0, covered = 0, under = 0; // the delivered ones by way
        uint64_t refused = 0;       // hand-overs refused before DLAA ran (the game's pass ran as the game drew it)
        uint64_t eval_refused = 0;  // DLAA itself refused (the output untouched; the game's pass ran)
        uint64_t unarmed = 0;       // DLAA's picture went into the pass's output, but the pass was not left out and wrote over it
        uint64_t missed = 0;        // engaged frames on which no hand-over reached the pass at all (no refusal, no DLAA)
        uint64_t no_shift = 0;      // frames on which the game's constants did not tell its shift (filled in by the API); of those,
        uint64_t foretold = 0, by_camera = 0, guessed = 0; // told all the same (ShiftFrom)
        uint64_t unread[4] = {};                           // by Unread
        uint64_t old_camera = 0;    // the camera the motion is made with came from another picture's block (its shift is another one)
        char miss_why[160] = "";    // why, on the last of the missed ones
        uint64_t blend_refused = 0; // the operation after DLAA's picture was not the pass (filled in by the API's hook)
        const char* why = "";       // the last refusal at the hand-over
        uint64_t why_count = 0;     // how many in a row had that reason
        const char* blend_why = "";
    };

    // At the hand-over on an engaged frame. A frame's refusals count once, with its first reason: the nearest to the
    // cause (a later hand-over on that frame only meets what the first one left).
    void Refused(uint64_t frame, const char* why)
    {
        if (refused_frame_ == frame) return;
        refused_frame_ = frame;
        passing_ = why == kShiftUnread || why == kCameraUnsure;
        lasting_ = Lasting(why);
        if (counts_.why != why) { counts_.why = why; counts_.why_count = 0; }
        ++counts_.refused;
        ++counts_.why_count;
    }
    void EvalRefused(uint64_t frame)
    {
        if (refused_frame_ == frame) return;
        refused_frame_ = frame;
        passing_ = lasting_ = false;
        eval_frame_ = frame;
        ++counts_.eval_refused;
    }
    void NoShift(ShiftFrom told = ShiftFrom::Unknown, Unread why = Unread::NotSeen)
    {
        ++counts_.no_shift;
        ++counts_.unread[size_t(why)];
        if (told == ShiftFrom::Foretold) ++counts_.foretold;
        if (told == ShiftFrom::Camera) ++counts_.by_camera;
        if (told == ShiftFrom::Middle) ++counts_.guessed;
    }

    // `told` is what this picture was drawn with, `camera` what the camera read for its motion holds. True: that camera is
    // another picture's (a game may leave an old block bound). Motion made with it would be a picture out of step, and on
    // the next picture too, so the picture is handed over without a camera and its motion is measured.
    // VARIANT: camera/of-this-picture
    bool MotionCamera(const double told[2], const double camera[2])
    {
        const bool other = ShiftForecast::Apart(told, camera[0], camera[1]) > ShiftForecast::kMiss;
        counts_.old_camera += other;
        return other;
    }

    // The real interval (ms) that ended with this frame's present. Frames with DLAA delivering on one side, frames
    // with it not engaged (the game's own TAA) on the other; engaged frames that did not deliver count on neither.
    void Interval(double ms, bool delivered, bool engaged)
    {
        if (!(ms > 0) || ms >= 250) return; // a pause, a loading screen or a stall is not a frame interval
        if (delivered) { route_ms_ += ms; ++route_n_; }
        else if (!engaged) { game_ms_ += ms; ++game_n_; }
    }

    void EndFrame(uint64_t frame, const RouteFrame& f)
    {
        if (f.way == Way::None) return;
        ++counts_.engaged;
        if (f.delivered) {
            ++counts_.delivered;
            ++(f.way == Way::StandIn ? counts_.stood_in : f.way == Way::Cover ? counts_.covered : counts_.under);
            ok_frame_ = frame;
            if (f.way == Way::Under) { waiting_ = false; return; }
            misses_ = strikes_ = 0;
            thin_ -= thin_ != 0;
            delivered_since_engaged_ = true;
            recheck_asked_ = false;
            if (++in_a_row_ >= 120) rests_ = unsettled_ = calm_tries_ = 0;
            // It works again: earlier failures that are over do not add up over a long session.
            if (in_a_row_ == 120)
                steps_.erase(std::remove_if(steps_.begin(), steps_.end(), [&](const Step& s) { return s.sig == route_sig_ && s.until <= frame; }), steps_.end());
            return;
        }
        const bool refused = refused_frame_ == frame;
        if (f.written) ++counts_.unarmed;
        else if (!refused) {
            ++counts_.missed;
            std::snprintf(counts_.miss_why, sizeof counts_.miss_why, "%s", f.miss_why && f.miss_why[0] ? f.miss_why : "no reason given");
        }
        // Under is the ordinary hand-over: what keeps it from running is not this route's doing. A frame without the
        // scene (a menu, a loading screen) says nothing about the way either.
        if (f.way == Way::Under) return;
        const bool came_from_dlaa = in_a_row_ != 0;
        in_a_row_ = 0;
        if (!f.written && !refused && !f.held) return;
        if (refused && lasting_) { step_down(Way::Under, frame, true); return; }
        if (came_from_dlaa && (thin_ += kThinMiss) >= kThin) {
            // Or half its pictures are other ones now: the frame is looked at again, and another pass gets its own try.
            struck_ = !refused && !f.written;
            thin_ = 0;
            step_down(Way::Under, frame);
            return;
        }
        const bool passing = refused && passing_;
        if (passing && ++passed_ % kPassing) return;
        if (++misses_ < kStepMisses) return;
        if (passing) {
            (delivered_since_engaged_ ? resting_ : waiting_) = true;
            unread_ = resting_ ? Unread_::Began : Unread_::No;
            lost(frame);
            return;
        }
        // What DLAA itself refuses in the pass's place it refuses over it as well.
        if (eval_frame_ == frame) strike(Way::Under, frame);
        else if (!delivered_since_engaged_) {
            struck_ = !refused && !f.written;
            strike(f.way == Way::StandIn ? Way::Cover : Way::Under, frame);
        }
        else if (!resting_) {
            // It worked and does not any more: the pass is gone or changed. DLAA goes on the ordinary way until the
            // next window has looked at the frame again.
            resting_ = true;
            if (++rests_ >= 4) { rests_ = 0; step_down(Way::Under, frame); }
            else lost(frame);
        }
    }

    // The way for the coming frames. Our own sample follows from the next frame on.
    RoutePlan Decide(const EngageAsk& a, const RouteOne& r, uint64_t frame)
    {
        if (!a.dlaa_on) return {Way::None, "DLAA is switched off"};
        const bool steady = steady_now(r.allowed, frame);
        // The game draws its pass, only its shift can't be read: its TAA is on. It keeps the last word, without a shift of
        // ours on top, and DLAA is back in its place as soon as the shift is read again.
        if (unread_ == Unread_::Began && a.shift_quiet) unread_ = Unread_::Quiet;
        if (unread_ == Unread_::Quiet && !a.shift_quiet) { unread_ = Unread_::No; resting_ = false; }
        const bool pass_gone = resting_ && unread_ == Unread_::No;
        if (!r.allowed) return {Way::None, r.why && r.why[0] ? r.why : "no temporal pass of the game has been proven yet"};
        // Not read for long is no standstill either: only a shift that was read and stands, or the pass gone from a look at the frame.
        const bool only_unread = unread_ == Unread_::Quiet && !a.shift_stands && r.shader;
        if (r.game_shifts && !a.shift_live && !only_unread) return {Way::None, "the game has stopped shifting its camera (its TAA is off)"};
        // The pass and the shift went together: no need to wait for longer proof before our own sample comes back.
        // Where no pass was ever seen, a camera that is merely not read (a cutscene's own) proves nothing.
        if (r.game_shifts && a.shift_quiet && (pass_gone || last_why_ == kGone || (a.shift_stands && !r.shader))) return {Way::None, kGone};
        if (r.most == Way::Under || r.most == Way::None) return {r.most, r.why};
        // Before the pass, not left alone: DLAA runs in any case, and there it is told the shift while it is known.
        if (!steady) return {Way::Under, kComesAndGoes};
        if (!a.trace_running) return {Way::Under, "the frame trace is not running (DLAA is not on the scene picture at the screen's size)"};
        if (!a.dlaa_ready) return {Way::Under, "DLAA is still starting"};
        const uint64_t sig = Signature(r);
        if (late_blocked_ && sig == late_blocked_)
            return {Way::Under, "the game filled in the temporal pass's bindings after recording it: tried again when the game draws another pass", true};
        if (frame < calm_until_)
            return {Way::Under, "DLAA lost the game's temporal pass again and again (the game keeps changing it): it works before the pass for a while", true};
        if (waiting_) return {Way::Under, "DLAA did not reach the game's temporal pass: it works before the pass until it runs again"};
        if (resting_ && unread_ != Unread_::No) return {Way::Under, "the game draws its TAA, but its camera shift can't be read now: its own TAA has the last word until it can"};
        if (resting_) return {Way::Under, "the game's temporal pass was not met any more: the frame is being looked at again"};
        for (const auto& s : steps_)
            if (s.sig == sig && frame < s.until && uint8_t(s.cap) < uint8_t(r.most))
                return {s.cap, s.cap == Way::Cover ? "leaving the pass out did not work: DLAA's picture goes over it instead"
                                                   : "DLAA never reached the game's temporal pass: it works before that pass instead", true};
        return {r.most, r.why};
    }
    // After Decide: whether to log the decision (a change, or a new reason), and the miss count starts afresh when a way
    // begins. A window that proved another pass while DLAA works with one (the player changed the game's TAA setting, or
    // the game made new pictures) moves the route to it: its books start as a new engagement, and the move is logged.
    bool Settle(const RoutePlan& p, Way was, const RouteOne& r)
    {
        const bool on = p.way != Way::None;
        const uint64_t sig = Signature(r);
        const bool moved = on && was != Way::None && sig != route_sig_;
        const bool say = p.way != was || moved || (p.why != last_why_ && (r.allowed || r.shader));
        if (on && (p.way != was || moved)) {
            misses_ = in_a_row_ = thin_ = 0;
            if (moved || was == Way::None) { resting_ = waiting_ = false; unread_ = Unread_::No; rests_ = strikes_ = 0; }
            if (moved || !resting_) delivered_since_engaged_ = false;
            recheck_asked_ = recheck_asked_ && !moved;
            route_sig_ = sig;
        }
        last_why_ = p.why;
        return say;
    }
    // Which pass a route is: its shader and its pictures, in any order (a window that starts on the other picture of
    // a pair taking turns lists them the other way round: the same pass).
    static uint64_t Signature(const RouteOne& r)
    {
        const auto mix = [](uint64_t x) {
            x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
            return x;
        };
        uint64_t pictures = 0;
        if (!r.any_output)
            for (uint32_t i = 0; i < r.output_count && i < RouteOne::kMaxOutputs; ++i) pictures += mix(r.outputs[i]);
        return (mix(r.shader) ^ (pictures * 1099511628211ull)) | 1u;
    }
    bool Blocked(const RouteOne& r, uint64_t frame) const
    {
        const uint64_t sig = Signature(r);
        if (late_blocked_ && late_blocked_ == sig) return true;
        for (const auto& s : steps_) if (s.sig == sig && frame < s.until) return true;
        return false;
    }
    // At submission (DX12): the pass DLAA took the place of writes another picture than the one its bindings named
    // when it was recorded. That frame is lost; DLAA works before that pass until the game draws another.
    void LateBound(const RouteOne& r) { late_blocked_ = Signature(r); }
    // After EndFrame: true once when a route that delivered has missed the pass kStepMisses frames in a row (no longer
    // drawn, or drawn into other pictures), or when a way that just began never met it: what the last window saw may be
    // long over. The API then asks its schedule for a window at once. Asked again only after
    // DLAA delivers again, so a route that keeps missing for another reason does not keep the trace running.
    bool AskRecheck()
    {
        const bool struck = std::exchange(struck_, false);
        if (recheck_asked_ || (!struck && (!delivered_since_engaged_ || misses_ < kStepMisses))) return false;
        recheck_asked_ = true;
        return true;
    }
    // The latest reason a frame of this window went without DLAA (for the recheck's log line).
    const char* LastMiss() const
    {
        if (counts_.miss_why[0]) return counts_.miss_why;
        return counts_.why && counts_.why[0] ? counts_.why : "no reason given";
    }
    // A fresh window: a route that kept missing may try again.
    void NewWindow()
    {
        misses_ = 0;
        if (resting_ && unread_ != Unread_::Quiet) { resting_ = false; unread_ = Unread_::No; delivered_since_engaged_ = false; }
    }

    FiveFps Limit(uint64_t min_frames = kFiveFpsMinFrames) const { return FiveFpsOf(game_ms_, game_n_, route_ms_, route_n_, min_frames); }
    Counts& counts() { return counts_; }
    const Counts& counts() const { return counts_; }
    bool AnyInWindow() const { return counts_.engaged || route_n_; }
    // The window line was written: its counts and intervals start again.
    void ClearWindow()
    {
        counts_ = {};
        game_ms_ = route_ms_ = 0;
        game_n_ = route_n_ = 0;
    }
    uint32_t misses() const { return misses_; }
    uint64_t ok_frame() const { return ok_frame_; }
    void Reset() { *this = RouteLedger{}; }

private:
    static constexpr const char* kComesAndGoes = "the game's camera shift was found and lost again and again: DLAA works before the game's TAA until it has been there for a while";
    // Whether what allows DLAA here has been there for long enough (see kLosses).
    bool steady_now(bool allowed, uint64_t frame)
    {
        if (!allowed) {
            if (used_since_) losses_ = frame - used_since_ < kSoon ? losses_ + 1 : 1;
            used_since_ = allowed_since_ = 0;
            return false;
        }
        if (!allowed_since_) allowed_since_ = (std::max)(frame, uint64_t(1));
        if (used_since_) return true;
        const uint64_t need = losses_ < kLosses ? 0 : kSteady << (std::min)(losses_ - kLosses, kMostSteady);
        if (frame - allowed_since_ < need && frame >= allowed_since_) return false;
        used_since_ = (std::max)(frame, uint64_t(1));
        return true;
    }
    static constexpr const char* kGone = "the game's temporal pass and its camera shift are gone (its TAA is off)";
    struct Step { uint64_t sig = 0; Way cap = Way::Under; uint64_t until = 0; uint32_t tries = 0; };
    // See kStepMisses.
    void strike(Way weaker, uint64_t frame)
    {
        misses_ = 0;
        if (++strikes_ >= 2) { strikes_ = 0; step_down(weaker, frame); return; }
        waiting_ = true;
        lost(frame);
    }
    void step_down(Way to, uint64_t frame, bool for_good = false)
    {
        misses_ = 0;
        Step* s = nullptr;
        for (auto& x : steps_) if (x.sig == route_sig_) s = &x;
        if (!s) {
            if (steps_.size() >= 16) steps_.erase(steps_.begin());
            steps_.push_back({});
            s = &steps_.back();
            s->sig = route_sig_;
        }
        const bool further = s->until > frame; // from Cover on to Under within the same try
        if (!further) { ++s->tries; lost(frame); }
        s->cap = to;
        s->until = for_good || s->tries >= 5 ? ~0ull : frame + (kStepFrames << (s->tries - 1));
    }

    // A way lost its pass (stepped down, waiting for DLAA, or resting until the next window): see kUnsettledTries.
    void lost(uint64_t frame)
    {
        if (++unsettled_ < kUnsettledTries) return;
        unsettled_ = 0;
        calm_until_ = frame + (kStepFrames << (std::min)(calm_tries_, 4u));
        ++calm_tries_;
    }

    Counts counts_;
    uint32_t misses_ = 0, strikes_ = 0, in_a_row_ = 0, rests_ = 0;
    uint32_t unsettled_ = 0, calm_tries_ = 0;
    uint64_t calm_until_ = 0;
    uint64_t ok_frame_ = 0;
    uint32_t passed_ = 0;
    uint32_t thin_ = 0;                  // see kThin
    uint32_t losses_ = 0;                // in short succession; see kLosses
    uint64_t allowed_since_ = 0, used_since_ = 0; // 0: not now
    bool passing_ = false;               // the last refusal was of that picture alone
    bool lasting_ = false;               // or holds as long as the pass and its pictures are these
    uint64_t refused_frame_ = ~0ull;     // the last frame a refusal was counted on
    uint64_t eval_frame_ = ~0ull;        // of those, the last on which it was DLAA itself that refused
    bool delivered_since_engaged_ = false;
    bool struck_ = false;                // a way that never met its pass was struck on this frame: AskRecheck
    bool recheck_asked_ = false;         // AskRecheck answered true since DLAA last delivered
    bool resting_ = false;               // it worked, then the pass was gone: Under until the next window
    enum class Unread_ : uint8_t { No, Began, Quiet };
    Unread_ unread_ = Unread_::No;       // it rests because the shift was unread, not the pass gone; Quiet: no shift for longer
    bool waiting_ = false;               // it did not work once: Under until DLAA has delivered there (strike)
    uint64_t route_sig_ = 0;             // the engaged route
    uint64_t late_blocked_ = 0;          // a route whose bindings changed after recording (0 = none)
    std::vector<Step> steps_;            // routes on a weaker way for now
    const char* last_why_ = "";
    double game_ms_ = 0, route_ms_ = 0;
    uint64_t game_n_ = 0, route_n_ = 0;
};

// The two pop-ups (Cort, Dec 23): "TAA detected, adjusting." when DLAA first works with a game's TAA that was not
// announced before in this run (the first one, or another after the player changed the game's TAA setting), and "TAA
// adjustment successful" once it has done so on kNoticeDelivered frames in a row and its way is settled, so it is only
// ever shown when true. If the route lets go first, the first message goes, and the second waits until DLAA is back at
// that pass and works. A route that comes back to a pass whose success was told (after a pause screen, or new pictures
// at a resize) says nothing.
constexpr uint32_t kNoticeDelivered = 30;
inline constexpr const char* kNoticeAdjusting = "TAA detected, adjusting.";
inline constexpr const char* kNoticeSuccessful = "TAA adjustment successful";
class RouteNotice {
public:
    enum class Event { None, Adjusting, Successful, Ended };
    static constexpr uint32_t kUnsettled = 600; // working this long while its pictures still cannot be told: as settled as it gets
    // Once a frame, after the way for the coming frames is settled: whether DLAA works with the game's TAA, whether it
    // delivered on the frame that just ended, the pass's shader (0: none seen), and whether the way may still change
    // (its pictures are being compared, DLAA is starting).
    Event Frame(bool engaged, bool delivered, uint64_t shader, bool settled = true)
    {
        const uint64_t pass = shader ? shader : 1;
        if (engaged && pass != announced_) {
            // The pass found after the game's shift alone was known, or lost again, is the same TAA.
            const bool same_taa = announced_ && (announced_ == 1 || pass == 1);
            if (pass != 1 || !announced_) announced_ = pass;
            if (!same_taa) {
                adjusting_ = true;
                unfinished_ = false;
                working_ = 0;
                streak_ = delivered ? 1 : 0;
                return Event::Adjusting;
            }
        }
        if (engaged && unfinished_) { // back at a pass whose first message went before DLAA had settled there
            unfinished_ = false;
            adjusting_ = true;
            streak_ = working_ = 0;
        }
        if (!adjusting_) return Event::None;
        if (!engaged) { adjusting_ = false; unfinished_ = true; return Event::Ended; }
        streak_ = delivered ? streak_ + 1 : 0;
        if (delivered) ++working_;
        if (streak_ < kNoticeDelivered || (!settled && working_ < kUnsettled)) return Event::None;
        adjusting_ = false;
        return Event::Successful;
    }
    bool adjusting() const { return adjusting_; }
    void Reset() { *this = RouteNotice{}; }
private:
    uint64_t announced_ = 0;
    bool adjusting_ = false, unfinished_ = false;
    uint32_t streak_ = 0, working_ = 0;
};

// The window line both APIs write (after "api=... frame=..."): what ran, why not, and the five-FPS pair.
inline int RouteWindowText(char* out, size_t n, const RouteLedger::Counts& c, const FiveFps& f, int camera_holds)
{
    return std::snprintf(out, n,
        "window engaged=%llu delivered=%llu{stand_in=%llu cover=%llu under=%llu} refused=%llu evaluator_refused=%llu blend_not_left_out=%llu no_handover=%llu "
        "shift_not_read=%llu{no_block=%llu bytes_not_kept=%llu another_camera=%llu odd=%llu told{foretold=%llu camera=%llu guessed=%llu}} last_no_handover=\"%s\" last_refusal=\"%s\" x%llu "
        "blend_refused=%llu last_blend_refusal=\"%s\" fps{with_dlaa=%.2f over %llu frames, game_taa=%.2f over %llu frames} "
        "five_fps{measured=%d loss=%.2f added_ms=%.3f max_ms=%.3f within=%d} camera_holds_shift=%d camera_of_another_picture=%llu",
        static_cast<unsigned long long>(c.engaged), static_cast<unsigned long long>(c.delivered),
        static_cast<unsigned long long>(c.stood_in), static_cast<unsigned long long>(c.covered), static_cast<unsigned long long>(c.under),
        static_cast<unsigned long long>(c.refused), static_cast<unsigned long long>(c.eval_refused),
        static_cast<unsigned long long>(c.unarmed), static_cast<unsigned long long>(c.missed), static_cast<unsigned long long>(c.no_shift),
        static_cast<unsigned long long>(c.unread[0]), static_cast<unsigned long long>(c.unread[1]),
        static_cast<unsigned long long>(c.unread[2]), static_cast<unsigned long long>(c.unread[3]),
        static_cast<unsigned long long>(c.foretold), static_cast<unsigned long long>(c.by_camera), static_cast<unsigned long long>(c.guessed),
        c.miss_why, c.why ? c.why : "", static_cast<unsigned long long>(c.why_count),
        static_cast<unsigned long long>(c.blend_refused), c.blend_why ? c.blend_why : "",
        f.route_fps, static_cast<unsigned long long>(f.route_frames), f.game_fps, static_cast<unsigned long long>(f.game_frames),
        int(f.measured), f.loss, f.added_ms, f.max_ms, int(f.within), camera_holds, static_cast<unsigned long long>(c.old_camera));
}

// One log line: the verdict with what it rests on.
inline const char* HistoryName(uint8_t role)
{
    return role == 1 ? "turns" : role == 2 ? "copy" : role == 3 ? "drawn_on" : role == 4 ? "moved_first" : "unknown";
}
inline int Describe(char* out, size_t n, const char* api, uint64_t frame, const Verdict& v, const TemporalPasses& passes,
                    const ShiftTracker::Report& s, const PictureBook& book)
{
    const auto* c = PickPass(passes, book, s.state == ShiftTracker::State::Proven);
    if (!c) c = passes.Best(false);
    const char* role = c ? HistoryName(c->history_role) : "-";
    const char* sstate = s.state == ShiftTracker::State::Proven ? "proven" : s.state == ShiftTracker::State::Learning ? "learning"
                       : s.state == ShiftTracker::State::Undecided ? "undecided" : "no_pair";
    const PictureAnswer a = c ? book.For(PictureKey(*c)) : PictureAnswer{};
    const char* pictures = a.kind == PictureAnswer::Kind::Same ? "same" : a.kind == PictureAnswer::Kind::Different ? "different" : "unknown";
    // The passes that keep a history and are not worked with, the latest in the frame first: which kind, and why not.
    char refused[420] = "";
    size_t used = 0;
    std::vector<const TemporalPasses::Candidate*> others;
    for (const auto& o : passes.Candidates()) if (&o != c && o.transitions >= 3) others.push_back(&o);
    std::sort(others.begin(), others.end(), [](const auto* a1, const auto* b1) { return std::tie(a1->last_frame, a1->order) > std::tie(b1->last_frame, b1->order); });
    for (size_t i = 0; i < others.size() && i < 3; ++i) {
        const auto& o = *others[i];
        const char* why = Refused(o, book, s.state == ShiftTracker::State::Proven);
        const int k = std::snprintf(refused + used, sizeof refused - used, "%s%llu %s %ux%u>%ux%u: %s", i ? "; " : "", static_cast<unsigned long long>(o.shader),
                                    HistoryName(o.history_role), o.input.w, o.input.h, o.output.w, o.output.h, why ? why : "another pass comes first");
        if (k < 0 || used + size_t(k) >= sizeof refused) break;
        used += size_t(k);
    }
    return std::snprintf(out, n,
        "api=%s frame=%llu kind=%s route=%s shift{state=%s from=%s live=%d samples=%u cycle=%u x=%.3f..%.3f y=%.3f..%.3f pairs=%u ours_in_matrix=%u} "
        "pass{shader=%llu %s transitions=%u in=%llu %ux%u/%u out=%llu %ux%u/%u history=%llu role=%s list=%s screen=%d depth=%d motion=%d "
        "input=%s pictures=%s slots=%x parts=%u%s outputs=%u other_writes=%u history_readers=%u after_handover=%d first_reader=%d} "
        "candidates=%zu traced{frames=%u ops=%u dropped=%u unseen=%u} why=\"%s\" others=\"%s\"",
        api, static_cast<unsigned long long>(frame), v.kind, v.route, sstate, s.numbers ? "numbers" : s.solo ? "one_matrix" : s.still ? "still" : "pair", int(s.live), s.samples, s.cycle,
        s.min_x, s.max_x, s.min_y, s.max_y, s.pairs_seen, s.contaminated,
        c ? static_cast<unsigned long long>(c->shader) : 0ull, c && c->compute ? "cs" : "draw", c ? c->transitions : 0u,
        c ? static_cast<unsigned long long>(c->input.id) : 0ull, c ? c->input.w : 0u, c ? c->input.h : 0u, c ? c->input.format : 0u,
        c ? static_cast<unsigned long long>(c->output.id) : 0ull, c ? c->output.w : 0u, c ? c->output.h : 0u, c ? c->output.format : 0u,
        c ? static_cast<unsigned long long>(c->history.id) : 0ull, role, !c || !c->in_list ? "no" : c->list_alone ? "alone" : "shared", c ? (c->screen_known ? int(c->reaches_screen) : -1) : -1,
        c ? int(c->reads_depth) : 0, c ? int(c->reads_motion) : 0,
        !c ? "-" : c->input_is_scene ? "scene" : c->input_from_scene ? "made_from_scene" : "other", pictures, c ? c->picture_slots : 0u,
        c ? c->parts : 0u, c && c->parts_vary ? "(varies)" : "",
        c ? c->colour_outputs : 0u, c ? c->other_writes : 0u, c ? c->history_readers : 0u,
        c ? int(c->after_handover) : 0, c ? int(c->first_scene_reader) : 0, passes.Candidates().size(), passes.frames(), passes.last_ops(), passes.last_dropped(),
        passes.last_unseen(), v.why, refused);
}

} // namespace na::taa
