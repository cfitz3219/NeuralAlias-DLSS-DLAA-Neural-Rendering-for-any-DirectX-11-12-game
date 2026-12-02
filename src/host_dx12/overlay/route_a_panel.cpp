#include "host_dx12/native11/samplers.hpp"
#include "core/temporal_jitter.hpp"
#include <cstring>
#include <cmath>
#include "host_dx12/background/work.hpp"
#include "host_dx12/gpu/mem_alloc.hpp"
#include "host_dx12/gpu/services.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/effects/donut.hpp"
#include "host_dx12/adapters/tlou1/apply.hpp"
#include "host_dx12/adapters/tsushima/apply.hpp"
#include "host_dx12/adapters/unreal/screen_percentage.hpp"
#include "host_dx12/adapters/mode_control.hpp"
#include "host_dx12/scale/native_control.hpp"
#include "host_dx12/sl_boundary/sl_boundary.hpp"
// Route A menu content (A30 redesign): the Picture page (status, master
// switch, mode cards, preset), the Enhancements rows (Ray Reconstruction;
// Neural Rendering and Frame Generation placeholders) and the Details rows
// (Connection, Save pictures for analysis). The host draws the chrome.
// Copy rules: docs/UI-STYLE.md (plain language, one sentence per instruction,
// requested and confirmed state kept distinct).
#include "host_dx12/overlay/route_a_panel.hpp"
#include "host_dx12/overlay/lighting_trials.hpp"
#include "providers/discovery/upscaler_menu.hpp"

#include <shlobj.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <ctime>
#include <string>

#include <imgui.h>
#include <imgui_internal.h>

#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "core/live_frame_gen.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "core/fold_shading.hpp"
#include "host_dx12/j2/native_hud.hpp"
#include "host_dx12/j2/hud_unblend.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/native_d3d11/live_dlaa.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/effects/xegtao.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/motion/live_flow.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/ngx_observe/ngx_observe.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/nr/nr_controls.hpp"
#include "host_dx12/overlay/menu.hpp"
#include "host_dx12/overlay/dlss_debug.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/overlay/na_style.hpp"
#include "host_dx12/overlay/sharpness_preview.hpp"
#include "host_dx12/overlay/overlay.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/scale/live_driver.hpp"
#include "host_dx12/scale/auto_scene.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"

namespace na::overlay {
namespace {
na::tlou1::ApplyStatus engine_apply_status() {
    auto ghost=na::tsushima::GetApplyStatus();
    return ghost.available ? ghost : na::tlou1::GetApplyStatus();
}


using na::settings::DlssMode;

// ---- Requested vs confirmed (DESIGN.md "State contract") ----
// A click records the request and the evidence counters at that moment.
// "Active" needs, after the request: a successful DLSS feature creation
// whose width AND height match what we asked for, at least one evaluate
// since, and evaluates still arriving. Nothing is marked active from the
// act of saving a preference.
struct Request {
    uint64_t sr_creates_at = 0;
    uint64_t evaluates_at = 0;
};
Request g_req;
wchar_t g_capture_dir[MAX_PATH] = {};
uint64_t g_apply_ok_at = 0, g_apply_fail_at = 0; // A46: counters when Apply was clicked
bool g_apply_clicked = false;
constexpr uint64_t kInterruptedAfterPresents = 240; // ~4 s at 60 fps

void note_request()
{
    na::ngx::Stats s = na::ngx::GetStats();
    g_req.sr_creates_at = s.sr_creates;
    g_req.evaluates_at = s.evaluates;
}

// The render size a mode asks for, from the display size the game's DLSS
// actually outputs. NOT from the last optimal-settings call: other callers
// probe it with unrelated sizes (PBZ: 1000x1000, which produced "584x584").
void requested_size(unsigned out_w,unsigned out_h,int mode,unsigned* rw,unsigned* rh){
    *rw=na::mode::AlignedRenderExtent(out_w,mode);*rh=na::mode::AlignedRenderExtent(out_h,mode);
}

bool valid_size(unsigned w, unsigned h) { return w && h && w != 0xFFFFFFFFu && h != 0xFFFFFFFFu; }

// Unreal: the screen percentage for a mode, from the ratios NVIDIA gave the
// engine at startup (PBZ asked with 1000x1000: 333/500/580/667/1000), so our
// request lands exactly on the engine's own table. Defaults if not seen.
float unreal_percent_for_mode(int mode){return na::mode::UnrealPercentForMode(mode);}

enum class Conn { NoDlss, Interrupted, Connected };

Conn connection(const na::ngx::Stats& ngx)
{
    if (!ngx.module_attached || ngx.evaluates == 0) return Conn::NoDlss;
    if (na::overlay::PresentsSinceLastEvaluate() > kInterruptedAfterPresents) return Conn::Interrupted;
    return Conn::Connected;
}

// True when the game created its DLSS feature after our request with the
// requested size and has evaluated it since.
bool confirmed(const na::ngx::Stats& ngx, unsigned rw, unsigned rh)
{
    if (ngx.sr_creates <= g_req.sr_creates_at) return false;
    if (ngx.evaluates <= g_req.evaluates_at) return false;
    if (ngx.last_sr_in_w == 0xFFFFFFFFu || ngx.last_sr_in_h == 0xFFFFFFFFu) return false;
    return ngx.last_sr_in_w == rw && ngx.last_sr_in_h == rh;
}

static const char* kModes[] = {"DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
static const char* kModeLine1[] = {"Full resolution", "More detail", "Middle ground", "More speed", "Maximum speed"};
static const char* kModeLine2[] = {"Highest GPU cost", "Less GPU work", "Detail & speed", "Less fine detail", "Lowest input resolution"};
static const char* kModeHelp[] = {
    "DLAA smooths edges while keeping the game's full drawing resolution.",
    "Quality draws fewer pixels and reconstructs the full-size picture.",
    "Balanced reduces drawing resolution further to favor performance.",
    "Performance prioritizes speed with a larger reduction in drawing resolution.",
    "Ultra Performance draws at one third of each output dimension. Preset L is the recommended starting point."};
// Presets offered: only the ones NVIDIA's SDK marks as usable (A42). Aâ€“D are
// removed, E/F deprecated, G/H/I/N/O revert to default; J and K are the
// current models for DLAA/Quality/Balanced, L and M are the defaults for
// Ultra Performance / Performance. Values are the SDK's numbers.
static const char* kPresets[] = {"Automatic", "J", "K", "L", "M"};
static const int kPresetValues[] = {-1, 10, 11, 12, 13};
static int preset_index(int value)
{
    for (int i = 1; i < 5; ++i)
        if (kPresetValues[i] == value) return i;
    return 0;
}
// Ray Reconstruction's own presets: the SDK marks only D, E and F usable.
static const char* kRrPresets[] = {"Automatic", "D (transformer)", "E (latest transformer)", "F (Ray Reconstruction 2)"};
static const int kRrPresetValues[] = {0, 4, 5, 6};
static int rr_preset_index(int value)
{
    for (int i = 1; i < 4; ++i)
        if (kRrPresetValues[i] == value) return i;
    return 0;
}

void DrawPicture()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    na::ngx::Stats ngx = na::ngx::GetStats();
    na::ngx::OptimalStats opt = na::ngx::GetOptimalStats();
    char buf[200];

    auto engine_apply = engine_apply_status();
    bool engine_busy = engine_apply.stage == na::tlou1::Stage::Queued || engine_apply.stage == na::tlou1::Stage::Entered || engine_apply.stage == na::tlou1::Stage::Rebuilding;
    bool enabled = st.enabled.load() != 0;
    bool follow_game = st.follow_game_resolution.load() != 0;
    int mode = static_cast<int>(st.dlss_mode.load());
    if (mode < 0 || mode >= static_cast<int>(DlssMode::Count)) mode = 0;
    // Display size: the game's last DLSS creation output (the one-pixel rebuild
    // nudge is ignored by rounding through the mode's scale). Fall back to the
    // optimal-callback size only before any creation has been seen.
    unsigned out_w = valid_size(ngx.last_sr_out_w, ngx.last_sr_out_h) ? ngx.last_sr_out_w : opt.last_user_w;
    unsigned out_h = valid_size(ngx.last_sr_out_w, ngx.last_sr_out_h) ? ngx.last_sr_out_h : opt.last_user_h;
    // True when no optimal-settings query for the game's display size has been
    // seen. That is NOT proof the game ignores DLSS's answer: an engine may ask
    // with a reference size (PBZ: 1000x1000) at startup. Used for guidance only.
    const bool game_sets_size = !engine_apply_status().available && valid_size(ngx.last_sr_out_w, ngx.last_sr_out_h) &&
                                !na::ngx::OptimalQueriedFor(ngx.last_sr_out_w, ngx.last_sr_out_h);
    // No longer locks the picture mode (Cort's 16:41 run: the game's only
    // queries were 1000x1000, possibly an engine reference size read at
    // startup, so "no display-size query" is not proof the size can't change).
    // Unreal games: live render-resolution control through the engine's own
    // r.ScreenPercentage (the setting its DLSS menu changes).
    const na::unreal::SpStatus sp = na::unreal::GetScreenPercentageStatus();
    const bool unreal_size = sp.available && !engine_apply_status().available;
    unsigned rw = 0, rh = 0;
    if (valid_size(out_w, out_h)) {
        if (unreal_size) {
            const float pct = unreal_percent_for_mode(mode);
            rw = na::unreal::ExpectedExtent(out_w, pct);
            rh = na::unreal::ExpectedExtent(out_h, pct);
        } else {
            requested_size(out_w, out_h, mode, &rw, &rh);
        }
    }
    if (follow_game && valid_size(ngx.last_sr_in_w, ngx.last_sr_in_h)) {
        rw = ngx.last_sr_in_w; rh = ngx.last_sr_in_h;
    }
    Conn conn = connection(ngx);
    bool blocked = conn != Conn::Connected;

    // Status banner.
    int state = 2;
    const char* text = "";
    if (conn == Conn::NoDlss) {
        text = "Waiting for DLSS. Enable it in the game's video settings.";
    } else if (conn == Conn::Interrupted) {
        text = "Connection interrupted. Active picture settings cannot be confirmed.";
    } else if (!enabled) {
        if (ngx.sr_creates > g_req.sr_creates_at) {
            state = 1;
            text = "NeuralAlias is off. The game's own DLSS settings are in use.";
        } else {
            text = "Returning control to the game. Change the DLSS mode once in the game's settings to apply.";
        }
    } else if (engine_busy) {
        text = engine_apply.reason;
    } else if (game_sets_size && follow_game && !unreal_size) {
        state = 1;
        snprintf(buf, sizeof(buf), "This game has not asked DLSS for its render size in a way NeuralAlias can change (%ux%u now). Pick Performance, Balanced or Quality in the game's video settings; NeuralAlias sets the DLSS preset.", rw, rh);
        text = buf;
    } else if (follow_game) {
        state = 1;
        snprintf(buf, sizeof(buf), "Using the game's resolution: %ux%u. Presets can be changed below.", rw, rh);
        text = buf;
    } else if (engine_apply.stage == na::tlou1::Stage::Failed && engine_apply.choice.mode == static_cast<uint32_t>(mode) && engine_apply.choice.width == rw && engine_apply.choice.height == rh) {
        text = engine_apply.reason;
    } else if (rw && confirmed(ngx, rw, rh)) {
        state = 1;
        snprintf(buf, sizeof(buf), "%s is active.", kModes[mode]);
        text = buf;
    } else {
        snprintf(buf, sizeof(buf), "%s selected. Choose Apply to update the picture.",
                 kModes[mode]);
        text = buf;
    }
    // An NVIDIA app override takes DLSS model control away from NeuralAlias;
    // say so where it is seen first, not only under the preset row.
    {
        const auto drv = na::fg::preset::GetUpscalerOverrides();
        if (state == 1 && enabled && conn == Conn::Connected && (ngx.active_upscaler == 13 ? drv.RrForced() : drv.SrForced())) {
            state = 2;
            text = "A driver DLSS model override is enabled. In the NVIDIA app, set DLSS Override to \"Use 3D app setting\", then restart the game (details under DLSS preset).";
        }
    }
    StatusBanner(state, text);

    // Master switch.
    ImGui::Dummy(ImVec2(0, S(6)));
    ImGui::BeginDisabled(engine_busy || (blocked && conn == Conn::NoDlss));
    BeginRow("Use NeuralAlias", "Control DLSS presets and supported picture settings.", SwitchWidth());
    if (Switch("master", &enabled)) {
        st.enabled.store(enabled ? 1u : 0u);
        if (!enabled) na::mode::Cancel(true); // hand resolution control back to the game
        note_request();
        na::settings::Save();
    }
    EndRow();
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!enabled || engine_busy);
    BeginRow("Use game's resolution", "Choose DLAA, Quality or Ultra Performance in the game's video settings. NeuralAlias can still change presets.", SwitchWidth());
    if (Switch("follow_game_resolution", &follow_game)) {
        st.follow_game_resolution.store(follow_game ? 1u : 0u);
        if (follow_game) na::mode::Cancel(true); // the game's resolution again
        note_request();
        na::settings::Save();
    }
    EndRow();
    ImGui::EndDisabled();

    // Mode cards.
    if (na::tsushima::GetApplyStatus().available && !follow_game)
        Hint("Apply uses Ghost's live graphics-settings update. Fixed picture modes turn dynamic resolution off.");
    SectionTitle("Picture mode");
    ImGui::BeginDisabled(!enabled || blocked || engine_busy || follow_game);
    float avail = ImGui::GetContentRegionAvail().x;
    int cols = avail < S(640) ? 2 : 4; // A44: reflow by available width only
    float gap = S(9);
    float card_w = (avail - gap * (cols - 1)) / cols;
    for (int i = 0; i < static_cast<int>(DlssMode::Count); ++i) {
        if (i % cols != 0) ImGui::SameLine(0.0f, gap);
        if (ModeCard(kModes[i], kModeLine1[i], kModeLine2[i], !follow_game && i == mode, card_w) && i != mode) {
            mode = i;
            st.dlss_mode.store(static_cast<uint32_t>(mode));
            na::mode::Cancel(false); // a running Apply was for the previous choice
            note_request();
            na::settings::Save();
        }
    }
    ImGui::EndDisabled();
    Hint(unreal_size && !follow_game ? "Apply changes the game's own resolution setting, the same one its DLSS menu uses. No restart needed." :
         game_sets_size && !follow_game ? "This game has not asked DLSS for its render size while running. It may only read it at startup: if Apply does not change the size, keep this mode selected and restart the game." :
         follow_game ? "Picture mode follows the game's video settings, including Ultra Performance." : kModeHelp[mode]);

    // Preset + Apply. (A46: the disabled Sharpness row is gone until a
    // sharpening backend exists; a dead control only invites clicks.)
    ImGui::Dummy(ImVec2(0, S(4)));
    BeginGroupBox("picture-group");
    {
        ImGui::BeginDisabled(!enabled || blocked || engine_busy);
        // The game's upscaler decides which preset list applies: Ray Reconstruction
        // (feature 13) has its own keys and only presets D/E/F.
        const bool rr_upscaler = ngx.active_upscaler == 13; // what the game uses NOW (follows its RR toggle)
        int sel = 0;
        if (rr_upscaler) {
            sel = rr_preset_index(st.rr_preset.load());
            BeginRow("Ray Reconstruction preset",
                     "This game upscales with Ray Reconstruction, which has its own models.\nLeave on Automatic unless one looks better. E is required by games that use its depth-of-field guide.",
                     DropdownWidth());
            if (Combo("rr_preset", &sel, kRrPresets, 4, DropdownWidth())) {
                st.rr_preset.store(kRrPresetValues[sel]);
                note_request();
                na::settings::Save();
            }
        } else {
            sel = preset_index(st.preset.load());
            BeginRow("DLSS preset",
                     "Leave on Automatic unless a particular preset looks better.\nJ and K suit DLAA, Quality and Balanced; L and M are meant for Performance modes.",
                     DropdownWidth());
            if (Combo("preset", &sel, kPresets, 5, DropdownWidth())) {
                st.preset.store(kPresetValues[sel]);
                note_request();
                na::settings::Save();
            }
        }
        EndRow();
        ImGui::EndDisabled();
        // The NVIDIA app's "DLSS Override - Model presets" replaces whatever preset
        // the game or NeuralAlias asks for: every choice here would look the same.
        const auto drv = na::fg::preset::GetUpscalerOverrides();
        if (rr_upscaler ? drv.RrForced() : drv.SrForced()) {
            StatusLine(2, rr_upscaler
                ? "A driver Ray Reconstruction model override is enabled and may replace this preset request. In the NVIDIA app, open this game's settings and set DLSS Override (Ray Reconstruction) to \"Use 3D app setting\", then restart the game."
                : "A driver DLSS model override is enabled and may replace this preset request. In the NVIDIA app, open this game's settings and set DLSS Override (Super Resolution model presets) to \"Use 3D app setting\", then restart the game.");
        } else if (ngx.preset_rejected) {
            // The runtime refused a preset hint; the detour already reset the
            // setting in memory (A42). Persist it and say so.
            static bool saved = false;
            if (!saved) { na::settings::Save(); saved = true; }
            StatusLine(2, "NVIDIA's software refused the requested preset, so Automatic is used instead.");
        } else if (sel == 0) {
            Hint("Automatic lets NVIDIA's software choose.");
        } else {
            snprintf(buf, sizeof(buf), "Preset %s requested. Whether NVIDIA's software uses it is not confirmed.",
                     rr_upscaler ? kRrPresets[sel] : kPresets[sel]);
            Hint(buf);
        }
        if (ngx.quality_rejected)
            StatusLine(2, "NVIDIA's software refused the requested mode for this size; the game's own mode is in use.");
        RowDivider();
        bool size_matches = rw && ngx.last_sr_in_w == rw && ngx.last_sr_in_h == rh;
        static bool engine_clicked = false;
        static bool admission_failed = false;
        static bool rebuild_clicked = false;   // generic: window nudge so the game rebuilds its DLSS
        static bool rebuild_refused = false;
        static uint32_t rebuild_attempts_at = 0;
        static bool unreal_clicked = false;
        static bool unreal_refused = false;
        static bool mode_clicked = false;     // one Apply across all resolution methods (mode_control)
        static bool mode_refused = false;
        // Any game upscaler counts: plain DLSS (feature 1) or Ray Reconstruction (13).
        const bool have_upscaler = ngx.active_upscaler != 0;
        // Picture-mode changes go through na::mode (mode_control.hpp): it picks the
        // method this game responds to and confirms the rendered size. Preset-only
        // changes keep the in-place path; with "Use game's resolution" a rebuild
        // carries the preset into the game's own re-creation.
        ImGui::BeginDisabled(!enabled || blocked || !have_upscaler || engine_busy);
        BeginRow("Apply changes", follow_game ? "Update the preset while keeping the game's resolution." : "Update the picture mode and preset together.", ButtonWidth("Apply"));
        if (Button("Apply")) {
            admission_failed = false;
            engine_clicked = rebuild_clicked = rebuild_refused = unreal_clicked = unreal_refused = mode_clicked = mode_refused = false;
            g_apply_clicked = false;
            // Plain DLSS can take a new PRESET in place (A46). A size change, or any
            // change while the game uses Ray Reconstruction, needs the game to
            // re-create its DLSS feature.
            const bool in_place = size_matches && ngx.active_upscaler == 1;
            if (in_place) {
                na::ngx::RequestReapply();
                g_apply_ok_at = ngx.reapplies;
                g_apply_fail_at = ngx.reapply_failures;
                g_apply_clicked = true;
            } else if (!follow_game) {
                // Picture mode: one Apply that picks the method this game responds to
                // (Streamline query, Unreal setting, this game's settings path, rebuild),
                // confirmed by the size the game's DLSS actually renders.
                na::mode::Request mr;
                mr.mode = static_cast<uint32_t>(mode);
                mr.preset = st.preset.load();
                mr.out_w = out_w;
                mr.out_h = out_h;
                mr.render_w = rw;
                mr.render_h = rh;
                mr.unreal_percent = unreal_percent_for_mode(mode);
                mode_clicked = true;
                mode_refused = !na::mode::RequestApply(mr);
            } else {
                rebuild_clicked = true;
                rebuild_attempts_at = na::overlay::GetPictureRebuild().attempts;
                rebuild_refused = !na::overlay::RequestPictureRebuild(rw, rh);
            }
        }
        EndRow();
        ImGui::EndDisabled();
        if (!have_upscaler && enabled)
            Hint("Apply becomes available once the game has started DLSS.");
        if (rebuild_clicked) {
            const auto pr = na::overlay::GetPictureRebuild();
            const auto check = na::ngx::GetSizeConfirmation();
            if (rebuild_refused)
                StatusLine(2, "A previous Apply is still in progress. Try again in a moment.");
            else if (pr.state == 4)
                StatusLine(2, pr.reason[0] ? pr.reason : "The picture could not be rebuilt.");
            else if (pr.attempts == rebuild_attempts_at || pr.state == 1 || pr.state == 2)
                StatusLine(0, "Asking the game to rebuild its picture...");
            else if (check.id && check.id == pr.confirm_id && check.state == 3)
                StatusLine(1, follow_game ? "DLSS rebuilt with the preset request; the game's resolution is retained." : "Applied: the game is now rendering at the selected mode.");
            else if (check.id && check.id == pr.confirm_id && check.state == 4) {
                snprintf(buf, sizeof(buf), check.creations
                    ? "DLSS rebuilt, but the game kept %ux%u. It may only read the render size at startup: keep this mode selected and restart the game, or choose the mode in the game's menu."
                    : "No DLSS rebuild was observed (last %ux%u). Change DLSS or ray tracing once in the game's menu.", check.last_w, check.last_h);
                StatusLine(2, buf);
            } else
                StatusLine(0, "Picture rebuilt; checking the new size...");
        }
        if (mode_clicked) {
            const na::mode::Status ms = na::mode::GetStatus();
            StatusLine(ms.state == na::mode::State::Confirmed ? 1 : ms.state == na::mode::State::Trying ? 0 : 2,
                       mode_refused && ms.state != na::mode::State::Trying ? "A previous Apply is still running. Try again in a moment." : ms.reason);
        }
        if (unreal_clicked) {
            const na::unreal::SpStatus now = na::unreal::GetScreenPercentageStatus();
            const int level = now.state == na::unreal::SpState::Confirmed ? 1 :
                              now.state == na::unreal::SpState::Applying ? 0 : 2;
            StatusLine(unreal_refused && now.state != na::unreal::SpState::Applying ? 2 : level, now.reason);
        }
        if (engine_clicked) {
            auto progress = engine_apply_status();
            if (admission_failed)
                StatusLine(2, progress.available ? "Another change is in progress, or the selection changed. Try Apply again." : progress.reason);
            else if (progress.choice.mode != st.dlss_mode.load() || progress.choice.preset != st.preset.load())
                StatusLine(2, "Selection changed. Choose Apply to update the picture.");
            else
                StatusLine(progress.stage == na::tlou1::Stage::Confirmed ? 1 :
                           (progress.stage == na::tlou1::Stage::Failed || progress.stage == na::tlou1::Stage::Cancelled ? 2 : 0), progress.reason);
        } else if (ngx.reapply_pending)
            StatusLine(0, "Applying the preset at the next frame.");
        else if (g_apply_clicked && ngx.reapplies > g_apply_ok_at)
            StatusLine(1, follow_game ? "Preset request applied; the game's resolution is retained." : "Preset applied. The picture mode already matches your selection.");
        else if (g_apply_clicked && ngx.reapply_failures > g_apply_fail_at)
            StatusLine(2, "The preset could not be applied. The previous setup is still in use.");
        if (BeginDetails("Apply details")) {
            auto progress = engine_apply_status();
            auto check = na::ngx::GetSizeConfirmation();
            if (progress.available) {
                // A game with a hand-written engine adapter (TLOU).
                Hint(progress.stage == na::tlou1::Stage::Confirmed ? "The requested resolution was observed with coherent inputs. Visual quality is checked separately." : "Uses this game's graphics-settings update and waits for matching rendered frames.");
                snprintf(buf, sizeof(buf), "Request %llu; engine updates %llu; rebuilds requested %llu; thread %u.",
                         static_cast<unsigned long long>(progress.request_id), static_cast<unsigned long long>(progress.frame_calls),
                         static_cast<unsigned long long>(progress.triggers), progress.trigger_thread);
                Hint(buf);
                if (progress.request_id && progress.request_id == check.id) {
                    snprintf(buf, sizeof(buf), "Requested %ux%u; observed %ux%u; %u of %u consecutive frames; result %u/%u.",
                             check.req_w, check.req_h, check.last_w, check.last_h, check.streak, check.need, check.state, check.reason);
                    Hint(buf);
                }
            } else if (unreal_size) {
                Hint("Unreal game: Apply sets the engine's r.ScreenPercentage, then checks that the game's next DLSS creation uses the expected size.");
                snprintf(buf, sizeof(buf), "Engine setting now %.1f%%; requested %.1f%% (expect %ux%u); game's DLSS input %ux%u; request %llu.",
                         sp.current, sp.requested, sp.expect_w, sp.expect_h, sp.seen_w, sp.seen_h,
                         static_cast<unsigned long long>(sp.request_id));
                Hint(buf);
            } else {
                // Every other game: the general rebuild (no game-specific code).
                const auto pr = na::overlay::GetPictureRebuild();
                Hint(follow_game ? "Apply retains the engine's render size and quality value. Ray Reconstruction asks the game to rebuild its feature; the preset is a request to NVIDIA's runtime."
                     : ngx.active_upscaler == 1
                         ? "A preset change is applied directly to the game's DLSS. A mode change asks the game to rebuild its picture (its window is resized by one pixel and back), then checks the size it renders."
                         : "Apply asks the game to rebuild its picture (its window is resized by one pixel and back) so it re-creates its DLSS with your mode and preset, then checks the size it renders.");
                snprintf(buf, sizeof(buf), "Rebuilds tried %u, failed %u.", pr.attempts, pr.failures);
                Hint(buf);
                if (pr.confirm_id && pr.confirm_id == check.id) {
                    snprintf(buf, sizeof(buf), "Requested %ux%u; observed %ux%u; %u of %u consecutive frames; result %u/%u.",
                             check.req_w, check.req_h, check.last_w, check.last_h, check.streak, check.need, check.state, check.reason);
                    Hint(buf);
                }
            }
        }

    }
    EndGroupBox();

    if (BeginDetails("How this affects the picture")) {
        if (rw) {
            snprintf(buf, sizeof(buf), "Requested drawing size %ux%u, shown at %ux%u.", rw, rh,
                     opt.last_user_w, opt.last_user_h);
            Hint(buf);
        } else {
            Hint("No drawing size has been requested yet; the game has not asked about DLSS sizes.");
        }
        if (ngx.sr_creates && ngx.last_sr_in_w != 0xFFFFFFFFu) {
            snprintf(buf, sizeof(buf), "The game last created DLSS drawing at %ux%u for a %ux%u picture.",
                     ngx.last_sr_in_w, ngx.last_sr_in_h, ngx.last_sr_out_w, ngx.last_sr_out_h);
            Hint(buf);
        } else {
            Hint("The game has not created a DLSS pass yet, so no confirmed drawing size exists.");
        }
        Hint("Changing a saved preference does not mean the game has applied it. The status above reports that separately.");
    }
}

// Neural Rendering (A30, live pass phase 3). The switch is real; the pass
// reports its own state and reason. Sliders are percentages, applied live.
void DrawNeuralRenderingRows()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    na::nr::Stats nr = na::nr::GetStats();
    char buf[200];
    bool on = st.nr_enabled.load() != 0;
    bool can = nr.runtime_present != 0;
    const char* help = can ? "AI processing for the finished picture. Costs graphics-card time; see below."
                           : "AI processing for the finished picture.\nWaiting for the DLSS connection.";
    BeginRow("Neural Rendering", help, SwitchWidth());
    ImGui::BeginDisabled(!can);
    if (Switch("nr", &on)) {
        const uint32_t input_flags=(ImGui::IsMouseReleased(ImGuiMouseButton_Left)?1u:0u) |
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown,false)?2u:0u) |
            (ImGui::IsKeyPressed(ImGuiKey_Enter,false)?4u:0u) |
            (ImGui::IsKeyPressed(ImGuiKey_Space,false)?8u:0u);
        na::settings::SetNrEnabled(on,na::settings::NrWriteSource::Overlay,input_flags);
        if (on) na::nr::ResetLatch();
        nr = na::nr::GetStats();
        na::settings::Save();
    }
    ImGui::EndDisabled();
    EndRow();
    if (on) {
        int state = nr.latched_off ? 2 : (nr.active ? 1 : 0);
        StatusLine(state, nr.active ? "Neural Rendering is active." : nr.reason);
        if (nr.gpu_samples) {
            snprintf(buf, sizeof(buf), "Graphics-card time for Neural Rendering: %.1f ms per frame (average %.1f ms).",
                     nr.last_ms, nr.avg_ms);
            Hint(buf);
        }
        auto pct_row = [&](const char* label, const char* h, std::atomic<uint32_t>& field) {
            int v = static_cast<int>(field.load());
            RowDivider();
            BeginRow(label, h, S(220));
            ImGui::SetNextItemWidth(S(220));
            PushLabel();
            ImGui::PushID(label);
            if (ImGui::SliderInt("##s", &v, 0, 100, "%d%%")) field.store(static_cast<uint32_t>(v));
            if (ImGui::IsItemDeactivatedAfterEdit()) na::settings::Save();
            ImGui::PopID();
            PopFont();
            EndRow();
        };
        pct_row("Intensity", "How strongly the picture is processed.", st.nr_intensity);
        RowDivider();
        static constexpr const char* kStyles[] = {"1", "2", "3"};
        static_assert(sizeof(kStyles) / sizeof(*kStyles) == na::nr::kStyleCount);
        int style = static_cast<int>(na::nr::ClampStyle(st.nr_style.load()));
        BeginRow("Style", "The look used by the current Neural Rendering model.", DropdownWidth());
        if (Combo("nrstyle", &style, kStyles, int(na::nr::kStyleCount), DropdownWidth())) {
            st.nr_style.store(static_cast<uint32_t>(style));
            na::settings::Save();
        }
        EndRow();
        RowDivider();
        // NVIDIA's runtime (310.9.x) carries two models, chosen at creation by
        // DLSSNR.Hint.Render.Preset: 2 = the newer default, 1 = the original.
        static const char* kModels[] = {"Fast", "Quality"}; // Fast: NVIDIA's newer model (faster, subtler). Quality: its original model (stronger, about twice the time)
        int model = static_cast<int>(st.nr_model.load());
        BeginRow("Neural Rendering Model", "Fast changes the picture a little less and costs about half the time of Quality. Switches at once, no restart.",
                 DropdownWidth());
        if (Combo("nrmodel", &model, kModels, 2, DropdownWidth())) {
            st.nr_model.store(static_cast<uint32_t>(model));
            na::settings::Save();
        }
        EndRow();
        RowDivider();
        static const char* kHdrModes[] = {"Automatic", "HDR picture", "Standard picture"};
        int hm = static_cast<int>(st.nr_hdr_mode.load());
        BeginRow("Picture type", "Automatic follows the game's HDR setting. Change only if the picture looks wrong.",
                 DropdownWidth());
        if (Combo("hdrmode", &hm, kHdrModes, 3, DropdownWidth())) {
            st.nr_hdr_mode.store(static_cast<uint32_t>(hm));
            na::settings::Save();
        }
        EndRow();
        if (nr.hdr || hm == 1) {
            int pw = static_cast<int>(st.nr_paper_white.load());
            RowDivider();
            BeginRow("HDR brightness reference", "Brightness of white in the game's HDR settings (nits).", S(220));
            ImGui::SetNextItemWidth(S(220));
            PushLabel();
            if (ImGui::SliderInt("##pw", &pw, 80, 1000, "%d")) st.nr_paper_white.store(static_cast<uint32_t>(pw));
            if (ImGui::IsItemDeactivatedAfterEdit()) na::settings::Save();
            PopFont();
            EndRow();
        }
    }
}

// A52: live hardware optical flow (experimental, off by default). Produces
// the motion field the universal pipeline needs for games without motion
// vectors; in a DLSS game it is only measured here, nothing consumes it yet.
void DrawMotionRow()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    na::motion::Stats ms = na::motion::GetStats();
    char buf[200];
    bool on = st.motion_enabled.load() != 0;
    BeginRow("Motion analysis (experimental)",
             "Measures how the picture moves using NVIDIA's optical-flow hardware. Groundwork for games without their own motion data; it changes nothing on screen and costs graphics-card time.",
             SwitchWidth());
    if (Switch("motion", &on)) {
        st.motion_enabled.store(on ? 1u : 0u);
        if (on) na::motion::ResetLatch();
        na::settings::Save();
    }
    EndRow();
    if (on) {
        StatusLine(ms.latched_off ? 2 : (ms.active ? 1 : 0), ms.reason);
        if (ms.frames) {
            snprintf(buf, sizeof(buf), "Motion fields produced: %llu at %ux%u (grid %u), engine time %.1f ms per frame (average %.1f ms).",
                     static_cast<unsigned long long>(ms.frames), ms.width, ms.height, ms.grid, ms.flow_ms, ms.avg_ms);
            Hint(buf);
        }
    }
}

// A59 Frame Generation: NVIDIA's DLSS Frame Generation driven by NeuralAlias
// (the game never asked for it). Off / Fixed / Dynamic with a multiplier.
// Driver-profile FG model request and the freeze note: these apply to the
// game's own frame generation and to ours alike.
void DrawFgDriverPresetRows()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    char buf[240];
    int preset_choice = static_cast<int>(st.fg_preset.load()) - 1;
    if (preset_choice < 0 || preset_choice > 2) preset_choice = 0;
    const char* presets[] = {"Preset A", "Preset B", "Preset C (Performance)"};
    BeginRow("Frame Generation preset", "Chooses NVIDIA's driver model request for this game. Restart the game after changing it.", DropdownWidth());
    if (Combo("fg_preset", &preset_choice, presets, 3, DropdownWidth())) {
        st.fg_preset.store(static_cast<uint32_t>(preset_choice + 1));
        na::settings::Save(); na::fg::preset::Request(static_cast<uint32_t>(preset_choice + 1));
    }
    EndRow();
    const auto preset_status = na::fg::preset::GetStatus();
    if (preset_status.pending) Hint("Saving the driver preset...");
    else if (!preset_status.available) Hint("Preset saved for the next supported game launch.");
    else if (preset_status.result != 0) Hint("The driver did not accept the preset. See Details.");
    else if (preset_status.restart) Hint("Preset saved. Restart the game to use the new request.");
    else Hint("Driver preset request saved; the runtime decides which model is supported.");
    if (uint32_t frozen = st.fg_frozen_at.load()) { // A69: the watchdog switched it off after a freeze
        time_t tt = static_cast<time_t>(frozen);
        struct tm lt{};
        localtime_s(&lt, &tt);
        snprintf(buf, sizeof(buf), "Frame Generation was switched off after the game froze on %04d-%02d-%02d at %02d:%02d. The freeze was recorded for Claude (status log and a dump file). Switch it on again only if asked to.",
                 lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
        StatusLine(2, buf);
    }
}

// The GAME's own frame generation (Streamline DLSS-G): controls go to the
// game's slDLSSGSetOptions through the SL boundary. The game keeps presenting;
// our own generator is never stacked on top.
void DrawNativeFrameGenerationRows(const na::ngx::Stats& ngx)
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    const na::slb::FgState fg = na::slb::GetFgState();
    char buf[260];
    const bool hooked = fg.set_hooked != 0;
    static const char* kNativeFgModes[] = {"Game's setting", "Off", "On", "Dynamic"};
    int mode = static_cast<int>(st.native_fg_mode.load());
    if (mode < 0 || mode > 3) mode = 0;
    const int modes_shown = fg.dynamic_supported == 1 ? 4 : 3; // Dynamic only where the runtime reports it
    if (mode >= modes_shown) mode = 0;
    BeginRow("Game's Frame Generation",
             "This game runs NVIDIA's own Frame Generation. NeuralAlias can switch it or change how many pictures it makes, through the game's own settings call. \"Game's setting\" leaves it exactly as the game asks.",
             DropdownWidth());
    ImGui::BeginDisabled(!hooked);
    if (Combo("native_fg_mode", &mode, kNativeFgModes, modes_shown, DropdownWidth())) {
        st.native_fg_mode.store(static_cast<uint32_t>(mode));
        na::slb::SetFgRequest({static_cast<na::slb::FgMode>(mode), st.native_fg_frames.load()});
        na::settings::Save();
    }
    ImGui::EndDisabled();
    EndRow();
    static const char* kMults[] = {"Game's", "2x", "3x", "4x", "5x", "6x"};
    int frames = static_cast<int>(st.native_fg_frames.load());
    if (frames < 0 || frames > 5) frames = 0;
    int shown = fg.max_frames == 0xFFFFFFFFu ? 1 : static_cast<int>(fg.max_frames) + 1; // "Game's" + supported multipliers
    if (shown > 6) shown = 6;
    if (frames >= shown) frames = 0;
    BeginRow(mode == 3 ? "Maximum" : "Multiplier",
             "Pictures shown per rendered frame. Only multipliers this system reports are listed.", DropdownWidth());
    ImGui::BeginDisabled(!hooked || mode == 1 || shown <= 1);
    if (Combo("native_fg_frames", &frames, kMults, shown, DropdownWidth())) {
        st.native_fg_frames.store(static_cast<uint32_t>(frames));
        na::slb::SetFgRequest({static_cast<na::slb::FgMode>(mode), static_cast<uint32_t>(frames)});
        na::settings::Save();
    }
    ImGui::EndDisabled();
    EndRow();
    // A Streamline older than 2.7 (Ghost of Tsushima ships 2.4.0) can request
    // one generated frame only, and its state has no usable frame limit, so
    // the limit reads 0 while the game runs 2x. Name the version the boundary
    // read from sl.interposer.dll instead of leaving the multiplier greyed out
    // without a word; without a version, say only what was observed.
    const bool sl_version_known = fg.sl_version[0] != 0 || fg.sl_version[1] != 0;
    const bool sl_before_27 = sl_version_known && (fg.sl_version[0] < 2 || (fg.sl_version[0] == 2 && fg.sl_version[1] < 7));
    const bool no_multi_frame = hooked && fg.max_frames == 0 && shown <= 1;
    char sl_text[48] = "";
    if (sl_version_known) snprintf(sl_text, sizeof(sl_text), "Streamline %u.%u.%u", fg.sl_version[0], fg.sl_version[1], fg.sl_version[2]);
    if (no_multi_frame && sl_before_27) {
        snprintf(buf, sizeof(buf), "Only 2x here: this game ships %s, which can request one generated frame only (2.7 or newer is needed for 3x and 4x). Off and On still work.", sl_text);
        Hint(buf);
    } else if (no_multi_frame) {
        Hint("Only 2x here: this game's Streamline reports no multi-frame limit. Off and On still work.");
    }
    // Requested versus what actually reached Streamline (and what it reports).
    static const char* kSlModes[] = {"off", "on", "auto", "dynamic"};
    auto mode_name = [](uint32_t m) { return m < 4 ? kSlModes[m] : "unknown"; };
    if (!hooked) {
        StatusLine(0, ngx.fg_seen ? "Waiting for the game's frame generation settings call..." : "The game has not started its frame generation.");
    } else if (fg.set_calls == 0) {
        StatusLine(0, "Waiting for the game to update its frame generation settings.");
    } else {
        // Applied = what reached NVIDIA is what was asked for (the game's value where "Game's").
        static const uint32_t kToSl[] = {0xFFFFFFFFu, 0u, 1u, 3u};
        const uint32_t want_mode = mode == 0 ? fg.game_mode : kToSl[mode];
        const uint32_t want_frames = frames == 0 ? fg.game_frames : static_cast<uint32_t>(frames);
        const bool applied = fg.sent_mode == want_mode && (want_mode == 0 || fg.sent_frames == want_frames);
        // Lead with what reached NVIDIA; the game's own request is constant and
        // was being read as "the control did nothing" when it came first.
        snprintf(buf, sizeof(buf), "Sent to NVIDIA: %s %ux. (The game itself keeps asking for %s %ux; that part never changes.) %s",
                 mode_name(fg.sent_mode), fg.sent_frames + 1, mode_name(fg.game_mode), fg.game_frames + 1, fg.reason);
        StatusLine(fg.last_result == 0 && applied ? 1 : 2, buf);
    }
    if (BeginDetails("Game frame generation details")) {
        char max_text[64] = "not reported yet";
        if (no_multi_frame) snprintf(max_text, sizeof(max_text), "not reported (%s)", sl_version_known ? sl_text : "no frame limit in state");
        else if (fg.max_frames != 0xFFFFFFFFu) snprintf(max_text, sizeof(max_text), "%ux", fg.max_frames + 1);
        snprintf(buf, sizeof(buf), "Settings calls %llu; state reads %llu; system maximum %s; dynamic %s; status 0x%x; pictures presented at last read %u.",
                 static_cast<unsigned long long>(fg.set_calls), static_cast<unsigned long long>(fg.get_calls), max_text,
                 fg.dynamic_supported < 0 ? "unknown" : (fg.dynamic_supported ? "supported" : "not supported"), fg.status, fg.presented);
        Hint(buf);
    }
}

void DrawFrameGenerationRow()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    na::ngx::Stats ngx = na::ngx::GetStats();
    na::fg::Stats fs = na::fg::GetStats();
    na::present::Stats pr = na::present::GetStats();
    char buf[240];
    bool on = st.fg_enabled.load() != 0;
    // A game with its own frame generation keeps it: controls go to the game's
    // generator, and ours is not offered on top (never two schedulers).
    if (ngx.fg_seen || na::slb::GetFgState().set_hooked) {
        DrawNativeFrameGenerationRows(ngx);
        RowDivider();
        DrawFgDriverPresetRows();
        return;
    }
    bool possible = na::present::Enabled();
    const char* help = ngx.fg_seen
        ? "Creates extra pictures between rendered frames.\nThis game runs NVIDIA's own Frame Generation; switching this on as well is not recommended."
        : "Creates extra pictures between rendered frames using NVIDIA's Frame Generation. Smoother motion; the delay between your input and the picture grows a little.";
    BeginRow("Frame Generation", possible ? help : "Creates extra pictures between rendered frames.\nNot available on this route.", SwitchWidth());
    ImGui::BeginDisabled(!possible);
    if (Switch("fg", &on)) {
        st.fg_enabled.store(on ? 1u : 0u);
        if (on) { na::fg::ResetLatch(); st.fg_frozen_at.store(0); } // A69: re-enabling clears the safe-mode note
        na::settings::Save();
    }
    ImGui::EndDisabled();
    EndRow();
    RowDivider();
    DrawFgDriverPresetRows();
    if (!on || !possible) return;
    static const char* kFgModes[] = {"Fixed", "Dynamic"};
    int mode = st.fg_mode.load() ? 1 : 0;
    BeginRow("Mode", "Fixed always shows the chosen number of pictures per rendered frame. Dynamic picks the multiplier for you: at least 2x, more when needed to reach your display's refresh rate, up to the maximum. Frame Generation never switches itself off while it is on; if the pictures exceed what the display can show, the game's own V-Sync setting decides (off: tearing above the refresh rate; on: the game is paced down, as in any game with native Frame Generation).", DropdownWidth());
    if (Combo("fgmode", &mode, kFgModes, 2, DropdownWidth())) {
        st.fg_mode.store(mode ? 1u : 0u);
        na::settings::Save();
    }
    EndRow();
    static const char* kMults[] = {"2x", "3x", "4x", "5x", "6x"};
    int mult = static_cast<int>(st.fg_multiplier.load()) - 2;
    if (mult < 0) mult = 0;
    if (mult > 4) mult = 4;
    int allowed = fs.max_supported ? static_cast<int>(fs.max_supported) : 5; // items shown = supported multipliers
    if (allowed > 5) allowed = 5;
    BeginRow(mode ? "Maximum" : "Multiplier",
             mode ? "The most pictures shown per rendered frame in Dynamic mode." : "Pictures shown per rendered frame (2x = one generated picture between each pair).",
             DropdownWidth());
    if (Combo("fgmult", &mult, kMults, allowed, DropdownWidth())) {
        st.fg_multiplier.store(static_cast<uint32_t>(mult + 2));
        na::settings::Save();
    }
    EndRow();
    StatusLine(fs.latched_off ? 2 : (fs.active ? 1 : 0), fs.reason);
    if (fs.active || fs.generated) {
        if (pr.shown_fps > 0.f)
            snprintf(buf, sizeof(buf), "Submitted %.0f pictures per second from %.0f rendered (display %.0f Hz). Last frame: %u generated, graphics-card time %.1f ms (average %.1f ms).",
                     pr.shown_fps, pr.base_fps, pr.display_hz, fs.last_count, pr.fg_ms, pr.fg_avg_ms);
        else
            snprintf(buf, sizeof(buf), "Generated pictures so far: %llu.", static_cast<unsigned long long>(fs.generated));
        Hint(buf);
    }
}

// Which DLSS upscaler the game itself created (status only). Ray Reconstruction cannot
// be switched on from outside: it replaces the game's ray-tracing denoiser and needs
// the un-denoised lighting plus albedo / normal / roughness guides that only the game
// produces. The former on/off switch saved a choice nothing read; removed (Cort).
void DrawDlssInUseRow()
{
    using namespace na::ui;
    na::ngx::Stats ngx = na::ngx::GetStats();
    // The upscaler the game is using NOW (its most recent DLSS creation): many games
    // offer ray reconstruction as a toggle, and switching it re-creates DLSS.
    const bool rr = ngx.active_upscaler == 13, sr = ngx.active_upscaler == 1;
    const char* badge = rr ? "RAY RECONSTRUCTION" : sr ? "SUPER RESOLUTION" : "NOT YET SEEN";
    const char* help =
        rr   ? "The game is using Ray Reconstruction now (its ray-traced DLSS, switched on in its settings). Turn it off there and the game switches to plain DLSS; NeuralAlias follows either way."
        : sr ? "The game is using plain DLSS Super Resolution now. If it offers Ray Reconstruction, turning that on switches DLSS over; NeuralAlias follows either way."
             : "The game has not started DLSS yet. Enable DLSS in its video settings.";
    BeginRow("DLSS in use", help, BadgeWidth(badge));
    Badge(badge);
    EndRow();
}

void DrawConnectionRow()
{
    using namespace na::ui;
    na::ngx::Stats ngx = na::ngx::GetStats();
    Conn conn = connection(ngx);
    const char* help;
    if (conn == Conn::Connected)
        help = ngx.core_preloaded ? "Connected to DLSS from startup. Picture settings can be confirmed."
                                  : "Connected to DLSS after startup. Picture settings can be confirmed.";
    else if (conn == Conn::Interrupted)
        help = "DLSS stopped running. Nothing can be confirmed until it resumes.";
    else
        help = "Not connected to DLSS. Enable it in the game's video settings.";
    BeginRow("Connection", help, BadgeWidth("ROUTE A"));
    Badge("ROUTE A");
    EndRow();
}

void DrawLatencyRow()
{
    using namespace na::ui;
    const auto s = na::latency::GetStats();
    int choice = na::settings::Get().reflex_mode.load();
    const char* choices[] = {"Off", "On", "On + Boost"};
    BeginRow("NVIDIA Reflex", "Reduces the delay between your input and the game drawing its response.", DropdownWidth());
    ImGui::BeginDisabled(!s.available);
    if (Combo("reflex", &choice, choices, 3, DropdownWidth())) { na::settings::Get().reflex_mode.store(choice); na::settings::Save(); }
    ImGui::EndDisabled(); EndRow();
    if (choice == 2) Hint("Boost keeps graphics clocks higher and can use more power.");
    Hint(s.engine_complete && !s.engine_errors ? (s.low_latency ? "On â€” connected to the game's input and frame timings." : "Off â€” frame timing remains connected.") : !s.available ? "NVIDIA low-latency controls are unavailable." : !s.status_valid ? "Waiting for driver confirmation." : s.low_latency ? (s.game_sleep ? "Driver confirms On; game timing calls are present." : "Driver confirms On; engine-timed Reflex is not connected.") : "Driver reports low-latency mode Off.");
    if (s.available && na::settings::Get().reflex_mode.load() >= 0 && s.set_result != 0) Hint("The driver did not accept the requested setting; see Details.");
}

void DrawLatencyDetails()
{
    using namespace na::ui;
    const auto s = na::latency::GetStats(); const auto p = na::present::GetStats();
    char text[512];
    snprintf(text, sizeof(text), "Generated pictures ready: %.1f ms (95%% %.1f, %u samples). Real picture submitted: %.1f ms (95%% %.1f). These start at game Present, not at your input, and exclude scanout.", p.ready_age.mean, p.ready_age.p95, p.ready_age.count, p.real_age.mean, p.real_age.p95); Hint(text);
    snprintf(text, sizeof(text), "Submission interval %.2f ms (95%% %.2f); Present call %.2f ms. V-Sync interval %u; driver V-Sync override %s; fullscreen VRR %s.", p.submit_interval.mean, p.submit_interval.p95, p.present_call.mean, p.requested_sync, !s.status_valid ? "unknown" : s.vsync_override ? "On" : "Off", !s.status_valid || !s.foreground ? "unknown" : s.fullscreen_vrr ? "On" : "not reported"); Hint(text);
    snprintf(text, sizeof(text), "Native latency samples %llu; simulation-to-GPU %.2f ms (not full FG/display latency). Driver set/query results %d/%d.", static_cast<unsigned long long>(s.native_samples), s.native_render_ms, s.set_result, s.query_result); Hint(text);
    snprintf(text, sizeof(text), "Engine timing: %llu complete frames, %llu rejected phases, %llu driver errors. Matched frame IDs are carried through the presentation queue.", static_cast<unsigned long long>(s.engine_complete), static_cast<unsigned long long>(s.engine_rejected), static_cast<unsigned long long>(s.engine_errors)); Hint(text);
    snprintf(text, sizeof(text), "Incoming timing calls: sleep %llu, simulation start %llu, input sample %llu. Observation %s; lost observations %llu. Call counts alone do not verify engine placement.", static_cast<unsigned long long>(s.audit.calls[na::latency::NativeAudit::Sleep].count), static_cast<unsigned long long>(s.audit.calls[0].count), static_cast<unsigned long long>(s.audit.calls[6].count), s.sleep_observer && s.marker_observer ? "active" : "incomplete", static_cast<unsigned long long>(s.audit_dropped)); Hint(text);
}

void DrawCaptureRow()
{
    using namespace na::ui;
    na::capture::Stats cap = na::capture::GetStats();
    char buf[MAX_PATH + 64];
    // A44: the capture starts 6 s after the click and the menu closes itself,
    // so the user can turn the camera and the frames contain real movement.
    constexpr uint32_t kCaptureDelayMs = 6000;
    BeginRow("Save pictures for analysis",
             "Saves two frames for neural-rendering tests. The menu closes and the pictures are taken 6 seconds later: use that time to turn the camera.",
             ButtonWidth("Save 2 frames"));
    ImGui::BeginDisabled(cap.frames_requested != 0 && cap.frames_written < cap.frames_requested);
    if (Button("Save 2 frames")) {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        wchar_t* local = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
            wchar_t dir[MAX_PATH];
            swprintf_s(dir, L"%s\\NeuralAlias\\captures", local);
            CreateDirectoryW(dir, nullptr);
            swprintf_s(g_capture_dir, L"%s\\NeuralAlias\\captures\\%llu", local,
                       static_cast<unsigned long long>(qpc.QuadPart));
            CoTaskMemFree(local);
            na::capture::Request(2, g_capture_dir, kCaptureDelayMs);
            na::overlay::SetOpen(false); // let the user move straight away
        }
    }
    ImGui::EndDisabled();
    EndRow();
    if (cap.frames_requested) {
        uint32_t wait_ms = na::capture::DelayRemainingMs();
        if (wait_ms) {
            snprintf(buf, sizeof(buf), "Pictures will be taken in %u seconds. Close the menu and turn the camera.", (wait_ms + 999) / 1000);
        } else if (cap.frames_written < cap.frames_requested) {
            snprintf(buf, sizeof(buf), "Saving picture %u of %u.", cap.frames_written + 1, cap.frames_requested);
        } else if (cap.errors) {
            snprintf(buf, sizeof(buf), "Saved %u of %u pictures, with errors. Check the log.",
                     cap.frames_written, cap.frames_requested);
        } else {
            char dir_a[MAX_PATH] = {};
            WideCharToMultiByte(CP_UTF8, 0, g_capture_dir, -1, dir_a, sizeof(dir_a), nullptr, nullptr);
            snprintf(buf, sizeof(buf), "Saved %u pictures to %s", cap.frames_written, dir_a);
        }
        Hint(buf);
    }
}

// J2: live DLAA for games without an upscaler. A switch to compare with and
// without, and what it is doing (or waiting for) right now.
void DrawLiveDlaa()
{
    using namespace na::ui;
    // Our DLAA injector for games WITHOUT DLSS ([j2] enabled=1 per game). In a game
    // that runs its own DLSS it never starts, and "Not running yet ... 0 frames
    // improved" only confused (Cort, Phantom Blade Zero): draw nothing there.
    if (!na::j2::Configured()) return;
    const na::j2::Stats st = na::j2::GetStats();
    const bool fsr = na::dlss::UsingFsr316();
    BeginGroupBox(fsr ? "FSR 3.1.6" : "Live DLAA");
    bool on = !na::j2::Paused();
    BeginRow(fsr ? "FSR Native AA" : "NeuralAlias DLAA", fsr ? "Rebuild the game's 3D scene with FSR 3.1.6." : "NVIDIA DLSS at full resolution on this game's 3D picture. Switch off to compare.", SwitchWidth());
    if (Switch("j2", &on)) {
        na::j2::SetPaused(!on);
        const auto mip = na::observe::GetMipLiveStats();
        if (mip.enabled && !na::j2::RenderSmall() &&
            (!na::settings::AddedUpscalingAllowed() || na::settings::Get().j2_scale_mode.load() == 0))
            na::observe::SetSamplerMipBiasLive(on ? na::settings::LodBias(na::settings::Get()) : 0.0f);
    }
    EndRow();
    if (const na::dlss::UpscalerMenu choice = na::dlss::GetUpscalerMenu(); choice.offered) {
        // DLSS | FSR 3.1, the same choice as the glass menu's More (one control per setting; no restart). A family
        // that cannot be used here stays in the list and cannot be chosen.
        const char* kFamilies[] = {"DLSS", "FSR 3.1"};
        const bool offered[] = {choice.dlss_offered, choice.fsr_offered};
        const int family = choice.family == na::upscaler::Family::Fsr ? 1 : 0;
        BeginRow("Upscaler", choice.pending ? "Changing: waiting for the graphics card to finish the frames already given."
                 : !choice.fsr_offered ? "FSR 3.1 was not installed for this game." : !choice.dlss_offered ? "DLSS needs an NVIDIA graphics card."
                 : "NVIDIA DLSS or AMD FSR 3.1 rebuilds the picture. Changes while the game runs.", S(300));
        ImGui::SetNextItemWidth(S(150));
        if (ImGui::BeginCombo("##j2family", kFamilies[family])) {
            for (int i = 0; i < 2; ++i)
                if (ImGui::Selectable(kFamilies[i], i == family, offered[i] ? 0 : ImGuiSelectableFlags_Disabled) && offered[i] && i != family)
                    na::present::SetUpscalerFamily(static_cast<uint32_t>(i));
            ImGui::EndCombo();
        }
        EndRow();
    }
    {
        // DLSS level, one control on both routes. First choice on every level: the game's own 3D picture drawn
        // small (native DX11 route; the true Quality / Balanced / Performance render sizes), which the Referee
        // watches. When that cannot be had, the Fold (shading in blocks, core/fold_shading.hpp) carries Quality
        // and Performance, and Balanced stays in the list but cannot be chosen (Cort 2026-11-28). DLAA stays on
        // screen until a chosen level has proven itself. Not saved: every launch starts on DLAA.
        const char* kLevels[] = {fsr ? "FSR Native AA" : "DLAA", "Quality", "Balanced", "Performance"};
        constexpr uint32_t storage[]{0, 1, 3, 2}; // the setting's values in the list's order (Balanced was added last)
        na::settings::Settings& fs = na::settings::Get();
        const bool native = na::on12::NativeRoute();
        const uint32_t saved = fs.j2_fold_mode.load();
        const int level = saved == 2 ? 3 : saved == 3 ? 2 : int((std::min)(saved, 1u));
        using WorldState = na::native11::WorldRouteStatus::State;
        const na::native11::WorldRouteStatus world = native ? na::native11::WorldRoute() : na::native11::WorldRouteStatus{};
        const auto dx12_world = native ? na::scale::AutomaticSceneStats{} : na::scale::GetAutomaticSceneStats();
        const bool balanced_offered = native ? world.state != WorldState::Held : dx12_world.manages_levels && !dx12_world.held;
        // One word beside the list says which method is on screen (Cort 2026-11-28): "Upscaled" = the game's
        // 3D picture itself is drawn smaller; "Upscaled Shading" = the Fold (the picture stays full size, its
        // shading is done in blocks); "Preparing" until one of them is.
        const bool world_small = native ? (world.state == WorldState::Small || world.state == WorldState::Checking)
            : dx12_world.delivered_level != 0 && dx12_world.delivered_level == saved;
        // DLAA itself is not reaching the screen (the game's own anti-aliasing is on, or another named reason):
        // no level can be "Preparing" then. The word is "Stopped" and the reason stands right under this row
        // (Cort's CK3 session 2026-11-29: MSAA x2 was on, nothing ran for hours, and the levels said "Preparing").
        char dlaa_status[200]{};
        bool dlaa_stopped = false; // the same on both routes
        if (on && !na::j2::Paused()) {
            if (native) dlaa_stopped = !na::native_d3d11::FormatMenuStatus(dlaa_status, sizeof dlaa_status);
            else if (!st.active) {
                dlaa_stopped = true;
                std::snprintf(dlaa_status, sizeof dlaa_status, "DLAA is NOT running: you are seeing the game's own picture. %s", st.reason[0] ? st.reason : "Starting.");
            }
        }
        // Balanced has no Fold: until its smaller picture is on screen the word is "Preparing", never the Fold's.
        const char* method = dlaa_stopped ? "Stopped" : level == 0 ? "" : world_small ? "Upscaled"
            : saved != na::fold::kLevelBalanced && fs.j2_level_shown.load() != 0 ? "Upscaled Shading" : "Preparing";
        BeginRow(fsr ? "FSR 3.1.6" : "DLSS level", fsr ? "Native AA works at output resolution. The other levels reconstruct a smaller scene or supported shading input." : "DLAA rebuilds the picture at full size. Quality, Balanced and Performance draw the game's 3D picture smaller and let DLSS rebuild it. Where a game cannot do that, its shading is upscaled instead and Balanced cannot be chosen.", S(300));
        ImGui::SetNextItemWidth(S(150));
        if (ImGui::BeginCombo("##j2fold", kLevels[level])) {
            for (int i = 0; i < 4; ++i) {
                const bool unavailable = i == 2 && !balanced_offered;
                if (ImGui::Selectable(kLevels[i], i == level, unavailable ? ImGuiSelectableFlags_Disabled : 0) && !unavailable && i != level) {
                    fs.j2_fold_mode.store(storage[i]);
                    // The LOD bias sets itself for the new level; a number picked by hand ends here.
                    if (fs.j2_texture_detail_x100.load() <= 0) {
                        fs.j2_texture_detail_x100.store(na::settings::kTextureDetailAuto);
                        if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(fs));
                    }
                }
            }
            ImGui::EndCombo();
        }
        if (method[0]) { ImGui::SameLine(); ImGui::AlignTextToFramePadding(); ImGui::TextColored(kText, "%s", method); }
        EndRow();
        if (dlaa_stopped) StatusLine(2, dlaa_status);
        else if (level != 0 && !world_small) {
            // WHY, in one line, only while the smaller picture is not what is on screen.
            char line[420]{};
            if (native && world.state == WorldState::Held) {
                std::snprintf(line, sizeof line, "The 3D picture cannot be drawn smaller here: %s.", na::native11::WorldHoldText(world.why));
                Hint(line);
            } else if (!native && dx12_world.manages_levels && dx12_world.reason[0]) {
                Hint(dx12_world.reason);
            } else if (fs.j2_level_shown.load() == 0) {
                if (native) na::native_d3d11::FoldStatus(line, sizeof line);
                else na::j2::FoldStatus(line, sizeof line);
                if (line[0]) Hint(line);
            }
        }
    }
    char native_status[200]{};
    const bool recording_ready = na::on12::NativeRoute() ? na::native_d3d11::FormatMenuStatus(native_status, sizeof native_status) : st.active;
    DrawLightingTrials(on && recording_ready);
    if (on && !recording_ready) Hint("Recording will be available when Live DLAA starts producing frames.");
    Hint("For sharpest results and best FPS, set Anti-Aliasing to Off in the game's video settings.");
    const auto automatic_scene = na::scale::GetAutomaticSceneStats();
    const bool legacy_scene_mode = automatic_scene.enabled && !automatic_scene.manages_levels;
    if (na::settings::AddedUpscalingAllowed() &&
        (na::scale::native::Available() || na::scale::SliderRouteActive() ||
         legacy_scene_mode || na::j2::ProjectionWindow() || na::j2::RenderSmall())) {
        // P4-4 slider route: the mode sets the game's own render scale (read at start-up; live
        // when the game allows it). The game's own Render Scale slider is left to the user.
        na::settings::Settings& ss = na::settings::Get();
        int mode = static_cast<int>(ss.j2_scale_mode.load());
        // Render-small draws the HUD small too: Ultra Performance (33%) is not offered there.
        const int modes = na::j2::RenderSmall() ? 4 : 5;
        if (mode < 0 || mode >= modes) mode = mode >= modes ? modes - 1 : 0;
        BeginRow("Render mode", na::scale::native::Available()
            ? "Changes the game's scene resolution through its own settings system while you play. DLSS reconstructs at full display size; your window mode stays the same. DLAA uses full resolution."
            : na::j2::RenderSmall()
            ? "DLAA uses full resolution. Quality, Balanced and Performance draw the whole game smaller for more FPS (67%, 58%, 50%) and DLSS brings it back to full size. The game's own HUD is drawn smaller too, so text is a little softer. Changes apply while you play."
            : legacy_scene_mode
            ? "DLAA uses full resolution. The other modes draw the prepared scene into smaller textures and reconstruct it at full display size, independently of window mode. Changes apply while you play; the status reports the actual DLSS input and output."
            : na::j2::ProjectionWindow()
            ? "DLAA uses full resolution. Quality, Balanced, Performance and Ultra Performance render the scene smaller for more FPS. Menus and the HUD keep their normal size. Changes apply while you play."
            : "DLAA draws the game at full resolution. Quality, Balanced, Performance and Ultra Performance draw it smaller for more FPS (67%, 58%, 50%, 33%). NeuralAlias sets the game's Render Scale for you; leave the game's own slider at 100%.", S(220));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::Combo("##j2scale", &mode, kModes, modes)) {
            ss.j2_scale_mode.store(static_cast<uint32_t>(mode));
            na::settings::Save();
            if(na::scale::SliderRouteActive())na::scale::RequestMode(mode);
            if(na::scale::native::Available())na::scale::native::Request(mode);
        }
        EndRow();
          if(na::scale::native::Available()){const auto native=na::scale::native::GetStats();
              // Audit 2026-11-06: when the game is smaller but DLSS is not
              // reconstructing, say why (the bridge's reason), not only "checking".
              const auto bridge=na::j2::GetNativeBridgeStats();char note[260];
              if(!native.confirmed&&bridge.reduced&&!bridge.recorded&&bridge.reason[0])
                  std::snprintf(note,sizeof note,"Scene %u x %u, DLSS not reconstructing yet: %s",bridge.rw,bridge.rh,bridge.reason);
              else std::snprintf(note,sizeof note,"%s",native.reason);
              StatusLine(native.confirmed?1:0,note);}
          else if(na::j2::RenderSmall()){const auto j2=na::j2::GetStats();const auto ps=na::present::GetStats();
              char note[200];
              if(ps.scaled_w)std::snprintf(note,sizeof note,"Rendering the game at %ux%u, DLSS to %ux%u.",ps.scaled_w,ps.scaled_h,ps.native_w,ps.native_h);
              else std::snprintf(note,sizeof note,"%s",mode?"Waiting for the game to rebuild at the smaller size.":"Rendering at full resolution.");
              StatusLine(ps.scaled_w&&j2.small_dlss?1:0,note);}
          else if(na::j2::ProjectionWindow()){const auto j2=na::j2::GetStats();
              char note[200];
              if(j2.window_engaged)std::snprintf(note,sizeof note,"Rendering the scene at %ux%u, DLSS to full size.",j2.window_w,j2.window_h);
              else std::snprintf(note,sizeof note,"%s",j2.window_note[0]?j2.window_note:(mode?"Starting once DLAA is running steadily.":"Rendering at full resolution."));
              StatusLine(j2.window_engaged?1:0,note);}
          else if(na::scale::GetAutomaticSceneStats().enabled){const auto automatic=na::scale::GetAutomaticSceneStats();
              char note[240];
              const bool actual=automatic.reconstructed&&st.active&&st.render_w==automatic.render_w&&st.render_h==automatic.render_h&&
                  st.out_w==automatic.out_w&&st.out_h==automatic.out_h;
              if(mode==0&&st.active&&st.render_w==st.out_w&&st.render_h==st.out_h)
                  std::snprintf(note,sizeof note,"DLAA at %u x %u.",st.render_w,st.render_h);
              else if(actual)std::snprintf(note,sizeof note,"Scene renders at %u x %u; DLSS output %u x %u.",st.render_w,st.render_h,st.out_w,st.out_h);
              else std::snprintf(note,sizeof note,"%s",automatic.reason);
              StatusLine((actual||(mode==0&&st.active&&st.render_w==st.out_w))?1:0,note);}
          else StatusLine(0, na::scale::GetDriverStats().state);
        if (na::j2::RenderSmall()) {
            // Borderless/full screen make the game ignore the smaller size; a window that covers
            // the screen keeps Quality/Balanced/Performance working and looks the same.
            bool fill = ss.fill_screen.load() != 0;
            BeginRow("Fill the screen", "Keeps the game in its Windowed mode and removes the window's frame so it covers the whole screen, like borderless. Set the game's own display mode to Windowed: in borderless or full screen the game ignores the smaller size, so Quality, Balanced and Performance cannot work there. Applies at once.", S(220));
            if (ImGui::Checkbox("##fillscreen", &fill)) { ss.fill_screen.store(fill ? 1u : 0u); na::settings::Save(); }
            EndRow();
        }
    }
    {
        na::settings::Settings& ss = na::settings::Get();
        int sharp = static_cast<int>(ss.j2_sharpness.load());
        BeginRow("NeuralAlias Sharpening", "Brings out edges and fine detail and adds up to 4.5% vibrance to muted colors. 0% turns it off. Drag to see more of the picture. Move away to bring the menu back.", S(220));
        ImGui::SetNextItemWidth(S(220));
        auto& preview = PicturePreview();
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, (std::min)(1.0f, ImGui::GetStyle().Alpha / preview.opacity));
        const ImVec2 pad = ImGui::GetStyle().FramePadding;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad.x, pad.y + S(5)));
        if (ImGui::SliderInt("##j2sharp", &sharp, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
            ss.j2_sharpness.store(static_cast<uint32_t>(sharp));
        }
        preview.ObserveSlider();
        if (ImGui::IsItemDeactivatedAfterEdit()) na::settings::Save();
        if (ImGui::IsItemVisible() && !ImGui::TempInputIsActive(ImGui::GetItemID()))
            DrawSharpnessTrack(sharp, preview.opacity < .95f);
        ImGui::PopStyleVar(2);
        EndRow();
    }
    if (na::j2::RenderSmall() && na::j2::native_hud::Automatic()) {
        const auto method=na::j2::native_hud::AutomaticMethod();
        if(method==na::j2::hud_routes::Method::Off)
            Hint("HUD separation unavailable after four methods; DLSS keeps running with the HUD in the image.");
        else if(na::j2::native_hud::AutomaticVerified())
            Hint("HUD separation verified; compatible HUD pixels are drawn at native resolution.");
        else
            Hint("Checking automatic HUD separation; DLSS keeps running during the checks.");
    }
    if (!fsr) {
        // DLSS render preset. NGX values: J 10, K 11, L 12, M 13; 0 = NVIDIA's default;
        // Automatic (Cort 2026-11-04): L for DLAA/Quality, M for Balanced/Performance.
        static const char* kLivePresets[] = {"Automatic (L / M)", "L (all modes)", "M (all modes)", "K", "J", "NVIDIA default"};
        static const uint32_t kLiveValues[] = {na::j2::kPresetAuto, 12, 13, 11, 10, 0};
        na::settings::Settings& ss = na::settings::Get();
        const uint32_t cur = ss.j2_preset.load();
        int idx = 0;
        for (int i = 0; i < 6; ++i) if (kLiveValues[i] == cur) idx = i;
        BeginRow("DLSS preset", "Which DLSS model runs. Automatic uses L for DLAA and Quality and M for Balanced and Performance. L and M are the newest (DLSS 4.5) transformer models; K and J are the earlier transformer models. Changing it restarts DLAA's history for one frame.", S(220));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::Combo("##j2preset", &idx, kLivePresets, 6)) {
            ss.j2_preset.store(kLiveValues[idx]);
            na::settings::Save();
        }
        EndRow();
    }
    const bool native = na::on12::NativeRoute();
    if (native) {
        StatusLine(recording_ready ? 1 : 0, native_status);
    }
    if (!native) {
        static const char* kViews[] = {"Off (normal picture)", "Motion vectors", "Fine motion (sub-pixel)", "Depth"};
        int dv = na::j2::DebugView();
        BeginRow("Debug view", "Shows what DLAA is given instead of its result. Motion: colour = direction, brightness = speed, black = still. Fine motion makes tiny false motion visible (0.2 px = full colour). Colour wheel: red = right, green = down-left, blue = up-left, magenta = right-and-up. White = broken values.", S(220));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::Combo("##j2dbg", &dv, kViews, 4)) na::j2::SetDebugView(dv);
        EndRow();
    }
    if (!native) {
        // Where DLAA is placed in this game's frame, chosen automatically (or forced in the ini).
        const auto& rt = st.route;
        static const char* kWhere[] = {"not placed yet", "between the game's command lists", "inside the game's scene list", "handled by the game's own upscaler call"};
        char pl[360];
        std::snprintf(pl, sizeof pl, "Placement: %s%s%s (%s). %s%s%s", kWhere[rt.route < 4 ? rt.route : 0],
                      rt.mode ? ", forced in settings" : "", rt.state ? "" : ", still learning",
                      rt.mode ? "override" : "automatic", rt.reason, rt.missing[0] ? " Missing: " : "", rt.missing);
        StatusLine(0, pl);
    }
    {
        // Evidence capture: N consecutive DLAA frames (inputs, DLAA output, presented
        // picture) for analysis. Also on the capture key (F8 by default) and the ini.
        const auto cs = na::capture::j2::GetStats();
        const uint32_t n = na::settings::Get().j2_capture_frames.load();
        char lbl[64];
        std::snprintf(lbl, sizeof lbl, "Capture %u frames", n);
        BeginRow("Capture DLAA frames", "Saves what DLAA was given, what it produced and the picture you saw, for the next few frames, to LocalAppData\\NeuralAlias\\captures. Large files; for diagnosis only.", ButtonWidth(lbl));
        ImGui::BeginDisabled(!on || na::capture::j2::Armed());
        if (Button(lbl)) na::capture::j2::RequestTimestamped(n);
        ImGui::EndDisabled();
        EndRow();
        if (!native) {   // Smear test: DLAA variants back to back, 8 captured frames each (Cort 2026-11-06).
            const bool running = na::j2::SmearTestRunning();
            BeginRow("Smear test", "About 20 seconds: DLAA runs in 7 variants one after another (normal, no motion, current frame only, no sharpening, DLSS preset L, the game's own motion, normal) and saves 8 frames of each. The picture changes while it runs; keep the view still. Shift + the capture key starts it too.", ButtonWidth("Start smear test"));
            ImGui::BeginDisabled(!on || running || na::capture::j2::Armed());
            if (Button("Start smear test")) na::j2::StartSmearTest();
            ImGui::EndDisabled();
            EndRow();
            char smear_text[200] = {};
            na::j2::SmearTestStatus(smear_text, sizeof smear_text);
            if (smear_text[0]) StatusLine(0, smear_text);
        }
        if (cs.requested) {
            char cl[200];
            std::snprintf(cl, sizeof cl, "Capture: %u of %u recorded, %u saved, %u skipped (busy), %u without the presented picture, %u errors.",
                          cs.recorded, cs.requested, cs.written, cs.dropped_busy + cs.discarded + cs.retired, cs.without_present, cs.errors);
            StatusLine(0, cl);
        }
        // Every presented frame for a short burst, DLAA or not, with what J2 did on each: the
        // only way to see WHICH presents flash (Cort, SE5 2026-11-02). Starts 3 s after the click.
        const na::capture::Stats pc = na::capture::GetStats();
        constexpr uint32_t kPresentFrames = 40;
        BeginRow(native ? "Capture presented frames" : "Capture every presented frame", native ? "Saves up to 40 presented pictures without blocking the game for GPU readback." : "Saves the picture you saw for the next 40 frames in a row, whether DLAA ran on them or not, with a note of what DLAA did on each. For finding flashing. About 1.6 GB; to LocalAppData\\NeuralAlias\\captures.", ButtonWidth("Capture 40 presents"));
        ImGui::BeginDisabled(pc.frames_requested != 0 && pc.frames_written < pc.frames_requested);
        if (Button("Capture 40 presents")) {
            wchar_t dir[MAX_PATH];
            if (na::capture::MakeDir(L"presents", dir, MAX_PATH)) { // ...-<exe>-p<pid>, with session.json
                na::capture::RequestPresents(kPresentFrames, dir, 3000);
                na::overlay::SetOpen(false);
            }
        }
        ImGui::EndDisabled();
        EndRow();
        if (pc.frames_requested) {
            char pl[160];
            const uint32_t wait_ms = na::capture::DelayRemainingMs();
            if (wait_ms) std::snprintf(pl, sizeof pl, "Capturing in %u s: close the menu and play.", (wait_ms + 999) / 1000);
            else std::snprintf(pl, sizeof pl, "Presented frames: %u of %u saved, %u errors.", pc.frames_written, pc.frames_requested, pc.errors);
            StatusLine(0, pl);
        }
    }
    if (native) { EndGroupBox(); return; }
    char buf[320];
    if (!on) {
        StatusLine(0, "Off: you are seeing the game's own picture.");
    } else if (st.active) {
        std::snprintf(buf, sizeof buf, "Running: %ux%u, %llu frames improved so far.", st.width, st.height,
                      static_cast<unsigned long long>(st.frames));
        StatusLine(1, buf);
    } else {
        std::snprintf(buf, sizeof buf, "Not running yet: %s (%llu frames improved so far)", st.reason[0] ? st.reason : "starting.",
                      static_cast<unsigned long long>(st.frames));
        StatusLine(2, buf);
    }
    EndGroupBox();
}


// Cort 2026-11-03: the DLAA enhancements (camera jitter, moving-object motion, texture detail)
// live on the Enhancements page, the same for every game.
void DrawLiveDlaaEnhancements()
{
    using namespace na::ui;
    if (!na::j2::Configured()) return;
    const bool native = na::on12::NativeRoute();
    BeginGroupBox("DLAA enhancements");
    bool jit = na::j2::Jitter();
    BeginRow("Camera jitter", "Shifts the camera by a fraction of a pixel each frame so DLAA can sharpen as well as smooth. Switch off if the picture shimmers or flickers.", SwitchWidth());
    if (Switch("j2jit", &jit)) na::j2::SetJitter(jit);
    EndRow();
    {
        // VARIANT: camera/optional
        // One control, live, saved per game ([j2] camera), on both routes.
        na::settings::Settings& cs = na::settings::Get();
        static const char* kCameraUse[] = {"Use it when found", "Measure motion from picture", "Require it (old behaviour)"};
        static const int kCameraValue[] = {1, 0, 2};
        const int now = cs.j2_camera.load();
        int pick = now == 0 ? 1 : now == 2 ? 2 : 0;
        BeginRow("Scene camera", "DLAA no longer needs to find the game's camera. Use it when found: the camera's exact motion is used on frames where it is found, and motion measured from the picture on frames where it is not. Measure motion from picture: DLAA always measures motion. On native DX11, XeGTAO can still read the camera projection for shading. Require it: frames without a camera are left as the game drew them, as before. Takes effect on the next frame.", S(220));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::Combo("##j2camera", &pick, kCameraUse, 3)) {
            cs.j2_camera.store(kCameraValue[pick]);
            na::settings::Save();
        }
        EndRow();
    }
    if (na::j2::flow::Enabled() && !na::j2::Paused()) {
        const auto hardware = na::j2::flow::GetStats();
        const auto compute = na::j2::compute_flow::GetStats();
        char line[500];
        if (na::on12::NativeRoute() || na::j2::GetStats().inline_mode || (!hardware.available && compute.recorded)) {
            na::j2::compute_flow::DescribeStats(compute, line, sizeof line);
            StatusLine(0, line);
        } else {
            std::snprintf(line, sizeof line, "Optical flow  %s GPU cost averages %.2f ms.", hardware.reason, hardware.ms_avg);
            StatusLine(hardware.latched ? 2 : 0, line);
        }
    }
    {
        const auto ml = na::observe::GetMipLiveStats();
        na::settings::Settings& ss = na::settings::Get();
        // LOD bias (Cort 2026-11-28): it sets itself for the level in use (DLAA -1.00, Quality -1.58, Balanced
        // -2.00, Performance -2.25, as totals that count what the game already applies). The list shows only
        // the number in use and still lets one be picked; one word beside it says whether it is on screen yet.
        const bool chooses = !na::j2::RenderSmall() && (!na::settings::AddedUpscalingAllowed() || ss.j2_scale_mode.load() == 0);
        static const char* kNumbers[] = {"0.00", "-0.50", "-1.00", "-1.58", "-2.00", "-2.25"};
        static const int32_t kNumbersX100[] = {0, -50, -100, -158, -200, -225};
        const int32_t in_use = chooses ? na::settings::LodBiasX100(ss) : int32_t(ml.want_bias * 100.f - 0.5f);
        int idx = 0, best = 1 << 30;
        for (int i = 0; i < 6; ++i) { // a value in between shows as the nearest number
            const int d = kNumbersX100[i] > in_use ? kNumbersX100[i] - in_use : in_use - kNumbersX100[i];
            if (d < best) { best = d; idx = i; }
        }
        bool applied = false;
        if (native) {
            const auto bound = na::native11::GetSamplerStats();
            applied = bound.material_binds && bound.bias <= float(in_use) / 100.f + 0.005f; // a sampler already beyond the total keeps its value
        } else applied = ml.enabled && !ml.preparing && ml.want_bias == ml.live_bias;
        BeginRow("LOD Bias", "How much sharper the game's textures are sampled. It sets itself for the DLSS level in use.", S(220));
        ImGui::SetNextItemWidth(S(110));
        ImGui::BeginDisabled(!chooses);
        if (ImGui::Combo("##j2detail", &idx, kNumbers, 6)) {
            // The level's own number is "automatic"; any other is a hand pick until the level changes.
            const uint32_t level_now = ss.j2_level_shown.load();
            ss.j2_texture_detail_x100.store(kNumbersX100[idx] == na::settings::LevelLodBiasX100(level_now) ? na::settings::kTextureDetailAuto : kNumbersX100[idx]);
            ss.j2_mip_bias_x100.store(na::settings::DlaaMipBiasX100(ss));
            // With DLAA switched off the game's own sampling stays; the choice applies when it is switched on.
            if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(ss));
        }
        ImGui::EndDisabled();
        if (!na::j2::Paused()) { ImGui::SameLine(); ImGui::AlignTextToFramePadding(); ImGui::TextColored(kText, "%s", applied ? "Applied" : "Preparing"); }
        EndRow();
        if (!native && !ml.enabled) StatusLine(2, "Live texture adjustments are disabled for this session.");
    }
    {
        // Anisotropic filtering has no control (Cort 2026-11-20): it is automatic for DX11 and
        // DX12 (core/anisotropic_auto.hpp), hidden [j2] anisotropic_filter, decisions in the log.
        // Only a driver override that forces filtering over every game is worth a line here.
        const auto drv = na::fg::preset::GetAnisoOverride();
        if (drv.ForcedNow()) {
            ImGui::PushTextWrapPos(0.f);
            StatusLine(2, "Set Anisotropic filtering to \"Application-controlled\" in your graphics driver controls");
            ImGui::PopTextWrapPos();
        }
    }
    {
        // Jitter sequence (Cort 2026-11-05): where inside each pixel DLAA/DLSS samples, frame
        // by frame. Same number of positions either way (16 for DLAA); switches live.
        static const char* kSeq[] = {"Halton (NVIDIA's recommendation)", "R2 (Roberts)"};
        na::settings::Settings& ss = na::settings::Get();
        int idx = ss.j2_jitter_r2.load() ? 1 : 0;
        BeginRow("Jitter pattern", "The order of tiny sub-pixel shifts DLAA/DLSS uses to rebuild detail over frames. Halton is NVIDIA's recommendation; R2 (Martin Roberts) spaces the positions a little more evenly. Compare them standing still on fine detail (wires, fences, grass). Switches live; remembered for this game.", S(220));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::Combo("##jitterseq", &idx, kSeq, 2)) {
            ss.j2_jitter_r2.store(idx ? 1u : 0u);
            na::settings::Save();
        }
        EndRow();
    }
    EndGroupBox();
}

// NVIDIA's development DLSS DLL: its debug views and hotkeys, and one button that records
// what they show (Cort 2026-11-05: "a section of the overlay where I can use it, and a button
// to record images, data, logs from the debugged view").
void DrawDlssDebug()
{
    using namespace na::ui;
    const auto i = na::dlss_debug::Query();
    char line[400];
    if (!i.loaded) StatusLine(2, "DLSS DLL: not loaded yet (DLSS has not been created in this session).");
    else {
        std::snprintf(line, sizeof line, "DLSS DLL: %s%s%s (%llu bytes, SHA-256 %s...)",
                      i.build == 2 ? "NVIDIA development build" : i.build == 1 ? "release build" : i.sha256_16[0] ? "unknown build" : "checking...",
                      i.version[0] ? " " : "", i.version[0] ? i.version : "", static_cast<unsigned long long>(i.bytes), i.sha256_16[0] ? i.sha256_16 : "-");
        StatusLine(i.build == 2 ? 1 : 0, line);
        char narrow[260];
        std::snprintf(narrow, sizeof narrow, "%ls", i.path);
        Hint(narrow);
    }
    std::snprintf(line, sizeof line, "NVIDIA on-screen indicator (registry ShowDlssIndicator): %s%s",
                  !i.indicator_known ? "unknown" : i.indicator ? "on, value " : "off", (i.indicator_known && i.indicator) ? std::to_string(i.indicator).c_str() : "");
    StatusLine(i.indicator_known && i.indicator ? 1 : 0, line);
    {
        // GPU breadcrumbs (AMD FidelityFX Breadcrumbs): markers around our passes so a freeze or
        // crash report shows which one the GPU was in. Live; not remembered (diagnostics only).
        bool crumbs = na::diag::crumbs::Enabled();
        BeginRow("GPU breadcrumbs", "Records which NeuralAlias pass the GPU was running, for the crash report written if the game's device is lost. Costs two tiny GPU writes per pass. Turn on while chasing a freeze or crash.", S(220));
        if (ImGui::Checkbox("##crumbs", &crumbs)) na::diag::crumbs::SetEnabled(crumbs);
        EndRow();
        Hint(na::diag::crumbs::StatusLine().c_str());
    }
    BeginRow("Indicator", "NVIDIA's own DLSS indicator and, with the development DLL, its debug text. Changing it asks for administrator rights (a Windows prompt appears; the game may minimise). Takes effect when DLSS is next created, usually after a restart of the game.",
             ButtonWidth("Turn off"));
    if (i.indicator_known && i.indicator) { if (Button("Turn off")) na::dlss_debug::SetIndicator(false); }
    else if (Button("Turn on")) na::dlss_debug::SetIndicator(true);
    EndRow();
    SectionTitle("Jitter diagnostic");
    auto& selection = na::settings::Get().j2_debug_jitter;
    const auto before = selection.load(std::memory_order_relaxed);
    neural_alias::JitterDiagnostic mode{before};
    BeginRow("Test jitter", "If edges shake, press Reset.", ButtonWidth("Next setting") + ImGui::GetStyle().ItemSpacing.x + ButtonWidth("Reset"));
    if (Button("Next setting")) mode.value = mode.WithConfig(mode.Config() + 1);
    ImGui::SameLine();
    if (Button("Reset")) mode.value = 0;
    EndRow();
    bool swapped = mode.Swapped();
    BeginRow("Swap sideways and up/down", nullptr, SwitchWidth());
    if (ImGui::Checkbox("##swapaxes", &swapped)) mode.value = mode.ToggleAxes();
    EndRow();
    if (before != mode.value) selection.store(mode.value, std::memory_order_relaxed);
    BeginGroupBox("##selected-jitter");
    Eyebrow("CURRENT SETTING");
    const auto& config = mode.scales[mode.Config()];
    PushLabelStrong();
    ImGui::PushTextWrapPos(0.f);
    ImGui::TextColored(mode.value ? kWarn : kOk, "%s", swapped && !mode.Config() ? "Directions swapped" : config.name);
    ImGui::PopTextWrapPos();
    PopFont();
    if (swapped) {
        const auto movement = [](float gain) {
            return std::fabs(gain) == .5f ? " (half)" : std::fabs(gain) == 2.f ? " (double)" : "";
        };
        std::snprintf(line, sizeof line, "Right becomes %s%s. Down becomes %s%s.",
                      config.x < 0 ? "up" : "down", movement(config.x),
                      config.y < 0 ? "left" : "right", movement(config.y));
        Hint(line);
    }
    EndGroupBox();
    SectionTitle("Development DLL hotkeys");
    Hint("NVIDIA keyboard shortcuts are separate.");
    struct Key { const char* label; const char* help; int vk; const char* btn; };
    const Key keys[] = {
        {"Debug view", "CTRL+ALT+F12: cycles the development DLL's overlays (jitter, motion vectors, depth, exposure, ...).", VK_F12, "Next view"},
        {"Accumulation", "CTRL+ALT+F6: toggles temporal accumulation (a single-frame picture shows what one frame alone contains).", VK_F6, "Toggle"},
    };
    for (const Key& k : keys) {
        BeginRow(k.label, k.help, ButtonWidth(k.btn));
        if (Button(k.btn)) na::dlss_debug::PressHotkey(k.vk);
        EndRow();
    }
    SectionTitle("Record");
    const na::capture::Stats pc = na::capture::GetStats();
    const auto cs = na::capture::j2::GetStats();
    const bool busy = (pc.frames_requested != 0 && pc.frames_written < pc.frames_requested) || na::capture::j2::Armed();
    BeginRow("Record the debugged view", "Saves the next 3 presented pictures exactly as shown (NVIDIA's overlay included; .bmp and .raw), what DLSS was given and produced on the next 3 evaluations, a copy of the status log and a note with the DLSS/HUD status lines, into one folder under LocalAppData\\NeuralAlias\\captures. The results CMD collects it.",
             ButtonWidth("Record now"));
    ImGui::BeginDisabled(busy);
    if (Button("Record now")) {
        wchar_t dir[MAX_PATH];
        na::dlss_debug::Record(3, dir, MAX_PATH);
    }
    ImGui::EndDisabled();
    EndRow();
    if (na::dlss_debug::LastRecordDir()[0]) {
        std::snprintf(line, sizeof line, "%s: %ls (pictures %u/%u, DLSS planes %u/%u)", busy ? "Recording" : "Last recording", na::dlss_debug::LastRecordDir(),
                      pc.frames_written, pc.frames_requested, cs.written, cs.requested);
        StatusLine(busy ? 2 : 1, line);
    }
}

} // namespace

static void DrawExperimentalGpu();
static void DrawDonutLighting();
static void DrawAmbientOcclusion();

// Route B live Frame Generation: one control, Off / On, live with no restart and
// remembered for this game. When it cannot run, the row says why in plain words.
static void DrawLiveFrameGeneration()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    char why[160] = {};
    const bool can = na::fg::Available(why, sizeof why);
    const bool on = st.fg_enabled.load() != 0;
    const uint32_t generated = on ? (st.fg_multiplier.load() > 1 ? st.fg_multiplier.load() - 1 : 1) : 0;
    int choice = static_cast<int>(generated > na::fglive::kMaxGeneratedThisBuild ? na::fglive::kMaxGeneratedThisBuild : generated);
    static const char* kItems[] = {na::fglive::ChoiceLabel(0), na::fglive::ChoiceLabel(1), na::fglive::ChoiceLabel(2)};
    static_assert(na::fglive::kChoices == 3, "one menu item per offered count");
    const uint32_t card_max = na::fg::GetStats().max_supported; // 0 until NVIDIA's feature was first made
    int offered = 1;
    while (offered < static_cast<int>(na::fglive::kChoices) && na::fglive::ChoiceOffered(static_cast<uint32_t>(offered), card_max)) ++offered;
    BeginRow("Frame Generation",
             "Shows one (x2) or two (x3) extra pictures between each pair of rendered frames, made by NVIDIA's Frame Generation from NeuralAlias's own depth and motion. "
             "Works with DLAA, Quality and Performance and switches at once, no restart. The HUD stays exact: generated pictures carry the newer real frame's HUD. "
             "The delay between your input and the picture grows a little.",
             DropdownWidth());
    // Switching OFF is always allowed; switching on only when NVIDIA's runtime says it can run here
    // (before DLSS has started it cannot know yet, so the choice is accepted and applied then).
    const bool waiting = !can && std::strstr(why, "waiting for DLSS") != nullptr;
    ImGui::BeginDisabled(!can && !on && !waiting);
    if (choice >= offered) choice = offered - 1;
    if (Combo("fglive", &choice, kItems, offered, DropdownWidth())) na::present::SetFrameGeneration(static_cast<uint32_t>(choice));
    ImGui::EndDisabled();
    EndRow();
    if (offered < static_cast<int>(na::fglive::kChoices)) Hint("x3 is not offered: this graphics card's Frame Generation makes one extra picture per frame at most.");
    {   // Frame Gen Model: the same setting as the glass menu's More card (one control per setting).
        const auto model = na::present::GetFrameGenModel();
        static const char* kModels[] = {"NVIDIA default", "Fast", "Quality"};
        int mi = model.chosen == na::fglive::kModelFast ? 1 : model.chosen == na::fglive::kModelQuality ? 2 : 0;
        BeginRow("Frame Gen Model", "Fast makes each extra picture in less graphics-card time; Quality spends more on it. Switches at once, no restart.", DropdownWidth());
        const int was = mi;
        if (Combo("fgmodel", &mi, kModels, 3, DropdownWidth()) && mi != was && mi > 0)
            na::present::SetFrameGenModel(mi == 1 ? na::fglive::kModelFast : na::fglive::kModelQuality);
        EndRow();
        if (model.why[0]) StatusLine(model.state == 3 ? 2 : 0, model.why);
    }
    const na::fg::Stats fs = na::fg::GetStats();
    const auto lv = na::present::GetLiveStats();
    const auto hud = na::j2::GetLiveHudStatsAnyApi();
    const auto pr = na::present::GetStats();
    char line[320];
    if (!can && !waiting) StatusLine(2, why);
    else if (!on) StatusLine(0, waiting ? why : "Off. Pictures are presented exactly as the game renders them.");
    else {
        if (lv.waiting_ms) StatusLine(2, lv.waiting); // never a silent "nothing"
        else StatusLine(fs.latched_off ? 2 : (fs.active ? 1 : 0), fs.reason);
        if (fs.active || fs.generated) {
            snprintf(line, sizeof line, "%.0f pictures per second shown from %.0f rendered. Graphics-card time per rendered frame: Frame Generation %.2f ms, HUD %.2f ms, presenting %.2f ms.",
                     pr.shown_fps, pr.base_fps, lv.eval_avg, lv.hudcopy_avg + lv.paste_avg + hud.grab_avg + hud.redraw_avg, lv.copy_avg);
            Hint(line);
        }
        snprintf(line, sizeof line, "HUD: %s", hud.learned ? hud.method : hud.verdict);
        Hint(line);
    }
    {   // DX11: a chain our presenter could not serve keeps the game's own (x2 cannot run there)
        char reason[160] = {};
        unsigned long long refused = 0;
        na::on12::ProxyReason(reason, sizeof reason, &refused);
        if (na::on12::NativeRoute() && refused) StatusLine(2, reason);
    }
    if (on) {
        // Still-area steadying (Astra): live A/B, x2 stays on either way.
        int steady = st.fg_steady.load() ? 0 : 1;
        static const char* kSteady[] = {"On", "Off"};
        BeginRow("Still-area steadying",
                 "Where the picture is still, the generated picture is steadied toward the two real frames around it (less shimmer on thin wires and edges "
                 "when you hold still). Moving parts keep the generated picture.",
                 DropdownWidth());
        if (Combo("fgsteady", &steady, kSteady, 2, DropdownWidth())) {
            st.fg_steady.store(steady == 0 ? 1u : 0u);
            na::settings::Save();
            na::eventlog::Emit("fg_steady", "menu: Still-area steadying %s", steady == 0 ? "On" : "Off");
        }
        EndRow();
        if (lv.steady_why[0]) StatusLine(2, lv.steady_why);
        else if (st.fg_steady.load() && lv.steady_frames) {
            snprintf(line, sizeof line, "Steadied %llu generated pictures, %.1f %% of each picture on average, %.2f ms per rendered frame.",
                     static_cast<unsigned long long>(lv.steady_frames), lv.steady_share, lv.steady_avg);
            Hint(line);
        }
        if (lv.capture[0]) Hint(lv.capture);
    }
}

void RegisterLiveDlaaMenu()
{
    if (na::present::LiveFrameGeneration())
        na::menu::Register({"Frame Generation (live)", na::menu::Availability::Available, nullptr, &DrawLiveFrameGeneration, na::menu::Page::Picture});
    na::menu::Register({"Live DLAA", na::menu::Availability::Available, nullptr, &DrawLiveDlaa, na::menu::Page::Picture});
    na::menu::Register({"DLSS debug", na::menu::Availability::Available, nullptr, &DrawDlssDebug, na::menu::Page::Details});
    na::menu::Register({"DLAA enhancements", na::menu::Availability::Available, nullptr, &DrawLiveDlaaEnhancements, na::menu::Page::Enhancements});
    // XeGTAO and Lighting run inside live DLAA too, but their rows were only registered with
    // the Route A menu, so a live-DLAA-only game (Sniper Elite 5, Cort 2026-11-05) never showed
    // them. Register them here unless the Route A menu already did.
    const auto registered = [](void (*draw)()) {
        for (int i = 0; i < na::menu::Count(); ++i)
            if (const na::menu::Section* s = na::menu::At(i); s && s->draw == draw) return true;
        return false;
    };
    if (!registered(&DrawAmbientOcclusion))
        na::menu::Register({"XeGTAO (Ambient Occlusion)", na::menu::Availability::Available, nullptr, &DrawAmbientOcclusion, na::menu::Page::Enhancements});
    if (!registered(&DrawDonutLighting))
        na::menu::Register({"Lighting", na::menu::Availability::Available, nullptr, &DrawDonutLighting, na::menu::Page::Experimental});
    if (!registered(&DrawExperimentalGpu))
        na::menu::Register({"GPU infrastructure", na::menu::Availability::Available, nullptr, &DrawExperimentalGpu, na::menu::Page::Experimental});
}

static void DrawExperimentalGpu()
{
    using namespace na::ui;
    const auto memory=na::gpu::mem::GetStats();const auto preparation=na::background::GetStats();char details[192];
    std::snprintf(details,sizeof details,"GPU scratch memory: %.1f MB used in %.1f MB of reusable heaps.",memory.allocation_bytes/1048576.0,memory.block_bytes/1048576.0);Hint(details);
    std::snprintf(details,sizeof details,"Background preparation: %u working, %u waiting; %llu jobs completed.",preparation.active,
        preparation.pending>=preparation.active?preparation.pending-preparation.active:0,static_cast<unsigned long long>(preparation.completed));Hint(details);
}

static void DrawDonutLighting()
{
    using namespace na::ui;
    // Adaptive tone mapping was removed on Cort's order (2026-11-06: "not helpful or useful to
    // our core purpose"). Only Bloom remains here; the tone setting is no longer shown, read or saved.
    auto& s=na::settings::Get();bool bloom=s.donut_bloom.load()!=0;
    // BeginRow pushes the row label as an ID, so the popup ID is taken outside the row: an
    // OpenPopup("...") inside it named a different popup than BeginPopupModal below, and the
    // button did nothing (Cort 2026-11-05).
    const ImGuiID bloom_popup=ImGui::GetID("Bloom settings");
    BeginRow("Bloom","Adds an adjustable soft glow around bright scene details.",S(220));
    if(ImGui::Checkbox("##donutbloom",&bloom)){s.donut_bloom=bloom;na::settings::Save();}
    ImGui::SameLine();if(Button("Bloom settings..."))ImGui::OpenPopup(bloom_popup);EndRow();
    if(bloom){const auto status=na::donut::ScenePass().GetStats();char activity[224];
        std::snprintf(activity,sizeof activity,"%s Processed %llu scenes.",status.reason,static_cast<unsigned long long>(status.recorded));Hint(activity);}
    bool open=true;ImGui::SetNextWindowSize(ImVec2(S(580),0),ImGuiCond_Appearing);
    if(!ImGui::BeginPopupModal("Bloom settings",&open,ImGuiWindowFlags_AlwaysAutoResize))return;
    bool changed=false;
    const auto title=[&](const char* name,const char* tip){ImGui::TextUnformatted(name);if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",tip);ImGui::SameLine(S(220));ImGui::SetNextItemWidth(S(310));};
    const auto scalar=[&](const char* name,const char* tip,const char* id,std::atomic<uint32_t>& field,float lo,float hi){
        title(name,tip);float v=field.load()*.001f;if(ImGui::SliderFloat(id,&v,lo,hi,"%.2f")){field=uint32_t(v*1000+.5f);changed=true;}};
    if(ImGui::Checkbox("Bloom",&bloom)){s.donut_bloom=bloom;changed=true;}
    scalar("Glow amount","Sets the added glow; zero leaves scene colour unchanged.","##bloomamount",s.donut_bloom_amount,0,1);
    scalar("Glow radius","Spreads light over a wider or narrower area, in scene pixels.","##bloomsigma",s.donut_bloom_sigma,4,64);
    scalar("Glow threshold","How much brighter than the scene's average a spot must be to glow (1 = about 5x the average).","##bloomthreshold",s.donut_bloom_threshold,0,20);
    if(Button("Reset bloom defaults")){s.donut_bloom_amount=100;s.donut_bloom_sigma=16000;s.donut_bloom_threshold=1000;changed=true;}
    if(changed)na::settings::Save();
    const auto stats=na::donut::ScenePass().GetStats();
    if(bloom)Hint(stats.reason);else Hint("Bloom is off. No effect work is submitted.");
    Hint("Settings apply live. The game's own final colour processing remains active.");
    ImGui::EndPopup();
}

static void DrawAmbientOcclusion()
{
    using namespace na::ui;
    constexpr char ao_tip[] = "Disable in-game Ambient Occlusion before enabling XeGTAO";
    auto& s=na::settings::Get();bool enabled=s.xegtao_enabled.load()!=0;
    const ImGuiID xegtao_popup=ImGui::GetID("XeGTAO settings"); // outside the row: see DrawDonutLighting
    BeginRow("XeGTAO (Ambient Occlusion)", "Adds soft shading around corners and where objects meet.", S(220), ao_tip);
    if(ImGui::Checkbox("##xegtao",&enabled)){s.xegtao_enabled.store(enabled?1u:0u);na::settings::Save();}
    ImGui::SetItemTooltip("%s", ao_tip);
    ImGui::SameLine();if(Button("Settings..."))ImGui::OpenPopup(xegtao_popup);EndRow();
    ImGui::SetNextWindowSize(ImVec2(S(580),0),ImGuiCond_Appearing);
    // The modal stays open on outside clicks; its own X dismisses it.
    bool open=true;
    if(!ImGui::BeginPopupModal("XeGTAO settings",&open,ImGuiWindowFlags_AlwaysAutoResize))return;
    bool changed=false;
    if(ImGui::Checkbox("Enable XeGTAO",&enabled)){s.xegtao_enabled.store(enabled?1u:0u);changed=true;}
    ImGui::SetItemTooltip("%s", ao_tip);
    const auto title=[&](const char* label,const char* tip){
        ImGui::TextUnformatted(label);if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",tip);
        ImGui::SameLine(S(220));ImGui::SetNextItemWidth(S(310));
    };
    const auto scalar=[&](const char* name,const char* tip,const char* id,std::atomic<uint32_t>& field,float lo,float hi,bool logarithmic=false){
        title(name,tip);float value=field.load()*.001f;
        if(ImGui::SliderFloat(id,&value,lo,hi,"%.3f",logarithmic?ImGuiSliderFlags_Logarithmic:0)){
            field.store(uint32_t(value*1000+.5f));changed=true;
        }
    };
    title("Quality","More samples improve contact detail at a higher GPU cost.");
    int quality=int(s.xegtao_quality.load());const char* quality_names[]={"Low","Medium","High","Ultra"};
    if(ImGui::SliderInt("##aoquality",&quality,0,3,quality_names[quality])){s.xegtao_quality.store(quality);changed=true;}
    title("Denoising","Smooths sampling noise; higher settings soften more detail.");
    int denoise=int(s.xegtao_denoise.load());const char* denoise_names[]={"Off","Sharp","Medium","Soft"};
    if(ImGui::SliderInt("##aodenoise",&denoise,0,3,denoise_names[denoise])){s.xegtao_denoise.store(denoise);changed=true;}
    scalar("Radius","How far nearby surfaces cast contact shading.","##aoradius",s.xegtao_radius_x1000,.01f,100.f,true);
    scalar("Radius multiplier","Fine-tunes the reach of the contact shading.","##aomult",s.xegtao_radius_multiplier,.3f,3.f);
    scalar("Falloff","How gradually shading fades with distance.","##aofalloff",s.xegtao_falloff,.001f,1.f);
    scalar("Sample distribution","Concentrates samples near small details or spreads them farther out.","##aodist",s.xegtao_sample_distribution,.1f,3.f);
    scalar("Thin-object compensation","Reduces excessive shading from thin foreground objects.","##aothin",s.xegtao_thin_occluder,0.f,1.f);
    scalar("Shadow strength","Adjusts the contrast of the computed contact shading.","##aopower",s.xegtao_final_power,0.f,5.f);
    scalar("Depth mip offset","Trades distant depth detail against speed and stability.","##aomip",s.xegtao_depth_mip_offset,0.f,30.f);
    scalar("Temporal stability","Carries the shading over from earlier frames along the motion, so it does not shimmer along edges while the camera moves. 0 turns it off; higher is steadier but follows moving shadows more slowly.","##aotemporal",s.xegtao_temporal,0.f,.95f);
    if(Button("Reset to Intel defaults")){
        s.xegtao_amount.store(100);s.xegtao_quality.store(2);s.xegtao_denoise.store(1);s.xegtao_radius_x1000.store(500);
        s.xegtao_radius_multiplier.store(1457);s.xegtao_falloff.store(615);s.xegtao_sample_distribution.store(2000);
        s.xegtao_thin_occluder.store(0);s.xegtao_final_power.store(2200);s.xegtao_depth_mip_offset.store(3300);s.xegtao_temporal.store(850);changed=true;
    }
    if(changed)na::settings::Save();
    if(enabled){const auto status=na::xegtao::ScenePass().GetStats();StatusLine(0,status.reason);}
    else Hint("Off. Settings are remembered; enable XeGTAO to see changes while playing.");
    ImGui::EndPopup();
}

void RegisterRouteAMenu()
{
    using na::menu::Availability;
    using na::menu::Page;
    na::menu::Clear();
    note_request(); // startup: whatever the game creates first is evidence for the loaded settings
    na::menu::Register({"Picture", Availability::Available, nullptr, &DrawPicture, Page::Picture});
    na::menu::Register({"Neural Rendering", Availability::Available, nullptr, &DrawNeuralRenderingRows,
                        Page::Enhancements});
    na::menu::Register({"Frame Generation", Availability::Available, nullptr, &DrawFrameGenerationRow,
                        Page::Enhancements});
    na::menu::Register({"Responsiveness", Availability::Available, nullptr, &DrawLatencyRow, Page::Enhancements});
    na::menu::Register({"Latency and display", Availability::Available, nullptr, &DrawLatencyDetails, Page::Details});
    na::menu::Register({"DLSS in use", Availability::Available, nullptr, &DrawDlssInUseRow, Page::Enhancements});
    na::menu::Register({"Motion analysis", Availability::Available, nullptr, &DrawMotionRow, Page::Enhancements});
    na::menu::Register({"XeGTAO (Ambient Occlusion)", Availability::Available, nullptr, &DrawAmbientOcclusion, Page::Enhancements});
    na::menu::Register({"GPU infrastructure", Availability::Available, nullptr, &DrawExperimentalGpu, Page::Experimental});
    na::menu::Register({"Lighting", Availability::Available, nullptr, &DrawDonutLighting, Page::Experimental});
    na::menu::Register({"Connection", Availability::Available, nullptr, &DrawConnectionRow, Page::Details});
    na::menu::Register({"Save pictures for analysis", Availability::Available, nullptr, &DrawCaptureRow,
                        Page::Details});
    if (!na::discovery::RegisterUpscalerReport())
        OutputDebugStringA("NeuralAlias: could not register Upscaler detection menu.\n");
}

} // namespace na::overlay
