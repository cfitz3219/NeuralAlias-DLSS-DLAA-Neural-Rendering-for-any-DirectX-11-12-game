#pragma once

#include "host_dx12/settings.hpp"

#include <cstdint>

namespace na::nr {

// All three choices produce distinct output on both models of the bundled
// 310.9.16 runtime. The runtime clamps any larger IDs to the last style.
inline constexpr uint32_t kStyleCount = 3;
inline constexpr uint32_t ClampStyle(uint32_t style) {
    return style < kStyleCount ? style : kStyleCount - 1;
}

struct Look {
    uint32_t intensity;
    uint32_t style;
    uint32_t paper_white;
    uint32_t model = 1; // 0 the newer, faster model ("Fast"), 1 the original one ("Quality")

    uint64_t Signature() const { return intensity | (PictureSignature() << 8); }
    // What changes the picture the model is given or the look it aims at. The slider is not in it (nr_pass.cpp, OnPresent).
    uint64_t PictureSignature() const { return uint64_t(style) | (uint64_t(paper_white) << 8); }

    // One slider, two halves (measured on NVIDIA's 310.9 model, offline, on saved game pictures):
    //   0..50   NVIDIA's own overall blend rises 0 -> 1 with every part at NVIDIA's default (50 = NVIDIA's default look).
    //   50..100 the blend stays at 1 (the model ignores anything above 1: the picture at 2 is identical) and the fine
    //           detail part (contact shadows, reflections, light through skin) rises 1 -> 2. The broad light-and-colour
    //           part stays at 1: raising it only shifts the shade of the whole picture further.
    // The parts are never scaled together with the blend: that weakened the detail twice (50 gave a quarter).
    // The newer, faster model ("Fast") grows weaker overall above a detail strength of 1 (measured 2026-12-29 on two moving
    // pictures: 4.2 at 50, 3.7 at 100) and turns brighter instead of stronger. So on it the whole slider is NVIDIA's blend,
    // 0 -> 1, and 100 is its strongest look (Cort, Dec 29: stretch 0-50 over 0-100). The original model ("Quality") grows
    // steadily stronger up to 100 and keeps the two halves.
    float Blend() const { return model == 0 ? intensity / 100.f : intensity >= 50 ? 1.f : intensity / 50.f; }
    float Structure() const { return intensity <= 50 || model == 0 ? 1.f : intensity / 50.f; }

    template<class Params>
    void Apply(Params* params) const {
        params->Set("DLSSNR.Intensity", Blend());
        params->Set("DLSSNR.LocalStructureStrength", Structure());
        params->Set("DLSSNR.LocalToneStrength", 1.f);
        params->Set("DLSSNR.SkinStructureStrength", -1.f); // NVIDIA's default: skin follows the detail part
        params->Set("DLSSNR.Style", style);
    }
};

inline Look ReadLook(const settings::Settings& settings) {
    const uint32_t intensity = settings.nr_intensity.load();
    return {intensity < 100 ? intensity : 100, ClampStyle(settings.nr_style.load()),
            settings.nr_paper_white.load(), settings.nr_model.load() == 1 ? 1u : 0u};
}

inline bool Requested(const settings::Settings& settings) {
    return settings.nr_enabled.load(std::memory_order_relaxed) != 0 &&
           settings.nr_intensity.load(std::memory_order_relaxed) != 0;
}

}
