#include "host_dx12/capture/referee_route_a.hpp"

#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/settings.hpp"

#include <algorithm>
#include <atomic>
#include <windows.h>

#include <cmath>
#include <mutex>

namespace na::referee::route_a {
namespace {

std::atomic<bool> configured{false};

struct State {
    std::mutex m;
    uint64_t frame = 1;              // ordinal the next present will carry
    bool unowned = false;            // the last present had no other owner
    bool evaluated = false;          // the game ran DLSS for this frame
    bool recorded = false;           // a capture was recorded for this frame
    bool submitted = false;          // ...and the list that holds it was submitted
    ID3D12CommandList* list = nullptr; // holds a capture that has not been submitted yet
    uint32_t token = 0;
    uint64_t recorded_frame = 0;
    uint64_t feature = 0, scene = 0; // scene changes with the feature or its render size
    uint32_t width = 0, height = 0;
    bool announced = false, refused_announced = false;
    Stats stats;
    Picture pending, submitted_picture, last_picture;
    ID3D12CommandList* picture_list = nullptr;
    uint64_t picture_frame = 0;
    uint32_t age = 0;
    float requested_bias = 0.f;
};
State& S()
{
    static State& state = *new State; // process lifetime: nothing to destroy at exit
    return state;
}

} // namespace

void Configure(const wchar_t* ini)
{
    configured.store(true, std::memory_order_release);
    observe::SetSamplerMipBiasLiveEnabled(GetPrivateProfileIntW(L"j2", L"mip_bias_live", 1, ini) != 0);
    observe::SetSamplerMipPrewarm(GetPrivateProfileIntW(L"j2", L"mip_prewarm", 1, ini) != 0);
    constexpr float common_bias[] = {-1.0f, -1.5849625f, -2.0f, -2.25f};
    observe::SetSamplerMipLevelsWanted(common_bias, 4);
}

bool Configured() { return configured.load(std::memory_order_acquire); }

// The added-DLAA route says whether it owns the picture (j2::SetEnabled), so this
// witness needs no link to that route's library.
static std::atomic<bool> added_route_owns{false};
void SetAddedRouteOwns(bool on) { added_route_owns.store(on, std::memory_order_release); }
static bool AddedRouteOwns() { return added_route_owns.load(std::memory_order_acquire); }

Picture LastPicture()
{
    auto& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    return s.last_picture;
}

int32_t LodBiasX100(const Picture& picture)
{
    const int32_t picked = settings::Get().j2_texture_detail_x100.load(std::memory_order_relaxed);
    if (picked <= 0) return (std::max)(picked, -300);
    if (!picture) return 0;
    const float scale = (std::min)(float(picture.render_w) / picture.output_w, float(picture.render_h) / picture.output_h);
    return static_cast<int32_t>(std::lround((std::clamp)(std::log2(scale) - 1.f, -3.f, -1.f) * 100.f));
}

void OnReset(ID3D12GraphicsCommandList* list)
{
    if (!Configured()) return;
    auto& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.picture_list == static_cast<ID3D12CommandList*>(list)) s.picture_list = nullptr;
    if (s.list != static_cast<ID3D12CommandList*>(list)) return;
    gpu::Discard(s.token, false);
    s.list = nullptr;
    s.token = 0;
    s.recorded = false;
}

void OnEvaluated(ID3D12GraphicsCommandList* list, const Evaluated& e)
{
    if (!list || !e.color || !e.output) return;
    auto& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    ++s.stats.evaluations;
    s.evaluated = true;
    if (Configured() && !AddedRouteOwns() && !s.submitted_picture) {
        s.pending = {e.render_w, e.render_h, e.output_w, e.output_h};
        s.picture_list = list;
        s.picture_frame = s.frame;
    }
    // One capture per frame, none while an earlier one still waits for its list,
    // and only while this route owns the receipt.
    if (!s.unowned || s.recorded || s.list || !e.feature || !gpu::Wanted()) return;
    if (!std::isfinite(e.jitter_x) || !std::isfinite(e.jitter_y) || std::fabs(e.jitter_x) > 1.f || std::fabs(e.jitter_y) > 1.f ||
        !std::isfinite(e.mv_scale_x) || !std::isfinite(e.mv_scale_y)) return;
    if (e.feature != s.feature || e.render_w != s.width || e.render_h != s.height) {
        s.feature = e.feature;
        s.width = e.render_w;
        s.height = e.render_h;
        ++s.scene;
    }
    gpu::Evaluation evaluation;
    // The states DLSS itself requires of the game for these resources.
    evaluation.color = e.color;
    evaluation.motion = e.motion;
    evaluation.output = e.output;
    evaluation.present_ordinal = s.frame;
    evaluation.render_w = e.render_w; evaluation.render_h = e.render_h;
    evaluation.output_w = e.output_w; evaluation.output_h = e.output_h;
    evaluation.jitter_x = e.jitter_x; evaluation.jitter_y = e.jitter_y;
    evaluation.mv_scale_x = e.mv_scale_x; evaluation.mv_scale_y = e.mv_scale_y;
    evaluation.reset = e.reset;
    evaluation.mv_jittered = e.mv_jittered;
    evaluation.mv_display_res = !e.mv_low_res;
    evaluation.context.placement = {shadow::Path::Game, 0};
    evaluation.context.color = e.feature;
    evaluation.context.depth = 1; // not read on this route; the scene is identified by the game's DLSS feature
    evaluation.context.generation = s.scene;
    evaluation.context.width = e.render_w;
    evaluation.context.height = e.render_h;
    s.token = gpu::Record(list, evaluation);
    if (!s.token) return;
    s.list = list;
    s.recorded = true;
    s.recorded_frame = s.frame;
    ++s.stats.recorded;
}

void OnExecuted(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    if (!queue || !lists) return;
    auto& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.picture_list) {
        for (uint32_t i = 0; i < count; ++i) {
            if (lists[i] != s.picture_list) continue;
            if (s.picture_frame == s.frame) s.submitted_picture = s.pending;
            s.picture_list = nullptr;
            break;
        }
    }
    if (!s.token || !s.list) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (lists[i] != s.list) continue;
        s.list = nullptr;
        if (s.recorded_frame == s.frame) {
            gpu::Submitted(s.token, queue);
            s.submitted = true;
            ++s.stats.submitted;
        } else {
            // A present came between recording and submitting: the capture cannot be tied
            // to one present. Its copies have run now, so it is simply dropped.
            gpu::Discard(s.token, false);
            if (++s.stats.other_frame == 60 && !s.stats.submitted && !s.refused_announced) {
                s.refused_announced = true;
                eventlog::Emit("referee_route_a", "action=no_witness frame=%llu why=%s", (unsigned long long)s.frame,
                               "the game records its DLSS list in one frame and submits it in another: no capture can be tied to a present, so nothing is judged");
            }
        }
        s.token = 0;
        return;
    }
}

void OnPresent(gpu::Presentation& receipt)
{
    auto& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    const bool unowned = receipt.swapchain && !receipt.ordinal;
    if (unowned && s.unowned && s.evaluated) {
        receipt.ordinal = s.frame;
        receipt.eligible = true;
        receipt.submitted = s.submitted;
        ++s.stats.presents;
        if (!s.announced) {
            s.announced = true;
            eventlog::Emit("referee_route_a", "action=witness frame=%llu why=%s", (unsigned long long)s.frame,
                           "the game runs its own DLSS and no added route owns the picture: the Referee watches it and changes nothing");
        }
    }
    if (Configured() && !AddedRouteOwns() && unowned) {
        if (s.submitted_picture) {
            s.last_picture = s.submitted_picture;
            s.age = 0;
        } else if (s.last_picture && ++s.age >= 240) {
            s.last_picture = {};
        }
        const auto& st = settings::Get();
        if (observe::ProducersActive() && settings::EffectsReady() && observe::GetMipLiveStats().enabled) {
            const float bias = s.last_picture && st.enabled.load() ? LodBiasX100(s.last_picture) / 100.f : 0.f;
            if (bias != s.requested_bias) {
                s.requested_bias = bias;
                observe::SetSamplerMipBiasLive(bias);
            }
        }
    }
    s.submitted_picture = {};
    s.stats.active = unowned && s.evaluated;
    s.unowned = unowned;
    s.evaluated = s.recorded = s.submitted = false;
    ++s.frame;
}

Stats GetStats()
{
    auto& s = S();
    std::lock_guard<std::mutex> lock(s.m);
    return s.stats;
}

} // namespace na::referee::route_a
