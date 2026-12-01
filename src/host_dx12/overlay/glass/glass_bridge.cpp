#include "glass_bridge.hpp"

#include "core/live_frame_gen.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/native_d3d11/live_dlaa.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/settings.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace na::glass {
namespace {

// Cort's wording for the one case where the game itself must change (2026-11-22).
constexpr char kGameAa[] = "NeuralAlias cannot run DLAA (or FSR 3 AA) on top of in-game anti-aliasing. Please disable all in-game AA.";
// The strip always shows the four levels (Cort 2026-12-01: "Balanced should be seen in both types
// of upscaling. It just grays out when it falls back to fold"). Upscaling on main today is the fold
// (shading in blocks), which has no Balanced, so Balanced is shown greyed out. `fold`: the value of
// j2_fold_mode behind the entry, or -1 when this route cannot give that level.
struct LevelEntry { const char* name; int fold; };
constexpr LevelEntry kLevelList[] = {{"DLAA", 0}, {"Quality", 1}, {"Balanced", -1}, {"Performance", 2}};
constexpr int kLevelCount = 4;
constexpr int IndexOfFold(uint32_t fold) { return fold == 1 ? 1 : fold >= 2 ? 3 : 0; }

bool Starts(const char* text, const char* prefix) { return std::strncmp(text, prefix, std::strlen(prefix)) == 0; }

void SetEnabled(bool on)
{
    // The same steps as the earlier menu's switch (route_a_panel.cpp, DrawLiveDlaa).
    na::j2::SetPaused(!on);
    const auto mip = na::observe::GetMipLiveStats();
    if (mip.enabled && !na::j2::RenderSmall() &&
        (!na::settings::AddedUpscalingAllowed() || na::settings::Get().j2_scale_mode.load() == 0))
        na::observe::SetSamplerMipBiasLive(on ? na::settings::DlaaMipBias(na::settings::Get()) : 0.0f);
    na::eventlog::Emit("glass_menu", "action=enabled value=%u", on ? 1u : 0u);
}

void SetLevel(int index)
{
    if (index < 0 || index >= kLevelCount || kLevelList[index].fold < 0) return;
    na::settings::Get().j2_fold_mode.store(static_cast<uint32_t>(kLevelList[index].fold)); // not saved: every launch starts on DLAA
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

void SetFrameGeneration(bool on)
{
    na::settings::Settings& st = na::settings::Get();
    if (on) { st.fg_mode.store(0); st.fg_multiplier.store(2); na::fg::ResetLatch(); }
    st.fg_enabled.store(on ? 1u : 0u);
    na::settings::Save();
    na::eventlog::Emit("fg_live", "menu: Frame Generation %s", na::fglive::ChoiceLabel(on ? 1u : 0u));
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
    s.levels.clear();
    for (const LevelEntry& entry : kLevelList) s.levels.push_back({entry.name, entry.fold >= 0});
    s.level = IndexOfFold(st.j2_fold_mode.load());

    // Is DLAA on screen, and which level? Both routes describe it in a sentence today; the strip
    // reduces that to one word and keeps the sentence's reason for the line under it.
    const bool native11 = na::on12::NativeRoute();
    char running_text[240]{}, level_text[320]{};
    bool running = false;
    if (native11) {
        running = na::native_d3d11::FormatMenuStatus(running_text, sizeof running_text);
        na::native_d3d11::FoldStatus(level_text, sizeof level_text);
    } else {
        const na::j2::Stats js = na::j2::GetStats();
        running = js.active;
        std::snprintf(running_text, sizeof running_text, "%s", js.reason);
        na::j2::FoldStatus(level_text, sizeof level_text);
    }
    static bool ran_before = false; // this run of the game has shown DLAA at least once
    if (running) ran_before = true;
    const bool level_on_screen = Starts(level_text, "On screen: ") && !Starts(level_text, "On screen: DLAA");
    const bool level_preparing = Starts(level_text, "Getting ");

    if (!s.enabled) {
        s.state = StateKind::Running;
        s.word = "Off";
        s.reason = "You are seeing the game's own picture.";
        s.level_word.clear();
    } else if (running) {
        s.state = StateKind::Running;
        s.word = level_on_screen ? "Upscaled Shading" : "DLAA";
        if (s.level == 0 && !level_on_screen) { s.level_word = "Applied"; s.reason = "Full-size picture, rebuilt by DLSS."; }
        else if (level_on_screen && !level_preparing && Starts(level_text + 11, kLevelList[s.level].name)) {
            s.level_word = "Applied";
            s.reason = std::string(kLevelList[s.level].name) + ": shaded in blocks, rebuilt to full size.";
        } else {
            s.level_word = level_preparing ? "Preparing" : "Waiting";
            s.reason = level_text; // why the asked level is not on screen yet, in the route's own words
        }
    } else if (std::strstr(running_text, "in-game anti-aliasing")) {
        s.state = StateKind::Stopped;
        s.word = "Stopped";
        s.reason = kGameAa;
        s.level_word.clear();
    } else {
        s.state = ran_before ? StateKind::Stopped : StateKind::Preparing;
        s.word = ran_before ? "Stopped" : "Preparing";
        s.reason = running_text[0] ? running_text : (ran_before ? "DLAA is not on screen." : "Waiting for the game's 3D picture.");
        s.level_word.clear();
    }

    s.fg_offered = na::present::LiveFrameGeneration();
    s.fg_on = st.fg_enabled.load() != 0;
    char why[160]{};
    const bool can = na::fg::Available(why, sizeof why);
    // Before DLSS has started the runtime cannot know yet: the choice is accepted and applied then.
    s.fg_can = can || s.fg_on || std::strstr(why, "waiting for DLSS") != nullptr;
}

Actions HostActions(void (*open_full_menu)(), void (*close)())
{
    Actions a;
    a.set_enabled = &SetEnabled;
    a.set_level = &SetLevel;
    a.set_sharpness = &SetSharpness;
    a.commit = &Commit;
    a.set_frame_generation = &SetFrameGeneration;
    a.set_jitter_r2 = &SetJitterR2;
    a.open_full_menu = open_full_menu;
    a.close = close;
    return a;
}

} // namespace na::glass
