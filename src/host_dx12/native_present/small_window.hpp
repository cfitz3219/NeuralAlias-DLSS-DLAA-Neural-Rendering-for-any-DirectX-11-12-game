// Smaller-window upscaling: the fallback judge (2026-12-20).
//
// Quality and Performance are made by telling the game a smaller screen: it draws its whole frame
// small and DLSS upscales it to the monitor at Present. When that route fails for a game, the
// level falls back to the Fold for good. Pure state, no Windows calls, the same for DX11 and DX12:
// the caller feeds what the route sees and carries out the answer (told size, Fold on/off) and
// keeps the verdict in the Referee's memory (a "fold" row makes the next start begin on the Fold;
// deleting that row tries the small window again).
//
// It fails when, while the small window is in use:
//  (a) something stops responding: no game Present for kNoPresentMs while the game is neither
//      minimized nor in the background (within kResponseWindowMs of a size we told it: a loading
//      screen that holds Present is the game's own), or the device is removed or hung, or a told size is not
//      FOLLOWED by the game's swap chain within kFollowMs;
//  (b) the window does not reduce: the swap chain followed but the scene stays full size for
//      kStaysFullMs (only when the route can see the scene's size);
//  (c) the level is slower than DLAA: its game frame rate stays at least kFpsMargin below DLAA's
//      last steady frame rate (median of DLAA's last kDlaaWindowMs of play) for more than
//      kSustainMs. Loading, menus and the first kSettleMs after any level change are not counted.
//      When DLAA and the level both sit at the screen's refresh cap the frame rates say nothing;
//      then the game-thread work time (frame time minus the time spent waiting) is compared the
//      same way, if the caller gives it.
// Fold is switched on only after the full-size restore has finished (the game's swap chain is
// back at full size, or kRestoreMs passed), so the two are never on at once. Once on the Fold it
// stays there (no flapping). Frame Generation runs on top of the small window (on the full-size picture after the
// upscale); a level is then compared with DLAA's seconds that had Frame Generation in the same state.
#pragma once
#include <cstdint>

namespace na::native_present::small_window {

// The verdict's rows in the Referee's memory. The number goes up when the way a game is told its size changes: a
// verdict reached by an older way says nothing about the new one and is not read. v1 (no number, until 2026-12-20):
// a resize message only, and games were let into exclusive fullscreen. v2 (one build of 2026-12-20): judged while the
// player was in another program too, with a minimized window's size.
inline constexpr const char* kFoldRow = "present.small_window.fold.v3";
inline constexpr const char* kKeptRow = "present.small_window.kept.v3";
inline constexpr const char* kOldFoldRows[] = {"present.small_window.fold", "present.small_window.fold.v2"};

// Every limit of the fallback in one place.
struct Limits {
    // (c) direction: -1 = fails when the level is SLOWER than DLAA by the margin (Cort, 2026-12-20
    // 12:27 AM PT: "Thats what I meant", to "7 fps below DLAA's last frame rate for more than 10 s").
    static constexpr int kFpsDirection = -1;
    static constexpr double kFpsMargin = 7.0;          // frames per second
    static constexpr uint64_t kSustainMs = 10000;      // (c) how long it must last
    static constexpr uint64_t kSettleMs = 5000;        // not counted after a level change
    static constexpr uint64_t kDlaaWindowMs = 10000;   // DLAA's steady rate: the median of this much play
    static constexpr uint64_t kBucketMs = 1000;        // frame rate measured per second of play
    static constexpr uint64_t kNoPresentMs = 3000;     // (a) no Present while visible and focused,
    static constexpr uint64_t kResponseWindowMs = 10000; //   counted within this long after a told size change
    static constexpr uint64_t kFollowMs = 2000;        // (a) told size not followed by the swap chain, once every message is sent
    static constexpr uint64_t kSecondMessageMs = 500;  // the display change first; the resize message this much later if not followed
    static constexpr uint64_t kStaysFullMs = 2000;     // (b) swap chain followed, scene still full
    static constexpr uint64_t kRestoreMs = 4000;       // restore to full size before the Fold, at most
    static constexpr double kCapShare = 0.98;          // "at the refresh cap": rate >= this share of the refresh
    static constexpr uint64_t kKeptMs = 60000;         // this much play on the small window = "kept" is written
};

enum class Verdict : uint32_t { Trying, Kept, Fold };
enum class Why : uint32_t {
    None, Remembered, NoPresent, DeviceRemoved, NotFollowed, StaysFull, Slower, Unavailable
};
const char* WhyName(Why w);
const char* VerdictName(Verdict v);

// What the caller does now.
struct Plan {
    double told_scale = 1.0;  // the size the game is told, as a fraction of the real screen (1 = full)
    bool fold = false;        // the Fold carries this level (j2 fold mode = the level)
    bool reduce = false;      // the small window carries this level (Present-time DLSS)
};

struct Status {
    Verdict verdict = Verdict::Trying;
    Why why = Why::None;
    uint32_t level = 0;            // 0 DLAA, 1 Quality, 2 Performance (Balanced reads as Quality)
    bool restoring = false;        // failed: going back to full size before the Fold
    bool fg_fold = false;          // always false: Frame Generation runs on top of the smaller window (kept for the status line)
    double dlaa_fps = 0.0;         // DLAA's steady frame rate (median), 0 = not measured yet
    double dlaa_work_ms = 0.0;     // DLAA's game-thread work time (median), 0 = not given
    double level_fps = 0.0;        // the last whole second of play at this level
    double level_work_ms = 0.0;
    uint64_t slower_ms = 0;        // (c) how long it has been slower so far
    uint64_t told_at = 0, followed_at = 0;
    uint32_t told_w = 0, told_h = 0;
    uint64_t changes = 0;          // level changes seen
    uint64_t small_play_ms = 0;    // play on the small window (for Kept)
    bool kept_noted = false;
};

// Boot: what the Referee remembers for this game install (true = a "fold" row exists).
void Reset(bool remembered_fold);
// Optional per-API fraction for a level (default 1, 0.667, 0.5).
double LevelScale(uint32_t level);

// Once per game Present (the game's thread). level: the menu's level (0/1/2, 3 = Balanced reads as 1).
// scene: a picture of the game's world was drawn this frame (not loading, not a menu).
// menu_open: our own menu is open. fg_on: Frame Generation is on.
// work_ms: the game thread's work this frame without waits (0 = not known). display_hz: the refresh (0 = unknown).
Plan Frame(uint64_t now_ms, uint32_t level, bool scene, bool menu_open, bool fg_on, double work_ms, double display_hz);
// The game's swap chain holds this size now (after create/resize). real: the full screen size.
void Buffers(uint64_t now_ms, uint32_t w, uint32_t h, uint32_t real_w, uint32_t real_h);
// The size of the game's scene picture this frame (0 = not known on this route).
void Scene(uint32_t w, uint32_t h);
// The caller told the game this size (after a level change), at now_ms. scene_seen: the route reports
// the scene's size through Scene() (only then can (b) judge it).
// more_messages: another message about this size is still to be sent; the time to follow counts from AllSent.
void Told(uint64_t now_ms, uint32_t w, uint32_t h, bool scene_seen = true, bool more_messages = false);
// The last message about the told size has been sent.
void AllSent(uint64_t now_ms);
// The changeover gave the told size up: the buffers followed, the game's world was drawn at another size.
void NotDrawnAtSize(uint64_t now_ms);
// The device was removed or hung.
void DeviceLost(uint64_t now_ms);
// Watchdog, from any other thread every few hundred ms: visible = not minimized; focused = foreground.
void Poll(uint64_t now_ms, bool visible, bool focused);
// The route could not start at all (no presenter, no DLSS): Fold from now, not remembered.
void Unavailable(uint64_t now_ms);

// Plan without a new frame (for the level-window thread).
Plan Current();
Status Get();
// One verdict change to log and to remember (cleared on read): true when there is one.
bool TakeVerdictChange(Verdict& v, Why& why, bool& remember);

// Test only: the pure median used for DLAA's steady rate.
double MedianForTest(const double* v, uint32_t n);
} // namespace na::native_present::small_window
