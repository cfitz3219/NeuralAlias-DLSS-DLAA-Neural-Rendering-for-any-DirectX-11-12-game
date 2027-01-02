// What pair_light (pair_light_shader.inc) found, for the log: one line every five seconds of use, both motion engines
// and both APIs. Called under the engine's own lock.
#pragma once

#include <windows.h>

#include <cmath>
#include <cstdint>

#include "host_dx12/diag/event_log.hpp"

namespace na::j2 {
class PairLightLog {
public:
    // words: light change (float), detail limit used (float), places the noise was taken from; as read back.
    void Note(const char* engine, float light, float detail, uint32_t places, float fixed_limit)
    {
        ++pairs_;
        if (places) {
            ++known_;
            light_ += std::fabs(light);
            detail_ += detail;
            if (std::fabs(light) > std::fabs(most_)) most_ = light;
            if (detail < fixed_limit) ++lower_;
        }
        const ULONGLONG now = GetTickCount64();
        if (now - told_ < 5000) return;
        told_ = now;
        const double n = known_ ? double(known_) : 1.0;
        na::eventlog::Emit("motion_pair_light",
            "engine=%s pairs=%u known=%u light_change{mean=%.5f most=%.5f} detail_limit{mean=%.5f fixed=%.3f below_fixed=%u} last{light=%.5f detail=%.5f places=%u} "
            "why=\"the whole picture's change of light is taken out before two pictures are compared, and a detail must rise above the picture's own noise; "
            "not known = too few places followed the camera, the fixed limit is used\"",
            engine, pairs_, known_, light_ / n, most_, detail_ / n, fixed_limit, lower_, light, detail, places);
        pairs_ = known_ = lower_ = 0;
        light_ = detail_ = 0;
        most_ = 0;
    }

private:
    uint32_t pairs_ = 0, known_ = 0, lower_ = 0;
    double light_ = 0, detail_ = 0;
    float most_ = 0;
    ULONGLONG told_ = 0;
};
} // namespace na::j2
