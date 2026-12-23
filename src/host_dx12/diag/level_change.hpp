#pragma once
// A change of the level on screen (DLAA, Quality, Performance), the same for both APIs and both methods (blocks, smaller
// window). Called right before DLSS records each frame, which is before anything of a new level reaches the card and
// before the old level's feature is let go:
//  - on the first frame of another level the card first finishes everything given to this queue (bounded wait);
//  - for the frames after it NeuralAlias's GPU step markers are on (diag/gpu_breadcrumbs.hpp), so a card lost there leaves
//    the steps it had started and finished in the log. Windows' own step trace (DRED breadcrumbs) can only be chosen
//    before the game's device exists and then costs every frame of the session; its page-fault data is on anyway.
#include <cstdint>
struct ID3D12CommandQueue;
struct ID3D12Device;

namespace na::level_change {

struct Shown {
    uint64_t view = 0;     // the DLSS view that shows the level
    uint32_t quality = 0;  // DLSS's quality mode: a size that moves within one level is no change
    uint32_t out_w = 0, out_h = 0;
    bool operator==(const Shown& o) const { return view == o.view && quality == o.quality && out_w == o.out_w && out_h == o.out_h; }
};
constexpr uint32_t kTracedFrames = 300;

void BeforeFrame(ID3D12CommandQueue* queue, ID3D12Device* device, const Shown& level, const char* api);

} // namespace na::level_change