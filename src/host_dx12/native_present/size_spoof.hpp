// Render-small/native-present, S1. Game-facing geometry only.
// Desktop modes and the real HWND are never resized by these helpers.
#pragma once
#include <windows.h>
#include <dxgi1_2.h>
#include <cstdint>

namespace na::native_present {
struct Size { UINT w = 0, h = 0; };
struct SizeState {
    HWND hwnd = nullptr;
    Size output{}, render{}, requested{};
    uint64_t generation = 0, request = 0;
    bool enabled = false, request_delivered = false;
    bool request_window = false; // the pending request is a REAL window resize (BeginWindowResize), not our ask
    uint64_t mode_generation = 0; // real window style/monitor/exclusive state; independent of render requests
    Size request_output{}; // the full size the pending request was made from
    Size mode{};           // the display mode of a fullscreen that is only pretended ({}: a desktop window)
};
struct InputGeometry {
    RECT physical_client{}; // SCREEN coordinates, using real user32 calls
    Size render{};         // committed proxy extent, NOT an uncommitted request
    uint64_t generation = 0;
};

// Use around original DXGI creation/resize/descriptor calls and our overlay's
// user32 work, never around a callback into the game. Nestable/thread-local.
struct NativeScope {
    NativeScope();
    ~NativeScope();
    NativeScope(const NativeScope&) = delete;
    NativeScope& operator=(const NativeScope&) = delete;
};
// A standalone test EXE contains both the helper and simulated game. This
// scope lets that fixture exercise the same detours as a different game module.
struct GameScopeForTest {
    GameScopeForTest();
    ~GameScopeForTest();
    GameScopeForTest(const GameScopeForTest&) = delete;
    GameScopeForTest& operator=(const GameScopeForTest&) = delete;
};
bool GameCaller(const void* return_address);
// The game or a library in its own folder (engines keep their input in one). Only for noticing WHEN input is asked
// for: these libraries are not told other sizes. Overlays and stand-ins for Windows' files do not count.
bool GameInputCaller(const void* return_address);
// Main EXE is registered automatically. If the engine's window/render code is
// in a DLL, register an observed engine code address on the boot/watch worker.
// Unknown injected overlays and system DLLs keep physical geometry/input.
bool RegisterGameModule(const void* engine_code_address);
// Games keep their window or their drawing in a library of their own (SDL2.dll, UnityPlayer.dll, an engine's renderer):
// it is told the same sizes as the game's program. Learned from the window's class and from who creates the swap chain;
// Windows' own files, other programs' overlays and NeuralAlias are never taken for the game.
void LearnGameModules(HWND hwnd, const void* swapchain_caller);
// The game itself, or the Direct3D 11 runtime making a swap chain on its behalf (D3D11CreateDeviceAndSwapChain).
bool GameOrD3D11Caller(const void* caller);

// Install on the boot/watch worker only (not Present, WndProc or DllMain).
// Uses the existing transactional hook owner. Hooks persist until the host's
// quiescent shutdown; disabling/detaching makes them transparent immediately.
bool InstallSizeHooks();
bool Attach(HWND hwnd, Size output, Size render);
void Detach(HWND hwnd);
SizeState GetSizeState();
// Observe real DXGI Windowed state on the normal Present path. A mode change
// can require a new size request even when physical output dimensions match.
void ObserveWindowMode(HWND hwnd, bool windowed);
// told: in the size the game is told now, not the one its buffers were last confirmed at.
bool GetInputGeometry(InputGeometry* out, bool told = false);

// Caller-filter BEFORE invoking these explicit transforms from DXGI detours.
// Preserve every non-size field. GetFullscreenDesc has no size fields.
bool RewriteClientRect(HWND hwnd, RECT* rect);
bool RewriteWindowRect(HWND hwnd, RECT* rect);
bool RewriteDesc(DXGI_SWAP_CHAIN_DESC* desc);
bool RewriteDesc1(HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc);
// A game's ResizeTarget during our delivered render-only request describes
// the logical canvas. Keep the physical target at output size; unrelated
// game mode changes and natural window resizes remain unchanged.
bool RewriteResizeTarget(HWND hwnd, DXGI_MODE_DESC* mode);

// Posts one registered message to the WINDOW thread. PrepareSizeMessage turns
// it into a virtual WM_SIZE immediately before forwarding to the GAME WndProc.
// Returns a token, or 0 for failure/no change/pending request. No callback or
// physical SetWindowPos occurs under a helper lock (or at all here).
// force: ask even when `render` equals the committed size (the render-small controller's
// restore/supersede: the game may already hold buffers of the abandoned request's size).
// display_change_first: the window is told its display changed (WM_DISPLAYCHANGE, the new size already in every screen
// answer) before any resize message; FollowWithResize then sends the position and resize messages of the same request.
uint64_t RequestRenderSize(Size render, bool force = false, bool display_change_first = false);
// The WM_WINDOWPOSCHANGED and WM_SIZE of a request made with display_change_first. False when that request is over (already followed).
bool FollowWithResize(uint64_t token);
// Everything Windows sends when a window's screen changed, once more with the size told now: display change, position, size.
bool TellScreenAgain();
// While one lives on this thread, the game is told its size without a smaller picture of ours.
struct TrueSizeScope {
    explicit TrueSizeScope(bool on);
    ~TrueSizeScope();
    TrueSizeScope(const TrueSizeScope&) = delete;
    TrueSizeScope& operator=(const TrueSizeScope&) = delete;
private:
    bool on_;
};
// Staged answers: the client area is told smaller at once, with no message, while the swap chain, its buffers and every
// screen answer stay as they are. SetStaged(false) makes the smaller size count everywhere (the game asked for it);
// WithdrawStaged ends the request. Any other end of the request ends it too.
uint64_t RequestStaged(Size render);
void SetStaged(bool on);
// The request under way goes on as a staged one: the swap chain, its buffers and the screen are told truly again.
bool TurnStaged(uint64_t token);
// The next stage: every screen answer is the smaller one too and a display change is announced. The swap chain stays true.
bool StagedScreenToo();
bool WithdrawStaged();
// Inside the game's own ResizeBuffers: it follows, but rounds the size told to one of its own (2294 to 2296). From now on
// that is the size told, so its buffers are the ones it asked for. False when it asked for anything else.
bool AdoptRounding(Size asked);
// The position and the size told now: before this returns on the window's own thread, posted from any other.
bool SendSizeNow();
// While on, the game's own changes of its window's place, size and style do nothing and are answered as done.
void HoldGameWindow(bool on);
void PrepareToHoldGameWindow(); // before InstallSizeHooks: the style calls are hooked only for a run that needs them
// Once per game Present: a game that heard one of our position or resize messages, and has since gone back to another size
// without a message (the smaller size was refused, expired or replaced), hears the size it is told now. Until then its window
// library would keep the small size and hold the mouse inside it. True when messages were posted.
bool SettleHeardSize();
// The game has still to hear the size it is told: SettleHeardSize saying no may only mean not now.
bool SizeOutOfStep();
// What the game is told now, by the rule of told_size.hpp: Windows' own answer, unless a smaller picture of ours is at work.
Size ToldSize();
// The size of that smaller picture; {} when none is at work. The only size the game's buffers are ever made smaller to.
Size LevelSize();
// The size the game would have without it: its display mode in a pretended fullscreen, else its real window.
Size FullSize();
// The real chain's size for buffers the game asks for ({0,0} = the window's own). ours: a size we told it before.
Size ChainSizeFor(Size asked, bool ours);
// Exclusive fullscreen that is only pretended: the display mode the game believes it set. True when that changed; the game
// then hears of it from SettleHeardSize, since the real window did not move. owner: the chain that asked.
bool SetFullscreenMode(HWND hwnd, const void* owner, Size mode);
void ClearFullscreenMode(const void* owner);
// The real display mode meant by one picked from the list the game is shown.
Size MeantMode(Size picked);
// The size told changed and no message has said so yet.
bool SizeOwed();
// Already on the window thread for a REAL WM_SIZE: caller computes render
// with the presenter's exact scale/rounding and supplies the new physical
// output. Supersedes an older pending request, without posting another message.
// Call before PrepareSizeMessage, never for our registered synthetic message.
uint64_t BeginWindowResize(HWND hwnd, Size output, Size render);
// Inside the game's own ResizeBuffers: the smaller picture of ours is over now, whatever is still on its way, and the
// buffers it is asking for are its own choice. False when nothing smaller was told.
bool EndLevelNow(HWND hwnd);
UINT ResizeMessage();
UINT PositionMessage();      // ours, turned into WM_WINDOWPOSCHANGED
UINT DisplayChangeMessage(); // ours, turned into WM_DISPLAYCHANGE for the game by PrepareSizeMessage
enum class MessageAction { Forward, Changed, Consume };
MessageAction PrepareSizeMessage(HWND hwnd, UINT& msg, WPARAM& wp,
                                 LPARAM& lp, WINDOWPOS& scratch);
// Called after presenter has actually allocated the new proxies. A failed
// resize rolls advertised geometry back, retains old input mapping, and may be
// retried. Token matching prevents a late completion changing a newer request.
bool CompleteResize(uint64_t token, bool success, Size actual_render);
// Call from the normal Present/status tick. Resolves an ignored WM_SIZE as a
// failed request, without changing route, touching the window or repeating old
// frames. No timer thread is created. now_ms=0 uses GetTickCount64.
bool ExpireResize(uint32_t timeout_ms = 5000, uint64_t now_ms = 0);
// Initial allocation or a natural game resize, with no pending live request.
bool CommitBuffers(HWND hwnd, Size output, Size actual_render);

// ONE virtual screen for every window mode (the tester 2026-11-06: windowed, borderless and the
// game's own fullscreen use the same mechanism, no per-mode paths). In render-small the game is
// told the whole display is smaller by the render scale. Client and window rects, WM_SIZE,
// monitor rect and work area, display modes, screen metrics, DXGI output desktop and mode
// lists, WM_DISPLAYCHANGE and the cursor all go through one map, fixed at the game window's
// real client origin: virtual = origin + (physical - origin) * scale. The game's own window
// moves/resizes and ResizeTarget map back, so it can never shrink the real window or display
// to the virtual size. Off (identity) while the window told is the real one.
struct ScreenMap {
    HWND hwnd = nullptr;
    HMONITOR monitor = nullptr;
    bool primary = false;
    POINT origin{};          // real client origin, SCREEN coordinates
    double sx = 1, sy = 1;   // advertised / output
    RECT monitor_rect{}, work_rect{}; // real
    wchar_t device[32] = {};
    Size advertised{}, output{}; // told, and the real window's
    Size full{};             // told without a smaller picture of ours: the mode list is scaled against this
    bool level = false, pretended = false;
};
// Fullscreen gate test (2026-12-18): the virtual screen from the first moment the game runs,
// before it has a window or a swap chain. Many games measure the monitor once, at start-up
// (Sniper Elite 5, Nov 6: three monitor reads at start, none later), so a virtual screen that
// only appears once the swap chain exists is never seen. With a boot screen set and no game
// window attached yet, the primary monitor's answers (monitor rect, display modes, screen
// metrics, DXGI output desktop and mode lists) are scaled by `scale`, origin at the monitor's
// top-left. Once a game window is attached, its own map takes over. 0 (or >= 1) clears.
bool SetBootScreen(double scale);
double BootScreenScale();
// CreateWindowExW/A for the game's own top-level windows while a boot screen is set: a window
// the game sizes for the (virtual) screen is created at the real size, then attached with
// render = real client x scale. Small helper windows (under half the virtual screen) are left alone.
bool InstallWindowCreationHook();
struct WindowCreationStats { uint64_t seen = 0, mapped = 0, attached = 0; };
WindowCreationStats GetWindowCreationStats();
// Change the advertised (render) size of the attached window directly, without a resize request
// (the gate's live tries post their own messages). False when nothing is attached.
bool SetAdvertisedForTest(Size render);
bool GetScreenMap(ScreenMap* out);
RECT MapScreenRect(const ScreenMap& m, RECT physical);
// Caller-filter BEFORE these (the probe detours do). Each returns true when it changed a value.
bool RewriteMonitorInfo(HMONITOR monitor, MONITORINFO* info);
// index: the mode asked for (ENUM_CURRENT_SETTINGS is the screen the game believes it is on, the others are the list).
bool RewriteDisplayModeW(const wchar_t* device, DWORD index, DWORD* w, DWORD* h);
bool RewriteDisplayModeA(const char* device, DWORD index, DWORD* w, DWORD* h);
bool RewriteScreenMetric(int index, int* value);
bool RewriteOutputRect(HMONITOR monitor, RECT* desktop);
bool RewriteOutputMode(HMONITOR monitor, UINT* w, UINT* h);
// The game's SetWindowPos/MoveWindow on its own window: virtual -> physical (size and origin).
bool RewriteGameWindowPos(HWND hwnd, int* x, int* y, int* cx, int* cy, UINT flags);
// The limits a game answers WM_GETMINMAXINFO with (many hold the window at the size they believe it has): virtual ->
// physical, or Windows would shrink the real window to the told size when it is restored or moved by anyone else.
// before: what Windows passed in; a value the game left alone is already the real one.
bool RewriteWindowLimits(HWND hwnd, const MINMAXINFO& before, MINMAXINFO* info);
// The same for WM_NCCALCSIZE: a game that answers its picture area with the told size would leave the real one in a corner
// of its window. window: the whole window Windows proposed; client: the game's answer.
bool RewriteClientArea(HWND hwnd, const RECT& window, RECT* client);
// Base of the registered game module containing `caller` (0 when none); no loader lock.
uintptr_t GameModuleBase(const void* caller);
struct ScreenStats {
    uint64_t monitor = 0, display_modes = 0, metrics = 0, outputs = 0, output_modes = 0;
    uint64_t window_moves = 0, clamped = 0, display_change = 0, resize_target = 0;
};
ScreenStats GetScreenStats();
void FormatScreenStatus(char* out, uint32_t capacity);

struct SizeStats {
    uint64_t client_queries = 0, window_queries = 0, desc_queries = 0;
    uint64_t size_messages = 0, position_messages = 0;
    uint64_t requests = 0, completed = 0, failed = 0;
};
SizeStats GetSizeStats();
void FormatSizeStatus(char* out, uint32_t capacity);
// Tick of the pending live request (0 when none); the size probe's after_req window.
uint64_t LastRequestTick();
} // namespace na::native_present
