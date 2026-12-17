// M3: rigid camera-motion correction fitted on the GPU in the same frame (2026-11-04).
//
// The tester's SE5 05dc62b run: the camera term of our motion vectors was ~0 while the player
// walked (the image translated by up to 11 px, depth-scaled); the selected matrix lacked the
// camera translation. Rather than hunting a per-game origin, the camera motion between the
// exact image pair the consumer uses is estimated from depth + reliable optical flow on
// static background (established pose estimation: back-projected depth + 2D
// correspondences + robust least squares, cf. OpenCV solvePnP/RANSAC refinement):
//   * six parameters (translation x/y/z, small rotation about the eye) as a correction of
//     the existing composed reprojection C (FitBasis, motion_arbiter_gpu.hpp), never added
//     twice: theta = 0 is exactly today's camera motion;
//   * IRLS Gauss-Newton with a Cauchy weight (1.5 px), Jacobi-scaled and damped, 6 steps
//     from theta = 0; flow samples at 8x8 block centres (the AMD engine's grid);
//   * HUD, sky (clear depth), moving objects and bad matches are down-weighted by the robust
//     weight or excluded by validity; the expansion's depth-aware validity is required;
//   * ordinary flow guard: at least 256 valid samples and 30% less error than the
//     uncorrected projection, with a 0.05 floor. Also apply that test with a half-pixel
//     dead zone against the better of the original and jitter-shifted hypotheses;
//   * on confirmed pairs, dispersed matches may seed a texture fit if both measures
//     improve. Its refinement needs a majority of nearby vectors and a stronger
//     independent vote on moderate gradients. The final raw error can increase;
//   * image check (FitImages given): the fit uses the even cells of the 8x8 grid; on the odd
//     cells the pair's images must prefer the fitted vector over the best camera hypothesis
//     (5x5 luma error, sampled at stride 2 for texture fits), in most samples and in at least 2/3 of the 3x3 screen regions with
//     evidence, so a large moving foreground cannot become the camera (the correction);
//   * everything stays on the GPU in the recording list: no CPU read of this frame's result,
//     no last-frame transform. The result is read back only for diagnostics (Collect).
// Output buffer (256 bytes, raw): words 0..15 G, 16 valid, 17..22 theta, 23 E0, 24 n0, 25 E,
// 26 n, 27 accepted (final), 28 flow support (1 ordinary, 2 texture), 29 quantised reference min(55, 56),
// 30 image cells tested, 31 better, 32 worse, 33/34 summed image error fit/camera (x4096),
// Texture fits scale both image errors by 0.125 / local contrast before voting.
// 35..43 better per region, 44..52 worse per region, 53 regions with evidence, 54 good regions,
// 55 quantised E0 (camera), 56 quantised E0 (camera + dj), 57 quantised E at the fit.
// 58..61 votes for original, for alternative, regions backing original, action
// (0 abstain, 1 reject global fit and matching local flow, 2 local flow only).
// 62..63 rejected raster shift in pixels, only when word 61 is set.
#pragma once

#include "core/motion_arbiter_gpu.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

namespace na::motion::gpu {

struct FitResult {
    float correction[16]{}; // G from the existing retired readback
    bool accepted = false;
    float theta[6] = {};
    float energy0 = 0, energy = 0; // mean robust error at theta = 0 / at the fit
    uint32_t samples0 = 0, samples = 0;
    bool flow_accepted = false;  // passed the flow test (before the image check)
    bool texture_fit = false;   // dispersed flow passed support, before the independent vote
    float energy_alt = 0;        // quantised mean robust error at theta = 0 with the jitter-delta hypothesis
    float energy_q0 = 0, energy_qfit = 0; // quantised (half-pixel dead zone) at theta = 0 / at the fit
    uint32_t photo_tested = 0, photo_better = 0, photo_worse = 0, photo_regions = 0, photo_regions_good = 0;
    float photo_e_fit = 0, photo_e_cam = 0; // mean image error on the tested cells
    uint32_t depth_camera = 0, depth_fit = 0, depth_regions = 0;
    bool depth_veto = false, depth_local_only = false;
};

// The pair's typed, float-sampleable encoded images (w x h, NON_PIXEL_SHADER_RESOURCE) for the image
// check, and the stabilisation jitter delta (current - previous, pixels) used by the encode.
struct FitImages {
    ID3D12Resource* current = nullptr;
    ID3D12Resource* previous = nullptr;
    float jitter_delta_px[2] = {};
    uint32_t fine_fit = 0; // bit 1: fractional consensus, bit 2: image alignment, bit 3: disable texture fit
    // Fit samples and depth use the raster grid. These validation images can
    // use a stabilised grid; image pixel = raster pixel + this offset.
    float raster_to_image_px[2] = {};
    // Optional raw RGBA8 pair, alpha holds quantised raster depth. Unlike the
    // encoded images, these have NOT had the raster sample shift removed.
    ID3D12Resource* raster_current = nullptr;
    ID3D12Resource* raster_previous = nullptr;
    float raster_delta_px[2] = {}; // current minus previous, in these textures' pixels
};

class CameraFit {
public:
    bool Init(ID3D12Device* device);
    // Records the fit for recording slot `slot` (the caller reuses a slot only after its GPU
    // work completed). depth R32_FLOAT, flow RG32_FLOAT (current -> previous, pixels,
    // jitter-stabilised), flow_valid R32_FLOAT: all NON_PIXEL_SHADER_RESOURCE, w x h.
    // Returns the slot's fix buffer, in NON_PIXEL_SHADER_RESOURCE, or nullptr (nothing recorded).
    ID3D12Resource* Record(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* depth, ID3D12Resource* flow,
                           ID3D12Resource* flow_valid, const FitBasis& basis, const float jitter_px[2], float depth_clear,
                           uint32_t width, uint32_t height, const FitImages* images = nullptr);
    // Diagnostics of the slot's last recording; only after that recording's GPU work completed.
    bool Collect(uint32_t slot, FitResult* out);
    bool Ready() const { return pso_accum_ != nullptr; }

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12Resource> upload, fix, part, readback;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        uint32_t groups = 0;
        bool recorded = false;
    };
    bool prepare(Slot& s, uint32_t groups);
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_accum_, pso_solve_, pso_validate_, pso_decide_;
    std::vector<Slot> slots_;
    UINT stride_ = 0;
};

} // namespace na::motion::gpu
