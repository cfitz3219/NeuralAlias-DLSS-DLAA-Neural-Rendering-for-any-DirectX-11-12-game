#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace na::viewport {

// DX11 records the two floats, including (0,0) when the draw wasn't shifted.
// DX12 records two fixed-point axes in the low word and a recording frame in
// the high word. A reused list can therefore agree with a newly recorded one.
struct Sample {
    uint64_t packed = 0;
    float border = 0.f;
    bool mixed_border = false, mixed_translation = false;
    uint32_t draws = 0;
};

// Count scene draws, not command lists. Uniform frames allocate nothing.
// For a split vote keep the incumbent until another offset overtakes it.
template<bool HasFrame>
class SceneVotes {
    Sample winner;
    struct Other { uint64_t packed; uint32_t draws; };
    std::vector<Other> others;
    static bool Same(uint64_t a, uint64_t b) { return HasFrame ? uint32_t(a) == uint32_t(b) : a == b; }
public:
    void Clear() { winner = {}; others.clear(); }
    const Sample& Result() const { return winner; }
    void Include(const Sample& draw)
    {
        if (!draw.draws) return;
        if (!winner.draws) { winner = draw; return; }
        winner.mixed_border |= draw.mixed_border || draw.border != winner.border;
        if (draw.border > winner.border) winner.border = draw.border;
        if (Same(winner.packed, draw.packed)) { winner.draws += draw.draws; return; }
        winner.mixed_translation = true;
        std::size_t i = 0;
        while (i < others.size() && !Same(others[i].packed, draw.packed)) ++i;
        if (i == others.size()) others.push_back({draw.packed, 0});
        auto& vote = others[i];
        vote.draws += draw.draws;
        if (vote.draws > winner.draws) {
            std::swap(vote.draws, winner.draws);
            std::swap(vote.packed, winner.packed);
        }
    }
};

// A stable inset can coexist with a full-size view. Compare the widest
// border only with a delivered frame, never a failed recording attempt.
inline bool Unstable(bool mixed_translation, float border, uint64_t delivered, float previous)
{
    return mixed_translation || (delivered && border != previous);
}
} // namespace na::viewport
