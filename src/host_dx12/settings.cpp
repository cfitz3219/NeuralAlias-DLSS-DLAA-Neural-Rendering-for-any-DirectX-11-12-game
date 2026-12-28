#include "core/dxbc_centroid.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/overlay/screen_sync.hpp"
#include "core/jitter_domain.hpp"
#include "core/anisotropic_auto.hpp"
#include "core/live_frame_gen.hpp"

#include <shlobj.h>
#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <algorithm>
#include <vector>
#include <string>

// Persistence: games under Program Files run unelevated, so writes next to
// the game DLL fail silently (A17 finding). Defaults are read from the
// deploy-time ini beside the DLL; user changes are saved to and preferred
// from %LOCALAPPDATA%\NeuralAlias\NeuralAliasSL.ini.
namespace na::settings {
namespace {
#define NA_PERSISTED_FIELDS(F) F(enabled) F(dlss_mode) F(follow_game_resolution) F(preset) F(rr_preset) F(text_bold) F(menu_edge) F(fill_screen) F(win_x) F(win_y) F(win_w) F(win_h) F(nr_enabled) F(nr_intensity) F(nr_style) F(nr_structure) F(nr_tone) F(nr_skin) F(nr_paper_white) F(nr_hdr_mode) F(nr_model) F(motion_enabled) F(motion_grid) F(motion_perf) F(motion_downscale) F(j2_sharpness) F(j2_color_contrast) F(j2_hud_nis) F(game_msaa_off) F(j2_scale_mode) F(j2_preset) F(j2_mip_bias_x100) F(j2_texture_detail_x100) F(reflex_mode) F(fg_enabled) F(fg_mode) F(fg_preset) F(fg_multiplier) F(fg_target_fps) F(fg_frozen_at) F(fg_profile_override) F(native_fg_mode) F(native_fg_frames)
Settings g_settings;
Settings g_loaded_values;
std::atomic<bool> g_nr_user_touched{false};
std::atomic<bool> g_renderer_managed{false},g_renderer_ready{false},g_primary{false};
std::atomic<SaveDispatcher> g_save_dispatcher{nullptr};
std::atomic<uint32_t> g_failure_pending{0},g_safe_reason_code{0};
HANDLE g_renderer_journal=INVALID_HANDLE_VALUE;
HANDLE g_journal_election=nullptr;

wchar_t g_ini_defaults[MAX_PATH] = {};
wchar_t g_ini_user[MAX_PATH] = {};
wchar_t g_msaa_key[MAX_PATH] = {};
std::atomic<uint32_t> g_last_save{0};
std::mutex g_nr_write_mutex;
NrWrite g_nr_writes[16]{};
uint64_t g_nr_write_sequence=0;
std::atomic<bool> g_session_started{false},g_session_failed{false},g_safe_start{false};
std::atomic<uint32_t> g_safe_overrides{0};
uint32_t g_saved_switches[6]{};
wchar_t g_fg_game[64]{}; // Route B: Frame Generation is remembered per game under [fg_games] <this key>
bool g_safe_profile=false;
wchar_t g_session_marker[MAX_PATH]{};
const char* reason_text(uint32_t code){return code==2?"freeze":code==3?"crash":code?"unclean":"none";}
uint32_t reason_code(const char* text){return text && !strcmp(text,"freeze")?2u:text && !strcmp(text,"crash")?3u:1u;}
uint32_t PersistedSwitch(uint32_t slot,uint32_t current) {
    const uint32_t mask=1u<<slot;
    if(!(g_safe_overrides.load()&mask))return current;
    if(current){g_safe_overrides.fetch_and(~mask);return current;}
    return g_saved_switches[slot]; // saving another control must not save our forced OFF
}

void resolve_user_ini()
{
    if (g_ini_user[0]) return;
    wchar_t* local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        wchar_t dir[MAX_PATH];
        swprintf_s(dir, L"%s\\NeuralAlias", local);
        CreateDirectoryW(dir, nullptr);
        wchar_t scope[64]{};
        if (g_ini_defaults[0]) GetPrivateProfileStringW(L"settings", L"scope", L"", scope, 64, g_ini_defaults);
        bool valid = scope[0] != 0;
        for (const wchar_t* c = scope; *c; ++c)
            valid &= (*c >= L'a' && *c <= L'z') || (*c >= L'A' && *c <= L'Z') ||
                     (*c >= L'0' && *c <= L'9') || *c == L'-' || *c == L'_';
        if (valid) {
            swprintf_s(dir, L"%s\\NeuralAlias\\%s", local, scope);
            CreateDirectoryW(dir, nullptr);
        }
        swprintf_s(g_ini_user, L"%s\\NeuralAliasSL.ini", dir);
        // Installed games have their own scope. An unscoped host can share its preferences
        // with unrelated games, so use the executable path there. Never inherit the old
        // default-on game_msaa_off bit: it was written even without a player's choice.
        if (valid) wcscpy_s(g_msaa_key, scope);
        else {
            const auto n = GetModuleFileNameW(nullptr, g_msaa_key, MAX_PATH);
            if (!n || n >= MAX_PATH || wcschr(g_msaa_key, L'=')) g_msaa_key[0] = 0;
        }
        CoTaskMemFree(local);
    }
}

void load_from(const wchar_t* ini, bool only_if_present,Settings& target=g_settings)
{
    if (!ini || !ini[0]) return;
    if (only_if_present && GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES) return;
    target.game_msaa_off.store(only_if_present && g_msaa_key[0] &&
        GetPrivateProfileIntW(L"msaa_override_games", g_msaa_key, 0, ini) == 1);
    target.enabled.store(GetPrivateProfileIntW(L"dlss", L"enabled", 1, ini) ? 1u : 0u);
    uint32_t mode = GetPrivateProfileIntW(L"dlss", L"mode", 0, ini);
    if (mode >= static_cast<uint32_t>(DlssMode::Count)) mode = 0;
    target.dlss_mode.store(mode);
    target.follow_game_resolution.store(GetPrivateProfileIntW(L"dlss", L"follow_game_resolution", 0, ini) ? 1u : 0u);
    int preset = static_cast<int>(
        GetPrivateProfileIntW(L"dlss", L"preset", static_cast<UINT>(-1), ini));
    target.preset.store((preset >= 1 && preset <= 13) ? preset : -1);
    const int rr_preset = static_cast<int>(GetPrivateProfileIntW(L"dlss", L"rr_preset", 0, ini));
    target.rr_preset.store(rr_preset >= 4 && rr_preset <= 6 ? rr_preset : 0);
    const UINT edge = GetPrivateProfileIntW(L"overlay", L"menu_edge", only_if_present ? target.menu_edge.load() : 0u, ini);
    target.menu_edge.store(edge <= 3 ? edge : 0u);
    target.text_bold.store(
        GetPrivateProfileIntW(L"overlay", L"text_bold", 0, ini) ? 1u : 0u);
    target.fill_screen.store(GetPrivateProfileIntW(L"present", L"fill_screen", 0, ini) ? 1u : 0u);
    target.win_x.store(static_cast<int32_t>(GetPrivateProfileIntW(L"overlay", L"win_x", 0, ini)));
    target.win_y.store(static_cast<int32_t>(GetPrivateProfileIntW(L"overlay", L"win_y", 0, ini)));
    target.win_w.store(static_cast<int32_t>(GetPrivateProfileIntW(L"overlay", L"win_w", 0, ini)));
    target.win_h.store(static_cast<int32_t>(GetPrivateProfileIntW(L"overlay", L"win_h", 0, ini)));
    auto pct = [&](const wchar_t* key, uint32_t def) {
        int v = static_cast<int>(GetPrivateProfileIntW(L"nr", key, def, ini));
        return static_cast<uint32_t>(v < 0 ? 0 : (v > 100 ? 100 : v));
    };
    const bool nr=GetPrivateProfileIntW(L"nr",L"enabled",0,ini)!=0;
    if(&target==&g_settings)SetNrEnabled(nr,only_if_present?NrWriteSource::UserIni:NrWriteSource::DefaultIni);
    else target.nr_enabled.store(nr?1u:0u);
    // Until the 0.9.0 beta 100 was NVIDIA's default look; since then 50 is, and 100 doubles the fine detail. [nr] scale=2
    // says so in the file. The versions between saved no such line, but each saved a key the beta did not know (their own
    // controls, some gone since). A saved strength with none of them is an old one. 0 stays off.
    const uint32_t intensity = pct(L"intensity", 50);
    const auto holds = [&](const wchar_t* section, const wchar_t* key) { return GetPrivateProfileIntW(section, key, -1, ini) != static_cast<UINT>(-1); };
    const bool old_scale = holds(L"nr", L"intensity") && !holds(L"nr", L"scale") && !holds(L"j2", L"see_through") &&
        !holds(L"j2", L"game_msaa_off") && !holds(L"motion", L"effort");
    target.nr_intensity.store(old_scale ? (intensity + 1) / 2 : intensity);
    const int nr_style = static_cast<int>(GetPrivateProfileIntW(L"nr", L"style", -1, ini));
    if (nr_style >= 0) target.nr_style.store(static_cast<uint32_t>(nr_style));
    else if (!only_if_present) target.nr_style.store(0);
    {
        const int current = static_cast<int>(GetPrivateProfileIntW(L"j2", L"sharpen_v2", -1, ini));
        const int legacy = static_cast<int>(GetPrivateProfileIntW(L"j2", L"sharpen", -1, ini));
        if (current >= 0 && (legacy < 0 || legacy == static_cast<int>((SharpenStrength(current) + 1) / 2)))
            target.j2_sharpness.store((std::min)(static_cast<uint32_t>(current), 100u));
        else if (legacy >= 0)
            target.j2_sharpness.store(SharpenSliderFromLegacy(legacy));
        else {
            const int old = static_cast<int>(GetPrivateProfileIntW(L"j2", L"sharpness", -1, ini));
            if (old >= 0) target.j2_sharpness.store(SharpenSliderFromLegacy(((std::min)(old, 150) + 1) / 2));
            else if (!only_if_present) target.j2_sharpness.store(kDefaultSharpenSlider);
        }
        target.j2_color_contrast.store(1); // always on (Cort 2026-12-20: the switch is gone); a saved 0 is ignored
        const int hud = static_cast<int>(GetPrivateProfileIntW(L"j2", L"hud_nis", 50, ini));
        target.j2_hud_nis.store(static_cast<uint32_t>(hud < 0 ? 0 : (hud > 100 ? 100 : hud)));
        // Legacy flow and flow_loosen keys are ignored by this build.
        {
            // Hidden [j2] anisotropic_filter (no menu control): -1 / auto, 0 / off, 16 / force.
            // The old menu key [j2] anisotropic is not read: a level saved by the removed control
            // must not override automatic filtering.
            int32_t af_setting = 0;
            if (ReadAnisotropicFilter(ini, &af_setting)) target.af_mode.store(af_setting);
            else if (!only_if_present) target.af_mode.store(-1);
        }
        {
            wchar_t js[16] = {};
            // _v2 (2026-12-01): R2 became the default; a Halton saved under the old key was only the old default
            GetPrivateProfileStringW(L"j2", L"jitter_sequence_v2", L"r2", js, 16, ini);
            target.j2_jitter_r2.store(_wcsicmp(js, L"halton") == 0 ? 0u : 1u);
        }
        na::dxbc::g_shade_on_surface.store(GetPrivateProfileIntW(L"j2", L"shade_on_surface", 1, ini) != 0); // a test switch, never written
        // DLSS | FSR 3.1 (More): 0 DLSS, 1 FSR 3.1. What is used also depends on the card and on FSR's files being installed.
        target.j2_upscaler.store(GetPrivateProfileIntW(L"j2", L"upscaler", 0, ini) == 1 ? 1u : 0u);
        wchar_t mb[32] = {};
        GetPrivateProfileStringW(L"j2", L"mip_bias", L"-1.0", mb, 32, ini);
        double mbv = _wtof(mb);
        if (mbv != mbv) mbv = -1.0; // Windows reads the word "nan" as a number, and it slips through every limit
        mbv = mbv < -4.0 ? -4.0 : (mbv > 0.0 ? 0.0 : mbv);
        target.j2_mip_bias_x100.store(static_cast<int32_t>(mbv * 100.0 + (mbv < 0 ? -0.5 : 0.5)));
        {
            // [j2] texture_detail: "auto" (default) or the total the menu's Texture mip bias row
            // chose, 0 to -2.25. Separate from the old mip_bias key on purpose: values saved by
            // the earlier menu (Off, Light) must not come back as today's choice.
            wchar_t detail_text[32] = {};
            GetPrivateProfileStringW(L"j2", L"texture_detail", L"auto", detail_text, 32, ini);
            wchar_t* detail_end = nullptr;
            const double detail_total = wcstod(detail_text, &detail_end);
            // The tester 2026-11-28: the LOD bias sets itself for the level in use. A number picked in the menu
            // lasts until the level is changed or the game is closed, so a saved one is not taken up
            // again: every launch starts automatic.
            (void)detail_total; (void)detail_end;
            target.j2_texture_detail_x100.store(kTextureDetailAuto);
        }
        // The DLSS model: each level selects its own letter, and a picked one lasts until the level is changed or the
        // game is closed (Cort 2026-12-21). A letter saved by an earlier build ([j2] preset, preset_v2) is not taken up.
        target.j2_preset.store(255);
        const uint32_t sm = GetPrivateProfileIntW(L"j2", L"scale_mode", 0, ini);
        target.j2_scale_mode.store(sm > 4 ? 0 : sm);
        const uint32_t jf = GetPrivateProfileIntW(L"j2", L"jitter_conv_flow", 0, ini);
        const uint32_t jn = GetPrivateProfileIntW(L"j2", L"jitter_conv_final", 0, ini);
        target.j2_jitter_conv_flow.store(jf > 3 ? 0 : jf);
        target.j2_jitter_conv_final.store(jn > 3 ? 0 : jn);
        const int js = static_cast<int>(GetPrivateProfileIntW(L"j2", L"jitter_shift", 1, ini));
        target.j2_jitter_shift.store(js < 0 ? -1 : (js > 0 ? 1 : 0));
        target.j2_restart_ramp.store((std::min)(64u, static_cast<uint32_t>(GetPrivateProfileIntW(L"j2", L"restart_ramp", 8, ini))));
        const int vj = static_cast<int>(GetPrivateProfileIntW(L"j2", L"viewport_jitter", 1, ini));
        target.j2_viewport_jitter.store(vj < 0 ? -1 : (vj > 0 ? 1 : 0));
        {   // Automatic unless the hidden key holds it by hand. The earlier menu's saved [j2] draw_replay is not taken up.
            wchar_t orp[8] = {};
            GetPrivateProfileStringW(L"j2", L"object_replay", L"auto", orp, 8, ini);
            const bool by_hand = orp[0] == L'0' || orp[0] == L'1';
            target.j2_object_replay_auto.store(by_hand ? 0u : 1u);
            target.j2_draw_replay.store(orp[0] == L'1' ? 1u : 0u);
        }
        target.j2_replay_budget.store(GetPrivateProfileIntW(L"j2", L"replay_vertex_budget", 1000000, ini));
        target.j2_replay_movers.store(GetPrivateProfileIntW(L"j2", L"replay_movers", 1, ini) ? 1u : 0u);
        const int cam = static_cast<int>(GetPrivateProfileIntW(L"j2", L"camera", 1, ini));
        target.j2_camera.store(cam < 0 || cam > 2 ? 1 : cam);
    }
    target.referee_every_ms.store(GetPrivateProfileIntW(L"referee", L"every_ms", target.referee_every_ms.load(), ini));
    target.referee_log_s.store(GetPrivateProfileIntW(L"referee", L"log_seconds", target.referee_log_s.load(), ini));
    target.nr_structure.store(pct(L"structure", 100));
    target.nr_tone.store(pct(L"tone", 0));
    target.nr_skin.store(pct(L"skin", 100));
    int pw = static_cast<int>(GetPrivateProfileIntW(L"nr", L"paper_white", 200, ini));
    target.nr_paper_white.store(static_cast<uint32_t>(pw < 80 ? 80 : (pw > 1000 ? 1000 : pw)));
    uint32_t hm = GetPrivateProfileIntW(L"nr", L"hdr_mode", 0, ini);
    target.nr_hdr_mode.store(hm > 2 ? 0 : hm);
    target.nr_model.store(GetPrivateProfileIntW(L"nr", L"model", 0, ini) == 1 ? 1u : 0u);
    target.motion_enabled.store(GetPrivateProfileIntW(L"motion", L"enabled", 0, ini) ? 1u : 0u);
    uint32_t mg = GetPrivateProfileIntW(L"motion", L"grid", 4, ini);
    target.motion_grid.store(mg == 1 || mg == 2 || mg == 4 ? mg : 4);
    // "perf" was written by every earlier build as the old standard (5) and no menu ever set it, so a saved
    // "perf" is nobody's choice: the level is read under its own name, and the old key is removed on save.
    uint32_t mp = GetPrivateProfileIntW(L"motion", L"effort", 10, ini);
    target.motion_perf.store(mp == 5 || mp == 10 || mp == 20 ? mp : 10);
    uint32_t mdz = GetPrivateProfileIntW(L"motion", L"downscale", 2, ini);
    target.motion_downscale.store(mdz == 1 || mdz == 2 || mdz == 4 ? mdz : 2);
    int reflex = static_cast<int>(GetPrivateProfileIntW(L"latency", L"reflex", 1, ini));
    target.reflex_mode.store(reflex == 0 ? 0 : 1); // Low Latency Frame Pacing: Off or On (an older Boost reads as On)
    target.fg_enabled.store(GetPrivateProfileIntW(L"fg", L"enabled", 0, ini) ? 1u : 0u);
    target.fg_hud_move.store(GetPrivateProfileIntW(L"fg", L"hud_move", 1, ini) ? 1u : 0u);
    const UINT fg_preset = GetPrivateProfileIntW(L"fg", L"preset", 1, ini);
    target.fg_preset.store(fg_preset >= 1 && fg_preset <= 3 ? fg_preset : 1u);
    target.fg_mode.store(GetPrivateProfileIntW(L"fg", L"mode", 1, ini) ? 1u : 0u);
    uint32_t fm = GetPrivateProfileIntW(L"fg", L"multiplier", 2, ini);
    target.fg_multiplier.store(fm < 2 ? 2 : (fm > 6 ? 6 : fm));
    uint32_t ft = GetPrivateProfileIntW(L"fg", L"target_fps", 0, ini);
    target.fg_target_fps.store(ft > 1000 ? 0 : ft);
    target.fg_frozen_at.store(GetPrivateProfileIntW(L"fg", L"frozen_at", 0, ini)); // A69
    const UINT nfm = GetPrivateProfileIntW(L"native_fg", L"mode", 0, ini);
    target.native_fg_mode.store(nfm <= 3 ? nfm : 0u);
    const UINT nff = GetPrivateProfileIntW(L"native_fg", L"frames", 0, ini);
    target.native_fg_frames.store(nff <= 5 ? nff : 0u);
}
} // namespace

Settings& Get() { return g_settings; }

void ConfigureReferee(bool added_dlaa, bool gpu_checks)
{
    // Route B owns this decision. A saved value from the old switch must
    // never override it during startup, a save, or renderer election.
    bool requested = added_dlaa;
    if (!added_dlaa) {
        const UINT deployed = g_ini_defaults[0] && GetPrivateProfileIntW(L"referee", L"enabled", 0, g_ini_defaults);
        requested = g_ini_user[0] ? GetPrivateProfileIntW(L"referee", L"enabled", deployed, g_ini_user) != 0 : deployed != 0;
    }
    const bool active = requested && gpu_checks;
    g_settings.referee_enabled.store(active);
    na::eventlog::Emit("referee_start", "automatic_dlaa=%u gpu_checks=%u enabled=%u",
                       unsigned(added_dlaa), unsigned(gpu_checks), unsigned(active));
}
void SetNrEnabled(bool enabled,NrWriteSource source,uint32_t input_flags) {
    std::lock_guard<std::mutex> lock(g_nr_write_mutex);
    if(source==NrWriteSource::Overlay){g_safe_overrides.fetch_and(~2u);g_nr_user_touched.store(true);} // explicit Off is also a user choice
    const auto before=g_settings.nr_enabled.exchange(enabled?1u:0u);
    const auto sequence=++g_nr_write_sequence;
    g_nr_writes[(sequence-1)%16]={sequence,GetTickCount64(),GetCurrentThreadId(),before,enabled?1u:0u,source,input_flags};
}
NrWriteHistory GetNrWrites() {
    std::lock_guard<std::mutex> lock(g_nr_write_mutex);
    NrWriteHistory out;
    out.count=static_cast<uint32_t>((std::min)(g_nr_write_sequence,uint64_t{16}));
    const auto first=g_nr_write_sequence-out.count;
    for(uint32_t i=0;i<out.count;++i) out.entries[i]=g_nr_writes[(first+i)%16];
    return out;
}

void SetIniPath(const wchar_t* path)
{
    if (path) wcsncpy_s(g_ini_defaults, path, _TRUNCATE);
}

namespace {
char g_effective[1024] = {};
// Where a key's effective value came from: the user ini wins when it holds the key
// (load order above), else the game's deployed ini, else the built-in default.
const char* source_of(const wchar_t* section, const wchar_t* key)
{
    wchar_t v[8] = {};
    if (g_ini_user[0] && GetPrivateProfileStringW(section, key, L"\x01", v, 8, g_ini_user) && v[0] != 1) return "user";
    if (g_ini_defaults[0] && GetPrivateProfileStringW(section, key, L"\x01", v, 8, g_ini_defaults) && v[0] != 1) return "game";
    return "builtin";
}
void describe_effective()
{
    // Log what the runtime actually uses, with the origin of each setting.
    std::snprintf(g_effective, sizeof g_effective,
        "settings_effective game_ini=\"%ls\" user_ini=\"%ls\" j2.flow_loosen=%u(%s) j2.preset=%u(%s) j2.sharpen=%u(%s) "
        "j2.hud_nis=%u(%s) j2.scale_mode=%u(%s) j2.mip_bias_x100=%d(%s) dlss.mode=%u(%s) dlss.preset=%d(%s) j2.camera=%d(%s)",
        g_ini_defaults, g_ini_user,
        kObjectFlowLoosen, "builtin",
        g_settings.j2_preset.load(), "level",
        g_settings.j2_sharpness.load(), [] {
            const char* source = "builtin";
            for (const auto* key : {L"sharpen_v2", L"sharpen", L"sharpness"}) {
                const auto* at = source_of(L"j2", key);
                if (!strcmp(at, "user")) return at;
                if (!strcmp(at, "game")) source = at;
            }
            return source;
        }(),
        g_settings.j2_hud_nis.load(), source_of(L"j2", L"hud_nis"),
        g_settings.j2_scale_mode.load(), source_of(L"j2", L"scale_mode"),
        g_settings.j2_mip_bias_x100.load(), source_of(L"j2", L"mip_bias"),
        g_settings.dlss_mode.load(), source_of(L"dlss", L"mode"),
        g_settings.preset.load(), source_of(L"dlss", L"preset"),
        g_settings.j2_camera.load(), source_of(L"j2", L"camera"));
}
} // namespace
const char* EffectiveSummary() { return g_effective; }

const wchar_t* UserIniPath()
{
    resolve_user_ini();
    return g_ini_user;
}

// This game's own Frame Generation choice, from [fg_games]. The shared [fg] keys belong to other games.
static uint32_t read_game_fg(Settings& into)
{
    const uint32_t stored = g_ini_user[0] ? GetPrivateProfileIntW(L"fg_games", g_fg_game, 0, g_ini_user) : 0u;
    const uint32_t generated = na::fglive::GeneratedFromStored(stored);
    into.fg_mode.store(0);                 // Fixed: exactly the chosen count
    into.fg_multiplier.store(generated + 1 < 2 ? 2 : generated + 1);
    into.fg_target_fps.store(0);
    into.fg_enabled.store(generated ? 1u : 0u);
    return generated;
}

void BindFrameGenerationToGame(const wchar_t* game)
{
    wchar_t key[64]{};
    for (size_t i = 0, k = 0; game && game[i] && k + 1 < 64; ++i) {
        const wchar_t c = game[i];
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'-') key[k++] = c;
    }
    wcsncpy_s(g_fg_game, key, _TRUNCATE);
    if (!key[0]) return;
    resolve_user_ini();
    const uint32_t generated = read_game_fg(g_settings);
    if (g_safe_overrides.load() & (1u << 3)) {  // started safe after a crash: off, the choice is kept
        g_saved_switches[3] = generated ? 1u : 0u;
        g_settings.fg_enabled.store(0);
    }
    g_loaded_values.fg_enabled.store(g_settings.fg_enabled.load());
    g_loaded_values.fg_mode.store(0);
    g_loaded_values.fg_multiplier.store(g_settings.fg_multiplier.load());
    g_settings.fg_model.store(na::fglive::ModelFromStored(g_ini_user[0] ? GetPrivateProfileIntW(L"fg_model_games", key, 0, g_ini_user) : 0u));
    g_settings.fg_steady.store(g_ini_user[0] ? (GetPrivateProfileIntW(L"fg_steady_games", key, 1, g_ini_user) ? 1u : 0u) : 1u);
    // V-Sync On (default) / Off, this game's own choice (fg/our-own-screen-sync).
    na::present::SetScreenSync(!g_ini_user[0] || GetPrivateProfileIntW(L"fg_vsync_games", key, 1, g_ini_user) != 0,
                               "from this game's saved choice");
}
const wchar_t* FrameGenerationGameKey() { return g_fg_game; }

void Load()
{
    load_from(g_ini_defaults, false);
    // Test controls belong to this game only. Never persist them into the
    // user's shared menu preferences or inherit them from a different game.
    wchar_t checks[16]{};
    if (g_ini_defaults[0]) GetPrivateProfileStringW(L"diagnostics", L"motion_checks", L"", checks, 16, g_ini_defaults);
    g_settings.motion_checks.store(checks[0]>=L'0' && checks[0]<=L'7' && !checks[1] ?
        uint32_t(checks[0]-L'0') : Settings::kMotionChecks);
    g_settings.motion_repeat.store(!g_ini_defaults[0] || GetPrivateProfileIntW(L"diagnostics", L"motion_repeat", 1, g_ini_defaults) != 0);
    g_settings.motion_trace.store(g_ini_defaults[0] && GetPrivateProfileIntW(L"diagnostics", L"motion_trace", 0, g_ini_defaults) == 1);
    g_settings.game_msaa_one_sample.store(g_ini_defaults[0] && GetPrivateProfileIntW(L"diagnostics", L"game_msaa_one_sample", 0, g_ini_defaults) == 1);
    g_settings.fg_real_slot.store(!g_ini_defaults[0] || GetPrivateProfileIntW(L"diagnostics", L"fg_real_slot", 1, g_ini_defaults) != 0);
    g_settings.fg_profile_override.store(g_ini_defaults[0] && GetPrivateProfileIntW(L"fg", L"profile_override", 0, g_ini_defaults) == 1);
    resolve_user_ini();
    load_from(g_ini_user, true); // user choices win when present
    {   // Diagnostic switch: the package's ini, then the user's when it names it, then the environment (tests).
        UINT worker = g_ini_defaults[0] ? GetPrivateProfileIntW(L"diagnostics", L"handover_worker", 1, g_ini_defaults) : 1u;
        if (g_ini_user[0]) worker = GetPrivateProfileIntW(L"diagnostics", L"handover_worker", worker, g_ini_user);
        wchar_t env[4] = {};
        if (GetEnvironmentVariableW(L"NA_HANDOVER_WORKER", env, 4)) worker = env[0] == L'0' ? 0u : 1u;
        g_settings.handover_worker.store(worker ? 1u : 0u);
    }
    ApplyAnisotropicMode();
    PollHiddenSettings(); // records the ini times, so only a later edit counts as a change
    wchar_t fraction[8]{};
    if (g_ini_defaults[0]) GetPrivateProfileStringW(L"diagnostics", L"motion_fraction", L"", fraction, 8, g_ini_defaults);
    const unsigned bits = fraction[0] >= L'0' && fraction[0] <= L'7' && !fraction[1] ? unsigned(fraction[0] - L'0') : 7u;
    g_settings.motion_fraction.store(bits);
    na::eventlog::Emit("motion_fraction", "offset=%u fit=%u image=%u", bits & 1u, (bits >> 1) & 1u, bits >> 2);
    // Insertion mode is an explicit per-game deployment choice, never inherited
    // from another game's global menu preferences.
    g_settings.j2_inline.store(g_ini_defaults[0] && GetPrivateProfileIntW(L"j2", L"inline", 0, g_ini_defaults) != 0);
    // Route choice is per game too: automatic unless this game's ini forces one (diagnosis).
    {
        wchar_t rt[16] = {};
        if (g_ini_defaults[0]) GetPrivateProfileStringW(L"j2", L"route", L"auto", rt, 16, g_ini_defaults);
        g_settings.j2_route.store(!_wcsicmp(rt, L"between") ? 1u : (!_wcsicmp(rt, L"inline") ? 2u : 0u));
    }
    if (g_ini_defaults[0]) { // evidence capture: per game, diagnostic
        const UINT f = GetPrivateProfileIntW(L"j2", L"capture_frames", kDefaultJ2CaptureFrames, g_ini_defaults);
        g_settings.j2_capture_frames.store(f < 1 ? 1u : (f > 240 ? 240u : f));
        g_settings.j2_capture_key.store(GetPrivateProfileIntW(L"j2", L"capture_key", 0x77, g_ini_defaults) & 0xFFu);
        g_settings.j2_capture_after_s.store(GetPrivateProfileIntW(L"j2", L"capture_after_seconds", 0, g_ini_defaults));
        // Automatic evidence captures (test packages): sessions per run, cooldown between them.
        g_settings.j2_capture_auto.store(GetPrivateProfileIntW(L"j2", L"capture_auto", 0, g_ini_defaults));
        g_settings.j2_capture_cooldown_s.store(GetPrivateProfileIntW(L"j2", L"capture_cooldown_seconds", 20, g_ini_defaults));
    }
#define REMEMBER(member) g_loaded_values.member.store(g_settings.member.load());
    NA_PERSISTED_FIELDS(REMEMBER)
#undef REMEMBER
    // The old keys remain readable as launch hints. New observations go
    // through the Referee's game record instead of writing to the settings.
    na::jitter::Remembered().enabled.store(true);
    if (const uint32_t c = g_settings.j2_jitter_conv_flow.load()) na::jitter::Remembered().Put(na::jitter::kStageFlow, 0, c, true);
    if (const uint32_t c = g_settings.j2_jitter_conv_final.load()) na::jitter::Remembered().Put(na::jitter::kStageFinal, 0, c, true);
    describe_effective();

}

bool SaveFromWorker()
{
    if(g_renderer_managed.load() && !g_primary.load()){g_last_save.store(2);return false;}
    resolve_user_ini();
    const wchar_t* ini = g_ini_user[0] ? g_ini_user : g_ini_defaults;
    if (!ini[0]) {
        g_last_save.store(2);
        return false;
    }
    wchar_t v[32];
    bool ok = true;
    swprintf_s(v, L"%u", PersistedSwitch(0,g_settings.enabled.load()));
    ok &= WritePrivateProfileStringW(L"dlss", L"enabled", v, ini) != 0;
    swprintf_s(v, L"%u", g_settings.dlss_mode.load());
    ok &= WritePrivateProfileStringW(L"dlss", L"mode", v, ini) != 0;
    swprintf_s(v, L"%u", g_settings.follow_game_resolution.load());
    ok &= WritePrivateProfileStringW(L"dlss", L"follow_game_resolution", v, ini) != 0;
    swprintf_s(v, L"%d", g_settings.preset.load());
    ok &= WritePrivateProfileStringW(L"dlss", L"preset", v, ini) != 0;
    swprintf_s(v, L"%d", g_settings.rr_preset.load());
    ok &= WritePrivateProfileStringW(L"dlss", L"rr_preset", v, ini) != 0;
    swprintf_s(v, L"%u", g_settings.menu_edge.load());
    ok &= WritePrivateProfileStringW(L"overlay", L"menu_edge", v, ini) != 0;
    swprintf_s(v, L"%u", g_settings.text_bold.load());
    ok &= WritePrivateProfileStringW(L"overlay", L"text_bold", v, ini) != 0;
    swprintf_s(v, L"%u", g_settings.fill_screen.load());
    ok &= WritePrivateProfileStringW(L"present", L"fill_screen", v, ini) != 0;
    struct { const wchar_t* key; int32_t value; } win[] = {
        {L"win_x", g_settings.win_x.load()}, {L"win_y", g_settings.win_y.load()},
        {L"win_w", g_settings.win_w.load()}, {L"win_h", g_settings.win_h.load()}};
    for (const auto& kv : win) {
        swprintf_s(v, L"%d", kv.value);
        ok &= WritePrivateProfileStringW(L"overlay", kv.key, v, ini) != 0;
    }
    struct { const wchar_t* key; uint32_t value; } nr[] = {
        {L"enabled", PersistedSwitch(1,g_settings.nr_enabled.load())},   {L"intensity", g_settings.nr_intensity.load()},
        {L"structure", g_settings.nr_structure.load()}, {L"tone", g_settings.nr_tone.load()},
        {L"skin", g_settings.nr_skin.load()},         {L"paper_white", g_settings.nr_paper_white.load()},
        {L"hdr_mode", g_settings.nr_hdr_mode.load()}, {L"model", g_settings.nr_model.load()},
        {L"style", g_settings.nr_style.load()}};
    for (const auto& kv : nr) {
        swprintf_s(v, L"%u", kv.value);
        ok &= WritePrivateProfileStringW(L"nr", kv.key, v, ini) != 0;
    }
    ok &= WritePrivateProfileStringW(L"nr", L"scale", L"2", ini) != 0; // what the strength above means (load_from)
    // Backend selection is automatic; remove the obsolete user preference.
    ok &= WritePrivateProfileStringW(L"experimental",L"nvrhi",nullptr,ini)!=0;
    struct { const wchar_t* key; uint32_t value; } motion[] = {
        {L"enabled", PersistedSwitch(2,g_settings.motion_enabled.load())}, {L"grid", g_settings.motion_grid.load()}, {L"effort", g_settings.motion_perf.load()},
        {L"downscale", g_settings.motion_downscale.load()}};
    for (const auto& kv : motion) {
        swprintf_s(v, L"%u", kv.value);
        ok &= WritePrivateProfileStringW(L"motion", kv.key, v, ini) != 0;
    }
    ok &= WritePrivateProfileStringW(L"motion", L"perf", nullptr, ini) != 0; // the old standard under its old name
    ok &= WritePrivateProfileStringW(L"j2", L"color_contrast", g_settings.j2_color_contrast.load() ? L"1" : L"0", ini) != 0;
    const auto sharpness = g_settings.j2_sharpness.load();
    swprintf_s(v, L"%u", (std::min)(sharpness, 100u));
    ok &= WritePrivateProfileStringW(L"j2", L"sharpen_v2", v, ini) != 0;
    // Older binaries retain the same approximate strength if the user rolls back.
    swprintf_s(v, L"%u", (SharpenStrength(sharpness) + 1) / 2);
    ok &= WritePrivateProfileStringW(L"j2", L"sharpen", v, ini) != 0;
    WritePrivateProfileStringW(L"j2", L"sharpness", nullptr, ini); // the old sharpening-scale key
    swprintf_s(v, L"%u", (std::min)(g_settings.j2_hud_nis.load(), 100u));
    ok &= WritePrivateProfileStringW(L"j2", L"hud_nis", v, ini) != 0;
    // The removed menu control's key; [j2] anisotropic_filter is hidden and never written here.
    WritePrivateProfileStringW(L"j2", L"anisotropic", nullptr, ini);
    ok &= WritePrivateProfileStringW(L"j2", L"jitter_sequence_v2", g_settings.j2_jitter_r2.load() ? L"r2" : L"halton", ini) != 0;
    if (g_msaa_key[0])
        ok &= WritePrivateProfileStringW(L"msaa_override_games", g_msaa_key, g_settings.game_msaa_off.load() ? L"1" : L"0", ini) != 0;
    else if (g_settings.game_msaa_off.load()) ok = false;
    WritePrivateProfileStringW(L"j2", L"see_through", nullptr, ini); // the removed see-through mask's key
    ok &= WritePrivateProfileStringW(L"j2", L"upscaler", g_settings.j2_upscaler.load() == 1 ? L"1" : L"0", ini) != 0;
    WritePrivateProfileStringW(L"j2", L"draw_replay", nullptr, ini); // the removed menu control's key
    swprintf_s(v, L"%d", g_settings.j2_camera.load());
    ok &= WritePrivateProfileStringW(L"j2", L"camera", v, ini) != 0;
    {
        // Never a picked DLSS model (see load_from). Earlier builds read these two keys: both say automatic to them.
        ok &= WritePrivateProfileStringW(L"j2", L"preset_v2", L"auto", ini) != 0;
        ok &= WritePrivateProfileStringW(L"j2", L"preset", L"L", ini) != 0;
        swprintf_s(v, L"%u", g_settings.j2_scale_mode.load());
        ok &= WritePrivateProfileStringW(L"j2", L"scale_mode", v, ini) != 0;

        swprintf_s(v, L"%.2f", static_cast<int32_t>(PersistedSwitch(5,static_cast<uint32_t>(g_settings.j2_mip_bias_x100.load()))) / 100.0);
        ok &= WritePrivateProfileStringW(L"j2", L"mip_bias", v, ini) != 0;
        const int32_t detail = g_settings.j2_texture_detail_x100.load();
        if (detail > 0) swprintf_s(v, L"auto");
        else swprintf_s(v, L"%.2f", detail / 100.0);
        ok &= WritePrivateProfileStringW(L"j2", L"texture_detail", v, ini) != 0;
    }
    swprintf_s(v, L"%d", static_cast<int32_t>(PersistedSwitch(4,static_cast<uint32_t>(g_settings.reflex_mode.load()))));
    ok &= WritePrivateProfileStringW(L"latency", L"reflex", v, ini) != 0;
    if (g_fg_game[0]) {
        // Route B: this game's own Frame Generation choice, as the shown multiplier (0 = Off). The
        // shared [fg] keys belong to other games and stay as they are.
        // Off because it failed is not the player's choice: theirs stays, and the next start tries it again.
        const uint32_t on = PersistedSwitch(3, g_settings.fg_enabled.load());
        swprintf_s(v, L"%u", na::fglive::StoredFromGenerated(on ? g_settings.fg_multiplier.load() - 1 : g_settings.fg_kept.load()));
        ok &= WritePrivateProfileStringW(L"fg_games", g_fg_game, v, ini) != 0;
        swprintf_s(v, L"%u", g_settings.fg_steady.load() ? 1u : 0u);
        ok &= WritePrivateProfileStringW(L"fg_steady_games", g_fg_game, v, ini) != 0;
        swprintf_s(v, L"%u", na::present::ScreenSync() ? 1u : 0u);
        ok &= WritePrivateProfileStringW(L"fg_vsync_games", g_fg_game, v, ini) != 0;
        swprintf_s(v, L"%u", na::fglive::ModelFromStored(g_settings.fg_model.load()));
        ok &= WritePrivateProfileStringW(L"fg_model_games", g_fg_game, v, ini) != 0;
    } else {
        struct { const wchar_t* key; uint32_t value; } fg[] = {
            {L"enabled", PersistedSwitch(3,g_settings.fg_enabled.load())}, {L"mode", g_settings.fg_mode.load()}, {L"preset", g_settings.fg_preset.load()},
            {L"multiplier", g_settings.fg_multiplier.load()}, {L"target_fps", g_settings.fg_target_fps.load()},
            {L"frozen_at", g_settings.fg_frozen_at.load()}};
        for (const auto& kv : fg) {
            swprintf_s(v, L"%u", kv.value);
            ok &= WritePrivateProfileStringW(L"fg", kv.key, v, ini) != 0;
        }
    }
    swprintf_s(v, L"%u", g_settings.native_fg_mode.load());
    ok &= WritePrivateProfileStringW(L"native_fg", L"mode", v, ini) != 0;
    swprintf_s(v, L"%u", g_settings.native_fg_frames.load());
    ok &= WritePrivateProfileStringW(L"native_fg", L"frames", v, ini) != 0;
    g_last_save.store(ok ? 1u : 2u);
    return ok;
}

bool Save(){
    if(auto dispatch=g_save_dispatcher.load(std::memory_order_acquire))return dispatch();
    return SaveFromWorker();
}
void SetSavePending(){g_last_save.store(3);}
static std::atomic<bool> g_comparison_baseline{false};
bool ComparisonBaseline() { return g_comparison_baseline.load(std::memory_order_acquire); }
void SetComparisonBaseline(bool active) { g_comparison_baseline.store(active, std::memory_order_release); }
bool EffectsReady() {
    return !ComparisonBaseline() && (!g_renderer_managed.load(std::memory_order_acquire) || g_renderer_ready.load(std::memory_order_acquire));
}
bool CanPersist(){return !g_renderer_managed.load() || g_primary.load();}
void DeferForRenderer(SaveDispatcher dispatcher){
    g_renderer_ready.store(false);g_primary.store(false);g_renderer_managed.store(true,std::memory_order_release);
    g_save_dispatcher.store(dispatcher,std::memory_order_release);
}
void PublishRendererReady(){g_renderer_ready.store(true,std::memory_order_release);}
uint32_t LastSaveResult() { return g_last_save.load(); }

// Event log: every persisted setting change, with old and new value and who made it
// (the caller's source tag; the panel, ini reload and mode commit set one).
bool ReadAnisotropicFilter(const wchar_t* ini, int32_t* mode)
{
    if (!ini || !ini[0]) return false;
    wchar_t v[32] = {};
    GetPrivateProfileStringW(L"j2", L"anisotropic_filter", L"", v, 32, ini);
    const wchar_t* p = v;
    while (*p == L' ' || *p == L'\t') ++p;
    if (!*p) return false;
    int32_t m = -1;
    if (!_wcsnicmp(p, L"auto", 4)) m = -1;
    else if (!_wcsnicmp(p, L"off", 3)) m = 0;
    else if (!_wcsnicmp(p, L"force", 5)) m = 16;
    else {
        const int n = _wtoi(p);
        m = n < 0 ? -1 : n == 0 ? 0 : 16;
    }
    *mode = m;
    return true;
}

void ApplyAnisotropicMode()
{
    const int32_t m = g_settings.af_mode.load();
    na::af::Global().SetMode(na::af::ModeFromSetting(m));
}

bool PollHiddenSettings()
{
    // Live without a menu or restart: the hidden key is
    // re-read when either ini file changes, checked at most once a second.
    // Never destroyed: the discovery thread may still poll while the process exits.
    static std::mutex& m = *new std::mutex();
    static ULONGLONG last_check = 0;
    static FILETIME seen[2] = {};
    std::lock_guard<std::mutex> lk(m);
    const ULONGLONG now = GetTickCount64();
    if (last_check && now - last_check < 1000) return false;
    last_check = now;
    const wchar_t* files[2] = {g_ini_defaults, g_ini_user};
    bool changed = false;
    for (int i = 0; i < 2; ++i) {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        FILETIME t{};
        if (files[i][0] && GetFileAttributesExW(files[i], GetFileExInfoStandard, &a)) t = a.ftLastWriteTime;
        if (CompareFileTime(&t, &seen[i]) != 0) { seen[i] = t; changed = true; }
    }
    if (!changed) return false;
    int32_t mode = -1, from = 0;
    if (ReadAnisotropicFilter(g_ini_defaults, &from)) mode = from;
    if (g_ini_user[0] && ReadAnisotropicFilter(g_ini_user, &from)) mode = from;
    const int32_t was = g_settings.af_mode.exchange(mode);
    if (was == mode) return false;
    na::eventlog::Emit("setting", "af_mode=%d was=%d source=ini_change", mode, was);
    ApplyAnisotropicMode();
    return true;
}

void WatchChanges(const char* source)
{
    static std::mutex m;
    static bool primed = false;
    static int64_t last[256];
    std::lock_guard<std::mutex> lk(m);
    na::eventlog::ScopedSource tag(source ? source : na::eventlog::Source());
    int i = 0;
#define WATCH(member) { const int64_t v = static_cast<int64_t>(g_settings.member.load()); \
        if (i < 256) { if (primed && last[i] != v) na::eventlog::Emit("setting", "%s=%lld was=%lld", #member, (long long)v, (long long)last[i]); last[i] = v; } ++i; }
    NA_PERSISTED_FIELDS(WATCH)
#undef WATCH
    if (!primed) { // the whole persisted table once, in chunks, so every run starts with all values
        std::string chunk;
#define DUMP(member) { char kv[64]; snprintf(kv, sizeof kv, " %s=%lld", #member, static_cast<long long>(g_settings.member.load())); \
        if (chunk.size() + strlen(kv) > 400) { na::eventlog::Emit("settings_all", "%s", chunk.c_str()); chunk.clear(); } chunk += kv; }
        NA_PERSISTED_FIELDS(DUMP)
#undef DUMP
        if (!chunk.empty()) na::eventlog::Emit("settings_all", "%s", chunk.c_str());
    }
    primed = true;
}

namespace {
void apply_recovery(bool unclean,uint32_t reason){
    g_safe_reason_code.store(unclean?reason:0);g_safe_start.store(unclean);g_safe_overrides.store(unclean?63u:0u);g_safe_profile=false;
    if(!unclean)return;
    g_saved_switches[0]=g_settings.enabled.exchange(0);g_saved_switches[1]=g_settings.nr_enabled.load();
    SetNrEnabled(false,NrWriteSource::SafeStartup);
    g_saved_switches[2]=g_settings.motion_enabled.exchange(0);g_saved_switches[3]=g_settings.fg_enabled.exchange(0);
    g_saved_switches[4]=static_cast<uint32_t>(g_settings.reflex_mode.exchange(0));
    g_safe_profile=g_settings.fg_profile_override.exchange(0)!=0;
    g_saved_switches[5]=static_cast<uint32_t>(g_settings.j2_mip_bias_x100.exchange(0));
}
template<class T> void refresh_field(std::atomic<T>& current,const std::atomic<T>& loaded,const std::atomic<T>& fresh){
    if(static_cast<const void*>(&current)==static_cast<const void*>(&g_settings.nr_enabled) && g_nr_user_touched.load())return;
    T expected=loaded.load();current.compare_exchange_strong(expected,fresh.load());
}
void refresh_unedited(){
    Settings fresh;load_from(g_ini_defaults,false,fresh);load_from(g_ini_user,true,fresh);
    fresh.fg_profile_override.store(g_ini_defaults[0] && GetPrivateProfileIntW(L"fg",L"profile_override",0,g_ini_defaults)==1);
    // A game with its own choice keeps it: the shared [fg] keys read above switched x2 off again a moment after start.
    if(g_fg_game[0])read_game_fg(fresh);
#define REFRESH(member) refresh_field(g_settings.member,g_loaded_values.member,fresh.member);
    NA_PERSISTED_FIELDS(REFRESH)
#undef REFRESH
}
uint32_t read_reason(HANDLE file,bool* primary=nullptr){
    char bytes[96]{};DWORD read=0;ReadFile(file,bytes,sizeof(bytes)-1,&read,nullptr);
    if(primary)*primary=strstr(bytes,"primary=0")==nullptr;
    return strstr(bytes,"freeze")?2u:strstr(bytes,"crash")?3u:1u;
}
void write_journal(uint32_t reason){
    if(g_renderer_journal==INVALID_HANDLE_VALUE)return;
    char bytes[80]{};const int n=snprintf(bytes,sizeof(bytes),"primary=%u\n%s\n",g_primary.load()?1u:0u,reason_text(reason));
    SetFilePointer(g_renderer_journal,0,nullptr,FILE_BEGIN);DWORD written=0;
    WriteFile(g_renderer_journal,bytes,static_cast<DWORD>(n),&written,nullptr);SetEndOfFile(g_renderer_journal);
    FlushFileBuffers(g_renderer_journal);
}
} // namespace

bool BeginRendererSession(bool journal_allowed){
    // Serialized session startup, either on the init/control worker after
    // Present/evaluate evidence or at a successful game NGX Init boundary.
    resolve_user_ini();
    if(!g_ini_user[0])return false; // never create relative journals in a game/work directory
    uint64_t hash=1469598103934665603ull;
    for(const wchar_t* c=g_ini_user;*c;++c){hash^=static_cast<uint64_t>(towlower(*c));hash*=1099511628211ull;}
    wchar_t mutex_name[96]{};swprintf_s(mutex_name,L"Local\\NeuralAliasSettings-%016llx",static_cast<unsigned long long>(hash));
    HANDLE election=CreateMutexW(nullptr,FALSE,mutex_name);
    const DWORD wait=election?WaitForSingleObject(election,2000):WAIT_FAILED;
    if(wait!=WAIT_OBJECT_0 && wait!=WAIT_ABANDONED){if(election)CloseHandle(election);return false;}
    // Election is short-lived. Per-process journal handles, not PID existence,
    // distinguish live renderers from files left by a terminated renderer.
    std::wstring legacy=std::wstring(g_ini_user)+L".session";
    std::wstring pattern=legacy+L".*";
    std::vector<std::wstring> stale;bool live_primary=false;uint32_t recovery=0;
    auto inspect=[&](const std::wstring& path){
        HANDLE file=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        if(file!=INVALID_HANDLE_VALUE){recovery=(std::max)(recovery,read_reason(file));CloseHandle(file);stale.push_back(path);return;}
        const DWORD error=GetLastError();if(error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND)return;
        file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        bool primary=true;if(file!=INVALID_HANDLE_VALUE){read_reason(file,&primary);CloseHandle(file);}
        live_primary|=primary;
    };
    inspect(legacy);
    WIN32_FIND_DATAW data{};HANDLE find=FindFirstFileW(pattern.c_str(),&data);
    if(find!=INVALID_HANDLE_VALUE){
        auto dir=std::wstring(g_ini_user);dir.resize(dir.find_last_of(L"\\/")+1);
        do{
            const wchar_t* suffix=wcsrchr(data.cFileName,L'.');bool numeric=suffix && *++suffix;
            if(numeric)for(const wchar_t* c=suffix;*c;++c)numeric&=*c>=L'0' && *c<=L'9';
            if(numeric && !(data.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY))inspect(dir+data.cFileName);
        }while(FindNextFileW(find,&data));FindClose(find);
    }
    swprintf_s(g_session_marker,L"%s.session.%lu",g_ini_user,GetCurrentProcessId());
    g_renderer_journal=journal_allowed?CreateFileW(g_session_marker,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr):INVALID_HANDLE_VALUE;
    const bool created=g_renderer_journal!=INVALID_HANDLE_VALUE;
    g_primary.store(created && !live_primary);g_session_started.store(created);g_session_failed.store(false);
    if(g_primary.load()){
        // Refresh again under election: another primary may have saved and
        // exited since bootstrap; preserve fields the local UI already edited.
        refresh_unedited();apply_recovery(recovery!=0,recovery?recovery:1);
        for(const auto& path:stale)if(path!=g_session_marker)DeleteFileW(path.c_str());
    }else {refresh_unedited();apply_recovery(!live_primary && recovery!=0,recovery?recovery:1);}
    if(created)write_journal(1);
    ReleaseMutex(election);
    if(created)g_journal_election=election;else CloseHandle(election);
    return g_primary.load();
}
void FlushSessionFailure(){
    const auto pending=g_failure_pending.exchange(0);
    if(pending && g_renderer_journal!=INVALID_HANDLE_VALUE)write_journal(pending);
}

bool SafeStart(){return g_safe_start.load();}
bool SafeProfileRestoreRequired(){return SafeStart() && g_safe_profile;}
const char* SafeStartReason(){return reason_text(g_safe_reason_code.load());}
void MarkSessionFailed(const char* reason) {
    if(!g_session_started.load())return;
    g_session_failed.store(true);const auto code=reason_code(reason);
    if(g_renderer_managed.load()){g_failure_pending.store(code);return;}
    HANDLE file=CreateFileW(g_session_marker,GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file!=INVALID_HANDLE_VALUE){DWORD written=0;const char* text=reason_text(code);WriteFile(file,text,static_cast<DWORD>(strlen(text)),&written,nullptr);FlushFileBuffers(file);CloseHandle(file);}
}
void BeginSession(const wchar_t* marker_path) {
    // Legacy standalone test/host API. Managed production uses renderer evidence.
    if(g_session_started.exchange(true))return;
    if(marker_path)wcsncpy_s(g_session_marker,marker_path,_TRUNCATE);
    else {resolve_user_ini();swprintf_s(g_session_marker,L"%s.session",g_ini_user);}
    HANDLE previous=CreateFileW(g_session_marker,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    const bool unclean=previous!=INVALID_HANDLE_VALUE;uint32_t reason=1;
    if(unclean){reason=read_reason(previous);CloseHandle(previous);}
    apply_recovery(unclean,reason);MarkSessionFailed("unclean");g_session_failed.store(false);
}
void EndSession(uint32_t exit_code) {
    g_renderer_ready.store(false,std::memory_order_release);
    if(!g_session_started.exchange(false)){g_primary.store(false);return;}
    bool elected=false;
    if(g_renderer_managed.load()){
        const auto wait=g_journal_election?WaitForSingleObject(g_journal_election,2000):WAIT_FAILED;
        elected=wait==WAIT_OBJECT_0 || wait==WAIT_ABANDONED;
        FlushSessionFailure();
        if(g_renderer_journal!=INVALID_HANDLE_VALUE){CloseHandle(g_renderer_journal);g_renderer_journal=INVALID_HANDLE_VALUE;}
    }
    if(exit_code==0 && !g_session_failed.load() && g_session_marker[0] && (!g_renderer_managed.load() || elected))DeleteFileW(g_session_marker);
    if(g_journal_election){if(elected)ReleaseMutex(g_journal_election);CloseHandle(g_journal_election);g_journal_election=nullptr;}
    g_primary.store(false);
}

} // namespace na::settings
