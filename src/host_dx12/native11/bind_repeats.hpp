#pragma once
// native11_cpu_frame_split repeats{}: how many of the game's binds name what is already bound in that place. For each bind of a
// texture, target or depth state we ask the driver what lies behind it; a repeated one could keep the last answer. Log only,
// and counted only in the pictures whose calls are timed too (call_timer.hpp).
#include <algorithm>
#include <cstdint>

namespace na::native11 {

struct BindRepeats {
    static constexpr uint32_t kStages = 3, kSlots = 128, kTargets = 8;
    uint64_t picture = 0;
    uint64_t known[kStages][kSlots / 64]{}; // the place has been seen in this picture
    const void* views[kStages][kSlots]{};
    const void* targets[kTargets + 1]{};    // the last is the depth
    const void* depth_state = nullptr;
    bool targets_known = false, depth_state_known = false;

    // Nothing is taken over from another picture: a place's first bind in a picture is never a repeat.
    void Open(uint64_t now)
    {
        if (picture == now) return;
        picture = now;
        for (auto& stage : known) for (auto& bits : stage) bits = 0;
        targets_known = depth_state_known = false;
    }
    struct Count { uint32_t asked = 0, same = 0; }; // binding nothing asks the driver nothing: not counted
    template <class View> Count Views(uint64_t now, uint32_t stage, uint32_t start, uint32_t n, View* const* given)
    {
        Count c;
        Open(now);
        if (!given || stage >= kStages || start >= kSlots) return c;
        n = (std::min)(n, kSlots - start);
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t slot = start + i;
            uint64_t& bits = known[stage][slot / 64];
            const uint64_t bit = uint64_t(1) << (slot % 64);
            if (given[i]) {
                ++c.asked;
                if ((bits & bit) && views[stage][slot] == given[i]) ++c.same;
            }
            bits |= bit;
            views[stage][slot] = given[i];
        }
        return c;
    }
    template <class Target> bool Targets(uint64_t now, uint32_t n, Target* const* colour, const void* depth)
    {
        Open(now);
        const void* next[kTargets + 1]{};
        for (uint32_t i = 0; colour && i < n && i < kTargets; ++i) next[i] = colour[i];
        next[kTargets] = depth;
        const bool same = targets_known && std::equal(next, next + kTargets + 1, targets);
        std::copy(next, next + kTargets + 1, targets);
        targets_known = true;
        return same;
    }
    bool DepthState(uint64_t now, const void* state)
    {
        Open(now);
        const bool same = depth_state_known && depth_state == state;
        depth_state = state;
        depth_state_known = true;
        return same;
    }
};

} // namespace na::native11
