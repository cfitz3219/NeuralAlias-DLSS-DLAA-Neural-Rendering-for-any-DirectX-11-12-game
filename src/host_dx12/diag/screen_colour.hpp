#pragma once
// What decides how bright and how saturated a game looks after its picture has left the game: each screen's HDR state,
// Windows' automatic HDR (for every game, and Windows' own choice for this one), its graphics card choice for this game,
// and the colour space the game set on its swap chain. One `screen_colour` event at the start and one for every change,
// so a picture that turns too bright can be told apart from one the game or NeuralAlias drew that way. Reads only.
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/host_boot/host_boot.hpp"

namespace na::screen_colour {

inline std::string WindowsChoice(const wchar_t* name)
{
    wchar_t text[512]{};
    DWORD bytes = sizeof text - sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", name, RRF_RT_REG_SZ, nullptr, text, &bytes) != ERROR_SUCCESS)
        return "none";
    std::string out;
    for (const wchar_t* p = text; *p; ++p) out += *p < 128 ? static_cast<char>(*p) : '?';
    return out;
}

// From the status writer's thread, every few seconds. `game_space`: the DXGI colour space the game set, or its "not set".
inline void Tick(int game_space)
{
    static Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    static std::string said;
    const na::host::InternalFactoryScope internal; // our own factory, never the game's
    if ((!factory || !factory->IsCurrent()) && FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.ReleaseAndGetAddressOf())))) return;
    std::string now;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> card;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, card.ReleaseAndGetAddressOf())); ++i) {
        Microsoft::WRL::ComPtr<IDXGIOutput> screen;
        for (UINT k = 0; SUCCEEDED(card->EnumOutputs(k, screen.ReleaseAndGetAddressOf())); ++k) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> full;
            DXGI_OUTPUT_DESC1 d{};
            if (FAILED(screen.As(&full)) || FAILED(full->GetDesc1(&d))) continue;
            char one[160];
            std::snprintf(one, sizeof one, "screen=%ls hdr=%d colour_space=%d bits=%u max_nits=%.0f | ", d.DeviceName,
                          d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? 1 : 0, int(d.ColorSpace), d.BitsPerColor, d.MaxLuminance);
            now += one;
        }
    }
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    now += "windows_all_games=\"" + WindowsChoice(L"DirectXUserGlobalSettings") + "\" windows_this_game=\"" + WindowsChoice(exe) + "\"";
    now += game_space == int(DXGI_COLOR_SPACE_CUSTOM) ? " game_colour_space=not_set" : " game_colour_space=" + std::to_string(game_space);
    if (now == said) return;
    na::eventlog::Emit("screen_colour", "%s %s", said.empty() ? "start" : "CHANGED", now.c_str());
    said = std::move(now);
}

} // namespace na::screen_colour