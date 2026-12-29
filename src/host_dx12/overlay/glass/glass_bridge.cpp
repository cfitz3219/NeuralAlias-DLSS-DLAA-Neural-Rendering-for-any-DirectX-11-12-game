#include "glass_bridge.hpp"

#include "core/fold_shading.hpp"
#include "core/live_frame_gen.hpp"
#include "core/start_failure.hpp"
#include "host_dx12/overlay/window_stretch.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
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
#include "host_dx12/settings.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/native_present/small_window.hpp"
#include "host_dx12/native_present/size_spoof.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <string>

namespace na::glass {
namespace {

// The strip shows DLAA and two levels (the tester 2026-12-09: "I want 'balanced' taken out of the menu. Whether
// world drawn small or shaders, we'll just have the 2 options"). `stored`: the value of j2_fold_mode behind
// the entry. A stored Balanced from an earlier build (3) is shown and run as Quality.
struct LevelEntry { const char* name; uint32_t stored; };
constexpr LevelEntry kLevelList[] = {{"DLAA", 0}, {"Quality", 1}, {"Performance", 2}};
constexpr int kLevelCount = 3;
constexpr int IndexOfStored(uint32_t v) { return v == 1 || v == na::fold::kLevelBalanced ? 1 : v == 2 ? 2 : 0; }

// What the route that draws the 3D picture small says now; the same reading as the plain menu's
// DLSS level row (fallback_menu.cpp).
bool SmallOnScreen(bool native11, uint32_t stored)
{
    if (na::native_present::OwnFillShare() > 0.f) return true; // the game's own smaller resolution, whatever the level says
    if (!stored) return false;
    if (na::j2::SmallWindowLevel() == stored) return true; // the game's whole picture, upscaled at Present
    if (!native11) return false;
    using State = na::native11::WorldRouteStatus::State;
    const na::native11::WorldRouteStatus world = na::native11::WorldRoute();
    return world.level == stored && (world.state == State::Small || world.state == State::Checking);
}

void SetEnabled(bool on)
{
    na::j2::SwitchByPlayer(on);
    na::eventlog::Emit("glass_menu", "action=enabled value=%u", on ? 1u : 0u);
}

void SetLevel(int index)
{
    if (index < 0 || index >= kLevelCount) return;
    na::settings::Settings& st = na::settings::Get();
    const uint32_t stored = kLevelList[index].stored;
    if (st.level_window_test.load()) { // the level is the window size the game is told; no Fold
        if (st.level_window_asked.exchange(stored) != stored)
            na::eventlog::Emit("glass_menu", "action=level value=%s level_window_test=1 (smaller window, no block shading)", kLevelList[index].name);
        return;
    }
    if (st.small_window.load()) { // smaller-window upscaling: the judge sets the window size or the Fold per frame
        if (st.level_window_asked.exchange(stored) == stored) return;
        st.j2_preset.store(na::j2::kPresetAuto); // the new level selects its own DLSS model
        // A number picked by hand ends here; the new level's own bias is set when it is on screen.
        if (st.j2_texture_detail_x100.load() <= 0) {
            st.j2_texture_detail_x100.store(na::settings::kTextureDetailAuto);
            if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(st));
        }
        na::eventlog::Emit("glass_menu", "action=level value=%s small_window=1", kLevelList[index].name);
        return;
    }
    if (st.j2_fold_mode.load() == stored) return;
    st.j2_fold_mode.store(stored); // not saved: every launch starts on DLAA
    st.j2_preset.store(na::j2::kPresetAuto); // the new level selects its own DLSS model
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

void SetFrameGeneration(int generated)
{
    na::present::SetFrameGeneration(generated > 0 ? static_cast<uint32_t>(generated) : 0u);
}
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
    na::settings::Get().j2_preset.store(v); // both routes read it every frame: DLSS is made again with the model, no restart. Not saved.
    na::eventlog::Emit("glass_menu", "action=dlss_model value=%s", v == 12 ? "L" : v == 13 ? "M" : v == 11 ? "K" : v == 10 ? "J" : "the level's own");
}
// Low Latency Frame Pacing, live, on every card: On (1) or Off (0). The next Present applies it
// (to a game's own Reflex instead, when the game has one).
void SetReflex(int mode)
{
    if (mode < 0 || mode > 1) return;
    na::settings::Get().reflex_mode.store(mode);
    na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=low_latency_frame_pacing value=%s route=%s", mode ? "On" : "Off",
                       na::latency::UsesFramePacer() ? "frame_pacer" : "game_reflex_or_waiting");
}
void SetFrameGenModel(int model) { na::present::SetFrameGenModel(model > 0 ? static_cast<uint32_t>(model) : 0u); }
void SetFrameGenVsync(bool on)
{
    na::present::SetFrameGenVsync(on);
    na::eventlog::Emit("glass_menu", "action=vsync value=%s", on ? "On" : "Off");
}

na::overlay::msaa::Guide msaa_guide;

// LOD Bias is a TOTAL on the game's textures: the menu shows what the game brings plus
// what NeuralAlias adds, the level sets it by itself, and the player may set any total; only the
// difference to the game's own value is added (settings::LodBias and the sampler code do that part).
bool LodChooses()
{
    return na::j2::LodSelectable();
}

void SetLod(int x100)
{
    if (!LodChooses()) return;
    na::settings::Settings& st = na::settings::Get();
    const int32_t total = -static_cast<int32_t>((std::clamp)(x100, 0, 300));
    // The level's own number is "automatic"; any other is a hand pick until the level changes.
    const uint32_t level_now = st.j2_level_shown.load();
    st.j2_texture_detail_x100.store(x100 < 0 || total == na::settings::LevelLodBiasX100(level_now) ? na::settings::kTextureDetailAuto : total);
    st.j2_mip_bias_x100.store(na::settings::DlaaMipBiasX100(st));
    if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(st));
    static int32_t logged = 1;
    if (logged != total) { logged = total; na::eventlog::Emit("glass_menu", "action=lod_bias total=%.2f", total / 100.0); }
}

// ---- Debug menu: the plain menu's test tools, the same calls (fallback_menu.cpp) ----
enum DebugId { kDbgCaptureDlaa = 1, kDbgCapturePresents, kDbgRecord, kDbgView, kDbgSmear, kDbgCrumbs, kDbgIndicator, kDbgJitter, kDbgCaptureDlaaLong, kDbgStretch = 11 }; // 10 (smoke, fire and glass mask) retired: always on
static_assert(kDbgStretch == 11); // the notice above the bar presses it by number (menu.rml)
void SetJitterR2(bool r2);
void (*g_close_menu)() = nullptr;
std::atomic<bool> g_dlaa_capture_start_failed{false};

void DebugAction(int id)
{
    const bool native11 = na::on12::NativeRoute();
    switch (id) {
    case kDbgCaptureDlaa:
    case kDbgCaptureDlaaLong:
        if (!na::j2::Paused() && !na::capture::j2::Armed()) {
            const uint32_t frames = id == kDbgCaptureDlaaLong ? na::settings::kLongJ2CaptureFrames
                : na::settings::Get().j2_capture_frames.load();
            const bool started = na::capture::j2::RequestTimestamped(frames, 1500);
            g_dlaa_capture_start_failed.store(!started, std::memory_order_relaxed);
            if (started && g_close_menu) g_close_menu();
        }
        break;
    case kDbgCapturePresents: {
        constexpr uint32_t kPresentFrames = 40;
        wchar_t dir[MAX_PATH];
        if (na::capture::MakeDir(L"presents", dir, MAX_PATH, true, na::capture::EstimatedBytes(kPresentFrames, true)) &&
            na::capture::RequestPresents(kPresentFrames, dir, 3000)) { // leave 3 s for the menu to close
            if (g_close_menu) g_close_menu();
        }
        break;
    }
    case kDbgRecord: { wchar_t dir[MAX_PATH]; na::dlss_debug::Record(3, dir, MAX_PATH); break; }
    case kDbgView: if (!native11) na::j2::SetDebugView((na::j2::DebugView() + 1) % 4); break;
    case kDbgSmear: if (!native11 && !na::j2::Paused() && !na::j2::SmearTestRunning() && !na::capture::j2::Armed()) na::j2::StartSmearTest(); break;
    case kDbgCrumbs: na::diag::crumbs::SetEnabled(!na::diag::crumbs::Enabled()); break;
    case kDbgJitter: SetJitterR2(na::settings::Get().j2_jitter_r2.load() == 0); break; // R2 (default) <-> Halton, live
    case kDbgStretch: na::overlay::stretch::Toggle(); break;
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
    const bool presents_busy = pc.busy;
    char text[200]{};
    const uint32_t frames = na::settings::Get().j2_capture_frames.load();
    std::snprintf(text, sizeof text, "Capture %u", frames);
    s.debug_capture = {
        {kDbgCaptureDlaa, "DLAA frames, in and out", text, armed, on && !armed},
        {kDbgCapturePresents, "40 frames as shown", "Capture", presents_busy, !presents_busy},
        {kDbgRecord, "Debug folder for a report", "Record", false, !presents_busy && !armed},
    };
    if (frames != na::settings::kLongJ2CaptureFrames) {
        char long_button[32];
        std::snprintf(long_button, sizeof long_button, "Capture %u", na::settings::kLongJ2CaptureFrames);
        s.debug_capture.insert(s.debug_capture.begin() + 1,
            {kDbgCaptureDlaaLong, "Long DLAA capture", long_button, armed, on && !armed});
    }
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
    const na::overlay::stretch::Notice stretch = na::overlay::stretch::Get();
    s.stretch_note = stretch.text;
    // Said for a while, then gone, and gone for good once NeuralAlias has been switched on.
    static uint64_t careful_since = 0;
    static bool careful_done = false;
    if (!careful_since) careful_since = GetTickCount64();
    if (s.enabled || GetTickCount64() - careful_since > 15000) careful_done = true;
    s.careful_note.clear(); // the snapshot is kept from picture to picture
    if (!careful_done && na::settings::SafeStart())
        s.careful_note = "The game did not close normally last time, so NeuralAlias started switched off. Your settings are kept: use the switch to turn it on.";
    else { // as long as it holds: why the levels gain little here, and what the player can do about it
        namespace sw = na::native_present::small_window;
        const sw::Status w = sw::Get();
        na::native_present::Size screen;
        const na::native_present::Size own = na::native_present::OwnFill(&screen);
        if (own.w) {
            char line[240];
            std::snprintf(line, sizeof line, "The game draws %u x %u and DLSS fills your %u x %u screen. In Fullscreen the game's resolution decides how sharp it is, the same at Quality and Performance.",
                          own.w, own.h, screen.w, screen.h);
            s.careful_note = line;
        } else if (w.level && w.fullscreen && w.verdict == sw::Verdict::Fold && w.why == sw::Why::Unsettled)
            s.careful_note = "This game keeps its full size in Fullscreen, so this level gains little here. Pick a smaller resolution in the game's settings and DLSS fills your screen, or use Borderless.";
    }
    s.stretch_offered = stretch.offered;
    s.stretch_on = stretch.on;
    if (stretch.offered) s.debug_diagnose.push_back({kDbgStretch, "Full size on a scaled screen", stretch.on ? "On" : "Off", stretch.on, true});
    // One line: what the last capture is doing, in the earlier menu's words.
    text[0] = 0;
    if (cs.capture_busy) g_dlaa_capture_start_failed.store(false, std::memory_order_relaxed);
    if (g_dlaa_capture_start_failed.load(std::memory_order_relaxed)) {
        std::snprintf(text, sizeof text, "%s", na::capture::CaptureStoragePreparing()
            ? "Making room for the capture. Try again in a moment."
            : "Could not start DLAA capture. Check free disk space or wait for another capture to finish.");
    } else if (pc.frames_requested) {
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

const na::overlay::msaa::Guide& MsaaGuide() { return msaa_guide; }
void DismissMsaa() { msaa_guide.Dismiss(); }
void MsaaDrawn(bool passive) { msaa_guide.Drawn(GetTickCount64(), passive); }

void ChooseMsaa(bool on)
{
    auto& st = na::settings::Get();
    if (on && (!na::game_msaa::Possible() || na::game_msaa::RecentSamples() < 2)) return;
    msaa_guide.Choose(on);
    na::game_msaa::NewChoice();
    st.game_msaa_trial.store(on);
    if (!on && st.game_msaa_off.exchange(0)) na::settings::Save();
    na::eventlog::Emit("glass_menu", "action=msaa_override value=%s", on ? "try" : "off");
}

const na::overlay::msaa::Guide& AdvanceMsaa()
{
    using namespace na::overlay::msaa;
    namespace ms = na::game_msaa;
    if (!ms::Ever()) return msaa_guide;
    auto& st = na::settings::Get();
    const uint32_t samples = ms::RecentSamples();
    const bool delivered = ms::TakeDelivery();
    const auto before = msaa_guide.stage;
    const auto change = msaa_guide.Observe({GetTickCount64(), samples, na::j2::Enabled() && !na::j2::Paused(),
        st.MsaaRequested(), st.game_msaa_trial.load(), ms::Possible(), ms::GivenBack(), ms::InForce(samples),
        delivered, ms::Loading()});
    if (change != Change::None) {
        // A failed first trial never enters the settings file, even if another control saves during it.
        const uint32_t keep = change == Change::Remember ? 1u : 0u;
        const bool changed = st.game_msaa_off.exchange(keep) != keep;
        st.game_msaa_trial.store(false);
        if (changed) na::settings::Save();
    }
    if (before != msaa_guide.stage && msaa_guide.stage != Stage::Quiet)
        na::eventlog::Emit("msaa_notice", "samples=%u state=\"%s\" requested=%d delivered=%d", samples,
            msaa_guide.Title().c_str(), st.MsaaRequested(), delivered);
    return msaa_guide;
}

void FillMsaaNotice(Snapshot& s, bool passive, bool controller)
{
    using na::overlay::msaa::Stage;
    const auto& guide = msaa_guide;
    s.msaa_passive = passive;
    s.msaa_title.clear();
    s.msaa_help.clear();
    s.msaa_action.clear();
    s.msaa_failed = false;
    if (!guide.Visible(GetTickCount64())) return;
    s.msaa_title = guide.Title();
    s.msaa_help = passive ? guide.Hint(controller) : guide.Help();
    if (guide.stage == Stage::Active) {
        if (na::settings::LastSaveResult() == 1) s.msaa_help = "NeuralAlias is running. Override saved for this game.";
        else if (na::settings::LastSaveResult() == 2) s.msaa_help = "NeuralAlias is running. The override could not be saved.";
    }
    if (passive) return;
    s.msaa_failed = guide.stage == Stage::Restored;
    if (guide.Offer()) s.msaa_action = s.msaa_failed ? "Try again" : "Override MSAA";
}

// Show frame-start to GPU-finish timing. Never substitute the session mean for Off.
static void FillReflex(Snapshot& s, const na::settings::Settings& st)
{
    const auto l = na::latency::GetStats();
    s.reflex_offered = true; // Low Latency Frame Pacing: every DX11 and DX12 game, any graphics card
    s.frame_pacer = na::latency::UsesFramePacer();
    const int mode = st.reflex_mode.load() > 0 ? 1 : 0;
    s.reflex = mode;
    if (l.timing == na::latency::Timing::None || l.timing == na::latency::Timing::Game) { s.reflex_note = l.timing_why; return; }
    char text[192];
    if (s.frame_pacer) { // our own clock, the same on every card, Off and On alike
        na::latency::PacerReading(text, sizeof text);
        s.reflex_note = text;
        return;
    }
    const char* status = nullptr;
    if (l.timing == na::latency::Timing::Present && !l.present_frames)
        status = "Waiting for the first game frame.";
    else if (l.last_gameplay.settings.mode != mode || !l.available)
        status = "Waiting for the new setting.";
    else if (mode >= 0 && l.set_result != 0)
        status = "The driver did not apply the setting.";
    else if (mode >= 0 && (!l.status_valid || l.low_latency != 0)) // NeuralAlias keeps the driver's own mode off
        status = "Waiting for the driver to confirm the setting.";
    else if (!l.last_gameplay.confirmed && l.latency_result != 0)
        status = "No GPU timing from the driver.";
    l.last_gameplay.FormatGameplay(text, status);
    s.reflex_note = text;
}

static void FillNeuralRendering(Snapshot& s, const na::settings::Settings& st, bool offered)
{
    const auto status = na::nr::GetStats();
    s.nr_offered = offered;
    s.nr_on = st.nr_enabled.load() != 0;
    s.nr_can = offered && (s.nr_on || (na::nr::HasRuntime() && !status.latched_off));
    s.nr_model = st.nr_model.load() == 1 ? 1 : 0;
    s.nr_style_count = offered ? static_cast<int>(na::nr::kStyleCount) : 1;
    s.nr_style = static_cast<int>(na::nr::ClampStyle(st.nr_style.load()));
    s.nr_strength = static_cast<int>((std::min)(st.nr_intensity.load(), 100u));
    s.nr_hdr = status.hdr != 0;
    s.nr_paper_white = static_cast<int>(st.nr_paper_white.load());
    s.nr_note = s.nr_on ? status.reason : "";
}

// Why the picture work is not running, in a few words the player can act on or at least understand. The full text is
// in the log. Empty: nothing here says it better than "Failed to start".
static const char* ReasonWords(const char* text)
{
    const na::dlss::Capabilities caps = na::dlss::GetCapabilities();
    if (caps.needs_driver_update) return "Needs a newer graphics driver";
    struct Said { const char* part; const char* words; };
    static const Said kSaid[] = {
        {"in-game anti-aliasing", "Turn off in-game MSAA"},
        {"DirectX 11 error checker", "DirectX's error checker is on"},
        {"game's own MSAA is back on", "The game's own MSAA is back on"},
        {"MSAA scene colour", "Please disable all in-game AA"},
        {"DLSS is not available on this GPU", "No DLSS on this graphics card"},
        {"DLSS did not start on this device", "DLSS could not start"},
        {"NVIDIA runtime", "DLSS could not start"},
        {"FSR Native AA and upscaling require", "FSR 3.1 could not start"},
        {"Device removed", "The graphics driver restarted"},
        {"Could not allocate", "Not enough graphics memory"},
        {"colour format cannot be written", "Picture format not supported"},
        {"depth format is not supported", "Depth format not supported"},
        {"No supported camera", "Waiting for the 3D scene"},
        {"Waiting for", "Waiting for the 3D scene"},
        {"is not held from a live game view", "Waiting for the 3D scene"},
        {"Scene resources are not available", "Waiting for the 3D scene"},
    };
    for (const char* from : {text, caps.available ? "" : caps.reason})
        for (const Said& said : kSaid) if (std::strstr(from, said.part)) return said.words;
    return "";
}
// The same with the code of the step that refused (core/start_failure.hpp), when it is the start that failed: the log
// says the rest under that code.
static std::string ShortReason(const char* text, bool native11)
{
    using na::start_failure::Step;
    const na::dlss::Capabilities caps = na::dlss::GetCapabilities();
    Step step = native11 ? static_cast<Step>(na::native_d3d11::StartFailure()) : Step::None;
    if (step == Step::None && caps.start_failed) step = caps.attached ? Step::NotHere : Step::Runtime;
    char sign[96];
    na::start_failure::Sign(step, ReasonWords(text), sign, sizeof sign);
    return sign;
}

void FillSnapshot(Snapshot& s, const char* game, bool loupe_open)
{
    na::settings::Settings& st = na::settings::Get();
    s.game = game ? game : "";
    s.sharpness = static_cast<int>((std::min)(st.j2_sharpness.load(), 100u));
    FillMsaaNotice(s, false, false);
    s.enabled = !na::j2::Paused();
    s.jitter_r2 = st.j2_jitter_r2.load() != 0;
    const bool native11 = na::on12::NativeRoute();
    const uint32_t stored = st.level_window_test.load() || st.small_window.load() ? st.level_window_asked.load() : st.j2_fold_mode.load();
    s.level = IndexOfStored(stored);
    s.levels.clear();
    const bool fsr = na::dlss::UsingFsr316();
    const char* native_name = fsr ? "FSR Native AA" : "DLAA";
    for (int i = 0; i < kLevelCount; ++i) s.levels.push_back({i == 0 ? native_name : kLevelList[i].name, true});

    char running_text[240]{};
    s.word.clear();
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
        const bool game_aa = std::strstr(running_text, "in-game anti-aliasing") != nullptr;
        // DLSS or FSR that this PC cannot start will not become ready by waiting.
        const na::dlss::Capabilities caps = na::dlss::GetCapabilities();
        const bool cannot = caps.needs_driver_update || (!caps.available && caps.reason[0]) ||
                            (native11 && (na::native_d3d11::StartFailure() != 0 || na::native11::StoodBack())); // also a step before DLSS: it said Preparing for good
        const bool turning_msaa_off = std::strstr(running_text, na::game_msaa::kSwitching) != nullptr; // a moment, not a failure
        const bool stopped = (ran_before && !turning_msaa_off) || game_aa || cannot || na::game_msaa::GivenBack();
        s.status = stopped ? PictureStatus::FailedToStart : PictureStatus::Preparing;
        if (stopped) s.word = ShortReason(running_text, native11);
    } else {
        ran_before = true;
        if (SmallOnScreen(native11, stored)) s.status = PictureStatus::Upscaled;
        else if (stored != 0 && stored != na::fold::kLevelBalanced && st.j2_level_shown.load() == stored)
            s.status = PictureStatus::UpscaledShaders;
        else if (native11 ? na::native_d3d11::FoldRefused(stored) : na::j2::FoldRefused(stored))
        {
            s.status = PictureStatus::FailedToStart;
            s.word = "This level can't run here";
        }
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
            applied = bound.BiasApplied(in_use);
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
    using na::overlay::msaa::Stage;
    s.game_msaa_on = st.MsaaRequested();
    s.game_msaa_met = s.game_msaa_on || (na::game_msaa::RecentSamples() > 1 && na::game_msaa::Possible());
    if (s.enabled) {
        // A failed first start has no previous running picture. The guard's actual outcome
        // takes priority over a stale "Preparing" caption from either renderer.
        switch (msaa_guide.stage) {
        case Stage::Restored:
        case Stage::Blocked:
        case Stage::Unsupported:
            s.status = PictureStatus::FailedToStart;
            s.word = msaa_guide.stage == Stage::Restored ? "Game MSAA restored" : "Turn off in-game MSAA";
            break;
        case Stage::Testing: s.status = PictureStatus::Preparing; s.word.clear(); break;
        default: break;
        }
    }
    s.fg_offered = na::present::LiveFrameGeneration();
    s.fg_vsync = na::present::ScreenSync();
    FillNeuralRendering(s, st, !fsr && na::nr::HasRuntime());
    FillReflex(s, st);
    s.dlss_model = static_cast<int>(na::j2::ModelShown());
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
    // After a failure it shows Off and stays locked until it can run.
    s.fg_can = !na::present::FrameGenFailure() && (can || fg_on || std::strstr(why, "waiting for DLSS") != nullptr);
    char sign[64]{};
    if (s.fg_offered && !loupe_open) na::present::FrameGenSign(sign, sizeof sign);
    s.fg_note = sign;
}

Actions HostActions(void (*close)())
{
    Actions a;
    a.set_enabled = &SetEnabled;
    a.set_level = &SetLevel;
    a.set_sharpness = &SetSharpness;
    a.commit = &Commit;
    a.set_frame_generation = &SetFrameGeneration;
    a.set_frame_gen_model = &SetFrameGenModel;
    a.set_frame_gen_vsync = &SetFrameGenVsync;
    a.set_game_msaa = &ChooseMsaa;
    a.dismiss_msaa = &DismissMsaa;
    a.set_dlss_model = &SetDlssModel;
    a.set_neural_rendering = &SetNeuralRendering;
    a.set_upscaler = &SetUpscaler;
    a.set_nr_model = &SetNrModel;
    a.set_nr_style = &SetNrStyle;
    a.set_nr_strength = &SetNrStrength;
    a.set_nr_paper_white = &SetNrPaperWhite;
    a.set_jitter_r2 = &SetJitterR2;
    a.set_lod = &SetLod;
    a.set_reflex = &SetReflex;
    a.debug = &DebugAction;
    g_close_menu = close;
    a.close = close;
    return a;
}

} // namespace na::glass
