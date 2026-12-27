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

// VARIANT: viewport/most-drawn-area
// Which part of its target the scene fills this frame, from the viewports of the scene's own draws. Every draw counts as
// much as its viewport covers, so a weapon, a mirror, a minimap or a portrait drawn into the scene through a viewport of
// its own does not speak for the scene, however late it comes (before, the last draw did, and one small viewport drawn
// last left the picture without DLAA). Views side by side, as in a split screen, are one picture together.
struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
    bool Beside(const Rect& o) const { return x + w <= o.x || o.x + o.w <= x || y + h <= o.y || o.y + o.h <= y; }
};
class SceneArea {
public:
    void Clear() { n_ = last_ = 0; }
    void Include(const Rect& r, uint64_t draws)
    {
        if (!(r.w >= 1.f && r.h >= 1.f) || !draws) return;
        if (!n_ || !(views_[last_].rect == r)) {
            unsigned i = 0;
            while (i < n_ && !(views_[i].rect == r)) ++i;
            if (i == n_) {
                if (n_ < kViews) ++n_;
                else for (unsigned k = i = 0; k < kViews; ++k) if (views_[k].weight < views_[i].weight) i = k;
                views_[i] = {r, 0.};
            }
            last_ = i;
        }
        views_[last_].weight += double(draws) * r.w * r.h;
    }
    Rect Result() const
    {
        if (n_ < 2) return n_ ? views_[0].rect : Rect{};
        unsigned most = 0;
        for (unsigned i = 1; i < n_; ++i) if (views_[i].weight > views_[most].weight) most = i;
        const Rect& main = views_[most].rect;
        float left = main.x, top = main.y, right = main.x + main.w, bottom = main.y + main.h;
        for (unsigned i = 0; i < n_; ++i) {
            const Rect& r = views_[i].rect;
            if (views_[i].weight < .1 * views_[most].weight || !r.Beside(main)) continue;
            left = r.x < left ? r.x : left;
            top = r.y < top ? r.y : top;
            right = r.x + r.w > right ? r.x + r.w : right;
            bottom = r.y + r.h > bottom ? r.y + r.h : bottom;
        }
        return {left, top, right - left, bottom - top};
    }

private:
    static constexpr unsigned kViews = 8;
    struct View { Rect rect; double weight = 0; } views_[kViews];
    unsigned n_ = 0, last_ = 0;
};

// A stable inset can coexist with a full-size view. Compare the widest
// border only with a delivered frame, never a failed recording attempt.
inline bool Unstable(bool mixed_translation, float border, uint64_t delivered, float previous)
{
    return mixed_translation || (delivered && border != previous);
}
} // namespace na::viewport
