#pragma once
#include <array>
#include <cstdint>

namespace na::referee {

class LookBudget {
public:
    // r <= min(0.02, eta * B / ((1 - eta) * C)). Use the 2% count cap
    // until baseline B, marginal look cost C and allowed loss eta are measured.
    static constexpr uint64_t kFramesPerLook = 50;

    void Presented(uint64_t now)
    {
        ++frames_;
        ++At(now).frames;
    }

    bool MayLook(uint64_t now, bool settled = true, bool damage = false, uint32_t comparisons = 1)
    {
        if (!comparisons) return false;
        if (damage) { damage_ += comparisons; return true; }
        if (!settled) { acquisition_ += comparisons; return true; }
        const uint64_t tick = now / kTickMs;
        uint64_t frames = 0, looks = 0;
        for (const auto& b : buckets_) {
            if (tick < b.tick || tick - b.tick > kWindowTicks) continue;
            if (tick - b.tick < kWindowTicks) frames += b.frames;
            looks += b.looks;
        }
        // Count the oldest boundary conservatively: its frames may have gone
        // outside the window but any looks in it still count against the limit.
        if (frames_ - last_ < comparisons * kFramesPerLook || looks + comparisons > frames / kFramesPerLook) {
            refused_ += comparisons;
            return false;
        }
        At(now).looks += comparisons;
        last_ = frames_;
        looks_ += comparisons;
        return true;
    }

    uint64_t Looks() const { return looks_; }
    uint64_t Refused() const { return refused_; }
    uint64_t Acquisition() const { return acquisition_; }
    uint64_t Damage() const { return damage_; }

private:
    static constexpr uint64_t kTickMs = 100, kWindowTicks = 100;
    struct Bucket { uint64_t tick = 0, frames = 0, looks = 0; };
    Bucket& At(uint64_t now)
    {
        const auto tick = now / kTickMs;
        auto& bucket = buckets_[tick % buckets_.size()];
        if (bucket.tick != tick) bucket = {tick, 0, 0};
        return bucket;
    }
    std::array<Bucket, kWindowTicks + 1> buckets_{};
    uint64_t frames_ = 0, last_ = 0, looks_ = 0, refused_ = 0, acquisition_ = 0, damage_ = 0;
};

} // namespace na::referee
