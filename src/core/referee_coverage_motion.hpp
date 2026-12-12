#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

namespace na::referee {

// One writer starts and ends trials under the Referee's lock. Retired GPU
// work can flag only the trial that recorded it, without taking that lock.
class CoverageSignal {
public:
    uint64_t Start()
    {
        const auto id = (serial_ += 2);
        state_.store(id, std::memory_order_release);
        return id;
    }
    void Stop() { state_.store(0, std::memory_order_release); }
    uint64_t Current() const { return state_.load(std::memory_order_acquire) & ~uint64_t(1); }
    bool Failed() const { return (state_.load(std::memory_order_acquire) & 1u) != 0; }
    void Reject(uint64_t id)
    {
        if (id) state_.compare_exchange_strong(id, id | 1u, std::memory_order_acq_rel);
    }
private:
    uint64_t serial_ = 0;
    std::atomic<uint64_t> state_{0};
};

// Check the *difference* the fit would add to the supplied camera. Real
// camera motion, including a fast pan, is already present in both transforms.
struct CoverageFit {
    uint64_t trial = 0;
    float dx = 0, dy = 0;
    float camera[16]{};
    float far_depth = 0;

    bool FollowsSample(const float* change, unsigned width, unsigned height) const
    {
        const float length2 = dx * dx + dy * dy;
        if (!(length2 >= .25f) || !width || !height) return false;
        // A shifted copy of an already jittered scene adds the opposite of
        // the raster step to current-to-previous motion across the background.
        unsigned agree = 0;
        for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
            const auto at = [&](const float* m, int k) {
                return .4f * float(x) * m[k] + .4f * float(y) * m[4+k] + far_depth * m[8+k] + m[12+k];
            };
            const float w = at(camera, 3), shifted = w + at(change, 3);
            if (!(w > 1e-6f && shifted > 1e-6f)) continue;
            const auto delta = [&](int k) { return (at(camera,k) + at(change,k)) / shifted - at(camera,k) / w; };
            const float cx = .5f * float(width) * delta(0);
            const float cy = -.5f * float(height) * delta(1);
            const float size2 = cx*cx + cy*cy, dot = -(dx*cx + dy*cy);
            // A rigid fit to several moving layers need not match both axes
            // exactly. Require a comparable size and direction within 45 degrees.
            if (size2 >= .25f * length2 && size2 <= 2.25f * length2 &&
                dot > 0 && dot * dot >= .5f * length2 * size2) ++agree;
        }
        return agree >= 6;
    }
};

// Called in order of retirement, under the flow context's lock. A single
// fit or a constant tracking bias cannot establish phase-locked motion.
class CoverageFitHistory {
public:
    bool Observe(const CoverageFit& fit, uint64_t source, uint64_t frame)
    {
        // A zero ticket can only report a diagnostic in ordinary play.
        if (!frame) return false;
        if (trial_ == fit.trial && source_ == source) {
            if (frame <= frame_) return false;
            if (frame - frame_ <= 8 && dx_ * fit.dx + dy_ * fit.dy < 0.f) return true;
        }
        trial_ = fit.trial;
        source_ = source;
        frame_ = frame;
        dx_ = fit.dx;
        dy_ = fit.dy;
        return false;
    }
private:
    uint64_t trial_ = 0, source_ = 0, frame_ = 0;
    float dx_ = 0, dy_ = 0;
};

} // namespace na::referee
