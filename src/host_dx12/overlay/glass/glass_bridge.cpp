#include "glass_bridge.hpp"

#include "core/fold_shading.hpp"
#include "core/live_frame_gen.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native11/samplers.hpp"
#include "host_dx12/native_d3d11/live_dlaa.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/nr/nr_controls.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/overlay/dlss_debug.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/scale/auto_scene.hpp"
#include "host_dx12/settings.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace na::glass {
namespace {

// The strip always shows the four levels (Cort 2026-12-01: "Balanced should be seen in both types
// of upscaling. It just grays out when it falls back to fold"). `stored`: the value of j2_fold_mode
// behind the entry (Balanced was added last, so it is 3). Balanced can be picked while the game's 3D
// picture can be drawn small; under the fold (shading in blocks) it is shown greyed out.
struct LevelEntry { const char* name; uint32_t stored; };
constexpr LevelEntry kLevelList[] = {{"DLAA", 0}, {"Quality", 1}, {"Balanced", na::fold::kLevelBalanced}, {"Performance", 2}};
constexpr int kLevelCount = 4;
constexpr int kBalancedIndex = 2;
constexpr int IndexOfStored(uint32_t v) { return v == 1 ? 1 : v == na::fold::kLevelBalanced ? 2 : v == 2 ? 3 : 0; }

// What the route that draws the 3D picture small says now; the same reading as the earlier menu's
// DLSS level row (route_a_panel.cpp).
struct WorldNow { bool balanced_offered = false, small_on_screen = false; };
WorldNow ReadWorld(bool native11, uint32_t stored)
{
    WorldNow w;
    if (native11) {
        using State = na::native11::WorldRouteStatus::State;
        const na::native11::WorldRouteStatus world = na::native11::WorldRoute();
        w.balanced_offered = world.state != State::Held;
        w.small_on_screen = world.state == State::Small || world.state == State::Checking;
    } else {
        const auto world = na::scale::GetAutomaticSceneStats();
        w.balanced_offered = world.manages_levels && !world.held;
        w.small_on_screen = world.delivered_level != 0 && world.delivered_level == stored;
    }
    return w;
}

void SetEnabled(bool on)
{
    // The same steps as the earlier menu's switch (route_a_panel.cpp, DrawLiveDlaa).
    na::j2::SetPaused(!on);
    const auto mip = na::observe::GetMipLiveStats();
    if (mip.enabled && !na::j2::RenderSmall() &&
        (!na::settings::AddedUpscalingAllowed() || na::settings::Get().j2_scale_mode.load() == 0))
        na::observe::SetSamplerMipBiasLive(on ? na::settings::LodBias(na::settings::Get()) : 0.0f);
    na::eventlog::Emit("glass_menu", "action=enabled value=%u", on ? 1u : 0u);
}

void SetLevel(int index)
{
    if (index < 0 || index >= kLevelCount) return;
    na::settings::Settings& st = na::settings::Get();
    const uint32_t stored = kLevelList[index].stored;
    if (index == kBalancedIndex && !ReadWorld(na::on12::NativeRoute(), stored).balanced_offered) return;
    if (st.j2_fold_mode.load() == stored) return;
    st.j2_fold_mode.store(stored); // not saved: every launch starts on DLAA
    // The LOD bias sets itself for the new level; a number picked by hand ends here (as the earlier menu does).
    if (st.j2_texture_detail_x100.load() <= 0) {
        st.j2_texture_detail_x100.store(na::settings::kTextureDetailAuto);
        if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(st));
    }
    na::eventlog::Emit("glass_menu", "action=level value=%s", kLevelList[index].name);
}

void SetSharpness(int percent)
{
    na::settings::Get().j2_sharpness.store(static_cast<uint32_t>((std::clamp)(percent, 0, 100)));
}

void Commit()
{
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=sharpness value=%u", na::settings::Get().j2_sharpness.load());
}

void SetFrameGeneration(int generated) { na::present::SetFrameGeneration(generated > 0 ? static_cast<uint32_t>(generated) : 0u); }
void SetUpscaler(int family)
{
    na::present::SetUpscalerFamily(family == 1 ? 1u : 0u);
    na::eventlog::Emit("glass_menu", "action=upscaler value=%s", family == 1 ? "fsr31" : "dlss");
}
void SetNeuralRendering(bool on)
{
    na::settings::SetNrEnabled(on, na::settings::NrWriteSource::Overlay);
    if (on) na::nr::ResetLatch();
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=neural_rendering value=%s", on ? "on" : "off");
}
// The one strength control: NVIDIA's overall intensity, which scales everything Neural Rendering does.
void SetNrStrength(int percent) { na::settings::Get().nr_intensity.store(static_cast<uint32_t>((std::clamp)(percent, 0, 100))); }
void SetNrPaperWhite(int nits) { na::settings::Get().nr_paper_white.store(static_cast<uint32_t>((std::clamp)(nits, 80, 1000))); }
void SetNrStyle(int index)
{
    if (index < 0 || static_cast<uint32_t>(index) >= na::nr::kStyleCount) return;
    na::settings::Get().nr_style.store(static_cast<uint32_t>(index));
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=nr_style value=%d", index + 1);
}
void SetNrModel(int model)
{
    na::settings::Get().nr_model.store(model == 1 ? 1u : 0u); // the pass makes its feature again on the next frame (no restart)
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=nr_model value=%s", model == 1 ? "Quality (NVIDIA's original model)" : "Fast (NVIDIA's newer model)");
}
void SetDlssModel(int model)
{
    const uint32_t v = model >= 10 && model <= 13 ? static_cast<uint32_t>(model) : na::j2::kPresetAuto;
    na::settings::Get().j2_preset.store(v); // both routes read it every frame: DLSS is made again with the model, no restart
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=dlss_model value=%s", v == 12 ? "L" : v == 13 ? "M" : v == 11 ? "K" : v == 10 ? "J" : "Automatic (L for DLAA and Quality, M for Balanced and Performance)");
}
void SetFrameGenModel(int model) { na::present::SetFrameGenModel(model > 0 ? static_cast<uint32_t>(model) : 0u); }

// LOD Bias is a TOTAL on the game's textures (Cort 2026-12-01): the menu shows what the game brings plus
// what NeuralAlias adds, the level sets it by itself, and the player may set any total; only the
// difference to the game's own value is added (settings::LodBias and the sampler code do that part).
bool LodChooses()
{
    return !na::j2::RenderSmall() && (!na::settings::AddedUpscalingAllowed() || na::settings::Get().j2_scale_mode.load() == 0);
}

void SetLod(int x100)
{
    if (!LodChooses()) return;
    na::settings::Settings& st = na::settings::Get();
    const int32_t total = -static_cast<int32_t>((std::clamp)(x100, 0, 300));
    // The level's own number is "automatic"; any other is a hand pick until the level changes.
    const uint32_t level_now = st.j2_level_shown.load();
    st.j2_texture_detail_x100.store(total == na::settings::LevelLodBiasX100(level_now) ? na::settings::kTextureDetailAuto : total);
    st.j2_mip_bias_x100.store(na::settings::DlaaMipBiasX100(st));
    if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(st));
    static int32_t logged = 1;
    if (logged != total) { logged = total; na::eventlog::Emit("glass_menu", "action=lod_bias total=%.2f", total / 100.0); }
}

// ---- Debug menu: the earlier menu's test tools, the same calls (route_a_panel.cpp) ----
enum DebugId { kDbgCaptureDlaa = 1, kDbgCapturePresents, kDbgRecord, kDbgView, kDbgSmear, kDbgCrumbs, kDbgIndicator, kDbgJitter };
void SetJitterR2(bool r2);
void (*g_close_menu)() = nullptr;

void DebugAction(int id)
{
    const bool native11 = na::on12::NativeRoute();
    switch (id) {
    case kDbgCaptureDlaa:
        if (!na::j2::Paused() && !na::capture::j2::Armed()) {
            na::capture::j2::RequestTimestamped(na::settings::Get().j2_capture_frames.load(), 1500); // starts once the menu has gone
            if (g_close_menu) g_close_menu(); // both capture buttons take the menu out of view (Cort 2026-12-01)
        }
        break;
    case kDbgCapturePresents: {
        wchar_t dir[MAX_PATH];
        if (na::capture::MakeDir(L"presents", dir, MAX_PATH)) {
            na::capture::RequestPresents(40, dir, 3000); // starts 3 s later, so the menu is gone from the pictures
            if (g_close_menu) g_close_menu();
        }
        break;
    }
    case kDbgRecord: { wchar_t dir[MAX_PATH]; na::dlss_debug::Record(3, dir, MAX_PATH); break; }
    case kDbgView: if (!native11) na::j2::SetDebugView((na::j2::DebugView() + 1) % 4); break;
    case kDbgSmear: if (!native11 && !na::j2::Paused() && !na::j2::SmearTestRunning() && !na::capture::j2::Armed()) na::j2::StartSmearTest(); break;
    case kDbgCrumbs: na::diag::crumbs::SetEnabled(!na::diag::crumbs::Enabled()); break;
    case kDbgJitter: SetJitterR2(na::settings::Get().j2_jitter_r2.load() == 0); break; // R2 (default) <-> Halton, live
    case kDbgIndicator: { const auto i = na::dlss_debug::Query(); na::dlss_debug::SetIndicator(!(i.indicator_known && i.indicator)); break; }
    default: return;
    }
    na::eventlog::Emit("glass_menu", "action=debug id=%d", id);
}

void FillDebug(Snapshot& s, bool native11)
{
    const bool on = !na::j2::Paused();
    const bool armed = na::capture::j2::Armed();
    const na::capture::Stats pc = na::capture::GetStats();
    const auto cs = na::capture::j2::GetStats();
    const bool presents_busy = pc.frames_requested != 0 && pc.frames_written < pc.frames_requested;
    char text[200]{};
    std::snprintf(text, sizeof text, "Capture %u", na::settings::Get().j2_capture_frames.load());
    s.debug_capture = {
        {kDbgCaptureDlaa, "DLAA frames, in and out", text, armed, on && !armed},
        {kDbgCapturePresents, "40 frames as shown", "Capture", presents_busy, !presents_busy},
        {kDbgRecord, "Debug folder for a report", "Record", false, !presents_busy && !armed},
    };
    static const char* kViews[] = {"Off", "Motion", "Fine motion", "Depth"};
    const int view = native11 ? 0 : (std::clamp)(na::j2::DebugView(), 0, 3);
    const bool smear = !native11 && na::j2::SmearTestRunning();
    const auto info = na::dlss_debug::Query();
    const bool indicator = info.indicator_known && info.indicator;
    const bool fsr = na::dlss::UsingFsr316();
    s.debug_diagnose = {
        {kDbgView, fsr ? "Show FSR inputs" : "Show what DLAA is given", kViews[view], view != 0, !native11},
        {kDbgSmear, "Smear test, about 20 s", smear ? "Running" : "Start", smear, !native11 && on && !smear && !armed},
        {kDbgCrumbs, "GPU breadcrumbs for crashes", na::diag::crumbs::Enabled() ? "On" : "Off", na::diag::crumbs::Enabled(), true},
        {kDbgJitter, "Jitter pattern", na::settings::Get().j2_jitter_r2.load() ? "R2" : "Halton", false, true},
    };
    if (!fsr) s.debug_diagnose.push_back({kDbgIndicator, "NVIDIA DLSS indicator", indicator ? "On" : "Off", indicator, true});
    // One line: what the last capture is doing, in the earlier menu's words.
    text[0] = 0;
    if (pc.frames_requested) {
        const uint32_t wait_ms = na::capture::DelayRemainingMs();
        if (wait_ms) std::snprintf(text, sizeof text, "Capturing in %u s.", (wait_ms + 999) / 1000);
        else std::snprintf(text, sizeof text, "Shown frames: %u of %u saved, %u errors.", pc.frames_written, pc.frames_requested, pc.errors);
    } else if (cs.requested) {
        std::snprintf(text, sizeof text, "DLAA frames: %u of %u recorded, %u saved, %u errors.", cs.recorded, cs.requested, cs.written, cs.errors);
    } else if (smear) {
        na::j2::SmearTestStatus(text, sizeof text);
    } else std::snprintf(text, sizeof text, "Saved under LocalAppData\\NeuralAlias\\captures.");
    s.debug_note = text;
}

void SetJitterR2(bool r2)
{
    na::settings::Get().j2_jitter_r2.store(r2 ? 1u : 0u);
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=jitter value=%s", r2 ? "R2" : "Halton");
}

} // namespace

bool Applies() { return na::j2::Configured(); }

void FillSnapshot(Snapshot& s, const char* game)
{
    na::settings::Settings& st = na::settings::Get();
    s.game = game ? game : "";
    s.enabled = !na::j2::Paused();
    s.sharpness = static_cast<int>((std::min)(st.j2_sharpness.load(), 100u));
    s.jitter_r2 = st.j2_jitter_r2.load() != 0;
    const bool native11 = na::on12::NativeRoute();
    const uint32_t stored = st.j2_fold_mode.load();
    const WorldNow world = ReadWorld(native11, stored);
    s.level = IndexOfStored(stored);
    s.levels.clear();
    const bool fsr = na::dlss::UsingFsr316();
    const char* native_name = fsr ? "FSR Native AA" : "DLAA";
    for (int i = 0; i < kLevelCount; ++i) s.levels.push_back({i == 0 ? native_name : kLevelList[i].name, i != kBalancedIndex || world.balanced_offered});

    char running_text[240]{};
    bool running;
    if (native11) running = na::native_d3d11::FormatMenuStatus(running_text, sizeof running_text);
    else {
        const auto js = na::j2::GetStats();
        running = js.active;
        if (!running) std::snprintf(running_text, sizeof running_text, "%s", js.reason);
    }
    static bool ran_before = false;
    if (!s.enabled) {
        ran_before = false;
        s.status = PictureStatus::Quiet;
    } else if (!running) {
        const bool stopped = ran_before || std::strstr(running_text, "in-game anti-aliasing");
        s.status = stopped ? PictureStatus::FailedToStart : PictureStatus::Preparing;
    } else {
        ran_before = true;
        if (world.small_on_screen) s.status = PictureStatus::Upscaled;
        else if (stored != 0 && stored != na::fold::kLevelBalanced && st.j2_level_shown.load() != 0)
            s.status = PictureStatus::UpscaledShaders;
        else s.status = stored ? PictureStatus::Preparing : PictureStatus::Quiet;
    }

    // LOD Bias: the total in use (it sets itself per level) and whether it is on screen yet.
    {
        const auto ml = na::observe::GetMipLiveStats();
        s.lod_can = LodChooses();
        const int32_t in_use = s.lod_can ? na::settings::LodBiasX100(st) : int32_t(ml.want_bias * 100.f - 0.5f);
        s.lod_x100 = in_use < 0 ? -in_use : 0;
        bool applied = false;
        if (native11) {
            const auto bound = na::native11::GetSamplerStats();
            applied = bound.material_binds && bound.bias <= float(in_use) / 100.f + 0.005f;
        } else applied = ml.enabled && !ml.preparing && ml.want_bias == ml.live_bias;
        s.lod_word = !s.enabled ? "" : applied ? "Applied" : "Preparing";
    }
    FillDebug(s, native11);

    {   // DLSS | FSR 3.1 (More). The family shown is the one in use; while a switch is on its way the old one stays.
        const na::dlss::UpscalerMenu choice = na::dlss::GetUpscalerMenu();
        s.upscaler_offered = choice.offered;
        s.upscaler = choice.family == na::upscaler::Family::Fsr ? 1 : 0;
        s.dlss_offered = choice.dlss_offered;
        s.fsr_offered = choice.fsr_offered;
    }
    s.fg_offered = na::present::LiveFrameGeneration();
    // Neural Rendering is offered where NVIDIA's runtime for it exists on this route: games that ship DLSS, and games NeuralAlias adds DLSS to when NVIDIA's file for it is installed.
    s.nr_offered = !fsr && na::nr::HasRuntime(); // NVIDIA's product: not shown while FSR 3.1 is the family in use
    s.nr_on = st.nr_enabled.load() != 0;
    s.nr_can = s.nr_offered && (s.nr_on || !na::nr::GetStats().latched_off);
    s.nr_model = st.nr_model.load() == 1 ? 1 : 0;
    { const uint32_t p = st.j2_preset.load(); s.dlss_model = p >= 10 && p <= 13 ? static_cast<int>(p) : 255; }
    s.nr_style_count = s.nr_offered ? static_cast<int>(na::nr::kStyleCount) : 1;
    s.nr_style = static_cast<int>(na::nr::ClampStyle(st.nr_style.load()));
    s.nr_strength = static_cast<int>((std::min)(st.nr_intensity.load(), 100u));
    s.nr_hdr = na::nr::GetStats().hdr != 0; // what the pass itself last worked on
    s.nr_paper_white = static_cast<int>(st.nr_paper_white.load());
    const bool fg_on = st.fg_enabled.load() != 0;
    {
        const uint32_t generated = fg_on ? (st.fg_multiplier.load() > 1 ? st.fg_multiplier.load() - 1 : 1) : 0;
        s.fg_count = static_cast<int>(generated > na::fglive::kMaxGeneratedThisBuild ? na::fglive::kMaxGeneratedThisBuild : generated);
        s.fg_x3 = !fsr && na::fglive::ChoiceOffered(2, na::fg::GetStats().max_supported); // FSR 3.1 generates one picture (x2)
        if (fsr && s.fg_count > 1) s.fg_count = 1;
        const auto model = na::present::GetFrameGenModel();
        s.fg_model = static_cast<int>(model.chosen);
        s.fg_model_note = model.why;
    }
    char why[160]{};
    const bool can = na::fg::Available(why, sizeof why);
    // Before DLSS has started the runtime cannot know yet: the choice is accepted and applied then.
    s.fg_can = can || fg_on || std::strstr(why, "waiting for DLSS") != nullptr;
}

Actions HostActions(void (*open_full_menu)(), void (*close)())
{
    Actions a;
    a.set_enabled = &SetEnabled;
    a.set_level = &SetLevel;
    a.set_sharpness = &SetSharpness;
    a.commit = &Commit;
    a.set_frame_generation = &SetFrameGeneration;
    a.set_frame_gen_model = &SetFrameGenModel;
    a.set_dlss_model = &SetDlssModel;
    a.set_neural_rendering = &SetNeuralRendering;
    a.set_upscaler = &SetUpscaler;
    a.set_nr_model = &SetNrModel;
    a.set_nr_style = &SetNrStyle;
    a.set_nr_strength = &SetNrStrength;
    a.set_nr_paper_white = &SetNrPaperWhite;
    a.set_jitter_r2 = &SetJitterR2;
    a.set_lod = &SetLod;
    a.debug = &DebugAction;
    g_close_menu = close;
    a.open_full_menu = open_full_menu;
    a.close = close;
    return a;
}

} // namespace na::glass
