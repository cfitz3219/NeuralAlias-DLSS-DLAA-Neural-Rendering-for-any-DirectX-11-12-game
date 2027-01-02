// Rules that admit a ViewProjection as the main camera when no inverse sits
// beside it. One definition for every graphics API: a provider reports what its
// scene draws bound and calls these, it never carries its own copy.
//
// The inverse-pair rule (matrix_candidates.hpp, C12) stays the first proof. These
// two cover games that upload no inverse at all:
//  - StartWithoutInverse: a ViewProjection that keeps its logical slot and moves
//    like one camera over consecutive scene frames starts the camera.
//  - ContinuesCamera: a ViewProjection that continues the last main camera is
//    that camera for this frame.
// IsCameraRelative says whether an admitted matrix carries the camera position
// (a full camera) or has it removed (camera-relative rendering: the position
// must come from elsewhere, from a witness).
//
// History: both rules were written inside host_dx12/j2/live_dlaa.cpp (2026-11-09,
// for Call of Duty WWII through the DX11 bridge) and only DX12 had them. Moved
// here unchanged on 2026-11-11 so the native DX11 provider uses the same rules
//.
//
// Portable C++17 (Linux-tested).
#pragma once
#include "providers/camera/camera_tracker.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace na::camera {

// Where a matrix sits, as the shaders see it. Never the physical buffer: upload
// rings rotate the resource and its offset every frame (p12724).
// DX12: binding = root parameter (and table or not), size = block size.
// DX11: binding = shader stage and slot, range = first constant and count.
struct StartSlot {
    uint64_t binding = 0;
    uint64_t range = 0;
    uint64_t size = 0;        // tells apart ranges that share one binding and in-block offset
    uint64_t byte_offset = 0; // of the matrix inside the block
};
inline bool operator==(const StartSlot& a, const StartSlot& b)
{
    return a.binding == b.binding && a.range == b.range && a.size == b.size && a.byte_offset == b.byte_offset;
}
inline bool operator!=(const StartSlot& a, const StartSlot& b) { return !(a == b); }

// The same lens: both of its scales, the horizontal one as much as the vertical one.
// Until 2026-11-17 only the vertical scale was compared. The tester's Sniper Elite Resistance captures of
// that day (build 3621e3a8) hold a matrix that is no camera of the scene picture at all: vertical
// scale 2.096 beside the camera's 2.145, the same forward direction, a position 0.23 away, and a
// horizontal scale of 0.0027 where the camera's is 0.898 (its x axis lies along the view direction).
// ContinuesCamera admitted it on 3 of 30 captured frames and it was held for 5 more; reprojecting
// with it moved every pixel by thousands of pixels in one frame.
inline bool SameLens(const VpGeometry& last, const VpGeometry& v)
{
    return std::abs(v.sy - last.sy) <= 0.05 * std::abs(last.sy) && std::abs(v.sx - last.sx) <= 0.05 * std::abs(last.sx);
}

// Two consecutive frames of one camera: nearly the same direction, a bounded
// step, the same lens.
inline bool StartContinues(const Matrix& a, const Matrix& b)
{
    VpGeometry u{}, v{};
    if (!DecomposeViewProjection(a, u) || !DecomposeViewProjection(b, v)) return false;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += u.forward[j] * v.forward[j];
        d2 += (u.position[j] - v.position[j]) * (u.position[j] - v.position[j]);
    }
    const double step = StepLimit(50.0, (std::min)(u.near_plane, v.near_plane));
    return dot > 0.9 && d2 <= step * step && SameLens(v, u);
}

// The first main camera, proven by persistence instead of an inverse pair.
// Feed it one candidate per scene frame: the first camera-shaped matrix of the
// best-ranked block. One verdict per frame: a retry of the same frame reuses it
// instead of restarting the streak.
class StartWithoutInverse {
public:
    static constexpr uint32_t kFrames = 4;

    // True when `vp` at `slot` on `frame` completes the streak.
    bool Judge(const StartSlot& slot, const Matrix& vp, uint64_t frame)
    {
        const bool same_slot = valid_ && slot_ == slot;
        if (valid_ && frame_ == frame) // already judged this frame: the verdict belongs to that slot and camera only
            return same_slot && verdict_ && StartContinues(vp_, vp);
        const bool consecutive = valid_ && frame > frame_ && frame - frame_ <= 2; // a menu frame between is tolerated
        if (same_slot && consecutive && StartContinues(vp_, vp)) ++streak_;
        else streak_ = 1;
        valid_ = true;
        slot_ = slot;
        vp_ = vp;
        frame_ = frame;
        verdict_ = streak_ >= kFrames;
        return verdict_;
    }
    uint32_t streak() const { return streak_; }
    void Reset() { *this = {}; }

private:
    bool valid_ = false, verdict_ = false;
    StartSlot slot_{};
    Matrix vp_{};
    uint64_t frame_ = 0;
    uint32_t streak_ = 0;
};

// The step the next two rules allow from `last` to `v`, squared.
inline double NextStep2(const VpGeometry& last, const VpGeometry& v)
{
    double len2 = 0;
    for (int j = 0; j < 3; ++j) len2 += last.position[j] * last.position[j];
    const double step = StepLimit(10.0, (std::min)(last.near_plane, v.near_plane));
    return 0.01 * len2 + step * step;
}

// `m` shows the camera whose geometry is `last` (the last accepted main camera).
// Tighter than StartContinues: this one admits a matrix on its own frame.
inline bool ContinuesCamera(const VpGeometry& last, const Matrix& m)
{
    VpGeometry v{};
    if (!DecomposeViewProjection(m, v)) return false;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += v.forward[j] * last.forward[j];
        d2 += (v.position[j] - last.position[j]) * (v.position[j] - last.position[j]);
    }
    return dot > 0.98 && SameLens(last, v) && d2 <= NextStep2(last, v);
}

// For the logs: `m` continues `last` in direction and place and is refused for its lens alone.
inline bool ContinuesButForLens(const VpGeometry& last, const Matrix& m, VpGeometry* seen = nullptr)
{
    VpGeometry v{};
    if (!DecomposeViewProjection(m, v)) return false;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += v.forward[j] * last.forward[j];
        d2 += (v.position[j] - last.position[j]) * (v.position[j] - last.position[j]);
    }
    if (!(dot > 0.98 && d2 <= NextStep2(last, v)) || SameLens(last, v)) return false;
    if (seen) *seen = v;
    return true;
}

// Direction and lens only: for comparing a matrix that carries the camera position with one that has
// it removed. Their positions cannot be compared, everything else about one camera can.
inline bool ContinuesView(const VpGeometry& last, const Matrix& m)
{
    VpGeometry v{};
    if (!DecomposeViewProjection(m, v)) return false;
    double dot = 0;
    for (int j = 0; j < 3; ++j) dot += v.forward[j] * last.forward[j];
    return dot > 0.98 && SameLens(last, v);
}

// The matrix has the camera position removed (the game renders relative to the
// camera). It gives direction and lens; the position must be witnessed elsewhere.
inline bool IsCameraRelative(const Matrix& m)
{
    VpGeometry g{};
    return DecomposeViewProjection(m, g) && std::abs(g.position[0]) <= 1e-5 && std::abs(g.position[1]) <= 1e-5 &&
           std::abs(g.position[2]) <= 1e-5;
}

// `full` is `relative` with the camera position put back: the same direction and the same lens to
// float precision, and a position. Engines that render relative to the camera often upload both.
inline bool IsPositionedTwin(const Matrix& full, const Matrix& relative)
{
    VpGeometry f{}, r{};
    if (!DecomposeViewProjection(full, f) || !DecomposeViewProjection(relative, r)) return false;
    if (!IsCameraRelative(relative) || IsCameraRelative(full)) return false;
    double dot = 0;
    for (int j = 0; j < 3; ++j) dot += f.forward[j] * r.forward[j];
    return dot > 0.99999 && std::abs(f.sx - r.sx) <= 1e-3 * std::abs(r.sx) && std::abs(f.sy - r.sy) <= 1e-3 * std::abs(r.sy);
}

// ---------------------------------------------------------------------------
// VARIANT: camera/zoom-keeps-its-shape
// Aiming down sights, binoculars and scopes change the lens by more than SameLens allows, within one or a few pictures,
// and the camera stays the camera. Every rule that continues a camera refused it then, and kept refusing it for the whole
// aim, because the camera it was compared with was still the one from before.
//
// A zoom multiplies both scales by one factor. A matrix that is no camera of this picture does not (the Sniper Elite
// Resistance matrix above SameLens: horizontal factor 0.003, vertical 0.98).
//
// What shares the camera's place, direction AND aspect is a view with a lens of its own: a held weapon, a cockpit. Two
// things tell the world's camera from it: most of the scene is drawn with it, and it has not been standing BESIDE the
// camera all along.
inline bool ZoomedLens(const VpGeometry& last, const VpGeometry& v)
{
    if (!(last.sx > 0 && last.sy > 0 && v.sx > 0 && v.sy > 0)) return false;
    const double across = v.sx / last.sx, down = v.sy / last.sy;
    return down >= 1. / 32 && down <= 32 && std::abs(across - down) <= .01 * down;
}

class ZoomFollower {
public:
    // A view this picture's draws bound. `draws`: how many of them (0: not known).
    struct View {
        VpGeometry lens{};
        bool relative = false;
        uint32_t draws = 0;
    };
    static constexpr uint32_t kBeside = 8;  // pictures a lens stands beside the camera's before it is known as another view's
    static constexpr uint32_t kWait = 4;    // pictures without the camera before such a view may be it after all
    static constexpr uint32_t kManyDraws = 8; // fewer say nothing about which view is the world's

    // The view that is the camera `last` after a zoom, or -1. `same`: the view that continues it with its own lens (-1: none);
    // it stays the camera unless the scene has left it for a lens never seen before: a weapon goes on with the lens both
    // had while the world is drawn through the sight.
    int Follow(const VpGeometry& last, bool last_relative, const std::vector<View>& views, int same, uint64_t frame)
    {
        int fresh = -1, known = -1;
        for (int i = 0; i < static_cast<int>(views.size()); ++i) {
            const View& v = views[static_cast<size_t>(i)];
            if (i == same || !SamePlace(last, last_relative, v) || SameLens(last, v.lens) || !ZoomedLens(last, v.lens)) continue;
            int& best = Beside(v.lens) ? known : fresh;
            if (best < 0 || v.draws > views[static_cast<size_t>(best)].draws) best = i;
        }
        const auto draws = [&](int i) { return views[static_cast<size_t>(i)].draws; };
        if (same >= 0) {
            waiting_ = 0;
            const bool left = draws_ >= kManyDraws && uint64_t(draws(same)) * 4 <= draws_;
            if (fresh >= 0 && left && draws(fresh) >= kManyDraws && uint64_t(draws(fresh)) >= 2 * uint64_t(draws(same))) return fresh;
            Note(last, last_relative, views, same, frame);
            return -1;
        }
        // The camera had hundreds of draws and this view has three: a weapon seen for the first time in a picture
        // whose camera could not be read. And the other way round, a lens known from beside it that carries the scene.
        const auto carries = [&](int i) { return draws_ >= kManyDraws && uint64_t(draws(i)) * 2 >= draws_; };
        const auto meagre = [&](int i) { return draws_ >= kManyDraws && uint64_t(draws(i)) * 16 < draws_; };
        if (fresh >= 0 && !meagre(fresh)) return Taken(fresh);
        if (known >= 0 && carries(known)) return Taken(known);
        const int doubted = fresh >= 0 ? fresh : known;
        if (doubted < 0) { waiting_ = 0; return -1; }
        if (waiting_ && frame - waited_ > 2) waiting_ = 0;
        if (!waiting_ || frame != waited_) ++waiting_;
        waited_ = frame;
        return waiting_ >= kWait ? Taken(doubted) : -1;
    }
    // The camera of `frame`, whichever rule found it, was drawn with this often (0: not known).
    void Took(uint32_t draws) { draws_ = draws; }

private:
    struct Known { double sx = 0, sy = 0; uint32_t pictures = 0; uint64_t seen = 0; };

    static bool SamePlace(const VpGeometry& last, bool last_relative, const View& v)
    {
        double dot = 0, d2 = 0;
        for (int j = 0; j < 3; ++j) {
            dot += v.lens.forward[j] * last.forward[j];
            d2 += (v.lens.position[j] - last.position[j]) * (v.lens.position[j] - last.position[j]);
        }
        return dot > 0.98 && (v.relative != last_relative || d2 <= NextStep2(last, v.lens)); // one without a position: by direction
    }
    static bool Matches(const Known& k, const VpGeometry& lens)
    {
        return k.pictures && std::abs(k.sx - lens.sx) <= .01 * k.sx && std::abs(k.sy - lens.sy) <= .01 * k.sy;
    }
    bool Beside(const VpGeometry& lens) const
    {
        for (const auto& k : known_) if (Matches(k, lens) && k.pictures >= kBeside) return true;
        return false;
    }
    int Taken(int view) { waiting_ = 0; return view; }
    void Note(const VpGeometry& last, bool last_relative, const std::vector<View>& views, int same, uint64_t frame)
    {
        for (int i = 0; i < static_cast<int>(views.size()); ++i) {
            const View& v = views[static_cast<size_t>(i)];
            if (i == same || !SamePlace(last, last_relative, v) || SameLens(last, v.lens) || !ZoomedLens(last, v.lens)) continue;
            Known* slot = nullptr;
            for (auto& k : known_) if (Matches(k, v.lens)) { slot = &k; break; }
            if (!slot) {
                // A lens on its way (a weapon being raised) lasts a picture or two and never pushes out one that stayed.
                for (auto& k : known_)
                    if (!slot || (k.pictures >= kBeside) < (slot->pictures >= kBeside) ||
                        ((k.pictures >= kBeside) == (slot->pictures >= kBeside) && k.seen < slot->seen)) slot = &k;
                *slot = {v.lens.sx, v.lens.sy, 0, 0};
            }
            if (!slot->pictures || slot->seen != frame) ++slot->pictures;
            slot->seen = frame;
        }
    }

    std::array<Known, 4> known_{};
    uint64_t waited_ = 0;
    uint32_t waiting_ = 0, draws_ = 0;
};

// A main camera fills the scene picture: its aspect is the picture's.
inline bool MatchesSceneAspect(const Matrix& m, uint32_t width, uint32_t height, double tolerance = 0.02)
{
    VpGeometry g{};
    return width && height && DecomposeViewProjection(m, g) && g.sx > 0 &&
           std::abs(g.sy / g.sx - double(width) / height) <= tolerance;
}

// VARIANT: camera/positioned-twin
// The block that holds the camera-relative `relative` also holds the same camera with its position:
// that one is the camera to use (motion from the camera's own movement needs the position).
inline bool PositionedTwin(const uint8_t* bytes, size_t size, const Matrix& relative, uint32_t width, uint32_t height,
                           Candidate& out)
{
    const size_t usable = size & ~size_t(3);
    if (!bytes || usable < 64) return false;
    Snapshot s{};
    s.session = s.epoch = 1;
    s.submission = s.content_version = s.resource = 1;
    s.complete = s.lifetime_valid = s.constants = true;
    s.sync = Sync::AppSyncUnknown;
    s.bytes.assign(bytes, bytes + usable);
    for (const auto& c : FindMatrices(s).candidates) {
        if (c.kind != Kind::ViewProjection || c.has_inverse_pair || !MatchesSceneAspect(c.matrix, width, height)) continue;
        if (IsPositionedTwin(c.matrix, relative)) { out = c; return true; }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The two rules applied to one frame's constant blocks, for a provider that has
// found no camera on this frame by a stronger proof.
//
// A game shows what kind of camera it has, and the strongest kind it has shown
// decides which rules stay open:
//  - it uploads inverse pairs: the camera is always found by them. A lone matrix
//    may continue that camera for a frame, but never start a new one (a shadow or
//    reflection camera would qualify during a short loss). This holds while pairs
//    are how the game's camera is usually found, or one was seen in the last
//    kPairMemory scene frames. A game whose camera is usually a lone matrix and
//    which showed a pair now and then (2026-11-12: one such sighting closed the
//    start rule for the rest of the session, 950 of 995 frames lost after a turn)
//    keeps its start rule.
//  - it renders relative to the camera and witnesses the position elsewhere
//    (the relative-camera vote): the camera is that pair. A frame without the witness
//    is a miss with that reason, never a camera at the wrong place, so both rules
//    are closed.
//  - neither: both rules are open.
//
// `blocks` are the ranges the scene's draws bound, best-ranked first (most scene
// draws). Candidates are ViewProjections with no inverse beside them whose
// aspect is the scene picture's. In order:
//  1. Continued: a candidate that continues the last main camera, also through a zoom (ZoomFollower).
//  2. Started: the first candidate of the frame completes its streak.
struct AdmissionBlock {
    StartSlot slot{};             // byte_offset is filled per candidate
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    uint32_t draws = 0;           // scene draws that read it (0: not known)
};
enum class Admitted : uint8_t { None, Started, Continued };
// Why nothing was admitted. The status log prints it.
enum class NotAdmitted : uint8_t {
    Admitted,
    PositionGame, // closed: this game witnesses the camera position, and this frame had no witness
    NoCandidate,  // no camera-shaped matrix without an inverse has the scene's aspect
    InverseGame,  // candidates exist, none continues the camera, and the start rule is closed
    Waiting,      // the start candidate has not persisted long enough yet (see `streak`)
};
struct Admission {
    Admitted how = Admitted::None;
    NotAdmitted why = NotAdmitted::NoCandidate;
    size_t block = 0;        // index into `blocks`
    Candidate candidate{};
    bool relative = false;   // the admitted matrix has the camera position removed
    bool zoomed = false;     // it is the last camera through another lens (ZoomFollower)
    uint32_t candidates = 0; // camera-shaped matrices without an inverse, with the scene's aspect
    uint32_t streak = 0;     // frames the start candidate has persisted (kFrames admits)
};

// VARIANT: camera/learned-place
// Which of this frame's bound ranges is the place the camera was learned at. A game that carves
// its per-frame constants out of one large buffer gives the camera block a new start every frame,
// and often binds several blocks of the same shape (one per view: the world, a first-person pass).
// The place is therefore the buffer, the slot and the size of the range, and among those the range
// most scene draws read: the scene's camera is the one most of the scene was drawn with. The start
// only breaks a tie. Returns the index into `ranges`, or -1 when none has that shape.
struct BoundRange { uint64_t buffer; int slot; uint32_t first, count, draws; };
inline int LearnedRange(const std::vector<BoundRange>& ranges, uint64_t buffer, int slot, uint32_t first, uint32_t count)
{
    int best = -1;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto& r = ranges[i];
        if (r.buffer != buffer || r.slot != slot || r.count != count) continue;
        if (best < 0) { best = static_cast<int>(i); continue; }
        const auto& b = ranges[static_cast<size_t>(best)];
        if (r.draws > b.draws || (r.draws == b.draws && r.first == first && b.first != first)) best = static_cast<int>(i);
    }
    return best;
}

class NoInverseCamera {
public:
    static constexpr size_t kMaxBlocks = 12;

    static constexpr uint64_t kPairMemory = 30;

    // Every accepted main camera, whichever rule found it, on scene frame `frame`.
    void Remember(const Matrix& main_camera, bool by_inverse_pair, uint64_t frame = 0)
    {
        VpGeometry g{};
        if (DecomposeViewProjection(main_camera, g)) {
            last_ = g;
            have_last_ = true;
            last_relative_ = IsCameraRelative(main_camera);
        }
        if (by_inverse_pair) {
            inverse_pairs_ = true;
            ++pair_frames_;
            last_pair_frame_ = frame;
        } else {
            ++lone_frames_;
        }
    }
    // The start rule is closed on `frame` (see the first case above).
    bool StartClosed(uint64_t frame) const
    {
        if (!inverse_pairs_) return false;
        if (pair_frames_ >= lone_frames_) return true;
        return frame >= last_pair_frame_ && frame - last_pair_frame_ <= kPairMemory;
    }
    // The game showed where the camera is by other means (the relative-camera vote).
    void PositionWitnessed() { positions_ = true; }

    Admission Admit(const std::vector<AdmissionBlock>& blocks, uint32_t width, uint32_t height, uint64_t frame)
    {
        Admission r;
        if (positions_) { r.why = NotAdmitted::PositionGame; return r; }
        struct Found { size_t block; Candidate c; };
        std::vector<Found> found;
        for (size_t i = 0; i < blocks.size() && i < kMaxBlocks; ++i) {
            const auto& b = blocks[i];
            const size_t usable = b.size & ~size_t(3);
            if (!b.bytes || usable < 64) continue;
            Snapshot s{};
            s.session = s.epoch = 1;
            s.submission = s.content_version = s.resource = frame + 1; // read at the game's own upload: scope known
            s.complete = s.lifetime_valid = s.constants = true;
            s.sync = Sync::AppSyncUnknown;
            s.bytes.assign(b.bytes, b.bytes + usable);
            for (const auto& c : FindMatrices(s).candidates)
                if (c.kind == Kind::ViewProjection && !c.has_inverse_pair && MatchesSceneAspect(c.matrix, width, height))
                    found.push_back({i, c});
        }
        r.candidates = static_cast<uint32_t>(found.size());
        const auto admit = [&](const Found& f, Admitted how) {
            r.how = how;
            r.why = NotAdmitted::Admitted;
            r.block = f.block;
            r.candidate = f.c;
            r.relative = IsCameraRelative(f.c.matrix);
            return r;
        };
        if (found.empty()) return r;
        if (have_last_) {
            const Found* pick = nullptr;
            for (const auto& f : found)
                if (ContinuesCamera(last_, f.c.matrix)) { pick = &f; break; }
            // One of the two carries no position (the last camera or the candidate): the same
            // camera is then known by its direction and lens.
            if (!pick)
                for (const auto& f : found)
                    if (IsCameraRelative(f.c.matrix) != last_relative_ && ContinuesView(last_, f.c.matrix)) { pick = &f; break; }
            std::vector<ZoomFollower::View> views(found.size());
            for (size_t i = 0; i < found.size(); ++i) {
                DecomposeViewProjection(found[i].c.matrix, views[i].lens);
                views[i].relative = IsCameraRelative(found[i].c.matrix);
                views[i].draws = blocks[found[i].block].draws;
            }
            const int zoomed = zoom_.Follow(last_, last_relative_, views, pick ? static_cast<int>(pick - found.data()) : -1, frame);
            if (zoomed >= 0) pick = &found[static_cast<size_t>(zoomed)];
            r.zoomed = zoomed >= 0;
            if (pick) {
                zoom_.Took(blocks[pick->block].draws);
                if (IsCameraRelative(pick->c.matrix))
                    for (const auto& f : found)
                        if (f.block == pick->block && IsPositionedTwin(f.c.matrix, pick->c.matrix)) { pick = &f; break; }
                return admit(*pick, Admitted::Continued);
            }
        }
        if (StartClosed(frame)) { r.why = NotAdmitted::InverseGame; return r; }
        const Found& f = found.front(); // the best-ranked block's first candidate, once per frame
        StartSlot slot = blocks[f.block].slot;
        slot.byte_offset = f.c.byte_offset;
        const bool started = start_.Judge(slot, f.c.matrix, frame);
        r.streak = start_.streak();
        if (started) {
            zoom_.Took(blocks[f.block].draws);
            return admit(f, Admitted::Started);
        }
        r.why = NotAdmitted::Waiting;
        return r;
    }

private:
    StartWithoutInverse start_;
    ZoomFollower zoom_;
    VpGeometry last_{};
    bool have_last_ = false, last_relative_ = false, inverse_pairs_ = false, positions_ = false;
    uint64_t pair_frames_ = 0, lone_frames_ = 0, last_pair_frame_ = 0;
};

} // namespace na::camera
