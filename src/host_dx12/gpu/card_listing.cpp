#include "host_dx12/gpu/card_listing.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"

#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace na::gpu {
namespace {
// gdi32's kernel-graphics calls (documented in d3dkmthk.h, which the plain SDK build does not include).
struct OpenFromLuid { LUID luid; UINT adapter; };
struct QueryInfo { UINT adapter; int type; void* data; UINT size; };
struct CloseAdapter { UINT adapter; };
constexpr int kAdapterType = 15;                 // KMTQAITYPE_ADAPTERTYPE
constexpr UINT kRenders = 1u << 0;               // RenderSupported
constexpr UINT kIndirectDisplay = 1u << 6;       // IndirectDisplayDevice
using KmtFn = LONG(APIENTRY*)(void*);

bool same(LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }

KindFn g_kind_for_test = nullptr;
bool kind(LUID luid, UINT* bits)
{
    if (g_kind_for_test) return g_kind_for_test(luid, bits);
    static const HMODULE gdi = GetModuleHandleW(L"gdi32.dll") ? GetModuleHandleW(L"gdi32.dll") : LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const auto open = gdi ? reinterpret_cast<KmtFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid")) : nullptr;
    static const auto query = gdi ? reinterpret_cast<KmtFn>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo")) : nullptr;
    static const auto close = gdi ? reinterpret_cast<KmtFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
    if (!open || !query || !close) return false;
    OpenFromLuid o{luid, 0};
    if (open(&o) < 0) return false;
    QueryInfo q{o.adapter, kAdapterType, bits, sizeof *bits};
    const bool ok = query(&q) >= 0;
    CloseAdapter c{o.adapter};
    close(&c);
    return ok;
}
// Shows pictures only: not a card. Unknown counts as a card, so nothing is ever replaced on a guess.
bool only_shows(LUID luid) { UINT bits = 0; return kind(luid, &bits) && (bits & kIndirectDisplay) && !(bits & kRenders); }
bool renders(LUID luid) { UINT bits = 0; return kind(luid, &bits) && (bits & kRenders); }

using CreateDevice12Fn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
CreateDevice12Fn g_create12 = nullptr;
HRESULT WINAPI DetourCreateDevice12(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** out)
{
    if (const auto card = CardBehind(adapter)) {
        const HRESULT hr = g_create12(card.Get(), level, riid, out);
        if (SUCCEEDED(hr)) return hr; // refused: exactly what the game asked for, as without us
    }
    return g_create12(adapter, level, riid, out);
}
} // namespace

ComPtr<IDXGIAdapter> CardBehind(IUnknown* asked)
{
    ComPtr<IDXGIAdapter> from, none;
    DXGI_ADAPTER_DESC want{};
    if (!asked || FAILED(asked->QueryInterface(IID_PPV_ARGS(&from))) || FAILED(from->GetDesc(&want)) || !only_shows(want.AdapterLuid)) return none;
    ComPtr<IDXGIFactory> list;
    if (FAILED(from->GetParent(IID_PPV_ARGS(&list)))) return none;
    ComPtr<IDXGIAdapter> card;
    for (UINT i = 0; SUCCEEDED(list->EnumAdapters(i, card.ReleaseAndGetAddressOf())); ++i) {
        DXGI_ADAPTER_DESC d{};
        if (FAILED(card->GetDesc(&d)) || same(d.AdapterLuid, want.AdapterLuid) || d.VendorId != want.VendorId || d.DeviceId != want.DeviceId ||
            d.SubSysId != want.SubSysId || d.Revision != want.Revision || !renders(d.AdapterLuid)) continue;
        static std::atomic<unsigned> told{0};
        if (told.fetch_add(1) < 4)
            na::eventlog::Emit("card_listing", "the game asked for entry %08lX:%08lX of %04X:%04X, which only shows a virtual screen: it gets the card itself, %08lX:%08lX",
                               static_cast<unsigned long>(want.AdapterLuid.HighPart), want.AdapterLuid.LowPart, want.VendorId, want.DeviceId,
                               static_cast<unsigned long>(d.AdapterLuid.HighPart), d.AdapterLuid.LowPart);
        return card;
    }
    return none;
}

void SetKindForTest(KindFn fn) { g_kind_for_test = fn; }

bool InstallCardListing()
{
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        void* create = d3d12 ? reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
        ok = create && na::hooking::HookFunction(create, reinterpret_cast<void*>(&DetourCreateDevice12), reinterpret_cast<void**>(&g_create12));
        if (!ok) na::eventlog::Emit("card_listing", "D3D12CreateDevice could not be watched: a game that picks a virtual screen's entry keeps it");
    });
    return ok;
}
} // namespace na::gpu
