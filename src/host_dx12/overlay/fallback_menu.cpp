// The Home menu when the glass menu cannot start (or [overlay] menu asks for it): the same settings,
// drawn plainly on the pages the overlay lays out. Copy rules: plain language, one sentence per
// instruction, what was asked and what is confirmed kept apart.
#include "host_dx12/overlay/fallback_menu.hpp"
#include "core/door.hpp"

#include "core/fold_shading.hpp"
#include "core/live_frame_gen.hpp"
#include "core/temporal_jitter.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/gpu/mem_alloc.hpp"
#include "host_dx12/gpu/services.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/hud_unblend.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/native_hud.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native11/samplers.hpp"
#include "host_dx12/native_d3d11/live_dlaa.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/overlay/dlss_debug.hpp"
#include "host_dx12/overlay/lighting_trials.hpp"
#include "host_dx12/overlay/menu.hpp"
#include "host_dx12/overlay/na_style.hpp"
#include "host_dx12/overlay/overlay.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/overlay/sharpness_preview.hpp"
#include "host_dx12/overlay/window_stretch.hpp"
#include "host_dx12/scale/live_driver.hpp"
#include "host_dx12/scale/native_control.hpp"
#include "host_dx12/settings.hpp"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <imgui.h>
#include <imgui_internal.h>

namespace na::overlay {
namespace {
const char* const kModes[] = {"DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};

void DrawLiveDlaa()
{
    using namespace na::ui;
    // Our DLAA injector for games WITHOUT DLSS ([j2] enabled=1 per game). In a game
    // that runs its own DLSS it never starts, and "Not running yet ... 0 frames
    // improved" only confused: draw nothing there.
    if (!na::j2::Configured()) return;
    const na::j2::Stats st = na::j2::GetStats();
    const bool fsr = na::dlss::UsingFsr316();
    BeginGroupBox(fsr ? "FSR 3.1.6" : "Live DLAA");
    if (const auto stretch = na::overlay::stretch::Get(); stretch.offered || stretch.text[0]) { // the same notice as in the glass menu
        if (stretch.text[0]) StatusLine(2, stretch.text);
        if (stretch.offered && Button(stretch.on ? "Undo full size on a scaled screen" : "Fix for this game")) na::overlay::stretch::Toggle();
    }
    bool on = !na::j2::Paused();
    BeginRow(fsr ? "FSR Native AA" : "NeuralAlias DLAA", fsr ? "Rebuild the game's 3D scene with FSR 3.1.6." : "NVIDIA DLSS at full resolution on this game's 3D picture. Switch off to compare.", SwitchWidth());
    if (Switch("j2", &on)) na::j2::SwitchByPlayer(on);
    EndRow();
    if (const na::dlss::UpscalerMenu choice = na::dlss::GetUpscalerMenu(); choice.offered) {
        // DLSS | FSR 3.1, the same choice as the glass menu's More (one control per setting; no restart). A family
        // that cannot be used here stays in the list and cannot be chosen.
        const char* kFamilies[] = {"DLSS", "FSR 3.1"};
        const bool offered[] = {choice.dlss_offered, choice.fsr_offered};
        const int family = choice.family == na::upscaler::Family::Fsr ? 1 : 0;
        BeginRow("Upscaler", choice.pending ? "Changing: waiting for the graphics card to finish the frames already given."
                 : !choice.fsr_offered ? "FSR 3.1 was not installed for this game." : !choice.dlss_offered ? "DLSS needs an NVIDIA graphics card."
                 : choice.did_not_start == 1 ? "FSR 3.1 did not start, DLSS stays. Choose it again to try once more."
                 : choice.did_not_start == 0 ? "DLSS did not start, FSR 3.1 stays. Choose it again to try once more."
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
        // and Performance, and Balanced stays in the list but cannot be chosen. DLAA stays on
        // screen until a chosen level has proven itself. Not saved: every launch starts on DLAA.
        // Two levels only (the tester 2026-12-09: "I want 'balanced' taken out of the menu. Whether world drawn small
        // or shaders, we'll just have the 2 options").
        const char* kLevels[] = {fsr ? "FSR Native AA" : "DLAA", "Quality", "Performance"};
        constexpr uint32_t storage[]{0, 1, 2}; // the setting's values in the list's order
        na::settings::Settings& fs = na::settings::Get();
        const bool native = na::on12::NativeRoute();
        const bool window_test = fs.level_window_test.load() != 0 || fs.small_window.load() != 0; // the level is the window size the game is told
        const uint32_t saved = window_test ? fs.level_window_asked.load() : fs.j2_fold_mode.load();
        const int level = saved == 2 ? 2 : int((std::min)(saved, 1u)); // an earlier build's Balanced (3) reads as Quality
        using WorldState = na::native11::WorldRouteStatus::State;
        const na::native11::WorldRouteStatus world = native ? na::native11::WorldRoute() : na::native11::WorldRouteStatus{};
        // One word beside the list says which method is on screen: "Upscaled" = the game's
        // 3D picture itself is drawn smaller; "Upscaled Shading" = the Fold (the picture stays full size, its
        // shading is done in blocks); "Preparing" until one of them is.
        const bool world_small = (saved && na::j2::SmallWindowLevel() == saved) || (native && (world.state == WorldState::Small || world.state == WorldState::Checking));
        // DLAA itself is not reaching the screen (the game's own anti-aliasing is on, or another named reason):
        // no level can be "Preparing" then. The word is "Stopped" and the reason stands right under this row
        //.
        char dlaa_status[200]{};
        bool dlaa_stopped = false; // the same on both routes
        if (on && !na::j2::Paused()) {
            if (native) dlaa_stopped = !na::native_d3d11::FormatMenuStatus(dlaa_status, sizeof dlaa_status);
            else if (!st.active) {
                dlaa_stopped = true;
                std::snprintf(dlaa_status, sizeof dlaa_status, "DLAA is NOT running: you are seeing the game's own picture. %s", st.reason[0] ? st.reason : "Starting.");
            }
        }
        const char* method = dlaa_stopped ? "Stopped" : level == 0 ? "" : world_small ? "Upscaled"
            : fs.j2_level_shown.load() != 0 ? "Upscaled" : "Preparing" /* one word for both methods */;
        BeginRow(fsr ? "FSR 3.1.6" : "DLSS level", fsr ? "Native AA works at output resolution. The other levels reconstruct a smaller scene or supported shading input." : "DLAA rebuilds the picture at full size. Quality and Performance draw the game's 3D picture smaller and let DLSS rebuild it. Where a game cannot do that, its shading is upscaled instead.", S(300));
        ImGui::SetNextItemWidth(S(150));
        if (ImGui::BeginCombo("##j2fold", kLevels[level])) {
            for (int i = 0; i < 3; ++i) {
                const bool picked = ImGui::Selectable(kLevels[i], i == level) && i != level;
                if (picked && window_test) {
                    fs.level_window_asked.store(storage[i]);
                    fs.j2_preset.store(na::j2::kPresetAuto); // the new level selects its own DLSS model
                    // The same as in the glass menu: a hand-picked LOD bias ends with the level it was picked for.
                    if (fs.small_window.load() && fs.j2_texture_detail_x100.load() <= 0) {
                        fs.j2_texture_detail_x100.store(na::settings::kTextureDetailAuto);
                        if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(fs));
                    }
                    na::eventlog::Emit("glass_menu", "action=level value=%s level_window_test=1 (smaller window, no block shading)", kLevels[i]);
                } else if (picked) {
                    na::door::OpenAll();
                    fs.j2_fold_mode.store(storage[i]);
                    fs.j2_preset.store(na::j2::kPresetAuto); // the new level selects its own DLSS model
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
    if (na::settings::AddedUpscalingAllowed() &&
        (na::scale::native::Available() || na::scale::SliderRouteActive() ||
         na::j2::ProjectionWindow() || na::j2::RenderSmall())) {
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
            ? "DLAA uses full resolution. Quality and Performance draw the whole game smaller for more FPS (67%, 50%) and DLSS brings it back to full size. The game's own HUD is drawn smaller too, so text is a little softer. Changes apply while you play."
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
        BeginRow("NeuralAlias Sharpening", "Brings out edges and fine detail. The default is 49%. At 0% both sharpening and its optional color and contrast are off. Drag to see more of the picture. Move away to bring the menu back.", S(220));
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
        // DLAA in the place of the game's own TAA: its picture is the game's history, so it is not sharpened.
        bool taa_offered = false;
        char taa_unused[256] = "";
        if (na::on12::NativeRoute() ? na::native11::TaaRouteStatus(taa_unused, sizeof taa_unused, &taa_offered)
                                    : na::j2::TaaRouteStatus(taa_unused, sizeof taa_unused, &taa_offered))
            Hint("Off while DLAA takes the place of the game's own TAA: DLAA's picture becomes the game's history.");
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
        // The DLSS model (NGX render preset: J 10, K 11, L 12, M 13). The level selects one; another can be picked.
        static const char* kLivePresets[] = {"L", "M", "K", "J"};
        static const uint32_t kLiveValues[] = {12, 13, 11, 10};
        na::settings::Settings& ss = na::settings::Get();
        const uint32_t cur = na::j2::ModelShown();
        int idx = 0;
        for (int i = 0; i < 4; ++i) if (kLiveValues[i] == cur) idx = i;
        BeginRow("DLSS Model", "Each level selects its own model. You can pick another; it stays until you change the level or close the game.", S(220));
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::Combo("##j2preset", &idx, kLivePresets, 4)) {
            ss.j2_preset.store(kLiveValues[idx]); // not saved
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
        if (n != na::settings::kLongJ2CaptureFrames) {
            std::snprintf(lbl, sizeof lbl, "Capture %u frames", na::settings::kLongJ2CaptureFrames);
            BeginRow("Long DLAA capture", "Saves a longer run of DLAA input and output frames. This uses more disk space.", ButtonWidth(lbl));
            ImGui::BeginDisabled(!on || na::capture::j2::Armed());
            if (Button(lbl)) na::capture::j2::RequestTimestamped(na::settings::kLongJ2CaptureFrames);
            ImGui::EndDisabled();
            EndRow();
        }
        if (!native) {   // Smear test: DLAA variants back to back, 8 captured frames each.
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
        // only way to see WHICH presents flash. Starts 3 s after the click.
        const na::capture::Stats pc = na::capture::GetStats();
        constexpr uint32_t kPresentFrames = 40;
        BeginRow(native ? "Capture presented frames" : "Capture every presented frame", native ? "Saves up to 40 presented pictures without blocking the game for GPU readback." : "Saves the picture you saw for the next 40 frames in a row, whether DLAA ran on them or not, with a note of what DLAA did on each. For finding flashing. About 1.6 GB; to LocalAppData\\NeuralAlias\\captures.", ButtonWidth("Capture 40 presents"));
        ImGui::BeginDisabled(pc.busy);
        if (Button("Capture 40 presents")) {
            wchar_t dir[MAX_PATH];
            if (na::capture::MakeDir(L"presents", dir, MAX_PATH, true, na::capture::EstimatedBytes(kPresentFrames, true)) &&
                na::capture::RequestPresents(kPresentFrames, dir, 3000)) {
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


// The tester 2026-11-03: the DLAA enhancements (camera jitter, moving-object motion, texture detail)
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
        BeginRow("Scene camera", "DLAA no longer needs to find the game's camera. Use it when found: the camera's exact motion is used on frames where it is found, and motion measured from the picture on frames where it is not. Measure motion from picture: DLAA always measures motion. Require it: frames without a camera are left as the game drew them, as before. Takes effect on the next frame.", S(220));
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
        // Show the total for the level on screen, or the user's chosen total.
        const bool chooses = na::j2::LodSelectable();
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
            applied = bound.BiasApplied(in_use);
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
        // Anisotropic filtering has no control: it is automatic for DX11 and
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
        // Jitter sequence: where inside each pixel DLAA/DLSS samples, frame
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
// what they show (the tester 2026-11-05: "a section of the overlay where I can use it, and a button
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
    {
        // Our own V-Sync (variant fg/our-own-screen-sync): remembered per game.
        bool ours = na::present::ScreenSync();
        BeginRow("V-Sync", "On: tear-free. Fixed Frame Generation holds the game so every picture fits the screen's refresh rate.\nOff: output runs free past the refresh rate and may tear.\nThe game's own V-Sync takes priority.", S(220));
        if (ImGui::Checkbox("##screensync", &ours)) na::present::SetFrameGenVsync(ours);
        EndRow();
        const int st = na::present::ScreenSyncState();
        Hint(!ours ? (st == na::present::kScreenSyncFree ? "Off. Running free; may tear." : "Off.") : st == na::present::kScreenSyncGameVsync ? "The game's own V-Sync is on." :
             st == na::present::kScreenSyncUnsupported ? "Using game timing. Latest-frame sync needs a windowed flip chain." :
             st == na::present::kScreenSyncActive ? "Latest ready picture at refresh. Output can be limited by refresh." : "Waiting for the game's first picture.");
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
    const bool busy = pc.busy || na::capture::j2::Armed();
    BeginRow("Record the debugged view", "Saves the next 3 presented pictures exactly as shown (NVIDIA's overlay included; .jpg, and compressed data), what DLSS was given and produced on the next 3 evaluations, a copy of the status log and a note with the DLSS/HUD status lines, into one folder under LocalAppData\\NeuralAlias\\captures. The results CMD collects it.",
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

// Live Frame Generation: one control, Off / On, live with no restart and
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
    const bool failed = na::present::FrameGenFailure() != 0;
    ImGui::BeginDisabled(failed || (!can && !on && !waiting));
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
    char line[320];
    char sign[64];
    if (failed) { if (na::present::FrameGenSign(sign, sizeof sign)) StatusLine(2, sign); }
    else if (!can && !waiting) StatusLine(2, why);
    else if (!on) StatusLine(0, waiting ? why : "Off. Pictures are presented exactly as the game renders them.");
    else {
        if (lv.waiting_ms) StatusLine(2, lv.waiting); // never a silent "nothing"
        else StatusLine(fs.latched_off ? 2 : (fs.active ? 1 : 0), fs.reason);
        if (fs.active || fs.generated) {
            snprintf(line, sizeof line, "Graphics-card time per rendered frame: Frame Generation %.2f ms, HUD %.2f ms, presenting %.2f ms.",
                     lv.eval_avg, lv.hudcopy_avg + lv.paste_avg + hud.grab_avg + hud.redraw_avg, lv.copy_avg);
            Hint(line);
        }
        if (lv.display_reported_hz > 1.f && lv.display_max_hz > lv.display_reported_hz + 1.f) {
            snprintf(line, sizeof line, "Active display mode %.0f Hz. This display also offers %.0f Hz at this resolution.",
                     lv.display_reported_hz, lv.display_max_hz);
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
        // Still-area steadying: live A/B, x2 stays on either way.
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

static void DrawExperimentalGpu()
{
    using namespace na::ui;
    const auto memory=na::gpu::mem::GetStats();const auto preparation=na::background::GetStats();char details[192];
    std::snprintf(details,sizeof details,"GPU scratch memory: %.1f MB used in %.1f MB of reusable heaps.",memory.allocation_bytes/1048576.0,memory.block_bytes/1048576.0);Hint(details);
    std::snprintf(details,sizeof details,"Background preparation: %u working, %u waiting; %llu jobs completed.",preparation.active,
        preparation.pending>=preparation.active?preparation.pending-preparation.active:0,static_cast<unsigned long long>(preparation.completed));Hint(details);
}

void RegisterFallbackMenu()
{
    if (na::present::LiveFrameGeneration())
        na::menu::Register({"Frame Generation (live)", na::menu::Availability::Available, nullptr, &DrawLiveFrameGeneration, na::menu::Page::Picture});
    na::menu::Register({"Live DLAA", na::menu::Availability::Available, nullptr, &DrawLiveDlaa, na::menu::Page::Picture});
    na::menu::Register({"DLSS debug", na::menu::Availability::Available, nullptr, &DrawDlssDebug, na::menu::Page::Details});
    na::menu::Register({"DLAA enhancements", na::menu::Availability::Available, nullptr, &DrawLiveDlaaEnhancements, na::menu::Page::Enhancements});
    na::menu::Register({"GPU infrastructure", na::menu::Availability::Available, nullptr, &DrawExperimentalGpu, na::menu::Page::Experimental});
}

} // namespace na::overlay
