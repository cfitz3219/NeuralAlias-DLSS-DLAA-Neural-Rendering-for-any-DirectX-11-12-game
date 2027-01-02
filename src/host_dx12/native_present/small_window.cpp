#include "host_dx12/native_present/small_window.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace na::native_present::small_window {
namespace {
using L = Limits;
struct Sample { uint64_t t; double fps; double work_ms; bool fg; };
std::mutex g_m;
Status g_s;
bool g_started = false;
uint32_t g_level = UINT32_MAX;      // the level the last frame asked for
uint64_t g_level_at = 0;            // when it changed (settle counts from here)
uint64_t g_last_present = 0;        // the game's last Present
uint64_t g_bucket_at = 0;           // the open one-second bucket
uint32_t g_bucket_frames = 0;
double g_bucket_work = 0.0;
uint32_t g_bucket_work_n = 0;
bool g_bucket_clean = true;         // the whole bucket was play (scene, no menu, settled)
bool g_previous_play = false;       // do not charge the first frame back for time spent away
constexpr uint64_t kMaxPlayGapMs = 250;
std::vector<Sample> g_dlaa;         // DLAA's steady seconds (the last kDlaaWindowMs of play), each with Frame Generation on or off
bool g_fg = false;                  // Frame Generation is on: a level is compared with DLAA's seconds in the same state
double g_display_hz = 0.0;
// Told size and what followed.
bool g_waiting_buffers = false, g_waiting_scene = false;
uint32_t g_real_w = 0, g_real_h = 0, g_buf_w = 0, g_buf_h = 0;
uint64_t g_follow_from = 0;          // every message about the told size is out: the time to follow counts from here (0 = not yet)
uint64_t g_wait_ms = 0;              // play spent waiting for the swap chain, then for the scene, to follow
uint64_t g_restore_at = 0;          // failure: the full-size restore started
bool g_change = false;
uint64_t g_last_small_frame = 0;
bool g_insists[2] = {};              // in a window, in fullscreen: the game goes round asking for its own size there
// (c) The check: the slower run's own seconds, then DLAA's at the same place.
std::vector<double> g_run_fps, g_run_work, g_check_fps, g_check_work;
uint64_t g_check_from = 0;          // the check started
uint64_t g_check_full_at = 0;       // the game is at full size since
uint64_t g_check_not_before = 0;    // a level that passed its check is left alone until then

// What other parts saw since the last frame (0 = nothing, 1 = yes, 2 = no); taken by Frame.
std::atomic<uint32_t> g_saw_aa{0}, g_saw_upscale{0};
std::atomic<bool> g_room{true};
uint64_t g_aa_since = 0, g_aa_last = UINT64_MAX; // first and last observations contradicting the current hold
uint64_t g_no_dlss_ms = 0;                  // (d) play at the small size since the last upscaled frame
uint64_t g_starting_ms = 0;                 // (d) frames without one while DLSS was still starting, all told

bool near_px(uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) <= 2; }
uint32_t norm_level(uint32_t l) { return l == 3 ? 1u : l > 2 ? 2u : l; }

double median(std::vector<double> v)
{
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}
void dlaa_refresh_locked()
{
    std::vector<double> f, w;
    for (const Sample& s : g_dlaa) if (s.fg == g_fg) { f.push_back(s.fps); if (s.work_ms > 0) w.push_back(s.work_ms); }
    g_s.dlaa_fps = median(f);
    g_s.dlaa_work_ms = w.size() * 2 >= f.size() && !w.empty() ? median(w) : 0.0;
}
void end_run_locked() { g_s.slower_ms = 0; g_run_fps.clear(); g_run_work.clear(); }
void end_check_locked()
{
    g_s.checking = false; g_check_from = 0; g_check_full_at = 0;
    g_check_fps.clear(); g_check_work.clear();
    end_run_locked();
}
void fail_locked(Why why, uint64_t now)
{
    if (g_s.verdict == Verdict::Fold) return;
    const uint64_t slower_ms = g_s.slower_ms; // for the log line
    end_check_locked();
    g_s.slower_ms = slower_ms;
    if (why == Why::NotFollowed) g_insists[g_s.fullscreen] = true;
    g_s.verdict = Verdict::Fold;
    g_s.why = why;
    g_s.restoring = true;
    g_restore_at = now;
    g_waiting_buffers = g_waiting_scene = false;
    g_change = true;
}
bool small_level_locked() { return g_level == 1 || g_level == 2; }
bool small_carries_locked() { return g_s.verdict != Verdict::Fold && small_level_locked(); }
bool held_locked() { return g_s.held_game_aa || g_s.held_off; }
bool small_in_use_locked() { return small_carries_locked() && !g_s.checking && !held_locked(); }
bool full_size_locked() { return g_real_w && near_px(g_buf_w, g_real_w) && near_px(g_buf_h, g_real_h); }
// (c) `fps` against DLAA's. Both at the refresh cap: frame rates say nothing; the work time is compared when it is known.
bool slower_locked(double fps, double work, double dlaa_fps, double dlaa_work)
{
    const double cap = g_display_hz > 0 ? g_display_hz * L::kCapShare : 0.0;
    if (cap > 0 && dlaa_fps >= cap && fps >= cap) {
        if (dlaa_work <= 0 || work <= 0) return false;
        fps = 1000.0 / work; dlaa_fps = 1000.0 / dlaa_work;
    }
    return L::kFpsDirection < 0 ? fps <= dlaa_fps - L::kFpsMargin : fps >= dlaa_fps + L::kFpsMargin;
}
// The level is not slower than DLAA here: the small window again, and it is left alone for a while.
void pass_check_locked(uint64_t now)
{
    ++g_s.checks_passed;
    g_check_not_before = now + L::kCheckAgainMs;
    end_check_locked();
    g_level_at = now; // settle first
}
// One clean second of DLAA at the place where the level seemed slower.
void check_second_locked(uint64_t now, double fps, double work)
{
    g_check_fps.push_back(fps);
    if (work > 0) g_check_work.push_back(work);
    if (g_check_fps.size() < L::kCheckSeconds) {
        if (g_check_fps.size() < L::kCheckEnoughSeconds || median(g_check_fps) >= median(g_run_fps)) return;
        g_s.checked_dlaa_fps = median(g_check_fps); g_s.checked_level_fps = median(g_run_fps);
        pass_check_locked(now); // slower at full size than the level was: no need to stay there for the rest
        return;
    }
    const double dlaa = median(g_check_fps), dlaa_work = g_check_work.size() == g_check_fps.size() ? median(g_check_work) : 0.0;
    const double level = median(g_run_fps), level_work = g_run_work.size() == g_run_fps.size() ? median(g_run_work) : 0.0;
    g_s.checked_dlaa_fps = dlaa; g_s.checked_level_fps = level;
    // These seconds are DLAA's newest: what the level is compared with from here on.
    g_dlaa.clear();
    for (double v : g_check_fps) g_dlaa.push_back({now, v, dlaa_work, g_fg});
    dlaa_refresh_locked();
    if (slower_locked(level, level_work, dlaa, dlaa_work)) { g_s.level_fps = level; g_s.level_work_ms = level_work; fail_locked(Why::Slower, now); return; }
    pass_check_locked(now);
}
// The restore is finished when the game's chain is back at full size (or it took too long).
void restore_check_locked(uint64_t now)
{
    if (!g_s.restoring) return;
    if (full_size_locked() || (now > g_restore_at && now - g_restore_at >= L::kRestoreMs)) g_s.restoring = false;
}
Plan plan_locked()
{
    Plan p;
    const uint32_t l = g_level == UINT32_MAX ? 0u : g_level;
    if (l == 0) return p; // DLAA: full size, no Fold
    if (small_in_use_locked()) { p.reduce = true; p.told_scale = LevelScale(l); return p; }
    if (small_carries_locked()) return p; // the check (DLAA at full size for a few seconds) or held at full size: no Fold
    // Fold: only once the game is back at full size.
    p.fold = !g_s.restoring;
    return p;
}
// The game's own anti-aliasing, or NeuralAlias switched off: the full size for as long as it lasts.
void hold_locked(uint64_t now, bool off)
{
    const uint32_t saw = g_saw_aa.exchange(0, std::memory_order_relaxed);
    bool aa = g_s.held_game_aa;
    // Missing pictures cannot establish or clear a hold. Allow intermittent
    // observations, but start over after a gap longer than the debounce window.
    if (saw && (saw == 1) != aa) {
        if (now < g_aa_last || now - g_aa_last > L::kHoldMs) g_aa_since = now;
        g_aa_last = now;
        if (now - g_aa_since >= L::kHoldMs) {
            aa = saw == 1;
            g_aa_last = UINT64_MAX;
        }
    } else if (saw) g_aa_last = UINT64_MAX;
    if (aa == g_s.held_game_aa && off == g_s.held_off) return;
    g_s.held_game_aa = aa; g_s.held_off = off;
    end_check_locked();
    g_waiting_buffers = g_waiting_scene = false; // a newer Told starts them again
    g_no_dlss_ms = 0;
    g_level_at = now; // settle first
    g_bucket_clean = false;
}
// One finished second of frames.
void close_bucket_locked(uint64_t now)
{
    const uint64_t span = now - g_bucket_at;
    if (span == 0) return;
    const double fps = 1000.0 * g_bucket_frames / double(span);
    const double work = g_bucket_work_n ? g_bucket_work / g_bucket_work_n : 0.0;
    const bool clean = g_bucket_clean && g_bucket_frames > 0;
    g_bucket_at = now; g_bucket_frames = 0; g_bucket_work = 0.0; g_bucket_work_n = 0; g_bucket_clean = true;
    if (!clean) return; // loading, menus, settling: neither counted nor breaking a run
    if (g_s.checking) { check_second_locked(now, fps, work); return; }
    g_s.level_fps = fps;
    g_s.level_work_ms = work;
    if (g_level == 0) {
        g_dlaa.push_back({now, fps, work, g_fg});
        while (!g_dlaa.empty() && now - g_dlaa.front().t > L::kDlaaWindowMs) g_dlaa.erase(g_dlaa.begin());
        dlaa_refresh_locked();
        return;
    }
    if (!small_in_use_locked() || g_s.dlaa_fps <= 0.0 || !slower_locked(fps, work, g_s.dlaa_fps, g_s.dlaa_work_ms)) { end_run_locked(); return; }
    g_run_fps.push_back(fps);
    if (work > 0) g_run_work.push_back(work);
    // Discarded buckets freeze the run. Wall time would count menus and loads.
    g_s.slower_ms += span;
    if (g_s.slower_ms <= L::kSustainMs || now < g_check_not_before) return;
    if (const size_t part = g_run_fps.size() / 3;
        part && median({g_run_fps.end() - part, g_run_fps.end()}) >= median({g_run_fps.begin(), g_run_fps.begin() + part}) * L::kRecoveringShare) {
        end_run_locked();
        return;
    }
    if (!g_room.load(std::memory_order_relaxed) && median(g_run_fps) >= g_s.dlaa_fps * L::kCheckAnywayShare) {
        ++g_s.checks_no_room;
        g_check_not_before = now + L::kCheckNoRoomMs;
        end_run_locked();
        return;
    }
    // Slower than DLAA's last rate for long enough. That rate may belong to another place: measure DLAA here.
    g_s.checking = true; ++g_s.checks;
    g_check_from = now; g_check_full_at = 0; g_check_fps.clear(); g_check_work.clear();
    g_waiting_buffers = g_waiting_scene = false;
}
// The refusal does not hold here.
void try_again_locked(uint64_t now)
{
    g_s.verdict = Verdict::Trying;
    g_s.why = Why::None;
    g_s.restoring = false;
    g_s.small_play_ms = 0;
    end_check_locked();
    g_level_at = now; // settle first
    g_change = true;
}
} // namespace

const char* WhyName(Why w)
{
    switch (w) {
    case Why::None: return "none";
    case Why::NoPresent: return "stopped_responding";
    case Why::DeviceRemoved: return "device_removed";
    case Why::NotFollowed: return "window_not_reduced";
    case Why::StaysFull: return "scene_stays_full";
    case Why::Slower: return "slower_than_dlaa";
    case Why::Unavailable: return "route_unavailable";
    case Why::NoDlss: return "dlss_not_running";
    case Why::Unsettled: return "game_keeps_resizing";
    }
    return "?";
}
const char* VerdictName(Verdict v) { return v == Verdict::Kept ? "kept" : v == Verdict::Fold ? "fold" : "trying"; }

double LevelScale(uint32_t level)
{
    const uint32_t l = norm_level(level);
    return l == 1 ? 0.667 : l == 2 ? 0.5 : 1.0;
}

void Reset()
{
    std::lock_guard<std::mutex> lock(g_m);
    g_s = Status{};
    g_insists[0] = g_insists[1] = false;
    g_started = true;
    g_level = UINT32_MAX; g_level_at = 0; g_last_present = 0; g_previous_play = false;
    g_bucket_at = 0; g_bucket_frames = 0; g_bucket_work = 0; g_bucket_work_n = 0; g_bucket_clean = true;
    end_check_locked(); g_check_not_before = 0; g_dlaa.clear(); g_fg = false; g_display_hz = 0;
    g_waiting_buffers = g_waiting_scene = false;
    g_real_w = g_real_h = g_buf_w = g_buf_h = 0;
    g_follow_from = 0; g_wait_ms = 0; g_restore_at = 0; g_change = false; g_last_small_frame = 0;
    g_saw_aa.store(0); g_saw_upscale.store(0); g_aa_since = 0; g_aa_last = UINT64_MAX; g_no_dlss_ms = 0; g_starting_ms = 0;
}

Plan Frame(uint64_t now, uint32_t level, bool scene, bool menu_open, bool fg_on, double work_ms, double display_hz, bool counts, bool off)
{
    std::lock_guard<std::mutex> lock(g_m);
    const uint32_t l = norm_level(level);
    const uint64_t since_last = g_last_present && now > g_last_present ? now - g_last_present : 0;
    g_last_present = now;
    if (display_hz > 0) g_display_hz = display_hz;
    if (l != g_level) {
        if (g_level != UINT32_MAX) ++g_s.changes;
        g_level = l; g_s.level = l; g_level_at = now;
        end_check_locked(); g_check_not_before = 0; // a new choice is measured afresh
        g_waiting_buffers = g_waiting_scene = false; // a newer Told starts them again
        g_no_dlss_ms = 0; g_previous_play = false; g_last_small_frame = 0;
        g_bucket_at = now; g_bucket_frames = 0; g_bucket_work = 0; g_bucket_work_n = 0; g_bucket_clean = true;
    }
    hold_locked(now, off);
    // Frame Generation runs on top of the smaller window (on the full-size picture after the upscale). Its own work is in
    // the game's frame, so a level is compared only with DLAA's seconds in the same Frame Generation state.
    if (fg_on != g_fg) {
        g_fg = fg_on;
        dlaa_refresh_locked();
        end_check_locked();
        g_bucket_clean = false;
    }
    g_s.fg_fold = false;
    restore_check_locked(now);
    // (a)/(b) timers for the size told after this level change.
    // Only frames shown to a player who is playing count: a game that loads, stands still for a second or two to build its
    // pictures anew, or waits behind an open menu has not refused anything.
    if (small_in_use_locked() && g_s.told_at) {
        const uint64_t played = counts && !menu_open && since_last <= kMaxPlayGapMs ? since_last : 0;
        if (g_waiting_buffers) {
            if (g_follow_from) g_wait_ms += played;
            if (g_wait_ms > L::kFollowMs || (now > g_s.told_at && now - g_s.told_at > L::kFollowMaxMs)) fail_locked(Why::NotFollowed, now);
        } else if (g_waiting_scene && g_s.followed_at) {
            if (scene) g_wait_ms += played; // without the game's world on screen its size says nothing
            if (g_wait_ms > L::kStaysFullMs) fail_locked(Why::StaysFull, now);
        }
    }
    // (d) only charge intervals between active frames. A long gap is not evidence of play.
    const bool active = scene && counts && !menu_open;
    const bool continuous = g_previous_play && active && since_last <= kMaxPlayGapMs;
    g_previous_play = active;
    const uint32_t upscale = g_saw_upscale.exchange(0, std::memory_order_relaxed);
    const bool playing = active && g_s.followed_at && !g_waiting_buffers && !g_waiting_scene;
    if (upscale == 1 || !small_in_use_locked()) g_no_dlss_ms = 0;
    else if (upscale == 3 && g_starting_ms < L::kStartingMs) g_starting_ms += since_last; // DLSS is still starting
    else if (upscale && playing && continuous && now >= g_s.followed_at) {
        g_no_dlss_ms += (std::min)(since_last, now - g_s.followed_at);
        if (g_no_dlss_ms >= L::kNoDlssMs) fail_locked(Why::NoDlss, now);
    }
    // (c) the check waits for the full-size picture, and never holds the level up for long.
    if (g_s.checking) {
        if (!g_check_full_at && full_size_locked()) g_check_full_at = now ? now : 1;
        if (now > g_check_from && now - g_check_from >= L::kCheckMaxMs) { end_check_locked(); g_check_not_before = now + L::kCheckAgainMs; g_level_at = now; }
        else if (!g_check_full_at || now - g_check_full_at < L::kCheckSettleMs) g_bucket_clean = false;
    }
    // Frame rate, one bucket per second of play.
    if (!g_bucket_at) g_bucket_at = now;
    const bool settled = now - g_level_at >= L::kSettleMs;
    // DLAA's seconds count with our own menu open too: the player has it open right before choosing a level, and it can only
    // make DLAA look slower, never a level.
    if (since_last > kMaxPlayGapMs || !counts || !scene || (menu_open && g_level != 0) || !settled ||
        g_s.restoring || held_locked() || (small_level_locked() && (g_waiting_buffers || g_waiting_scene))) g_bucket_clean = false;
    ++g_bucket_frames;
    if (work_ms > 0) { g_bucket_work += work_ms; ++g_bucket_work_n; }
    if (now - g_bucket_at >= L::kBucketMs) close_bucket_locked(now);
    // Kept: enough play on the small window with no failure.
    if (playing && small_in_use_locked()) {
        if (g_last_small_frame && now > g_last_small_frame && now - g_last_small_frame <= kMaxPlayGapMs) g_s.small_play_ms += now - g_last_small_frame;
        g_last_small_frame = now;
        if (g_s.verdict == Verdict::Trying && g_s.small_play_ms >= L::kKeptMs) {
            g_s.verdict = Verdict::Kept; g_change = true;
        }
    } else g_last_small_frame = 0;
    return plan_locked();
}

void Buffers(uint64_t now, uint32_t w, uint32_t h, uint32_t real_w, uint32_t real_h)
{
    std::lock_guard<std::mutex> lock(g_m);
    g_buf_w = w; g_buf_h = h;
    if (real_w && real_h) { g_real_w = real_w; g_real_h = real_h; }
    if (g_waiting_buffers && near_px(w, g_s.told_w) && near_px(h, g_s.told_h)) {
        g_waiting_buffers = false;
        g_wait_ms = 0;
        g_s.followed_at = now ? now : 1;
    }
    restore_check_locked(now);
}

void Scene(uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!w || !h || !g_waiting_scene || g_waiting_buffers) return;
    if (near_px(w, g_s.told_w) && near_px(h, g_s.told_h)) g_waiting_scene = false;
}

void AllSent(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!g_follow_from) g_follow_from = now ? now : 1;
}

void Told(uint64_t now, uint32_t w, uint32_t h, bool scene_seen, bool more_messages)
{
    std::lock_guard<std::mutex> lock(g_m);
    g_s.told_w = w; g_s.told_h = h; g_s.told_at = now ? now : 1; g_s.followed_at = 0;
    g_follow_from = more_messages ? 0 : g_s.told_at;
    g_wait_ms = 0;
    const bool smaller = g_real_w && !(near_px(w, g_real_w) && near_px(h, g_real_h));
    const bool there = near_px(g_buf_w, w) && near_px(g_buf_h, h);
    g_waiting_buffers = smaller && !there;
    g_waiting_scene = smaller && scene_seen;
    if (smaller && there) g_s.followed_at = g_s.told_at;
}

void RoomForFullSize(bool enough) { g_room.store(enough, std::memory_order_relaxed); }
void GameAntiAliasing(bool on) { g_saw_aa.store(on ? 1u : 2u, std::memory_order_relaxed); }
void Upscaled(bool made, bool starting) { g_saw_upscale.store(made ? 1u : starting ? 3u : 2u, std::memory_order_relaxed); }

void NotDrawnAtSize(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (small_in_use_locked()) fail_locked(Why::StaysFull, now);
}

void NoDlssHere(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (small_in_use_locked()) fail_locked(Why::NoDlss, now);
}

void KeepsResizing(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!small_in_use_locked()) return;
    g_insists[g_s.fullscreen] = true;
    fail_locked(Why::Unsettled, now);
}

void Fullscreen(uint64_t now, bool on)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (on == g_s.fullscreen) return;
    g_s.fullscreen = on;
    if (g_insists[on]) { fail_locked(Why::Unsettled, now); return; }
    if (g_s.verdict != Verdict::Fold || (g_s.why != Why::Unsettled && g_s.why != Why::NotFollowed)) return;
    try_again_locked(now);
}

void PlaceChanged(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    g_insists[0] = g_insists[1] = false;
    if (g_s.verdict != Verdict::Fold) return;
    if (g_s.why == Why::Unsettled || g_s.why == Why::NotFollowed || g_s.why == Why::StaysFull || g_s.why == Why::NoDlss) try_again_locked(now);
}

void DeviceLost(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (small_in_use_locked()) fail_locked(Why::DeviceRemoved, now);
}

void Poll(uint64_t now, bool visible, bool focused)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!g_started || !g_last_present) return;
    if (!visible || !focused) { g_last_present = now; return; } // minimized or in the background: no judgement
    // Only around a size change of ours: a loading screen that holds Present for seconds is the game's own.
    const bool after_told = g_s.told_at && g_last_present >= g_s.told_at && g_last_present - g_s.told_at < L::kResponseWindowMs;
    if (small_in_use_locked() && after_told && now > g_last_present && now - g_last_present > L::kNoPresentMs) fail_locked(Why::NoPresent, now);
    restore_check_locked(now);
}

void Unavailable(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    fail_locked(Why::Unavailable, now);
}

Plan Current() { std::lock_guard<std::mutex> lock(g_m); return plan_locked(); }
Status Get() { std::lock_guard<std::mutex> lock(g_m); return g_s; }

bool TakeVerdictChange(Verdict& v, Why& why)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!g_change) return false;
    g_change = false;
    v = g_s.verdict; why = g_s.why;
    return true;
}

double MedianForTest(const double* v, uint32_t n) { return median(std::vector<double>(v, v + n)); }
} // namespace na::native_present::small_window
