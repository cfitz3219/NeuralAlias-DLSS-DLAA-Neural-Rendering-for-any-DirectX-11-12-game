#include "host_dx12/native_present/small_window.hpp"
#include <algorithm>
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
uint64_t g_slower_since = 0;        // (c): first slower bucket of the current run (0 = none)
std::vector<Sample> g_dlaa;         // DLAA's steady seconds (the last kDlaaWindowMs of play), each with Frame Generation on or off
bool g_fg = false;                  // Frame Generation is on: a level is compared with DLAA's seconds in the same state
double g_display_hz = 0.0;
// Told size and what followed.
bool g_waiting_buffers = false, g_waiting_scene = false;
uint32_t g_real_w = 0, g_real_h = 0, g_buf_w = 0, g_buf_h = 0;
uint64_t g_follow_from = 0;          // every message about the told size is out: the time to follow counts from here (0 = not yet)
uint64_t g_restore_at = 0;          // failure: the full-size restore started
bool g_change = false, g_change_remember = false;
uint64_t g_last_small_frame = 0;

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
void fail_locked(Why why, uint64_t now)
{
    if (g_s.verdict == Verdict::Fold) return;
    g_s.verdict = Verdict::Fold;
    g_s.why = why;
    g_s.restoring = true;
    g_restore_at = now;
    g_waiting_buffers = g_waiting_scene = false;
    g_change = true;
    g_change_remember = why != Why::Unavailable && why != Why::Remembered;
}
bool small_level_locked() { return g_level == 1 || g_level == 2; }
bool small_in_use_locked() { return g_s.verdict != Verdict::Fold && small_level_locked(); }
// The restore is finished when the game's chain is back at full size (or it took too long).
void restore_check_locked(uint64_t now)
{
    if (!g_s.restoring) return;
    const bool full = g_real_w && near_px(g_buf_w, g_real_w) && near_px(g_buf_h, g_real_h);
    if (full || (now > g_restore_at && now - g_restore_at >= L::kRestoreMs)) g_s.restoring = false;
}
Plan plan_locked()
{
    Plan p;
    const uint32_t l = g_level == UINT32_MAX ? 0u : g_level;
    if (l == 0) return p; // DLAA: full size, no Fold
    if (small_in_use_locked()) { p.reduce = true; p.told_scale = LevelScale(l); return p; }
    // Fold: only once the game is back at full size.
    p.fold = !g_s.restoring;
    return p;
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
    g_s.level_fps = fps;
    g_s.level_work_ms = work;
    if (g_level == 0) {
        g_dlaa.push_back({now, fps, work, g_fg});
        while (!g_dlaa.empty() && now - g_dlaa.front().t > L::kDlaaWindowMs) g_dlaa.erase(g_dlaa.begin());
        dlaa_refresh_locked();
        return;
    }
    if (!small_in_use_locked() || g_s.dlaa_fps <= 0.0) { g_slower_since = 0; g_s.slower_ms = 0; return; }
    // Both at the refresh cap: frame rates say nothing; compare the work time when it is known.
    const double cap = g_display_hz > 0 ? g_display_hz * L::kCapShare : 0.0;
    bool slower = false;
    if (cap > 0 && g_s.dlaa_fps >= cap && fps >= cap) {
        if (g_s.dlaa_work_ms > 0 && work > 0) {
            const double dlaa_rate = 1000.0 / g_s.dlaa_work_ms, level_rate = 1000.0 / work;
            slower = L::kFpsDirection < 0 ? level_rate <= dlaa_rate - L::kFpsMargin : level_rate >= dlaa_rate + L::kFpsMargin;
        }
    } else {
        slower = L::kFpsDirection < 0 ? fps <= g_s.dlaa_fps - L::kFpsMargin : fps >= g_s.dlaa_fps + L::kFpsMargin;
    }
    if (!slower) { g_slower_since = 0; g_s.slower_ms = 0; return; }
    if (!g_slower_since) g_slower_since = now - span;
    g_s.slower_ms = now - g_slower_since;
    if (g_s.slower_ms > L::kSustainMs) fail_locked(Why::Slower, now);
}
} // namespace

const char* WhyName(Why w)
{
    switch (w) {
    case Why::None: return "none";
    case Why::Remembered: return "remembered";
    case Why::NoPresent: return "stopped_responding";
    case Why::DeviceRemoved: return "device_removed";
    case Why::NotFollowed: return "window_not_reduced";
    case Why::StaysFull: return "scene_stays_full";
    case Why::Slower: return "slower_than_dlaa";
    case Why::Unavailable: return "route_unavailable";
    }
    return "?";
}
const char* VerdictName(Verdict v) { return v == Verdict::Kept ? "kept" : v == Verdict::Fold ? "fold" : "trying"; }

double LevelScale(uint32_t level)
{
    const uint32_t l = norm_level(level);
    return l == 1 ? 0.667 : l == 2 ? 0.5 : 1.0;
}

void Reset(bool remembered_fold)
{
    std::lock_guard<std::mutex> lock(g_m);
    g_s = Status{};
    g_started = true;
    g_level = UINT32_MAX; g_level_at = 0; g_last_present = 0;
    g_bucket_at = 0; g_bucket_frames = 0; g_bucket_work = 0; g_bucket_work_n = 0; g_bucket_clean = true;
    g_slower_since = 0; g_dlaa.clear(); g_fg = false; g_display_hz = 0;
    g_waiting_buffers = g_waiting_scene = false;
    g_real_w = g_real_h = g_buf_w = g_buf_h = 0;
    g_follow_from = 0; g_restore_at = 0; g_change = false; g_change_remember = false; g_last_small_frame = 0;
    if (remembered_fold) { g_s.verdict = Verdict::Fold; g_s.why = Why::Remembered; g_change = true; }
}

Plan Frame(uint64_t now, uint32_t level, bool scene, bool menu_open, bool fg_on, double work_ms, double display_hz)
{
    std::lock_guard<std::mutex> lock(g_m);
    const uint32_t l = norm_level(level);
    g_last_present = now;
    if (display_hz > 0) g_display_hz = display_hz;
    if (l != g_level) {
        if (g_level != UINT32_MAX) ++g_s.changes;
        g_level = l; g_s.level = l; g_level_at = now;
        g_slower_since = 0; g_s.slower_ms = 0;
        g_waiting_buffers = g_waiting_scene = false; // a newer Told starts them again
        g_bucket_at = now; g_bucket_frames = 0; g_bucket_work = 0; g_bucket_work_n = 0; g_bucket_clean = true;
    }
    // Frame Generation runs on top of the smaller window (on the full-size picture after the upscale). Its own work is in
    // the game's frame, so a level is compared only with DLAA's seconds in the same Frame Generation state.
    if (fg_on != g_fg) {
        g_fg = fg_on;
        dlaa_refresh_locked();
        g_slower_since = 0; g_s.slower_ms = 0;
        g_bucket_clean = false;
    }
    g_s.fg_fold = false;
    restore_check_locked(now);
    // (a)/(b) timers for the size told after this level change.
    if (small_in_use_locked() && g_s.told_at) {
        if (g_waiting_buffers && g_follow_from && now > g_follow_from && now - g_follow_from > L::kFollowMs) fail_locked(Why::NotFollowed, now);
        else if (g_waiting_scene && g_s.followed_at && now > g_s.followed_at && now - g_s.followed_at > L::kStaysFullMs)
            fail_locked(Why::StaysFull, now);
    }
    // Frame rate, one bucket per second of play.
    if (!g_bucket_at) g_bucket_at = now;
    const bool settled = now - g_level_at >= L::kSettleMs;
    if (!scene || menu_open || !settled || g_s.restoring || (small_level_locked() && g_waiting_buffers)) g_bucket_clean = false;
    ++g_bucket_frames;
    if (work_ms > 0) { g_bucket_work += work_ms; ++g_bucket_work_n; }
    if (now - g_bucket_at >= L::kBucketMs) close_bucket_locked(now);
    // Kept: enough play on the small window with no failure.
    if (small_in_use_locked() && scene && !menu_open) {
        if (g_last_small_frame && now > g_last_small_frame && now - g_last_small_frame < 250) g_s.small_play_ms += now - g_last_small_frame;
        g_last_small_frame = now;
        if (g_s.verdict == Verdict::Trying && g_s.small_play_ms >= L::kKeptMs) {
            g_s.verdict = Verdict::Kept; g_change = true; g_change_remember = true;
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
    const bool smaller = g_real_w && !(near_px(w, g_real_w) && near_px(h, g_real_h));
    const bool there = near_px(g_buf_w, w) && near_px(g_buf_h, h);
    g_waiting_buffers = smaller && !there;
    g_waiting_scene = smaller && scene_seen;
    if (smaller && there) g_s.followed_at = g_s.told_at;
}

void NotDrawnAtSize(uint64_t now)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (small_in_use_locked()) fail_locked(Why::StaysFull, now);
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

bool TakeVerdictChange(Verdict& v, Why& why, bool& remember)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!g_change) return false;
    g_change = false;
    v = g_s.verdict; why = g_s.why; remember = g_change_remember;
    g_change_remember = false;
    return true;
}

double MedianForTest(const double* v, uint32_t n) { return median(std::vector<double>(v, v + n)); }
} // namespace na::native_present::small_window
