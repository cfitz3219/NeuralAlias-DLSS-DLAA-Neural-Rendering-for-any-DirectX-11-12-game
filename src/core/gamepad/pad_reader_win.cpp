// Windows: the reading thread behind pad_reader.hpp.
// XInput pads are asked every tick (a slot with nothing in it only every two seconds: asking an
// empty slot is slow). Other controllers are found through the HID list every three seconds and
// read with overlapped reads, so a quiet pad costs nothing. A pad another program holds for
// itself, or that is unplugged, is simply left out. hid.dll and cfgmgr32.dll are loaded here, on
// first use, so a game that never opens the menu loads nothing new.
#include "pad_reader.hpp"

#include <windows.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

namespace na::pad {
namespace {

struct XState { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; }; // XINPUT_STATE
using XInputGetState = DWORD(WINAPI*)(DWORD, XState*);

// hid.dll and cfgmgr32.dll, by name, so nothing is linked into the game at load.
struct Hid {
    decltype(&HidD_GetHidGuid) get_guid = nullptr;
    decltype(&HidD_GetAttributes) attributes = nullptr;
    decltype(&HidD_GetPreparsedData) preparsed = nullptr;
    decltype(&HidD_FreePreparsedData) free_preparsed = nullptr;
    decltype(&HidP_GetCaps) caps = nullptr;
    decltype(&HidP_GetValueCaps) value_caps = nullptr;
    decltype(&HidP_GetUsages) usages = nullptr;
    decltype(&HidP_GetUsageValue) usage_value = nullptr;
    decltype(&CM_Get_Device_Interface_List_SizeW) list_size = nullptr;
    decltype(&CM_Get_Device_Interface_ListW) list = nullptr;
    bool Load()
    {
        HMODULE hid = LoadLibraryExW(L"hid.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE cm = LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!hid || !cm) return false;
        const auto get = [](HMODULE m, auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(GetProcAddress(m, name)));
            return fn != nullptr;
        };
        return get(hid, get_guid, "HidD_GetHidGuid") && get(hid, attributes, "HidD_GetAttributes") &&
               get(hid, preparsed, "HidD_GetPreparsedData") && get(hid, free_preparsed, "HidD_FreePreparsedData") &&
               get(hid, caps, "HidP_GetCaps") && get(hid, value_caps, "HidP_GetValueCaps") &&
               get(hid, usages, "HidP_GetUsages") && get(hid, usage_value, "HidP_GetUsageValue") &&
               get(cm, list_size, "CM_Get_Device_Interface_List_SizeW") && get(cm, list, "CM_Get_Device_Interface_ListW");
    }
};

struct Value { bool found = false; USAGE usage = 0; LONG min = 0, max = 0; USHORT bits = 0; };

// One HID controller being read.
struct HidPad {
    std::wstring path;
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    OVERLAPPED ov{};
    bool pending = false;
    std::vector<uint8_t> report;
    PHIDP_PREPARSED_DATA pp = nullptr;
    USHORT report_length = 0;
    uint16_t vendor = 0, product = 0;
    ButtonLayout layout{};
    Value x, y, hat;
    State state;
    ~HidPad();
};

Hid g_hid;
bool g_hid_ready = false;
std::atomic<XInputGetState> g_xinput{nullptr};
void (*g_on_open)() = nullptr;
void (*g_log)(const char*) = nullptr;
std::once_flag g_started;
std::atomic<uint32_t> g_state{0};      // buttons | (connected << 16)
std::atomic<uint32_t> g_stick{0};      // lx | ly << 16
std::atomic<uint32_t> g_used{0}; // XInput players whose Select press now down was taken by the menu (bit per player)
std::mutex g_gate_m;
SelectGate g_gates[4];
PacketCounter g_packets[4];
std::atomic<uint32_t> g_x_count{0}, g_h_count{0};

void Say(const char* fmt, ...)
{
    if (!g_log) return;
    char line[300];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    g_log(line);
}

HidPad::~HidPad()
{
    if (file != INVALID_HANDLE_VALUE) {
        CancelIo(file);
        if (pending) { DWORD got = 0; GetOverlappedResult(file, &ov, &got, TRUE); }
        CloseHandle(file);
    }
    if (event) CloseHandle(event);
    if (pp && g_hid.free_preparsed) g_hid.free_preparsed(pp);
}

bool IsXInputPath(const std::wstring& path)
{
    // Pads XInput already reads show up in the HID list too, marked "IG_": read them once only.
    std::wstring up(path);
    for (wchar_t& c : up) c = static_cast<wchar_t>(std::towupper(c));
    return up.find(L"IG_") != std::wstring::npos;
}

void FindValue(const std::vector<HIDP_VALUE_CAPS>& caps, USAGE usage, Value& out)
{
    for (const HIDP_VALUE_CAPS& c : caps) {
        if (c.UsagePage != 0x01) continue;
        const USAGE lo = c.IsRange ? c.Range.UsageMin : c.NotRange.Usage, hi = c.IsRange ? c.Range.UsageMax : c.NotRange.Usage;
        if (usage < lo || usage > hi) continue;
        out = {true, usage, c.LogicalMin, c.LogicalMax, c.BitSize};
        return;
    }
}

// A controller, or nothing: joysticks and gamepads only (keyboards, mice and the rest are left alone).
// `retry`: nothing came back, but it may be (or is) a controller that could not be opened just now
// (still starting up, or held by another program for a moment): worth asking again later.
std::unique_ptr<HidPad> Open(const std::wstring& path, bool* retry)
{
    *retry = true;
    HANDLE probe = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (probe == INVALID_HANDLE_VALUE) return nullptr;
    PHIDP_PREPARSED_DATA pp = nullptr;
    HIDP_CAPS caps{};
    const bool pad = g_hid.preparsed(probe, &pp) && g_hid.caps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 0x01 &&
                     (caps.Usage == 0x04 || caps.Usage == 0x05) && caps.InputReportByteLength > 0;
    HIDD_ATTRIBUTES attr{};
    attr.Size = sizeof attr;
    const bool named = pad && g_hid.attributes(probe, &attr);
    CloseHandle(probe);
    if (!named) {
        if (pp) g_hid.free_preparsed(pp);
        *retry = !pp || pad; // description unread, or a controller whose name did not come: ask again; not a controller: never
        return nullptr;
    }
    auto p = std::make_unique<HidPad>();
    p->path = path;
    p->pp = pp;
    p->report_length = caps.InputReportByteLength;
    p->vendor = attr.VendorID;
    p->product = attr.ProductID;
    p->layout = LayoutFor(attr.VendorID);
    if (caps.NumberInputValueCaps) {
        std::vector<HIDP_VALUE_CAPS> values(caps.NumberInputValueCaps);
        USHORT n = caps.NumberInputValueCaps;
        if (g_hid.value_caps(HidP_Input, values.data(), &n, pp) == HIDP_STATUS_SUCCESS) {
            values.resize(n);
            FindValue(values, 0x30, p->x);
            FindValue(values, 0x31, p->y);
            FindValue(values, 0x39, p->hat);
        }
    }
    p->file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (p->file == INVALID_HANDLE_VALUE) return nullptr; // held for itself by another program
    p->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!p->event) return nullptr;
    p->report.resize(p->report_length);
    return p;
}

void Parse(HidPad& p, DWORD got)
{
    if (!got) return;
    if (p.vendor == 0x054C && SonyFullReport(p.report.data(), got, p.state)) return; // PlayStation over Bluetooth
    PCHAR report = reinterpret_cast<PCHAR>(p.report.data());
    const ULONG length = got;
    USAGE pressed[64];
    ULONG count = 64;
    const NTSTATUS b = g_hid.usages(HidP_Input, 0x09, 0, pressed, &count, p.pp, report, length);
    if (b == HIDP_STATUS_INCOMPATIBLE_REPORT_ID) return; // another report of this pad: keep what we have
    State s;
    if (b == HIDP_STATUS_SUCCESS) s.buttons = ButtonsFrom(pressed, count, p.layout);
    ULONG raw = 0;
    if (p.hat.found && g_hid.usage_value(HidP_Input, 0x01, 0, p.hat.usage, &raw, p.pp, report, length) == HIDP_STATUS_SUCCESS)
        s.buttons |= HatToDpad(SignedValue(raw, p.hat.bits, p.hat.min), p.hat.min, p.hat.max);
    if (p.x.found && g_hid.usage_value(HidP_Input, 0x01, 0, p.x.usage, &raw, p.pp, report, length) == HIDP_STATUS_SUCCESS)
        s.lx = Axis(SignedValue(raw, p.x.bits, p.x.min), p.x.min, p.x.max, p.x.bits, false);
    if (p.y.found && g_hid.usage_value(HidP_Input, 0x01, 0, p.y.usage, &raw, p.pp, report, length) == HIDP_STATUS_SUCCESS)
        s.ly = Axis(SignedValue(raw, p.y.bits, p.y.min), p.y.min, p.y.max, p.y.bits, true);
    p.state = s;
}

// Collect what has arrived and ask for the next report. False: the pad is gone.
bool Pump(HidPad& p)
{
    for (int i = 0; i < 32; ++i) {
        DWORD got = 0;
        if (p.pending) {
            if (!GetOverlappedResult(p.file, &p.ov, &got, FALSE)) {
                const DWORD e = GetLastError();
                return e == ERROR_IO_INCOMPLETE; // still waiting is fine; anything else: unplugged
            }
            p.pending = false;
            Parse(p, got);
        }
        ResetEvent(p.event);
        p.ov = OVERLAPPED{};
        p.ov.hEvent = p.event;
        if (ReadFile(p.file, p.report.data(), p.report_length, nullptr, &p.ov)) {
            if (GetOverlappedResult(p.file, &p.ov, &got, FALSE)) Parse(p, got); // a report was already waiting
            continue;
        }
        if (GetLastError() != ERROR_IO_PENDING) return false;
        p.pending = true;
        return true;
    }
    return true;
}

std::vector<std::wstring> HidPaths()
{
    std::vector<std::wstring> out;
    GUID guid{};
    g_hid.get_guid(&guid);
    for (int tries = 0; tries < 3; ++tries) {
        ULONG size = 0;
        if (g_hid.list_size(&size, &guid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || size < 2) return out;
        std::vector<wchar_t> list(size);
        const CONFIGRET r = g_hid.list(&guid, nullptr, list.data(), size, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (r == CR_BUFFER_SMALL) continue; // a device arrived in between
        if (r != CR_SUCCESS) return out;
        for (const wchar_t* p = list.data(); *p; p += wcslen(p) + 1) out.emplace_back(p);
        return out;
    }
    return out;
}

DWORD WINAPI Run(void*)
{
    std::vector<std::unique_ptr<HidPad>> pads;
    std::vector<std::wstring> skipped; // listed, but not a controller
    struct Later { std::wstring path; ULONGLONG at; ULONGLONG wait; };
    std::vector<Later> later; // a controller (or maybe one) that could not be opened: asked again, less often each time
    ULONGLONG next_list = 0, probe_at[4] = {};
    bool connected_slot[4] = {};
    HMODULE own_xinput = nullptr;
    HoldToOpen hold;
    uint32_t last_x = ~0u, last_h = ~0u, select_before = 0;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        // Other controllers: look for new ones now and then.
        if (g_hid_ready && now >= next_list) {
            next_list = now + 3000;
            const std::vector<std::wstring> paths = HidPaths();
            const auto listed = [&paths](const std::wstring& p) { for (const auto& q : paths) if (q == p) return true; return false; };
            for (size_t i = 0; i < skipped.size();) { if (!listed(skipped[i])) skipped.erase(skipped.begin() + i); else ++i; }
            for (size_t i = 0; i < later.size();) { if (!listed(later[i].path)) later.erase(later.begin() + i); else ++i; }
            for (const std::wstring& path : paths) {
                if (IsXInputPath(path)) continue;
                bool known = false;
                for (const auto& p : pads) if (p->path == path) { known = true; break; }
                for (const auto& s : skipped) if (s == path) { known = true; break; }
                if (known) continue;
                Later* waiting = nullptr;
                for (auto& l : later) if (l.path == path) { waiting = &l; break; }
                if (waiting && now < waiting->at) continue;
                bool retry = false;
                auto p = Open(path, &retry);
                if (p && !Pump(*p)) p.reset(); // opened, but the first read failed: ask again later
                if (p) {
                    Say("controller: reading %04X:%04X (%s)", p->vendor, p->product,
                        p->vendor == 0x054C ? "PlayStation" : p->vendor == 0x057E ? "Nintendo" : "HID game controller");
                    if (waiting) later.erase(later.begin() + (waiting - later.data()));
                    pads.push_back(std::move(p));
                } else if (!retry) {
                    if (waiting) later.erase(later.begin() + (waiting - later.data()));
                    skipped.push_back(path);
                } else if (waiting) {
                    waiting->wait = waiting->wait * 2 > 60000 ? 60000 : waiting->wait * 2; // 6, 12, 24, 48, then every 60 s
                    waiting->at = now + waiting->wait;
                } else {
                    later.push_back(Later{path, now + 6000, 6000});
                }
            }
        }
        State all;
        bool any = false;
        for (size_t i = 0; i < pads.size();) {
            if (!Pump(*pads[i])) { Say("controller: %04X:%04X went away", pads[i]->vendor, pads[i]->product); pads.erase(pads.begin() + i); continue; }
            Merge(all, pads[i]->state);
            any = true;
            ++i;
        }
        // XInput pads.
        XInputGetState x = g_xinput.load(std::memory_order_acquire);
        if (!x && !own_xinput) {
            own_xinput = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!own_xinput) own_xinput = LoadLibraryExW(L"xinput9_1_0.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (own_xinput) {
                XInputGetState mine = reinterpret_cast<XInputGetState>(reinterpret_cast<void*>(GetProcAddress(own_xinput, "XInputGetState")));
                XInputGetState none = nullptr;
                g_xinput.compare_exchange_strong(none, mine);
                x = g_xinput.load(std::memory_order_acquire);
            }
        }
        uint32_t xpads = 0, select_down = 0;
        for (DWORD u = 0; x && u < 4; ++u) {
            if (!connected_slot[u] && now < probe_at[u]) continue;
            XState st{};
            connected_slot[u] = x(u, &st) == ERROR_SUCCESS;
            if (!connected_slot[u]) { probe_at[u] = now + 2000; continue; }
            ++xpads;
            any = true;
            if (st.buttons & kBack) select_down |= 1u << u;
            State s;
            s.buttons = st.buttons;
            s.lx = st.lx;
            s.ly = st.ly;
            Merge(all, s);
        }
        if (xpads != last_x || pads.size() != last_h) {
            last_x = xpads;
            last_h = static_cast<uint32_t>(pads.size());
            g_x_count.store(last_x);
            g_h_count.store(last_h);
        }
        g_stick.store(static_cast<uint16_t>(all.lx) | (static_cast<uint32_t>(static_cast<uint16_t>(all.ly)) << 16), std::memory_order_relaxed);
        g_state.store(all.buttons | (any ? 0x10000u : 0u), std::memory_order_release);
        const bool fire = hold.Update(all.buttons, now);
        // A player's press that opened or closed the menu never reaches the game; a new press starts clean.
        const uint32_t pressed_now = select_down & ~select_before;
        select_before = select_down;
        uint32_t used = g_used.load(std::memory_order_relaxed) & ~pressed_now;
        if (fire) used |= select_down;
        g_used.store(used, std::memory_order_release);
        if (fire && g_on_open) g_on_open();
        // Wait for a report from any controller, or 8 ms (about 120 looks a second).
        HANDLE events[MAXIMUM_WAIT_OBJECTS];
        DWORD n = 0;
        for (const auto& p : pads) if (p->pending && n < MAXIMUM_WAIT_OBJECTS) events[n++] = p->event;
        if (n) WaitForMultipleObjects(n, events, FALSE, 8);
        else Sleep(8);
    }
}

} // namespace

bool Start(const Config& config)
{
    if (config.xinput_get_state) SetXInput(config.xinput_get_state);
    bool ok = true;
    std::call_once(g_started, [&] {
        g_on_open = config.on_open;
        g_log = config.log;
        // The thread runs as long as the game does: keep this module loaded under it.
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&Start), &self);
        g_hid_ready = g_hid.Load();
        if (!g_hid_ready) Say("controller: the HID list could not be read; Xbox-style pads only");
        HANDLE t = CreateThread(nullptr, 0, &Run, nullptr, 0, nullptr);
        if (!t) { ok = false; Say("controller: the reading thread did not start (error %lu)", GetLastError()); return; }
        SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(t);
    });
    return ok;
}

void SetXInput(void* xinput_get_state)
{
    if (xinput_get_state) g_xinput.store(reinterpret_cast<XInputGetState>(xinput_get_state), std::memory_order_release);
}

State Read(bool* connected)
{
    const uint32_t v = g_state.load(std::memory_order_acquire), st = g_stick.load(std::memory_order_relaxed);
    if (connected) *connected = (v & 0x10000u) != 0;
    State s;
    s.buttons = static_cast<uint16_t>(v & 0xFFFF);
    s.lx = static_cast<int16_t>(static_cast<uint16_t>(st & 0xFFFF));
    s.ly = static_cast<int16_t>(static_cast<uint16_t>(st >> 16));
    return s;
}

uint16_t ForGame(unsigned index, uint16_t buttons, bool resting, uint32_t* packet)
{
    const unsigned i = index & 3;
    const bool used = (g_used.load(std::memory_order_acquire) >> i) & 1u;
    std::lock_guard<std::mutex> lock(g_gate_m);
    uint16_t out = g_gates[i].Filter(buttons, used, GetTickCount64());
    if (resting) out = 0;
    if (packet) *packet = g_packets[i].Shown(*packet, out, resting);
    return out;
}

void Count(uint32_t* xinput, uint32_t* others)
{
    if (xinput) *xinput = g_x_count.load();
    if (others) *others = g_h_count.load();
}

} // namespace na::pad
