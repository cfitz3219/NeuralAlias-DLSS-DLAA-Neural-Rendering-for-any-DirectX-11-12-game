#include "glass_bridge.hpp"

#include "core/fold_shading.hpp"
#include "core/live_frame_gen.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native11/samplers.hpp"
#include "host_dx12/native_d3d11/live_dlaa.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/scale/auto_scene.hpp"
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
struct WorldNow { bool balanced_offered = false, small_on_screen = false; char why[420]{}; };
WorldNow ReadWorld(bool native11, uint32_t stored)
{
    WorldNow w;
    if (native11) {
        using State = na::native11::WorldRouteStatus::State;
        const na::native11::WorldRouteStatus world = na::native11::WorldRoute();
        w.balanced_offered = world.state != State::Held;
        w.small_on_screen = world.state == State::Small || world.state == State::Checking;
        if (world.state == State::Held)
            std::snprintf(w.why, sizeof w.why, "The 3D picture cannot be drawn smaller here: %s.", na::native11::WorldHoldText(world.why));
    } else {
        const auto world = na::scale::GetAutomaticSceneStats();
        w.balanced_offered = world.manages_levels && !world.held;
        w.small_on_screen = world.delivered_level != 0 && world.delivered_level == stored;
        if (world.manages_levels && world.reason[0]) std::snprintf(w.why, sizeof w.why, "%s", world.reason);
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

void SetFrameGeneration(bool on)
{
    na::settings::Settings& st = na::settings::Get();
    if (on) { st.fg_mode.store(0); st.fg_multiplier.store(2); na::fg::ResetLatch(); }
    st.fg_enabled.store(on ? 1u : 0u);
    na::settings::Save();
    na::eventlog::Emit("fg_live", "menu: Frame Generation %s", na::fglive::ChoiceLabel(on ? 1u : 0u));
}

// LOD Bias: the same numbers and the same steps as the earlier menu's row (route_a_panel.cpp).
constexpr const char* kLodNumbers[] = {"0.00", "-0.50", "-1.00", "-1.58", "-2.00", "-2.25"};
constexpr int32_t kLodX100[] = {0, -50, -100, -158, -200, -225};
constexpr int kLodCount = 6;
bool LodChooses()
{
    return !na::j2::RenderSmall() && (!na::settings::AddedUpscalingAllowed() || na::settings::Get().j2_scale_mode.load() == 0);
}

void SetLod(int index)
{
    if (index < 0 || index >= kLodCount || !LodChooses()) return;
    na::settings::Settings& st = na::settings::Get();
    // The level's own number is "automatic"; any other is a hand pick until the level changes.
    const uint32_t level_now = st.j2_level_shown.load();
    st.j2_texture_detail_x100.store(kLodX100[index] == na::settings::LevelLodBiasX100(level_now) ? na::settings::kTextureDetailAuto : kLodX100[index]);
    st.j2_mip_bias_x100.store(na::settings::DlaaMipBiasX100(st));
    if (!na::j2::Paused()) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(st));
    na::eventlog::Emit("glass_menu", "action=lod_bias value=%s", kLodNumbers[index]);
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
    for (int i = 0; i < kLevelCount; ++i) s.levels.push_back({kLevelList[i].name, i != kBalancedIndex || world.balanced_offered});

    // Is DLAA on screen? Each route says it in a sentence; the strip keeps the sentence as the reason.
    char running_text[240]{}, fold_text[320]{};
    bool running = false;
    if (native11) {
        running = na::native_d3d11::FormatMenuStatus(running_text, sizeof running_text);
        na::native_d3d11::FoldStatus(fold_text, sizeof fold_text);
    } else {
        const na::j2::Stats js = na::j2::GetStats();
        running = js.active;
        std::snprintf(running_text, sizeof running_text, "%s", js.reason);
        na::j2::FoldStatus(fold_text, sizeof fold_text);
    }
    static bool ran_before = false; // this run of the game has shown DLAA at least once
    if (running) ran_before = true;
    // Balanced has no fold: until its smaller picture is on screen the word is "Preparing", never the fold's.
    const bool fold_on_screen = !world.small_on_screen && stored != 0 && stored != na::fold::kLevelBalanced && st.j2_level_shown.load() != 0;

    if (!s.enabled) {
        s.state = StateKind::Running;
        s.word = "Off";
        s.reason = "You are seeing the game's own picture.";
        s.level_word.clear();
    } else if (running) {
        s.state = StateKind::Running;
        const char* name = kLevelList[s.level].name;
        if (s.level == 0) {
            s.word = "DLAA"; s.level_word = "Applied"; s.reason = "Full-size picture, rebuilt by DLSS.";
        } else if (world.small_on_screen) {
            s.word = "Upscaled"; s.level_word = "Upscaled"; s.reason = std::string(name) + ". Drawn small, then rebuilt.";
        } else if (fold_on_screen) {
            s.word = "Upscaled Shading"; s.level_word = "Upscaled Shading";
            s.reason = std::string(name) + ": shaded in blocks, rebuilt to full size.";
        } else {
            s.word = "DLAA"; s.level_word = "Preparing";
            s.reason = world.why[0] ? world.why : fold_text[0] ? fold_text : "Getting the smaller picture ready.";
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

    // LOD Bias: the number in use (it sets itself per level) and whether it is on screen yet.
    {
        const auto ml = na::observe::GetMipLiveStats();
        s.lod_can = LodChooses();
        const int32_t in_use = s.lod_can ? na::settings::LodBiasX100(st) : int32_t(ml.want_bias * 100.f - 0.5f);
        int best = 1 << 30;
        for (int i = 0; i < kLodCount; ++i) { // a value in between shows as the nearest number
            const int d = kLodX100[i] > in_use ? kLodX100[i] - in_use : in_use - kLodX100[i];
            if (d < best) { best = d; s.lod = i; }
        }
        if (s.lod_numbers.size() != size_t(kLodCount)) s.lod_numbers.assign(kLodNumbers, kLodNumbers + kLodCount);
        bool applied = false;
        if (native11) {
            const auto bound = na::native11::GetSamplerStats();
            applied = bound.material_binds && bound.bias <= float(in_use) / 100.f + 0.005f;
        } else applied = ml.enabled && !ml.preparing && ml.want_bias == ml.live_bias;
        s.lod_word = !s.enabled ? "" : applied ? "Applied" : "Preparing";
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
    a.set_lod = &SetLod;
    a.open_full_menu = open_full_menu;
    a.close = close;
    return a;
}

} // namespace na::glass
