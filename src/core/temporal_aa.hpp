// A game's own temporal anti-aliasing: what the frames show of it, and route 1's rules and books (DLAA in the place of
// its temporal blend, the game keeping its own history and sample shift).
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
// While route 1 runs, both APIs keep the same books with RouteLedger: what each engaged frame did, whether it runs on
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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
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
inline double Dot4(const Mat& a, int ra, const Mat& b, int rb) { return Dot3(a, ra, b, rb) + a[ra * 4 + 3] * b[rb * 4 + 3]; }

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

// a = b + k0 * row_w (row x) and b + k1 * row_w (row y), rows z and w equal. False when the two are not one
// camera with a shift between them, or when they are identical.
inline bool PairShift(const Mat& a, const Mat& b, double k[2])
{
    for (int i = 8; i < 16; ++i)
        if (a[i] != b[i] && std::fabs(a[i] - b[i]) > 1e-6 * (std::fabs(a[i]) + std::fabs(b[i])) + 1e-12) return false;
    const double rr = Dot4(b, 3, b, 3);
    if (!(rr > 1e-12) || Dot3(b, 3, b, 3) < 1e-12) return false;
    bool any = false;
    for (int axis = 0; axis < 2; ++axis) {
        double d[4], dr = 0, scale = 0;
        for (int c = 0; c < 4; ++c) {
            d[c] = a[axis * 4 + c] - b[axis * 4 + c];
            dr += d[c] * b[12 + c];
            scale += std::fabs(a[axis * 4 + c]) + std::fabs(b[axis * 4 + c]);
        }
        k[axis] = dr / rr;
        double e2 = 0;
        for (int c = 0; c < 4; ++c) {
            const double e = d[c] - k[axis] * b[12 + c];
            e2 += e * e;
        }
        if (!std::isfinite(k[axis]) || std::sqrt(e2) > 1e-5 * scale + 1e-9) return false;
        if (std::fabs(k[axis]) > 1e-9) any = true;
    }
    return any;
}

struct MatrixSpot {
    uint64_t place = 0;   // where the bytes came from, stable across frames (binding place, not the buffer object)
    uint32_t offset = 0;  // byte offset in those bytes
    bool transposed = false;
    Mat m{};
};

// Possible perspective matrices at 16-byte steps, read as stored and transposed (the storage order alone does
// not say which convention the game multiplies with). Most spots are noise; the pair test removes them.
inline void FindSpots(const uint8_t* bytes, size_t size, uint64_t place, std::vector<MatrixSpot>& out, size_t cap = 1024)
{
    if (!bytes) return;
    for (size_t off = 0; off + 64 <= size && out.size() < cap; off += 16) {
        float f[16];
        std::memcpy(f, bytes + off, 64);
        bool ok = true;
        float mag = 0;
        for (float v : f) {
            if (!std::isfinite(v) || std::fabs(v) > 1e7f) { ok = false; break; }
            mag = (std::max)(mag, std::fabs(v));
        }
        if (!ok || mag < 1e-6f) continue;
        for (int t = 0; t < 2 && out.size() < cap; ++t) {
            MatrixSpot s;
            s.place = place;
            s.offset = uint32_t(off);
            s.transposed = t == 1;
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) s.m[r * 4 + c] = t ? f[c * 4 + r] : f[r * 4 + c];
            if (Dot3(s.m, 3, s.m, 3) < 1e-8 || Dot3(s.m, 0, s.m, 0) < 1e-8 || Dot3(s.m, 1, s.m, 1) < 1e-8) continue;
            out.push_back(s);
        }
    }
}

struct ShiftSample { uint64_t frame = 0; double x = 0, y = 0; };

// Learns one jittered/unjittered pair and reads the game's shift from it every frame its bytes are seen.
class ShiftTracker {
public:
    enum class State : uint8_t { NoPair, Learning, Undecided, Proven };
    struct Report {
        State state = State::NoPair;
        uint32_t pairs_seen = 0;    // distinct place pairs ever matched
        uint32_t samples = 0;       // shifts read from the chosen pair (ours not in the matrices)
        uint32_t contaminated = 0;  // frames whose matrices also held our own shift (taken out again)
        uint32_t cycle = 0;         // frames until the shift repeats, 0 = not seen
        double min_x = 0, max_x = 0, min_y = 0, max_y = 0;
        double last_x = 0, last_y = 0;
        uint64_t last_frame = 0;
        uint64_t jittered_place = 0, neutral_place = 0;
        uint32_t jittered_offset = 0, neutral_offset = 0;
        bool transposed = false;
        const char* why = "no unjittered copy of the camera has been seen next to a jittered one";
    };

    // Places worth reading this frame: all of them on a learning frame (every 8th), otherwise only the places of
    // pairs already met, every frame (a cycle of 8 samples read every 8th frame would look constant).
    bool WantPlace(uint64_t place, uint64_t frame) const
    {
        if (learning_frame(frame)) return true;
        for (const auto& t : tracks_) if (t.place_a == place || t.place_b == place) return true;
        return false;
    }
    bool WantAny(uint64_t frame) const { return learning_frame(frame) || !tracks_.empty(); }
    bool LearningFrame(uint64_t frame) const { return learning_frame(frame); }

    // One frame's spots. `w`, `h`: the size of the picture the scene is drawn at. `ours_in_matrix`: our own
    // shift (`ours_x`, `ours_y`, pixels) was written into the game's jittered camera upload this frame, so its
    // bytes hold both shifts; ours is taken out again.
    void Frame(uint64_t frame, const std::vector<MatrixSpot>& spots, uint32_t w, uint32_t h, bool ours_in_matrix,
               double ours_x = 0, double ours_y = 0)
    {
        if (!w || !h || spots.size() < 2) return;
        // Bucket by rows z and w (one camera shares them exactly).
        std::unordered_map<uint64_t, std::vector<uint32_t>> buckets;
        for (uint32_t i = 0; i < spots.size(); ++i) buckets[zw_key(spots[i])].push_back(i);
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
                    double qa[2], qb[2];
                    if (!OffAxis(a.m, qa) || !OffAxis(b.m, qb)) continue;
                    add(frame, a, b, qa, qb, px, py, w, h, ours_in_matrix ? ours_x : 0.0, ours_in_matrix ? ours_y : 0.0, ours_in_matrix);
                }
        }
    }

    Report GetReport() const
    {
        Report r = report_;
        r.pairs_seen = uint32_t(tracks_.size());
        const Track* t = best();
        if (!t) {
            // No pair decided yet: say how far the most advanced one got.
            for (const auto& x : tracks_)
                if (!t || x.raw.size() > t->raw.size()) t = &x;
            if (!t) { r.state = State::NoPair; return r; }
            r.state = t->state;
            r.why = t->why;
            r.contaminated = t->contaminated;
            return r;
        }
        r.jittered_place = t->jittered_is_a ? t->place_a : t->place_b;
        r.neutral_place = t->jittered_is_a ? t->place_b : t->place_a;
        r.jittered_offset = t->jittered_is_a ? t->offset_a : t->offset_b;
        r.neutral_offset = t->jittered_is_a ? t->offset_b : t->offset_a;
        r.transposed = t->transposed;
        r.contaminated = t->contaminated;
        r.samples = uint32_t(t->shifts.size());
        if (!t->shifts.empty()) {
            r.last_x = t->shifts.back().x;
            r.last_y = t->shifts.back().y;
            r.last_frame = t->shifts.back().frame;
            r.min_x = r.max_x = t->shifts[0].x;
            r.min_y = r.max_y = t->shifts[0].y;
            for (const auto& s : t->shifts) {
                r.min_x = (std::min)(r.min_x, s.x); r.max_x = (std::max)(r.max_x, s.x);
                r.min_y = (std::min)(r.min_y, s.y); r.max_y = (std::max)(r.max_y, s.y);
            }
        }
        r.cycle = cycle_of(*t);
        r.state = t->state;
        r.why = t->why;
        return r;
    }

    // The game's shift for `frame`, only once proven and only when read for that very frame.
    bool Current(uint64_t frame, double* x, double* y) const
    {
        const Track* t = best();
        if (!t || t->state != State::Proven || t->shifts.empty() || t->shifts.back().frame != frame) return false;
        *x = t->shifts.back().x;
        *y = t->shifts.back().y;
        return true;
    }

    void Reset() { tracks_.clear(); report_ = {}; }

private:
    struct Track {
        uint64_t place_a = 0, place_b = 0;
        uint32_t offset_a = 0, offset_b = 0;
        bool transposed = false;
        uint64_t first_frame = 0, last_frame = 0;
        // Off-axis share of each matrix and the raw a-minus-b shift, before the jittered one is known.
        struct Raw { uint64_t frame; double qa[2], qb[2], px, py, ox, oy; };
        std::vector<Raw> raw;          // up to 64
        bool decided = false, jittered_is_a = true;
        std::vector<ShiftSample> shifts; // the game's shift, newest last (up to 256)
        double neutral_q[2] = {0, 0};
        uint32_t contaminated = 0;
        State state = State::Learning;
        const char* why = "learning the pair";
    };

    static bool learning_frame(uint64_t frame) { return (frame & 7u) == 0; }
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
    const Track* best() const
    {
        const Track* pick = nullptr;
        for (const auto& t : tracks_) {
            if (!t.decided) continue;
            if (!pick || int(t.state) > int(pick->state) || (t.state == pick->state && t.shifts.size() > pick->shifts.size())) pick = &t;
        }
        return pick;
    }
    static uint32_t cycle_of(const Track& t)
    {
        // Frames until the shift repeats, from the newest run of consecutive frames.
        const auto& s = t.shifts;
        if (s.size() < 8) return 0;
        size_t start = s.size() - 1;
        while (start > 0 && s[start - 1].frame + 1 == s[start].frame && s.size() - start < 96) --start;
        const size_t n = s.size() - start;
        for (uint32_t p = 2; p <= 32 && 2 * p <= n; ++p) {
            bool same = true;
            for (size_t i = start + p; i < s.size() && same; ++i)
                same = std::fabs(s[i].x - s[i - p].x) < 1e-3 && std::fabs(s[i].y - s[i - p].y) < 1e-3;
            if (same) return p;
        }
        return 0;
    }
    static uint32_t distinct(const std::vector<ShiftSample>& v, size_t from, size_t to, bool x_axis)
    {
        std::vector<double> seen;
        for (size_t i = from; i < to && seen.size() < 8; ++i) {
            const double val = x_axis ? v[i].x : v[i].y;
            if (std::none_of(seen.begin(), seen.end(), [&](double s) { return std::fabs(s - val) < 0.01; })) seen.push_back(val);
        }
        return uint32_t(seen.size());
    }
    void add(uint64_t frame, const MatrixSpot& a, const MatrixSpot& b, const double qa[2], const double qb[2],
             double px, double py, uint32_t w, uint32_t h, double ox, double oy, bool ours_in_matrix)
    {
        Track* t = nullptr;
        for (auto& x : tracks_)
            if (x.place_a == a.place && x.offset_a == a.offset && x.place_b == b.place && x.offset_b == b.offset && x.transposed == a.transposed) {
                t = &x;
                break;
            }
        if (!t) {
            if (tracks_.size() >= 8) return;
            tracks_.push_back({});
            t = &tracks_.back();
            t->place_a = a.place; t->offset_a = a.offset; t->place_b = b.place; t->offset_b = b.offset;
            t->transposed = a.transposed;
            t->first_frame = frame;
        }
        if (t->last_frame == frame) return; // the same pair seen twice in one frame (bound in two places)
        t->last_frame = frame;
        if (ours_in_matrix) ++t->contaminated;
        if (!t->decided) {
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
            t->neutral_q[0] = t->jittered_is_a ? t->raw[0].qb[0] : t->raw[0].qa[0];
            t->neutral_q[1] = t->jittered_is_a ? t->raw[0].qb[1] : t->raw[0].qa[1];
            for (const auto& r : t->raw)
                t->shifts.push_back({r.frame, (t->jittered_is_a ? r.px : -r.px) - r.ox, (t->jittered_is_a ? r.py : -r.py) - r.oy});
            t->raw.clear();
            t->raw.shrink_to_fit();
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
        t->shifts.push_back({frame, (t->jittered_is_a ? px : -px) - ox, (t->jittered_is_a ? py : -py) - oy});
        if (t->shifts.size() > 256) t->shifts.erase(t->shifts.begin(), t->shifts.begin() + 64);
        judge(*t);
    }
    // Astra's starting counts: at least 12 informative frames in each of two disjoint windows, different
    // samples on each axis, every shift inside a pixel.
    static void judge(Track& t)
    {
        const auto& s = t.shifts;
        for (const auto& x : s)
            if (std::fabs(x.x) > 1.0 || std::fabs(x.y) > 1.0) {
                t.state = State::Undecided;
                t.why = "a shift larger than one pixel was read: not a sample pattern";
                return;
            }
        if (s.size() < 24) { t.state = State::Learning; t.why = "fewer than 24 frames read from the pair"; return; }
        // Window one: the first 12 samples; window two: samples at least 16 frames after window one ends.
        const size_t w1_end = 12;
        const uint64_t gap_frame = s[w1_end - 1].frame + 16;
        size_t w2 = w1_end;
        while (w2 < s.size() && s[w2].frame < gap_frame) ++w2;
        if (s.size() - w2 < 12) { t.state = State::Learning; t.why = "waiting for a second, separate window of frames"; return; }
        if (distinct(s, 0, w1_end, true) < 3 || distinct(s, 0, w1_end, false) < 3 ||
            distinct(s, w2, s.size(), true) < 3 || distinct(s, w2, s.size(), false) < 3) {
            t.state = State::Undecided;
            t.why = "the shift does not take at least three different values on each axis";
            return;
        }
        t.state = State::Proven;
        t.why = "the game's own sample shift, measured against its unjittered camera";
    }

    std::vector<Track> tracks_;
    Report report_;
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
};

// One traced frame, in submission order.
class FrameRecord {
public:
    explicit FrameRecord(size_t ops_cap = 8192) : cap_(ops_cap) { ops_.reserve(256); io_.reserve(1024); }
    void Clear()
    {
        ops_.clear(); io_.clear();
        dropped = unseen = 0;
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
        uint32_t colour_outputs = 0; // colour pictures it writes
        uint32_t other_writes = 0;   // everything else it writes (buffers, pictures that are not colour)
        uint32_t display_outputs = 0; // of those, the ones that are not next frame's history (known after two frames)
        bool reaches_screen = false, screen_known = false;
        bool reads_depth = false, reads_motion = false, after_handover = false, compute = false;
        // In this run of traced frames, the pictures it writes were bound after it was recorded on at least one frame.
        bool late_bound = false;
        bool converts = false;       // its output has another colour layout than its picture input
        bool enlarges = false;       // its output is larger than its picture input (temporal upscaling)
        uint8_t history_role = 0;    // 0 unknown, 1 its own earlier output (two pictures taking turns), 2 a copy of its output
        uint32_t history_readers = 0; // other operations reading its history this frame
        // It is the first operation to read the scene picture after the scene's last write this frame (nothing else
        // read it in between): the picture handed over to DLAA is then exactly the one it blends.
        bool first_scene_reader = false;
        // The pictures it wrote over its consecutive frames, with its history when that is its own earlier output: a
        // blend taking turns between two, three or four pictures writes each of them in turn.
        uint64_t ring[4] = {0, 0, 0, 0};
        uint32_t ring_size = 0;
        bool ring_overflow = false;
        void Ring(uint64_t id)
        {
            for (uint32_t i = 0; i < ring_size; ++i) if (ring[i] == id) return;
            if (ring_size < 4) ring[ring_size++] = id;
            else ring_overflow = true;
        }
    };

    void Frame(const FrameFacts& f, const FrameRecord& rec)
    {
        const bool consecutive = prev_frame_ && f.frame == prev_frame_ + 1;
        ++frames_;
        if (!consecutive) { prev_writes_.clear(); run_start_ = f.frame; }
        std::unordered_map<uint64_t, uint32_t> written; // id -> index of the last op writing it so far this frame
        std::unordered_map<uint64_t, Writer> now;
        const auto& ops = rec.Ops();
        std::vector<uint8_t> hit(ops.size(), 0);
        bool scene_written = false;      // the scene picture was written this frame
        uint32_t scene_readers = 0;      // operations that read it since its last write
        for (uint32_t i = 0; i < ops.size(); ++i) {
            const Op& o = ops[i];
            const Surface* io = rec.Io(o);
            bool reads_scene = false;
            for (uint32_t k = 0; k < o.reads; ++k) reads_scene = reads_scene || (f.scene_color && io[k].id == f.scene_color);
            if ((o.kind == OpKind::Draw || o.kind == OpKind::Dispatch) && o.shader && consecutive)
                look(f, rec, i, written, hit, reads_scene && scene_written && scene_readers == 0);
            if (reads_scene) ++scene_readers;
            for (uint32_t k = 0; k < o.writes; ++k)
                if (f.scene_color && io[o.reads + k].id == f.scene_color) { scene_written = true; scene_readers = 0; }
            // This frame's ledger.
            for (uint32_t k = 0; k < o.writes; ++k) {
                const Surface& w = io[o.reads + k];
                Writer wr;
                wr.shader = o.shader;
                if (o.kind == OpKind::Copy && o.reads) {
                    const uint64_t src = io[0].id;
                    const auto it = written.find(src);
                    if (it != written.end()) wr.copy_of = ops[it->second].shader;
                    else if (const auto p = prev_writes_.find(src); p != prev_writes_.end()) wr.copy_of = p->second.shader;
                }
                now[w.id] = wr;
                written[w.id] = i;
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

    // The strongest candidate: most transitions, the screen first. Only a pass seen in the latest traced frames counts:
    // one the game stopped drawing (another TAA setting, TAA turned off, another blend after a settings change) gives
    // way at once instead of holding its old count until it is forgotten.
    const Candidate* Best(bool on_screen_only) const
    {
        const Candidate* pick = nullptr;
        for (const auto& c : candidates_) {
            if (c.transitions < 3 || c.last_frame < run_start_) continue;
            if (on_screen_only && !c.reaches_screen) continue;
            if (!pick || (c.reaches_screen && !pick->reaches_screen) ||
                (c.reaches_screen == pick->reaches_screen && c.transitions > pick->transitions)) pick = &c;
        }
        return pick;
    }
    const std::vector<Candidate>& Candidates() const { return candidates_; }
    uint32_t frames() const { return frames_; }
    uint32_t last_ops() const { return last_ops_; }
    uint32_t last_dropped() const { return last_dropped_; }
    uint32_t last_unseen() const { return last_unseen_; }
    void Reset() { candidates_.clear(); prev_writes_.clear(); prev_frame_ = 0; run_start_ = 0; frames_ = 0; }

private:
    struct Writer { uint64_t shader = 0, copy_of = 0; };

    Candidate& candidate(uint64_t shader)
    {
        for (auto& c : candidates_) if (c.shader == shader) return c;
        if (candidates_.size() >= 32) {
            auto weakest = std::min_element(candidates_.begin(), candidates_.end(),
                [](const Candidate& a, const Candidate& b) { return a.last_frame < b.last_frame; });
            *weakest = {};
            weakest->shader = shader;
            return *weakest;
        }
        candidates_.push_back({});
        candidates_.back().shader = shader;
        return candidates_.back();
    }

    void look(const FrameFacts& f, const FrameRecord& rec, uint32_t index,
              const std::unordered_map<uint64_t, uint32_t>& written, std::vector<uint8_t>& hit, bool first_scene_reader)
    {
        const Op& o = rec.Ops()[index];
        const Surface* io = rec.Io(o);
        const Surface* hist = nullptr;
        const Surface* input = nullptr;
        uint8_t role = 0;
        bool depth = false, motion = false;
        for (uint32_t k = 0; k < o.reads; ++k) {
            const Surface& r = io[k];
            const Family fam = FamilyOf(r.format);
            if (r.id == f.scene_depth || fam == Family::Depth) depth = true;
            if (fam == Family::Motion) motion = true;
            const bool current = written.count(r.id) || r.id == f.scene_color;
            if (current) {
                // This frame's picture: the scene colour when it is read, else the largest colour picture made this frame.
                const bool better = !input || r.id == f.scene_color ||
                    (input->id != f.scene_color && uint64_t(r.w) * r.h > uint64_t(input->w) * input->h);
                if (ColourFamily(fam) && better) input = &r;
                continue;
            }
            const auto p = prev_writes_.find(r.id);
            if (p == prev_writes_.end() || !ColourFamily(fam)) continue;
            if (p->second.shader == o.shader) { hist = &r; role = 1; }
            else if (p->second.copy_of == o.shader) { hist = &r; role = 2; }
        }
        const Surface* output = nullptr;
        uint32_t colour_out = 0;
        for (uint32_t k = 0; k < o.writes; ++k) {
            const Surface& w = io[o.reads + k];
            if (!ColourFamily(FamilyOf(w.format))) continue;
            ++colour_out;
            if (!output || (hist && w.w == hist->w && w.h == hist->h && (output->w != hist->w || output->h != hist->h))) output = &w;
        }
        if (!hist || !input || !output) return;
        hit[index] = 1;
        Candidate& c = candidate(o.shader);
        c.transitions = c.last_frame + 1 == f.frame ? c.transitions + 1 : 1;
        if (c.transitions == 1) {
            c.ring_size = 0;
            c.ring_overflow = false;
            c.late_bound = false;
        }
        c.late_bound = c.late_bound || o.late_bound;
        c.Ring(output->id);
        if (role == 1) c.Ring(hist->id);
        c.last_frame = f.frame;
        ++c.seen;
        c.input = *input; c.output = *output; c.history = *hist;
        c.history_role = role;
        c.colour_outputs = colour_out;
        c.other_writes = uint32_t(o.writes) - colour_out + o.other_writes;
        c.reads_depth = depth; c.reads_motion = motion;
        c.after_handover = o.after_handover;
        c.first_scene_reader = first_scene_reader;
        c.compute = o.kind == OpKind::Dispatch;
        c.enlarges = uint64_t(output->w) * output->h > uint64_t(input->w) * input->h;
        c.converts = FamilyOf(output->format) != FamilyOf(input->format);
        // Its outputs that are not next frame's history. Taking turns with one output: that output is both. Taking
        // turns with two: one of them is the history (which one shows only in the next frame; counted as one).
        // A copy keeps the history: every output is shown.
        c.display_outputs = role == 1 && colour_out > 1 ? colour_out - 1 : colour_out;
    }

    void follow(const FrameFacts& f, const FrameRecord& rec, uint32_t index)
    {
        const auto& ops = rec.Ops();
        const Op& o = ops[index];
        const Surface* io = rec.Io(o);
        Candidate* c = nullptr;
        for (auto& x : candidates_) if (x.shader == o.shader) c = &x;
        if (!c) return;
        std::unordered_set<uint64_t> reach;
        for (uint32_t k = 0; k < o.writes; ++k) reach.insert(io[o.reads + k].id);
        uint32_t history_readers = 0;
        for (uint32_t i = index + 1; i < ops.size(); ++i) {
            const Op& p = ops[i];
            const Surface* pio = rec.Io(p);
            bool reads = false;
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
        c->history_readers = history_readers;
    }

    std::vector<Candidate> candidates_;
    std::unordered_map<uint64_t, Writer> prev_writes_;
    uint64_t prev_frame_ = 0;
    uint64_t run_start_ = 0; // the first frame of the latest run of consecutive traced frames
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
        if (n_ >= 8) decide();
    }
    Holds holds() const { return holds_; }
    void Reset() { n_ = 0; holds_ = Holds::Unknown; }
private:
    struct Sample { double qx, qy, sx, sy; };
    void decide()
    {
        double lo[6], hi[6];
        for (int k = 0; k < 6; ++k) { lo[k] = 1e300; hi[k] = -1e300; }
        for (const auto& e : s_) {
            const double v[6] = {e.qx, e.qy, e.qx - e.sx, e.qy - e.sy, e.sx, e.sy};
            for (int k = 0; k < 6; ++k) { lo[k] = std::min(lo[k], v[k]); hi[k] = std::max(hi[k], v[k]); }
        }
        const double raw = std::max(hi[0] - lo[0], hi[1] - lo[1]);
        const double rest = std::max(hi[2] - lo[2], hi[3] - lo[3]);
        const double moved = std::max(hi[4] - lo[4], hi[5] - lo[5]);
        if (moved < 0.05) return; // the shift hardly moved: nothing to tell
        holds_ = rest < 0.01 && raw > 0.05 ? Holds::Yes : raw < 0.01 ? Holds::No : Holds::Unknown;
    }
    Sample s_[8]{};
    uint32_t n_ = 0;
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
        if (!next_ || frame != next_ + window_) return false;
        if (watch_) --watch_;
        next_ = frame + (watch_ ? kWatchGap : stable_ >= 3 && !lost_ ? 1800 : 240);
        return true;
    }
    // Route 1's blend stopped being drawn: a window from `frame + lead` on (the layer's own arming delay), unless one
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
    void Verdict(uint64_t key) { stable_ = key == last_ ? stable_ + 1 : 1; last_ = key; }
    void Restart(uint64_t frame) { next_ = frame + 120; stable_ = 0; last_ = 0; }
    uint32_t window() const { return window_; }
    uint32_t watching() const { return watch_; }
    static constexpr uint32_t kWatchGap = 60;
    static constexpr uint32_t kWatchWindows = 10;
private:
    uint32_t window_;
    uint64_t next_ = 0, last_ = 0;
    uint32_t stable_ = 0, watch_ = 0;
    bool lost_ = false;
};

struct Verdict {
    const char* kind = "no_temporal_aa_seen";
    const char* route = "game_picture";
    const char* why = "";
    uint64_t key = 0; // changes when the verdict changes
};

inline Verdict Judge(const TemporalPasses& passes, const ShiftTracker::Report& shift)
{
    Verdict v;
    const auto* best = passes.Best(true);
    const auto* other = passes.Best(false);
    const bool proven = shift.state == ShiftTracker::State::Proven;
    if (!passes.frames() || (!passes.last_ops() && !best)) {
        v.kind = "unknown";
        v.why = "no operations of the game could be read in the traced frames";
    } else if (best) {
        const bool fused = best->converts || best->display_outputs > 1;
        v.kind = !proven ? "taa_shift_unproven" : fused ? "taa_fused" : "taa";
        if (!proven) v.why = shift.why;
        else if (best->enlarges) v.why = "the temporal pass enlarges the picture: temporal upscaling is a later step";
        else if (best->converts) v.why = "the temporal pass also changes the colour layout (tone mapping inside it)";
        else if (best->display_outputs > 1) v.why = "the temporal pass writes more than one picture besides its history";
        else if (!best->history_role) v.why = "how the temporal pass keeps its history is not known yet";
        else {
            v.route = best->history_role == 1 ? "replace_blend_turns" : "replace_blend_copy";
            v.why = best->history_role == 1
                ? "one same-size temporal blend whose output is next frame's history: DLAA can take its place and the game keeps its turns"
                : "one same-size temporal blend whose output the game copies into its history: DLAA can take its place and the game keeps its copy";
        }
    } else if (other) {
        v.kind = "history_not_shown";
        v.why = "a pass reads its own earlier output, but its result does not reach the screen (reflections, fog or exposure history)";
    } else if (proven) {
        v.kind = "jitter_without_taa";
        v.why = "the game shifts its camera, but no pass blending with its own earlier output was seen";
    } else {
        v.why = "no game shift and no temporal pass: anti-aliasing off, or a spatial filter (these two are not told apart)";
    }
    uint64_t h = 1469598103934665603ull;
    for (const char* s : {v.kind, v.route}) for (; *s; ++s) h = (h ^ uint8_t(*s)) * 1099511628211ull;
    v.key = h;
    return v;
}

// What route 1 (DLAA in the place of the game's temporal blend, the game keeping its own history) needs to know
// from the last window: the pass and the pictures it writes. Taking turns, the pass writes one of two (or three, or
// four) pictures, another one each frame; with a copy, always the same one.
struct RouteOne {
    static constexpr uint32_t kMaxOutputs = 4;
    bool allowed = false;
    uint64_t shader = 0;
    uint64_t outputs[kMaxOutputs] = {0, 0, 0, 0};
    uint32_t output_count = 0;
    uint64_t input = 0;
    uint32_t w = 0, h = 0, format = 0;
    bool compute = false;
    uint8_t role = 0;
    const char* why = "no temporal blend DLAA can take the place of has been proven yet"; // when not allowed
    bool Writes(uint64_t id) const
    {
        if (!id) return false;
        for (uint32_t i = 0; i < output_count && i < kMaxOutputs; ++i) if (outputs[i] == id) return true;
        return false;
    }
};
inline RouteOne RouteOneOf(const TemporalPasses& passes, const Verdict& v)
{
    RouteOne r;
    const auto* c = passes.Best(true);
    if (!c || (std::strcmp(v.route, "replace_blend_turns") != 0 && std::strcmp(v.route, "replace_blend_copy") != 0)) {
        if (v.why && v.why[0]) r.why = v.why; // the verdict's own reason (tone mapping inside the blend, the shift unproven ...)
        return r;
    }
    // DLAA is handed the scene picture before its first reader: the blend must be that reader, or DLAA would take a
    // picture that another pass has still to change before the blend reads it.
    if (!c->first_scene_reader) { r.why = "the temporal blend is not the first pass to read the scene picture after it is drawn"; return r; }
    // DLAA's picture goes into the one picture the blend writes: a blend writing two at once (its history beside the
    // shown picture, or a second picture) would leave the other one without DLAA's picture.
    if (c->colour_outputs != 1) { r.why = "the temporal blend writes more than one picture at once: only a blend with one output is replaced so far"; return r; }
    // Left out, the blend writes nothing at all: anything else it writes would be lost.
    if (c->other_writes) { r.why = "the temporal blend also writes other data (a buffer or a picture that is not colour): leaving it out would lose that"; return r; }
    if (c->ring_overflow || !c->ring_size) { r.why = "the temporal blend writes into more than four pictures in turn"; return r; }
    // A dispatch writes through bindings the GPU reads when the frame runs. DLAA is put in its place while the game
    // records it, so the picture it writes must be known then: a blend whose bindings the game fills in later would
    // send DLAA's picture into the wrong one.
    if (c->compute && c->late_bound) { r.why = "the game fills in the temporal blend's bindings after recording it: which picture it writes is not known in time"; return r; }
    r.allowed = true;
    r.why = "";
    r.shader = c->shader;
    r.output_count = (std::min)(c->ring_size, RouteOne::kMaxOutputs);
    for (uint32_t i = 0; i < r.output_count; ++i) r.outputs[i] = c->ring[i];
    r.input = c->input.id;
    r.w = c->output.w;
    r.h = c->output.h;
    r.format = c->output.format;
    r.compute = c->compute;
    r.role = c->history_role;
    return r;
}

// At a window's end, after RouteOneOf (both APIs): a blend that was proven and is gone now is watched for (the game
// may draw it again after a pause screen, or the player may turn TAA on again); a proven blend ends the watch.
inline void WatchAfterWindow(Schedule& s, const RouteOne& before, const RouteOne& now, uint64_t frame)
{
    s.BlendLost(!now.allowed && (before.allowed || s.lost()), frame);
}

// What route 1 is doing, for the menu (both APIs say it the same way). `why`: a static reason, as RouteOne::why and the
// engagement checks give it.
struct RouteStatus {
    bool offered = false;    // the last window proved a blend DLAA can take the place of
    bool engaged = false;    // route 1 runs on the coming frames
    bool delivering = false; // DLAA took the blend's place within the last half second or so
    const char* why = "";    // why it does not run (offered, not engaged)
};
inline bool RouteStatusText(char* out, size_t n, const RouteStatus& s)
{
    if (!out || !n) return s.engaged && s.delivering;
    if (s.engaged && s.delivering)
        std::snprintf(out, n, "DLAA is taking the place of the game's own TAA. NeuralAlias Sharpening is off here: DLAA's picture becomes the game's own history.");
    else if (s.engaged) std::snprintf(out, n, "Starting: DLAA takes the place of the game's own TAA as soon as it reaches that pass.");
    else if (s.offered) std::snprintf(out, n, "The game's own TAA runs for now (%s).", s.why && s.why[0] ? s.why : "not checked yet");
    else out[0] = 0;
    return s.engaged && s.delivering;
}

// --------------------------------------------------------------------------------------------------------
// 4. Route 1 while it runs (both APIs keep the same books and ask the same questions in the same order)
// --------------------------------------------------------------------------------------------------------
constexpr uint32_t kRouteMissLimit = 240;       // engaged frames in a row without DLAA in the blend's place: off until the next window
constexpr uint32_t kRouteRecheckMisses = 8;     // a route that delivered, then missed this many frames in a row: look at the frame again now
constexpr uint64_t kRouteDeliveringFrames = 30; // the menu says DLAA is taking the blend's place while it did so this recently
constexpr uint64_t kFiveFpsMinFrames = 120;     // real frames on each side before the five-FPS limit is judged

// Astra's five-FPS limit. With a baseline of B real frames a second the candidate must keep C >= B - 5, so the mean
// frame interval may grow by at most 1000/(B - 5) - 1000/B = 5000/[B(B - 5)] ms.
inline double MaxAddedIntervalMs(double base_fps) { return base_fps > 5.0 ? 5000.0 / (base_fps * (base_fps - 5.0)) : 0.0; }

// One window's pair: the game's own TAA (route 1 not engaged) against route 1 delivering. The decision itself needs
// matched scenes in alternating order (her section 4); one window's pair is evidence for it, not the decision.
struct FiveFps {
    bool measured = false;      // both sides have at least kFiveFpsMinFrames frames
    double game_fps = 0, route_fps = 0;
    double loss = 0;            // game_fps - route_fps
    double added_ms = 0;        // route 1's mean interval minus the game's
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

// What the engagement asks besides the route: what else runs. There is no switch (Cort, Dec 23: "if taa is present,
// this work engages"): a proven blend is taken over whenever nothing below stands in the way.
struct EngageAsk {
    bool trace_running = true; // the frame trace still sees frames (DX12: it stops when DLAA is not on the scene picture at the screen's size)
    bool level = false;        // Quality or Performance
    bool frame_gen = false, neural = false, fsr = false;
};

// Route 1's books: what each engaged frame did, whether it runs on the coming frames, the frame intervals for the
// five-FPS limit, and what the menu says. One per API, under that API's lock.
class RouteLedger {
public:
    struct Counts {
        uint64_t engaged = 0;       // engaged frames
        uint64_t delivered = 0;     // of those, frames on which DLAA's picture stood in for the game's blend
        uint64_t refused = 0;       // hand-overs refused before DLAA ran (the game's blend ran as the game drew it)
        uint64_t eval_refused = 0;  // DLAA itself refused (the output untouched; the game's blend ran)
        uint64_t unarmed = 0;       // DLAA's picture went into the blend's output, but the blend was not left out and wrote over it
        uint64_t missed = 0;        // engaged frames on which no hand-over reached the blend at all (no refusal, no DLAA)
        char miss_why[160] = "";    // why, on the last of those (DLAA's own reason that frame, from the API)
        uint64_t blend_refused = 0; // the operation after DLAA's picture was not the blend (filled in by the API's hook)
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
        if (counts_.why != why) { counts_.why = why; counts_.why_count = 0; }
        ++counts_.refused;
        ++counts_.why_count;
    }
    void EvalRefused(uint64_t frame)
    {
        if (refused_frame_ == frame) return;
        refused_frame_ = frame;
        ++counts_.eval_refused;
    }

    // The real interval (ms) that ended with this frame's present. Frames with route 1 delivering on one side, frames
    // with it not engaged (the game's own TAA) on the other; engaged frames that did not deliver count on neither.
    void Interval(double ms, bool delivered, bool engaged)
    {
        if (!(ms > 0) || ms >= 250) return; // a pause, a loading screen or a stall is not a frame interval
        if (delivered) { route_ms_ += ms; ++route_n_; }
        else if (!engaged) { game_ms_ += ms; ++game_n_; }
    }

    // The end of frame `frame`. `written`: DLAA's picture went into the blend's output; `delivered`: and the blend was
    // left out, so DLAA's picture is the frame's result and the game's next history. `miss_why`: why DLAA did not reach
    // the blend on this frame, when nothing was delivered or refused (the API's own reason; kept for the window line).
    void EndFrame(uint64_t frame, bool engaged, bool written, bool delivered, const char* miss_why = nullptr)
    {
        if (!engaged) return;
        ++counts_.engaged;
        if (delivered) {
            ++counts_.delivered;
            misses_ = 0;
            ok_frame_ = frame;
            delivered_since_engaged_ = true;
            recheck_asked_ = false;
            return;
        }
        ++misses_;
        if (written) ++counts_.unarmed;
        else if (refused_frame_ != frame) {
            ++counts_.missed;
            std::snprintf(counts_.miss_why, sizeof counts_.miss_why, "%s", miss_why && miss_why[0] ? miss_why : "no reason given");
        }
        // Engaged for kRouteMissLimit frames without ever delivering: this route is not tried again until the game's
        // frame shows another blend (each try costs DLAA for those frames).
        if (misses_ >= kRouteMissLimit && !delivered_since_engaged_) blocked_ = route_sig_;
    }

    // Whether route 1 runs on the coming frames: "" yes, else why not. Our own sample follows from the next frame on.
    const char* Decide(const EngageAsk& a, const RouteOne& r) const
    {
        if (!a.trace_running) return "the frame trace is not running (DLAA is not on the scene picture at the screen's size)";
        if (!r.allowed) return r.why && r.why[0] ? r.why : "no temporal blend DLAA can take the place of has been proven yet";
        if (a.level) return "a level is on: this route is DLAA only so far";
        if (a.frame_gen) return "Frame Generation is on: not tried with this route yet";
        if (a.neural) return "Neural Rendering is on: not tried with this route yet";
        if (a.fsr) return "FSR is chosen: this route is tried with DLAA only so far";
        if (late_blocked_ && Signature(r) == late_blocked_)
            return "the game filled in the temporal blend's bindings after recording it: tried again when the game draws another blend";
        if (blocked_ && Signature(r) == blocked_)
            return "the hand-over never reached the game's temporal blend: tried again when the game draws another blend";
        if (misses_ >= kRouteMissLimit) return "the hand-over kept missing the game's temporal blend (rechecked at the next window)";
        return "";
    }
    // After Decide: whether to log the decision (a change, or a new reason while a blend is proven), and the
    // miss count starts afresh when route 1 engages.
    // A window that proved another blend while route 1 runs (the player changed the game's TAA setting, or the game
    // made new pictures) moves the route to it: its books start as a new engagement, and the move is logged.
    bool Settle(bool on, bool was_on, const char* why, const RouteOne& r)
    {
        const bool moved = on && was_on && Signature(r) != route_sig_;
        const bool say = on != was_on || moved || (!on && why != last_why_ && r.allowed);
        if (on && (!was_on || moved)) {
            misses_ = 0;
            delivered_since_engaged_ = false;
            recheck_asked_ = false;
            route_sig_ = Signature(r);
        }
        last_why_ = why;
        return say;
    }
    // Which blend a route is: its shader and its pictures, in any order (a window that starts on the other picture of
    // a pair taking turns lists them the other way round: the same blend).
    static uint64_t Signature(const RouteOne& r)
    {
        const auto mix = [](uint64_t x) {
            x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
            return x;
        };
        uint64_t pictures = 0;
        for (uint32_t i = 0; i < r.output_count && i < RouteOne::kMaxOutputs; ++i) pictures += mix(r.outputs[i]);
        return (mix(r.shader) ^ (pictures * 1099511628211ull)) | 1u;
    }
    bool Blocked() const { return blocked_ != 0 || late_blocked_ != 0; }
    // At submission (DX12): the blend DLAA took the place of writes another picture than the one its bindings named
    // when it was recorded. That frame is lost; the route is not tried again until the game draws another blend.
    void LateBound(const RouteOne& r) { late_blocked_ = Signature(r); }
    // After EndFrame: true once when a route that delivered has missed kRouteRecheckMisses frames in a row (its blend
    // no longer drawn, or drawn into other pictures). The API then asks its schedule for a window at once. Asked again
    // only after DLAA delivers again, so a route that keeps missing for another reason does not keep the trace running.
    bool AskRecheck()
    {
        if (recheck_asked_ || !delivered_since_engaged_ || misses_ < kRouteRecheckMisses) return false;
        recheck_asked_ = true;
        return true;
    }
    // The latest reason a frame of this window went without DLAA in the blend's place (for the recheck's log line).
    const char* LastMiss() const
    {
        if (counts_.miss_why[0]) return counts_.miss_why;
        return counts_.why && counts_.why[0] ? counts_.why : "no reason given";
    }
    // A fresh window: a route that kept missing may try again.
    void NewWindow() { misses_ = 0; }

    RouteStatus Status(uint64_t frame, const RouteOne& r, bool engaged, const char* why) const
    {
        RouteStatus s;
        s.offered = r.allowed;
        s.engaged = engaged;
        s.delivering = engaged && ok_frame_ && frame < ok_frame_ + kRouteDeliveringFrames;
        s.why = why ? why : "";
        return s;
    }

    FiveFps Limit(uint64_t min_frames = kFiveFpsMinFrames) const { return FiveFpsOf(game_ms_, game_n_, route_ms_, route_n_, min_frames); }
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
    Counts counts_;
    uint32_t misses_ = 0;
    uint64_t ok_frame_ = 0;
    uint64_t refused_frame_ = ~0ull;     // the last frame a refusal was counted on
    bool delivered_since_engaged_ = false;
    bool recheck_asked_ = false;         // AskRecheck answered true since DLAA last delivered
    uint64_t route_sig_ = 0, blocked_ = 0; // the engaged route, and a route that never delivered (0 = none)
    uint64_t late_blocked_ = 0;            // a route whose bindings changed after recording (0 = none)
    const char* last_why_ = "";
    double game_ms_ = 0, route_ms_ = 0;
    uint64_t game_n_ = 0, route_n_ = 0;
};

// The two pop-ups (Cort, Dec 23): "TAA detected, adjusting." when route 1 engages on a blend not announced before in
// this run (the first one, or another after the player changed the game's TAA setting), and "TAA adjustment
// successful" once DLAA has stood in for that blend on kNoticeDelivered frames in a row, so it is only ever shown when
// true. If the route lets go first, the first message goes and the second is not shown. A route that comes back to
// the blend already announced (after a pause screen, or new pictures at a resize) says nothing.
constexpr uint32_t kNoticeDelivered = 30;
inline constexpr const char* kNoticeAdjusting = "TAA detected, adjusting.";
inline constexpr const char* kNoticeSuccessful = "TAA adjustment successful";
class RouteNotice {
public:
    enum class Event { None, Adjusting, Successful, Ended };
    // Once a frame, after the engagement for the coming frames is settled: route 1 engaged, DLAA delivered on the
    // frame that just ended, and the engaged blend's shader.
    Event Frame(bool engaged, bool delivered, uint64_t shader)
    {
        if (engaged && shader && shader != announced_) {
            announced_ = shader;
            adjusting_ = true;
            streak_ = delivered ? 1 : 0;
            return Event::Adjusting;
        }
        if (!adjusting_) return Event::None;
        if (!engaged) { adjusting_ = false; return Event::Ended; }
        streak_ = delivered ? streak_ + 1 : 0;
        if (streak_ < kNoticeDelivered) return Event::None;
        adjusting_ = false;
        return Event::Successful;
    }
    bool adjusting() const { return adjusting_; }
    void Reset() { *this = RouteNotice{}; }
private:
    uint64_t announced_ = 0;
    bool adjusting_ = false;
    uint32_t streak_ = 0;
};

// The window line both APIs write for route 1 (after "api=... frame=..."): what ran, why not, and the five-FPS pair.
inline int RouteWindowText(char* out, size_t n, const RouteLedger::Counts& c, const FiveFps& f, int camera_holds)
{
    return std::snprintf(out, n,
        "window engaged=%llu delivered=%llu refused=%llu evaluator_refused=%llu blend_not_left_out=%llu no_handover=%llu last_no_handover=\"%s\" last_refusal=\"%s\" x%llu "
        "blend_refused=%llu last_blend_refusal=\"%s\" fps{route1=%.2f over %llu frames, game_taa=%.2f over %llu frames} "
        "five_fps{measured=%d loss=%.2f added_ms=%.3f max_ms=%.3f within=%d} camera_holds_shift=%d",
        static_cast<unsigned long long>(c.engaged), static_cast<unsigned long long>(c.delivered),
        static_cast<unsigned long long>(c.refused), static_cast<unsigned long long>(c.eval_refused),
        static_cast<unsigned long long>(c.unarmed), static_cast<unsigned long long>(c.missed), c.miss_why, c.why ? c.why : "",
        static_cast<unsigned long long>(c.why_count),
        static_cast<unsigned long long>(c.blend_refused), c.blend_why ? c.blend_why : "",
        f.route_fps, static_cast<unsigned long long>(f.route_frames), f.game_fps, static_cast<unsigned long long>(f.game_frames),
        int(f.measured), f.loss, f.added_ms, f.max_ms, int(f.within), camera_holds);
}

// One log line: the verdict with what it rests on.
inline int Describe(char* out, size_t n, const char* api, uint64_t frame, const Verdict& v, const TemporalPasses& passes,
                    const ShiftTracker::Report& s)
{
    const auto* c = passes.Best(true);
    if (!c) c = passes.Best(false);
    const char* role = !c ? "-" : c->history_role == 1 ? "turns" : c->history_role == 2 ? "copy" : "unknown";
    const char* sstate = s.state == ShiftTracker::State::Proven ? "proven" : s.state == ShiftTracker::State::Learning ? "learning"
                       : s.state == ShiftTracker::State::Undecided ? "undecided" : "no_pair";
    return std::snprintf(out, n,
        "api=%s frame=%llu kind=%s route=%s shift{state=%s samples=%u cycle=%u x=%.3f..%.3f y=%.3f..%.3f pairs=%u ours_in_matrix=%u} "
        "pass{shader=%llu %s transitions=%u in=%llu %ux%u/%u out=%llu %ux%u/%u history=%llu role=%s screen=%d depth=%d motion=%d "
        "outputs=%u other_writes=%u history_readers=%u after_handover=%d first_reader=%d} candidates=%zu traced{frames=%u ops=%u dropped=%u unseen=%u} why=\"%s\"",
        api, static_cast<unsigned long long>(frame), v.kind, v.route, sstate, s.samples, s.cycle, s.min_x, s.max_x, s.min_y, s.max_y,
        s.pairs_seen, s.contaminated,
        c ? static_cast<unsigned long long>(c->shader) : 0ull, c && c->compute ? "cs" : "draw", c ? c->transitions : 0u,
        c ? static_cast<unsigned long long>(c->input.id) : 0ull, c ? c->input.w : 0u, c ? c->input.h : 0u, c ? c->input.format : 0u,
        c ? static_cast<unsigned long long>(c->output.id) : 0ull, c ? c->output.w : 0u, c ? c->output.h : 0u, c ? c->output.format : 0u,
        c ? static_cast<unsigned long long>(c->history.id) : 0ull, role, c ? (c->screen_known ? int(c->reaches_screen) : -1) : -1,
        c ? int(c->reads_depth) : 0, c ? int(c->reads_motion) : 0, c ? c->colour_outputs : 0u, c ? c->other_writes : 0u, c ? c->history_readers : 0u,
        c ? int(c->after_handover) : 0, c ? int(c->first_scene_reader) : 0, passes.Candidates().size(), passes.frames(), passes.last_ops(), passes.last_dropped(),
        passes.last_unseen(), v.why);
}

} // namespace na::taa
