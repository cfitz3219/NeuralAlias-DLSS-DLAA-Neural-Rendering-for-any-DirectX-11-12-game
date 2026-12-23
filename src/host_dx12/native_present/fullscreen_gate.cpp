#include "host_dx12/native_present/fullscreen_gate.hpp"
#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/native_present/size_probe.hpp"
#include "host_dx12/diag/event_log.hpp"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <mutex>

namespace na::native_present::gate {
namespace {
struct Target { uint32_t w = 0, h = 0; uint64_t count = 0, last = 0; };
constexpr int kTargets = 24;
std::mutex g_m;
Target g_targets[kTargets];
uint64_t g_targets_other = 0;
uint32_t g_buf_w = 0, g_buf_h = 0;
uint64_t g_buf_tick = 0, g_buf_changes = 0;
char g_buf_how[24] = {};
std::atomic<bool> g_active{false}, g_fake{false};
std::atomic<bool> g_borderless{false};
std::atomic<double> g_scale{0.0};
double g_start_scale = 0.0, g_live_scale = 0.0;
std::atomic<uint64_t> g_frames{0}, g_fake_calls{0};
uint64_t g_start_tick = 0;
wchar_t g_path[MAX_PATH] = {};
char g_verdict[160] = "waiting for the game to draw";
bool g_window_before = false;
std::atomic<bool> g_levels{false};             // level window test instead of the live tries
std::atomic<uint32_t> g_level_asked{UINT32_MAX}; // the menu's level (NoteLevel); none yet = MAX

uint64_t now() { return GetTickCount64(); }
bool close_to(uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) <= 2; }
Size of(Size out, double f) {
    return {static_cast<UINT>((std::max)(1L, static_cast<LONG>(std::lround(out.w * f)))),
            static_cast<UINT>((std::max)(1L, static_cast<LONG>(std::lround(out.h * f))))};
}
void line(const char* fmt, ...) {
    char text[1024];
    va_list ap; va_start(ap, fmt);
    int n = std::vsnprintf(text, sizeof text - 3, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > int(sizeof text) - 3) n = int(sizeof text) - 3;
    na::eventlog::Emit("fullscreen_gate", "%s", text);
    if (!g_path[0]) return;
    const HANDLE f = CreateFileW(g_path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char stamped[1100];
    const int m = std::snprintf(stamped, sizeof stamped, "[%7.1f s] %s\r\n", double(now() - g_start_tick) / 1000.0, text);
    DWORD written = 0;
    if (m > 0) WriteFile(f, stamped, DWORD((std::min)(m, int(sizeof stamped) - 1)), &written, nullptr);
    CloseHandle(f);
}
// The biggest screen-sized pictures the game made since `since` (most made first).
void targets_since(uint64_t since, char* out, size_t cap) {
    std::lock_guard<std::mutex> lock(g_m);
    Target pick[4] = {};
    for (const Target& t : g_targets) {
        if (!t.count || t.last < since) continue;
        for (int i = 0; i < 4; ++i)
            if (t.count > pick[i].count) { for (int j = 3; j > i; --j) pick[j] = pick[j - 1]; pick[i] = t; break; }
    }
    size_t n = 0; out[0] = 0;
    for (const Target& t : pick) {
        if (!t.count || n >= cap) continue;
        const int k = std::snprintf(out + n, cap - n, "%s%ux%u:%llu", n ? " " : "", t.w, t.h, static_cast<unsigned long long>(t.count));
        if (k < 0) return;
        n += size_t(k);
    }
    if (!n) std::snprintf(out, cap, "none");
}
// How many pictures of about this size the game made since `since`.
uint64_t targets_of(Size s, uint64_t since) {
    std::lock_guard<std::mutex> lock(g_m);
    uint64_t n = 0;
    for (const Target& t : g_targets) if (t.count && t.last >= since && close_to(t.w, s.w) && close_to(t.h, s.h)) n += t.count;
    return n;
}
void buffers(uint32_t& w, uint32_t& h, uint64_t& changes) {
    std::lock_guard<std::mutex> lock(g_m);
    w = g_buf_w; h = g_buf_h; changes = g_buf_changes;
}
BOOL CALLBACK find_existing(HWND w, LPARAM) {
    DWORD pid = 0; GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w)) return TRUE;
    RECT r{}; if (!GetClientRect(w, &r)) return TRUE;
    if ((r.right - r.left) * (r.bottom - r.top) >= 640 * 360) { g_window_before = true; return FALSE; }
    return TRUE;
}
// One live try: tell the game the other size, send one kind of message, wait for its rebuild.
bool try_live(const char* how, Size target, double target_scale, Size back, double back_scale) {
    const auto s = GetSizeState();
    if (!s.enabled || !s.hwnd) return false;
    const HWND hwnd = s.hwnd;
    uint32_t w0 = 0, h0 = 0; uint64_t c0 = 0;
    buffers(w0, h0, c0);
    const uint64_t t0 = now();
    g_scale.store(target_scale);
    SetAdvertisedForTest(target);
    bool fullscreen_before = g_fake.load();
    if (!std::strcmp(how, "resize_message")) {
        PostMessageW(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(s.output.w, s.output.h)); // the game reads the advertised size
    } else if (!std::strcmp(how, "display_change")) {
        const NativeScope native;
        PostMessageW(hwnd, WM_DISPLAYCHANGE, 32, MAKELPARAM(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN))); // scaled for the game
    } else { // focus lost and regained, the way an alt-tab looks to the game
        if (fullscreen_before) g_fake.store(false); // as after a real alt-tab from exclusive fullscreen
        PostMessageW(hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
        PostMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);
        PostMessageW(hwnd, WM_KILLFOCUS, 0, 0);
        Sleep(1000);
        PostMessageW(hwnd, WM_ACTIVATEAPP, TRUE, 0);
        PostMessageW(hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
        PostMessageW(hwnd, WM_SETFOCUS, 0, 0);
        Sleep(500);
        { // a game that minimizes itself when it loses focus is brought back
            const NativeScope native;
            if (IsIconic(hwnd)) { ShowWindowAsync(hwnd, SW_RESTORE); line("live_try focus: the game minimized itself; restored"); Sleep(1500); }
        }
        PostMessageW(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(s.output.w, s.output.h));
    }
    bool followed = false;
    while (now() - t0 < 8000) {
        Sleep(100);
        uint32_t w = 0, h = 0; uint64_t c = 0;
        buffers(w, h, c);
        if (c != c0 && close_to(w, target.w) && close_to(h, target.h)) { followed = true; break; }
    }
    Sleep(1500); // let the game make its pictures at the new size
    char made[200]; targets_since(t0, made, sizeof made);
    uint32_t w = 0, h = 0; uint64_t c = 0; buffers(w, h, c);
    const bool refs = g_fake.load();
    line("live_try how=%s asked=%ux%u followed=%d swap_chain=%ux%u (was %ux%u) pictures_made_since{%s} at_asked=%llu fullscreen_before=%d fullscreen_after=%d",
         how, target.w, target.h, followed ? 1 : 0, w, h, w0, h0, made,
         static_cast<unsigned long long>(targets_of(target, t0)), fullscreen_before ? 1 : 0, refs ? 1 : 0);
    if (!followed) { // put the game's answers back where its pictures are
        g_scale.store(back_scale);
        SetAdvertisedForTest(back);
        if (fullscreen_before && !g_fake.load()) g_fake.store(true);
        Sleep(2000);
    }
    return followed;
}
// Level window test: the menu's level sets the size the game is told, by the display-change message; a resize
// message is tried second when the game does not follow within 8 s. Runs until the game closes.
const char* level_name(uint32_t l) { return l == 0 ? "DLAA" : l == 2 ? "Performance" : "Quality"; }
double level_scale(uint32_t l) { return l == 0 ? 1.0 : l == 2 ? 0.5 : 0.667; }
void level_loop() {
    uint32_t applied = UINT32_MAX;
    std::snprintf(g_verdict, sizeof g_verdict, "level window test: waiting for a level");
    for (;;) {
        Sleep(250);
        const uint32_t want = g_level_asked.load(std::memory_order_relaxed);
        if (want == UINT32_MAX || want == applied) continue;
        const auto s = GetSizeState();
        if (!s.enabled || !s.hwnd) continue;
        const double f = level_scale(want);
        const Size real = s.output, to = f >= 1.0 ? real : of(real, f);
        uint32_t w0 = 0, h0 = 0; uint64_t c0 = 0; buffers(w0, h0, c0);
        const uint64_t t0 = now();
        bool followed = close_to(w0, to.w) && close_to(h0, to.h);
        const char* how = followed ? "already" : "display_change";
        for (int attempt = 0; attempt < 2 && !followed; ++attempt) {
            g_scale.store(f);
            SetAdvertisedForTest(to);
            if (attempt == 0) {
                const NativeScope native;
                PostMessageW(s.hwnd, WM_DISPLAYCHANGE, 32, MAKELPARAM(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)));
            } else {
                how = "resize_message";
                PostMessageW(s.hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(real.w, real.h)); // read with the told size
            }
            const uint64_t ta = now();
            while (now() - ta < 8000) {
                Sleep(100);
                uint32_t w = 0, h = 0; uint64_t c = 0; buffers(w, h, c);
                if (c != c0 && close_to(w, to.w) && close_to(h, to.h)) { followed = true; break; }
            }
        }
        Sleep(1500); // the game's own pictures at the new size
        char made[200]; targets_since(t0, made, sizeof made);
        uint32_t w = 0, h = 0; uint64_t c = 0; buffers(w, h, c);
        line("level_window level=%s scale=%.3f told=%ux%u real=%ux%u followed=%d how=%s swap_chain=%ux%u (was %ux%u) took_ms=%llu pictures_made_since{%s} fold=off",
             level_name(want), f, to.w, to.h, real.w, real.h, followed ? 1 : 0, followed ? how : "none", w, h, w0, h0,
             static_cast<unsigned long long>(now() - t0), made);
        std::snprintf(g_verdict, sizeof g_verdict, "level window test: %s told %ux%u, followed=%d", level_name(want), to.w, to.h, followed ? 1 : 0);
        applied = want;
    }
}
DWORD WINAPI runner(void*) {
    // 1. Wait for the game's window, its swap chain and a few hundred frames (up to 10 minutes).
    const uint64_t t0 = now();
    for (;;) {
        Sleep(500);
        const auto s = GetSizeState();
        uint32_t w = 0, h = 0; uint64_t c = 0; buffers(w, h, c);
        if (s.enabled && w && g_frames.load() >= 600) break;
        if (now() - t0 > 600000) { line("result: the game never drew 600 frames into an attached window (window attached=%d swap_chain=%ux%u frames=%llu)", s.enabled ? 1 : 0, w, h, static_cast<unsigned long long>(g_frames.load())); return 0; }
    }
    // The WM_SIZE a window gets while it is being created carries the real size (nothing can rewrite it
    // before the window exists). A game that sized its pictures from that message's own numbers is at the
    // real size now. One resize message with the REAL size goes to the window; the game's window procedure
    // receives it with the told size (the same rewrite every real resize gets). A message that already
    // carried the told size would be read as a real, smaller window and shrink the told size a second time.
    bool nudged = false;
    {
        const auto s0 = GetSizeState();
        uint32_t w = 0, h = 0; uint64_t c = 0; buffers(w, h, c);
        if (s0.enabled && s0.hwnd && !(close_to(w, s0.render.w) && close_to(h, s0.render.h))) {
            PostMessageW(s0.hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(s0.output.w, s0.output.h));
            nudged = true;
            line("start_nudge: swap chain was %ux%u, game told %ux%u; one resize message sent", w, h, s0.render.w, s0.render.h);
        }
    }
    Sleep(15000);
    const auto s = GetSizeState();
    const Size told = s.render, real = s.output;
    uint32_t bw = 0, bh = 0; uint64_t bc = 0; buffers(bw, bh, bc);
    char made[200]; targets_since(0, made, sizeof made);
    const auto ws = GetWindowCreationStats();
    char probe[1200] = {}; FormatSizeProbe(probe, sizeof probe);
    const uint64_t at_told = targets_of(told, 0), at_real = targets_of(real, 0);
    const bool swap_follows = close_to(bw, told.w) && close_to(bh, told.h);
    const char* verdict = swap_follows ? (nudged ? "FOLLOWED AFTER ONE RESIZE MESSAGE (started at another size)"
                                                 : at_real ? "FOLLOWED (swap chain small; some pictures still at the real size)" : "FOLLOWED")
                        : (close_to(bw, real.w) && close_to(bh, real.h)) ? "IGNORED (drew at the real size)" : "OTHER (neither size)";
    std::snprintf(g_verdict, sizeof g_verdict, "start: %s", verdict);
    line("result_start: %s. game told %ux%u, real %ux%u, swap_chain=%ux%u, fullscreen asked by game=%llu, pictures made{%s} at_told=%llu at_real=%llu",
         verdict, told.w, told.h, real.w, real.h, bw, bh, static_cast<unsigned long long>(g_fake_calls.load()), made,
         static_cast<unsigned long long>(at_told), static_cast<unsigned long long>(at_real));
    line("start_details: window existed before the test began=%d; game windows seen=%llu mapped=%llu attached=%llu; %s",
         g_window_before ? 1 : 0, static_cast<unsigned long long>(ws.seen), static_cast<unsigned long long>(ws.mapped),
         static_cast<unsigned long long>(ws.attached), probe[0] ? probe : "size_probe none");
    if (g_levels.load()) { level_loop(); return 0; } // level window test: the menu's level sets the size from here
    // 2. Live: to the other size and back, each by the first message kind that works.
    const char* hows[3] = {"resize_message", "display_change", "focus_lost_and_back"};
    const Size live = of(real, g_live_scale), start = of(real, g_start_scale);
    const char* worked[2] = {"none", "none"};
    for (int leg = 0; leg < 2; ++leg) {
        const Size to = leg == 0 ? live : start, from = leg == 0 ? start : live;
        const double to_s = leg == 0 ? g_live_scale : g_start_scale, from_s = leg == 0 ? g_start_scale : g_live_scale;
        bool ok = false;
        for (const char* how : hows) {
            if (try_live(how, to, to_s, from, from_s)) { worked[leg] = how; ok = true; break; }
        }
        if (!ok) break; // the game stays where it is; nothing to come back from
    }
    std::snprintf(g_verdict, sizeof g_verdict, "start: %s; live: down=%s back=%s", verdict, worked[0], worked[1]);
    line("result_live: smaller=%s back=%s (none = the game kept its size until restarted)", worked[0], worked[1]);
    line("result: %s", g_verdict);
    return 0;
}
} // namespace

bool Start(double scale, double live_scale, const wchar_t* result_path) {
    if (g_active.load()) return true;
    if (!(scale > 0.2 && scale < 1.0)) scale = 0.667;
    if (!(live_scale > 0.2 && live_scale < 1.0) || std::fabs(live_scale - scale) < 0.02) live_scale = scale > 0.55 ? 0.5 : 0.667;
    g_start_scale = scale; g_live_scale = live_scale; g_scale.store(scale);
    g_start_tick = now();
    if (result_path) lstrcpynW(g_path, result_path, MAX_PATH);
    EnumWindows(&find_existing, 0);
    SetBootScreen(scale);
    const bool hooks = InstallSizeHooks();
    const bool probe = SizeProbeInstalled() || InstallSizeProbe();
    const bool create = InstallWindowCreationHook();
    if (!hooks || !probe || !create) {
        SetBootScreen(0.0);
        line("not started: size hooks=%d screen hooks=%d window creation hook=%d", hooks ? 1 : 0, probe ? 1 : 0, create ? 1 : 0);
        return false;
    }
    g_active.store(true);
    line("started: game told %.3f of the real screen from now, live tries at %.3f; a game window existed already=%d",
         scale, live_scale, g_window_before ? 1 : 0);
    const HANDLE t = CreateThread(nullptr, 0, &runner, nullptr, 0, nullptr);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(t); }
    return true;
}
bool StartLevels(const wchar_t* result_path) {
    g_levels.store(true);
    if (Start(0.667, 0.5, result_path)) { line("level_window_test: on (DLAA = full screen, Quality = 0.667, Performance = 0.5; Fold off)"); return true; }
    g_levels.store(false);
    return false;
}
void NoteLevel(uint32_t level) {
    if (g_levels.load(std::memory_order_relaxed)) g_level_asked.store(level == 3 ? 1u : level, std::memory_order_relaxed);
}
bool EnableBorderless() {
    if (!RegisterGameModule(GetModuleHandleW(nullptr))) return false;
    g_borderless.store(true);
    return true;
}
bool Borderless() { return g_borderless.load(); }
bool Active() { return g_active.load(); }
double Scale() { return g_scale.load(); }
bool FakeFullscreen() { return g_fake.load(); }
void SetFakeFullscreen(bool on) {
    if (on) ++g_fake_calls;
    g_fake.store(on);
}
void NoteTarget(uint32_t w, uint32_t h) {
    if (!g_active.load() || !w || !h) return;
    const auto s = GetSizeState();
    const double floor_area = s.enabled ? 0.15 * double(s.output.w) * s.output.h : 0.15 * 1280.0 * 720.0;
    if (double(w) * h < floor_area) return; // only screen-sized pictures
    const uint64_t t = now();
    std::lock_guard<std::mutex> lock(g_m);
    for (Target& e : g_targets) {
        if (e.count && e.w == w && e.h == h) { ++e.count; e.last = t; return; }
        if (!e.count) { e.w = w; e.h = h; e.count = 1; e.last = t; return; }
    }
    ++g_targets_other;
}
void NoteBuffers(uint32_t w, uint32_t h, const char* how) {
    if (!g_active.load() || w < 256 || h < 256) return; // NeuralAlias's own small helper chains (DX11 proxy: 64x64)
    {
        std::lock_guard<std::mutex> lock(g_m);
        g_buf_w = w; g_buf_h = h; g_buf_tick = now(); ++g_buf_changes;
        std::snprintf(g_buf_how, sizeof g_buf_how, "%s", how ? how : "?");
    }
    // A pending window-size request the game has now followed (no presenter in this test).
    const auto s = GetSizeState();
    if (s.request && close_to(w, s.requested.w) && close_to(h, s.requested.h)) CompleteResize(s.request, true, {w, h});
    line("swap_chain %s %ux%u (game told %ux%u)", how ? how : "?", w, h, AdvertisedSize().w, AdvertisedSize().h);
}
void NotePresent() { if (g_active.load()) g_frames.fetch_add(1, std::memory_order_relaxed); }
void FormatStatus(char* out, uint32_t capacity) {
    if (!out || !capacity) return;
    out[0] = 0;
    if (!g_active.load()) return;
    uint32_t w = 0, h = 0; uint64_t c = 0; buffers(w, h, c);
    const Size a = AdvertisedSize();
    std::snprintf(out, capacity, "fullscreen_gate told=%ux%u swap_chain=%ux%u resizes=%llu fullscreen_faked=%d frames=%llu verdict=\"%s\"",
                  a.w, a.h, w, h, static_cast<unsigned long long>(c), g_fake.load() ? 1 : 0,
                  static_cast<unsigned long long>(g_frames.load()), g_verdict);
}
} // namespace na::native_present::gate
