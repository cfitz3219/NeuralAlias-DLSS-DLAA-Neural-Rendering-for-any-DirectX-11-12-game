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

    uint64_t Signature() const {
        return intensity | (uint64_t(style) << 8) | (uint64_t(paper_white) << 16);
    }

    template<class Params>
    void Apply(Params* params) const {
        const float strength = intensity / 100.f;
        params->Set("DLSSNR.Intensity", strength);
        params->Set("DLSSNR.LocalStructureStrength", strength);
        params->Set("DLSSNR.LocalToneStrength", strength);
        params->Set("DLSSNR.SkinStructureStrength", strength);
        params->Set("DLSSNR.Style", style);
    }
};

inline Look ReadLook(const settings::Settings& settings) {
    const uint32_t intensity = settings.nr_intensity.load();
    return {intensity < 100 ? intensity : 100, ClampStyle(settings.nr_style.load()),
            settings.nr_paper_white.load()};
}

inline bool Requested(const settings::Settings& settings) {
    return settings.nr_enabled.load(std::memory_order_relaxed) != 0 &&
           settings.nr_intensity.load(std::memory_order_relaxed) != 0;
}

}
