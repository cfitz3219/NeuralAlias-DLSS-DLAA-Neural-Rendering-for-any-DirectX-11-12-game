// Smaller-window upscaling: the fallback judge (2026-12-20).
//
// Quality and Performance are made by telling the game a smaller screen: it draws its whole frame
// small and DLSS upscales it to the monitor at Present. When that route fails for a game, the
// level falls back to the Fold until the game is closed. Pure state, no Windows calls, the same for DX11 and DX12:
// the caller feeds what the route sees and carries out the answer (told size, Fold on/off).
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
//  (d) DLSS does not run on the small picture: the game's world is drawn at the small size, yet for kNoDlssMs of play no
//      frame was upscaled (a picture format DLSS cannot take, an effect that will not start). Stretching it would leave
//      the player a blurred picture for good.
// Held, not failed: while the game's own anti-aliasing is on (DLSS cannot run then) or the player has switched NeuralAlias
// off, the game gets its full size back. The level returns by itself afterwards.
// Fold is switched on only after the full-size restore has finished (the game's swap chain is
// back at full size, or kRestoreMs passed), so the two are never on at once. Once on the Fold it
// stays there (no flapping). Frame Generation runs on top of the small window (on the full-size picture after the
// upscale); a level is then compared with DLAA's seconds that had Frame Generation in the same state.
#pragma once
#include <cstddef>
#include <cstdint>

namespace na::native_present::small_window {

// The verdict holds until the game is closed, never longer (Cort, 2026-12-20): what made a level fail may be gone at the next
// start. Builds of 2026-12-20 wrote it into the Referee's memory (present.small_window.*); those rows are not read.

// Every limit of the fallback in one place.
struct Limits {
    // (c) direction: -1 = fails when the level is SLOWER than DLAA by the margin (Cort, 2026-12-20
    // 12:27 AM PT: "Thats what I meant", to "7 fps below DLAA's last frame rate for more than 10 s").
    static constexpr int kFpsDirection = -1;
    static constexpr double kFpsMargin = 7.0;          // frames per second
    static constexpr uint64_t kSustainMs = 10000;      // (c) how long it must last
    // (c) DLAA's last rate may come from a lighter place in the game. So a level that seems slower is not given up at once:
    // the game goes to full size (as it would for the Fold), DLAA is measured right there, and only that rate decides.
    static constexpr uint64_t kCheckSettleMs = 2000;   // not counted after the game is at full size
    static constexpr size_t kCheckSeconds = 4;         // DLAA's seconds of play measured for the check
    // After a stumble (a switch that overfilled the card) a level comes back over many seconds. While it does, its rate says
    // nothing about the level: the last seconds of the run this much faster than its first ones start the run anew.
    static constexpr double kRecoveringShare = 1.15;
    static constexpr size_t kCheckEnoughSeconds = 2;   // DLAA no faster than the level in these already: the level stays, at once
    static constexpr uint64_t kCheckMaxMs = 12000;     // no answer by then (a menu, loading): back to the small window
    // Full size needs what the level saved. Where the graphics card has no room for that, the check itself would slow the
    // game to a crawl, and Windows moves its textures back only slowly: it waits, unless the level runs at less than half
    // DLAA's rate (then something is wrong with it, and full size is worth the try).
    static constexpr double kCheckAnywayShare = 0.5;
    static constexpr uint64_t kCheckNoRoomMs = 30000;  // asked again after this
    static constexpr uint64_t kCheckAgainMs = 300000;  // after a level passed its check, the next one not before this
    static constexpr uint64_t kSettleMs = 5000;        // not counted after a level change
    static constexpr uint64_t kDlaaWindowMs = 10000;   // DLAA's steady rate: the median of this much play
    static constexpr uint64_t kBucketMs = 1000;        // frame rate measured per second of play
    static constexpr uint64_t kNoPresentMs = 3000;     // (a) no Present while visible and focused,
    static constexpr uint64_t kResponseWindowMs = 10000; //   counted within this long after a told size change
    static constexpr uint64_t kFollowMs = 2000;        // (a) play without the swap chain following, once the game has taken every message
    static constexpr uint64_t kFollowMaxMs = 12000;    // (a) loading, standing still and an open menu do not count, this long at most in all
    static constexpr uint64_t kSecondMessageMs = 500;  // the display change first; the resize message this much later if not followed
    static constexpr uint64_t kStaysFullMs = 2000;     // (b) swap chain followed, play with the scene still full
    static constexpr uint64_t kNoDlssMs = 5000;        // (d) play at the small size without one upscaled frame
    static constexpr uint64_t kStartingMs = 30000;     // (d) not counted while DLSS is still being started, this long at most in all
    static constexpr uint64_t kHoldMs = 500;           // the game's anti-aliasing seen (or gone) this long before the size changes
    static constexpr uint64_t kRestoreMs = 4000;       // restore to full size before the Fold, at most
    static constexpr double kCapShare = 0.98;          // "at the refresh cap": rate >= this share of the refresh
    static constexpr uint64_t kKeptMs = 60000;         // this much play on the small window = "kept" is logged
};

enum class Verdict : uint32_t { Trying, Kept, Fold };
enum class Why : uint32_t {
    None, NoPresent, DeviceRemoved, NotFollowed, StaysFull, Slower, Unavailable, NoDlss, Unsettled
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
    bool checking = false;         // (c) seems slower: DLAA is being measured at the same place
    uint32_t checks = 0, checks_passed = 0; // (c) how often that happened, and how often the level was not slower after all
    uint32_t checks_no_room = 0;   // (c) how often it was put off because the card's memory had no room for full size
    double checked_dlaa_fps = 0.0, checked_level_fps = 0.0; // the last finished check's two rates
    bool held_game_aa = false;     // full size while the game's own anti-aliasing is on
    bool held_off = false;         // full size while the player has NeuralAlias switched off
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
    bool fullscreen = false;       // the game is in its fullscreen now
};

// Boot: every start of the game tries the smaller window.
void Reset();
// Optional per-API fraction for a level (default 1, 0.667, 0.5).
double LevelScale(uint32_t level);

// Once per game Present (the game's thread). level: the menu's level (0/1/2, 3 = Balanced reads as 1).
// scene: a picture of the game's world was drawn this frame (not loading, not a menu).
// menu_open: our own menu is open. fg_on: Frame Generation is on.
// work_ms: the game thread's work this frame without waits (0 = not known). display_hz: the refresh (0 = unknown).
// counts: NeuralAlias is on and the player is at the game; any other frame says nothing about DLAA or a level.
// off: NeuralAlias is switched off, by the player or for the Loupe's picture without it: the game's own full size.
Plan Frame(uint64_t now_ms, uint32_t level, bool scene, bool menu_open, bool fg_on, double work_ms, double display_hz, bool counts = true, bool off = false);
// Whether the graphics card has room for what full size needs beside what is in use now. Any thread; yes until told otherwise.
void RoomForFullSize(bool enough);
// The scene handed over has several samples per pixel (the game's own anti-aliasing), or it has one. Any thread.
void GameAntiAliasing(bool on);
// Once per Present that shows the small picture: DLSS (or FSR) made the full-size one, or it had to be stretched or repeated.
void Upscaled(bool made, bool starting = false); // starting: DLSS is still being started (core/first_setup.hpp)
// The game's swap chain holds this size now (after create/resize). real: the full screen size.
void Buffers(uint64_t now_ms, uint32_t w, uint32_t h, uint32_t real_w, uint32_t real_h);
// The size of the game's scene picture this frame (0 = not known on this route).
void Scene(uint32_t w, uint32_t h);
// The caller told the game this size (after a level change), at now_ms. scene_seen: the route reports
// the scene's size through Scene() (only then can (b) judge it).
// more_messages: another message about this size is still to be sent; the time to follow counts from AllSent.
void Told(uint64_t now_ms, uint32_t w, uint32_t h, bool scene_seen = true, bool more_messages = false);
// The game has taken the last message about the told size.
void AllSent(uint64_t now_ms);
// The changeover gave the told size up: the buffers followed, the game's world was drawn at another size.
void NotDrawnAtSize(uint64_t now_ms);
// The game follows, but its world is not the size of the picture it is told, and DLSS at Present takes only one of that size.
void NoDlssHere(uint64_t now_ms);
// Another window or another real monitor: what was refused before says nothing about this one.
void PlaceChanged(uint64_t now_ms);
// The game rebuilds its buffers on every picture at the told size (native_present/resize_loop.hpp).
void KeepsResizing(uint64_t now_ms);
// Once per Present: whether the game is in its fullscreen (one we only pretend). There many games insist on the size saved
// in their own settings; in a window or borderless they take the window's. So that one refusal holds for the state it was
// met in: in the other one the smaller window is tried, and back in this one the Fold carries the level without a new try.
void Fullscreen(uint64_t now_ms, bool on);
// The device was removed or hung.
void DeviceLost(uint64_t now_ms);
// Watchdog, from any other thread every few hundred ms: visible = not minimized; focused = foreground.
void Poll(uint64_t now_ms, bool visible, bool focused);
// The route could not start at all (no presenter, no DLSS): Fold from now.
void Unavailable(uint64_t now_ms);

// Plan without a new frame (for the level-window thread).
Plan Current();
Status Get();
// One verdict change to log (cleared on read): true when there is one.
bool TakeVerdictChange(Verdict& v, Why& why);

// Test only: the pure median used for DLAA's steady rate.
double MedianForTest(const double* v, uint32_t n);
} // namespace na::native_present::small_window
