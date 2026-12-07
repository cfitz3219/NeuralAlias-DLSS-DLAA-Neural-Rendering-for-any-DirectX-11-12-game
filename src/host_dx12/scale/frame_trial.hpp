#pragma once
#include "core/scale_trial.hpp"
#include "host_dx12/diag/event_log.hpp"
#include <atomic>
#include <mutex>

namespace na::scale {
struct SessionTrial {
    std::mutex mutex;
    ScaleTrial trial;
    ScalePicture scope;
    const void* chain = nullptr;
    uint64_t last_ordinal = 0, last_scene_us = 0;
    uint32_t configuration = 0;
    // Zero leaves discovery in charge. A positive value asks only this level to use Fold.
    std::atomic<uint32_t> fold_level{0};
};
inline SessionTrial& SessionFor(bool dx11) {
    static SessionTrial sessions[2];
    return sessions[dx11 ? 1 : 0];
}
inline void ResetTrialForChain(const void* chain) {
    for (bool dx11 : {false, true}) {
        auto& session = SessionFor(dx11);
        std::lock_guard<std::mutex> lock(session.mutex);
        if (session.chain != chain) continue;
        session.chain = nullptr; session.last_ordinal = 0; session.last_scene_us = 0; session.scope = {};
        session.trial = {}; session.fold_level.store(0, std::memory_order_relaxed);
    }
}
inline bool PreferFold(bool dx11, uint32_t level) {
    return level && SessionFor(dx11).fold_level.load(std::memory_order_relaxed) == level;
}
inline void FinishTrialFrame(bool dx11, const void* chain, uint64_t ordinal, const TrialReceipt& frame,
                             bool accepted, bool scene, bool submitted, uint64_t now) {
    if (!accepted || !chain || !ordinal) return;
    auto& session = SessionFor(dx11);
    std::lock_guard<std::mutex> lock(session.mutex);
    if (session.chain != chain) {
        if (!scene || !frame.enabled) return;
        session.chain = chain; session.last_ordinal = 0; session.last_scene_us = 0; session.scope = {};
        session.trial = {}; session.fold_level.store(0, std::memory_order_relaxed);
    }
    if (ordinal <= session.last_ordinal) return;
    session.last_ordinal = ordinal;
    auto& trial = session.trial;
    const auto& picture = frame.picture;
    // Rotating depth and color resources can be the same camera on consecutive frames.
    // Compare cadence across those rotations at the same presented output size.
    if (!frame.enabled || session.configuration != frame.configuration ||
        (submitted && picture.scene && session.scope.scene &&
         (picture.width != session.scope.width || picture.height != session.scope.height))) {
        trial = {}; session.last_scene_us = 0; session.scope = {}; session.fold_level.store(0, std::memory_order_relaxed);
    }
    session.configuration = frame.configuration;
    if (!frame.enabled) return;
    if (submitted && picture.scene) session.scope = picture;
    if (frame.menu) { session.last_scene_us = 0; trial.Gap(); return; }
    if (scene) session.last_scene_us = now;
    // An occasional missed observation still presented a real game frame. Its time
    // and count belong in the measured cadence. Sustained scene loss ends the window.
    if (!session.last_scene_us || now - session.last_scene_us > 250000) { trial.Gap(); return; }
    const auto result = trial.Frame(now, frame.requested, submitted ? picture.method : Method::Native,
                                    submitted ? picture.level : 0);
    session.fold_level.store(trial.method == Method::Fold ? trial.level : 0u, std::memory_order_relaxed);
    using R = ScaleTrial::Result;
    if (result != R::None)
        eventlog::Emit("scale_trial", "api=%s level=%u result=%s baseline_fps=%.2f target_gain=16 world_fps=%.2f fold_fps=%.2f next=%s",
            dx11 ? "dx11" : "dx12", trial.level, result == R::Trying ? "started" : result == R::TargetMet ? "target_met" :
            result == R::TryOther ? "try_other" : result == R::BestAvailable ? "best_available" : "no_delivery",
            trial.baseline, trial.WorldFps(), trial.FoldFps(), trial.method == Method::Fold ? "fold" : "world");
}
} // namespace na::scale
