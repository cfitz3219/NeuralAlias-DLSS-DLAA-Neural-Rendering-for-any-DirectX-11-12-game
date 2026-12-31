// Render-small changeover controller.
// Pure state, no Windows calls: the caller (overlay, presenter, J2) feeds events and carries out
// the returned action through size_spoof / presenter. One pending change at a time:
//
//   Choose(target)  -> Ask(target)            game is sent the virtual resize (size_spoof token)
//   Allocated(size) <- presenter proxies       the game rebuilt; buffers have their real size now
//   Observe(scene)  <- J2 selected scene size  per present, at most one sample; UNKNOWN is skipped
//   3 fresh matches after the allocation        -> Commit (applied size/mode, mip bias, status)
//   known contradiction (kContradict in a row) -> Restore (ask for the last applied size again)
//   timeout without allocation                 -> Ignored (advertisement rolls back; nothing rebuilt)
//   timeout after allocation, unconfirmed      -> Restore
//   full size (asked for, or a size the game chose by itself): kept in every case (Commit), never asked back
// A newer Choose supersedes the pending one; a late event for an old token is ignored.
#pragma once
#include <cstdint>

namespace na::native_present::ctl {
struct Extent { uint32_t w = 0, h = 0; };
inline bool Same(Extent a, Extent b) { return a.w == b.w && a.h == b.h; }
enum class Phase : uint32_t { Idle, Asked, Allocated, Restoring };
enum class Outcome : uint32_t { None, Committed, Ignored, Restored, Superseded, Contradicted };
enum class ActionKind : uint32_t { None, Ask, Commit, Ignored, Restore };
struct Action {
    ActionKind kind = ActionKind::None;
    Extent size{};      // Ask/Restore: the size to ask for; Commit: the applied size
    float scale = 1.f;  // Commit: the applied mode's scale (1 = native DLAA)
};
struct Status {
    Extent output{}, applied{}, buffers{}, target{};
    float applied_scale = 1.f, target_scale = 1.f;
    Phase phase = Phase::Idle;
    Outcome last = Outcome::None;
    uint64_t token = 0, alloc_generation = 0;
    uint32_t matches = 0, contradictions = 0;
    // A game may draw its world larger or smaller than its picture (its own resolution scale). Measured from steady pictures
    // before a change; {0,0} = not known. The world follows when it keeps that proportion to the new picture.
    Extent base_canvas{}, base_scene{};
    bool by_proportion = false; // the last match was of that kind: the world is not the size of the picture
    bool ours = false;  // the buffers are at a smaller size the game was asked for: it did not choose that
    Extent insists{};   // the size the game asked for itself in place of the target: the buffers it got are ours, not its answer
    uint64_t commits = 0, ignored = 0, restores = 0, superseded = 0;
};

constexpr uint32_t kAlign = 16;         // a game rounds its picture sizes to 8 or 16 pixels
constexpr uint32_t kMatches = 3;        // fresh matching scene samples after the allocation
constexpr uint32_t kContradict = 30;    // known different samples in a row after the allocation
constexpr uint64_t kContradictMs = 2500; // and for this long: the smaller window's own judge (2 s) decides first
constexpr uint64_t kTimeoutMs = 5000;

// Boot / output recreation: native buffers, nothing pending. applied = buffers.
void Reset(Extent output, Extent buffers, float applied_scale);
// The user's mode (or native DLAA: scale 1, target = output). Returns Ask when the game must be
// asked; None when it is already applied/pending at that size. Supersedes a pending change.
// revalidate: display mode changed at the same extent; ask again and require
// new submitted scene observations instead of reusing the old applied result.
Action Choose(Extent target, float scale, uint64_t now_ms, bool revalidate = false);
// The size_spoof token for the Ask just carried out (0 = posting failed: the change is dropped).
void Asked(uint64_t token, uint64_t now_ms);
// The presenter allocated the game's buffers at this size (inside the game's ResizeBuffers/GetBuffer).
void Allocated(Extent buffers, uint64_t now_ms);
// Inside the game's own ResizeBuffers, before Allocated: the size it asks for ({0,0} = as large as its window). A game told a
// smaller size that asks for another one has not followed, although the buffers it is given have the size told; the same
// for one told full size that asks for a smaller size of ours. Only its scene, seen at the target, says otherwise. True then.
bool GameAsked(Extent asked);
// On the way back to full size: the smaller size of ours the game just asked for once more, a late answer. It draws at that size
// until it asks again, so its buffers get it and the picture still fills the screen. {0,0} otherwise.
Extent LateAnswer();
// The size of the picture this scene belongs to: the target when the scene keeps its measured proportion to it, else the scene's own.
Extent PictureOf(Extent scene);
inline bool Insisting(const Status& s) { return s.insists.w && s.insists.h; }
// The game had taken the smaller size, and now names another one by itself: its saved resolution, looked at again after a menu
// or a loading screen. Within 16 pixels it only rounds; a size of ours from before is a late answer. True as soon as its
// buffers have the smaller size, before its scene confirmed it: buffers left small then stay small under a game that has asked.
bool TakesBack(Extent asked);
// It follows with a size within 16 pixels of the one told, and that one is told instead (size_spoof AdoptRounding). True when
// the change under way now has it for its target.
bool Rounded(Extent asked);
// It gets the size it names: a change its scene had not confirmed yet is over. Before Allocated.
void GivenBack();
// One scene sample per present: the J2-selected scene colour size, or {0,0} for UNKNOWN.
void Observe(Extent scene);
// Nothing of ours is at work: the game is at its own size and was not asked for another one.
inline bool AtOwnSize(const Status& s) { return s.applied_scale >= 1.f && s.target_scale >= 1.f && !s.ours; }
// Full size was asked back and the game stayed at the smaller size: it has to be asked again, or it stays small for good.
// Only while the player wants full size: a level in use looks the same.
inline bool LeftSmall(const Status& s) { return s.ours && s.phase == Phase::Idle; }
// Once per present, after Observe: commit / timeout decisions.
Action Tick(uint64_t now_ms);
Status Get();
// This size (within the two pixels a game rounds by) was one of ours, and the game has not been at its own size since. A
// player's 2560x1440 on a 4K screen is two thirds of it as well, so the fraction alone says nothing.
bool AskedSmall(Extent size);
// The buffers the presenter should create for the game now (applied unless a delivered change).
Extent AllocationSize();
} // namespace na::native_present::ctl
