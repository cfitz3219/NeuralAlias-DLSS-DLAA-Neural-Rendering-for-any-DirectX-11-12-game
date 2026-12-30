#pragma once
// VARIANT: overlays/drawn-after-dlss (DX12), the observer's part: which pipelines lay a piece over what is there, what the
// draw about to be recorded does, and the two changed copies of its pipeline that late_overlays12 binds.
#include <d3d12.h>
#include <cstdint>

namespace na::observe {

struct LateDraw {
    uint64_t list = 0, recording = 0, pipeline = 0;
    uint64_t rt = 0, ds = 0;
    uint32_t rt_sub = ~0u, ds_sub = ~0u, rt_count = 0, viewport_count = 0;
    uint32_t rtv_format = 0;
    bool restorable = false;                       // everything our passes change can be put back
    bool counting = false;                         // a pixel count of the game's is open
    bool depth_test = false, depth_write = false, depth_only_read = false, stencil_only_read = false;
    uint32_t depth_func = 0;
    bool uses_depth = false;                       // its pipeline names a depth picture: the layer's must be bound with it
    uint8_t colours = 7;                           // of red, green and blue, those it writes
    bool blended = false, over = false;            // over: src, dst and op are known, and there are copies to ask for
    uint8_t src = 0, dst = 0, op = 0;
    bool stencil_test = false, stencil_marks = false;
    uint8_t stencil_func = 0, stencil_reads = 0, stencil_writes = 0, stencil_ref = 0;
    bool writes_elsewhere = false, reads_scene = false;
    D3D12_VIEWPORT viewport{};
    bool graphics = false;                         // a graphics pipeline is bound
    ID3D12PipelineState* pso = nullptr;            // the game's own object
    ID3D12RootSignature* root = nullptr;           // the one the driver has bound (alive while the recording is)
};
bool ListLateDraw(ID3D12GraphicsCommandList* l, uint64_t scene_colour, LateDraw& out);

bool LatePieces();                                 // some pipeline marks what it paints
bool LatePiece(uint64_t pipeline);                 // may be one of them (never a false "no")

enum class LateCopy { Ready, Building, None };
// quiet: the game's pipeline without its red, green and blue. layer: into one RGBA16F picture with a depth picture of ours
// in the format of the game's (when it uses one), its alpha saying how much of what is under it is covered. An opaque
// pipeline has no quiet copy (it stays in the scene), and its layer copy takes away what is under it. Built in the background; both live as long as the process.
LateCopy LateCopies(const LateDraw& d, ID3D12PipelineState** quiet, ID3D12PipelineState** layer);

void LateNoBlocks(ID3D12GraphicsCommandList* l);   // one shading result per pixel until the next scene draw asks for blocks

// Told before every operation that reads the scene colour, after DLSS had its chance at it. No locks held.
using LateReadCallback = void (*)(ID3D12GraphicsCommandList*);
void SetLateReadCallback(LateReadCallback cb);

} // namespace na::observe