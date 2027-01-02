// How long a constant block stays bound in a recording.
//
// VARIANT: camera/bound-longest
// The camera is looked for in the blocks a recording binds, best first, and only so many can be read. "Best" was the block
// bound most often. That is right for a game that binds the camera again for every draw, and wrong for one that binds it
// once and then one block for every object: the camera counts once, like each of the objects, and a few hundred objects
// push it out of the blocks that are read. What both kinds of game have in common is that the camera is in place while the
// scene is drawn. So a block's worth is the number of recorded operations it was in place for, all its bindings together.
//
// Pure state, no Windows calls. A binding here is anything with param, compute and op_index: the operation that bound it,
// shared by the blocks of one descriptor table.
#pragma once
#include <algorithm>
#include <cstdint>

namespace na::observe {

// Walk a recording's bindings from the LAST to the first.
class BindTime {
public:
    static constexpr uint32_t kParams = 64; // a root signature holds no more
    // `last`: the recording's last operation so far.
    explicit BindTime(uint64_t last) : end_(last + 1) {}
    // The operations `b` was in place for: until the next binding of the same root parameter, or the end.
    template <class Binding>
    uint32_t InPlace(const Binding& b)
    {
        if (b.param >= kParams) return 1;
        Param& p = params_[b.compute ? 1 : 0][b.param];
        if (p.bound != b.op_index) {
            p.replaced = p.bound ? p.bound : end_;
            p.bound = b.op_index;
        }
        const uint64_t held = p.replaced > b.op_index ? p.replaced - b.op_index : 1;
        return static_cast<uint32_t>((std::min<uint64_t>)(held, UINT32_MAX));
    }

private:
    struct Param { uint64_t bound = 0, replaced = 0; };
    Param params_[2][kParams]{};
    uint64_t end_;
};

} // namespace na::observe
