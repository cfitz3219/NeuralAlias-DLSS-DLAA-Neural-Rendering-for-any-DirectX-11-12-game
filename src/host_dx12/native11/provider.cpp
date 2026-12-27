// Native DX11 input provider (WWII 40-50 fps plan, B1). See input_provider.hpp.
//
// Ported from the PR #90 DX11 host (src/host_dx11/dx11_host.cpp on team/project-thread-2b5ysj): the
// same hook set and frame model, with that host's own bridge/helper replaced by the SceneCallback, so
// the existing DX12 backend (the B2 handoff) does the evaluation inside the one program.
//
// Hook set (vtable functions of d3d11.dll's own context classes, found on a small private device;
// hooking the function covers every game context of that class). Immediate and deferred contexts
// are different classes, so both are hooked:
//   state:  OMSetRenderTargets(+AndUAVs), OMSetDepthStencilState, VS/PSSetConstantBuffers(+1),
//           RSSetViewports, ClearState
//   events: Draw* (6), ClearDepthStencilView, PS/CS/VSSetShaderResources,
//           CopyResource / CopySubresourceRegion / ResolveSubresource (reads),
//           Map/Unmap + UpdateSubresource(+1) on constant buffers
//   lists:  FinishCommandList (deferred), ExecuteCommandList (immediate)
//   frame:  IDXGISwapChain::Present / Present1 / ResizeBuffers
//
// Rules:
//   * never act on a context of another device (video players, overlays, our own devices);
//   * everything we and the consumer do runs with t_inside set, so it is forwarded unobserved;
//   * the scene colour and depth are held by references taken from the game's own live views, and
//     released before ResizeBuffers (a held back buffer would make ResizeBuffers fail);
//   * any missing evidence skips the frame with a reason; the game's frame is never changed then.
//   * native sampler policy is handled by samplers.cpp, sharing the own-work exclusion.
#include "host_dx12/native11/call_timer.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/native11/samplers.hpp"
#include "host_dx12/native11/textures.hpp"

#include "core/temporal_jitter.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/adapters/wwii/scene_camera.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/handover_split.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/overlay/screen_sync.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/native11/draw_replay.hpp"
#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/native11/camera_pick.hpp"
#include "host_dx12/native11/depth_direction.hpp"
#include "host_dx12/native11/depth_reads.hpp"
#include "host_dx12/native11/frame_model.hpp"
#include "host_dx12/native11/screen_check.hpp"
#include "host_dx12/native11/world_raster.hpp"
#include "core/referee_world_check.hpp"
#include "core/dxbc_centroid.hpp"
#include "core/dxbc_inputs.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/native11/lit_scene.hpp"
#include "host_dx12/native11/split_camera.hpp"
#include "host_dx12/native11/camera_uploads.hpp"
#include "host_dx12/native11/viewport_jitter.hpp"
#include "core/scene_viewport.hpp"
#include "host_dx12/native11/coarse11.hpp"
#include "host_dx12/native11/centred_samples.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/native11/gpu_frame_split.hpp"
#include "host_dx12/native_present/small_window.hpp"
#include "host_dx12/overlay/screen_notice.hpp"
#include "providers/camera/camera_admission.hpp"
#include "providers/camera/camera_tracker.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_aa_blocks.hpp"
#include "core/temporal_aa_pictures.hpp"
#include "core/temporal_aa_referee.hpp"

#include <d3d11_4.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "core/referee_camera_search.hpp"
#include "core/referee_painter.hpp"
#include "core/screen_depth_reader.hpp"

namespace na::native11 {
namespace {

using Microsoft::WRL::ComPtr;

// ID3D11DeviceContext vtable (d3d11.h order).
enum CtxSlot : uint32_t {
    kVSSetConstantBuffers = 7, kPSSetShaderResources = 8, kPSSetShader = 9, kPSSetConstantBuffers = 16, kDrawIndexed = 12, kDraw = 13, kMap = 14, kUnmap = 15,
    kDrawIndexedInstanced = 20, kDrawInstanced = 21, kVSSetShaderResources = 25, kOMSetRenderTargets = 33,
    kOMSetRenderTargetsAndUAVs = 34, kOMSetBlendState = 35, kOMSetDepthStencilState = 36, kDrawIndexedInstancedIndirect = 39,
    kGSSetShader = 23, kSetPredication = 30, kSOSetTargets = 37, kHSSetShader = 60, kDSSetShader = 64,
    kBegin = 27, kEnd = 28, kGetData = 29, kDrawInstancedIndirect = 40, kDrawAuto = 38, kDispatch = 41, kDispatchIndirect = 42,
    kRSSetState = 43, kRSSetViewports = 44, kCopySubresourceRegion = 46, kCopyResource = 47, kUpdateSubresource = 48,
    kClearRenderTargetView = 50, kClearUavUint = 51, kClearUavFloat = 52, kClearDepthStencilView = 53, kResolveSubresource = 57, kExecuteCommandList = 58, kCSSetShaderResources = 67,
    kOMGetRenderTargets = 89, kOMGetRenderTargetsAndUAVs = 90, kOMGetBlendState = 91, kRSGetState = 94, kRSGetViewports = 95,
    kClearState = 110, kFinishCommandList = 114,
    // ID3D11DeviceContext1
    kCopyRegion1 = 115, kDiscardResource = 117, kDiscardView = 118, kSwapContextState = 131, kClearView = 132, kDiscardView1 = 133,
    kUpdateSubresource1 = 116, kVSSetConstantBuffers1 = 119, kPSSetConstantBuffers1 = 123,
};
enum SwapSlot : uint32_t { kPresent = 8, kResizeBuffers = 13, kPresent1 = 22 };

constexpr size_t kMaxCbBytes = 64 * 1024; // unchanged whole-buffer path
constexpr uint32_t kLargeCbWindowBytes = 16 * 1024;
constexpr uint32_t kLargeCbDriftBytes = 2 * 1024; // adjacent offsets in a reused upload ring
struct CaptureWindow { uint32_t begin = 0, size = 0; };
constexpr size_t kLargeCbWindowCount = 4;
constexpr uint32_t kLargeCbTotalBytes = 32 * 1024;
struct CaptureWindows {
    std::array<CaptureWindow, kLargeCbWindowCount> ranges{};
    size_t count = 0;
    uint32_t bytes = 0;

    void Remember(CaptureWindow window)
    {
        if (!window.size) return;
        for (size_t i = 0; i < count; ++i) {
            const auto& saved = ranges[i];
            const uint32_t begin = std::min(saved.begin, window.begin);
            const uint32_t end = std::max(saved.begin + saved.size, window.begin + window.size);
            if (std::max(saved.begin, window.begin) > std::min(saved.begin + saved.size, window.begin + window.size) ||
                end - begin > kLargeCbWindowBytes ||
                bytes - saved.size + (end - begin) > kLargeCbTotalBytes) continue;
            bytes = bytes - saved.size + (end - begin);
            ranges[i] = {begin, end - begin};
            return;
        }
        if (count < ranges.size() && bytes + window.size <= kLargeCbTotalBytes) {
            ranges[count++] = window;
            bytes += window.size;
        }
    }
};
using CameraBytes = std::shared_ptr<const std::vector<uint8_t>>;
struct CameraUpload {
    uint32_t version = 0;
    CameraBytes bytes;
    uint32_t first_constant = 0; // position of bytes[0] in the real buffer
    bool windowed = false;
};
struct CameraUploads {
    CameraUpload primary;
    std::vector<CameraUpload> additional;
};
using DeferredUpload = std::pair<size_t, CameraUploads>;
// VARIANT: camera11/exact-range
// A large buffer the game fills piece by piece (D3D11_MAP_WRITE_NO_OVERWRITE) places each frame's
// constants wherever its allocator has reached, so the place moves with what is drawn. No kept
// window can follow that. When a scene draw binds a range of such a buffer, the range itself is
// read at the draw, through the same no-overwrite mapping the game uses: earlier contents are
// preserved by that mapping's contract, and nothing the game wrote is changed.
struct ExactRange {
    int slot = -1;
    CameraUpload upload; // windowed: exactly the bound range
};
using ExactSet = std::shared_ptr<const std::vector<ExactRange>>;
using DeferredExact = std::pair<size_t, ExactSet>; // from this draw event on (an empty set clears)
constexpr uint32_t kExactMaxConstants = 1024;      // 16 KiB per bound range
std::atomic<uint32_t> g_exact_frame{1};            // bumps at Present: a range is read again each frame
std::atomic<uint64_t> g_exact_reads{0}, g_exact_failed{0}, g_exact_draws{0};
constexpr size_t kMaxListEvents = 200000; // per deferred recording; beyond this the list's tail is not modelled
constexpr size_t kMaxCandidates = 8;       // constant buffers searched for the camera (VS and PS)
constexpr size_t kMaxLists = 512;          // recorded command lists kept

enum class DepthStage : size_t { Pixel, Vertex, Compute };
constexpr UINT kDepthSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
std::atomic<bool> g_depth_reads_enabled{false};
struct DepthReads {
    std::bitset<kDepthSlots> slots[3];
    std::unique_ptr<DepthReadTwin> twin;
    Id resource = 0;
    uint32_t frame = 0;
    uint64_t sample = 0;
    UINT width = 0, height = 0;
    bool cleared = false, seen = false, mixed = false, dirty = true, deferred = false;
    float border = 0.f; // the widening of the viewport the depth was drawn through (0: none)
    // Qualify recovery for each clearing/lighting role independently. A late
    // unsafe read must not make a stable earlier reader change texture.
    struct Reader {
        uint64_t key = 0;
        uint32_t frame = 0;
        uint8_t good = 0;
        bool blocked = false;
        int8_t given = -1; // the last answer this reader got (-1: none yet), for the Referee's ledger
        const char* reason = nullptr;
    };
    std::array<Reader, 24> readers{};

    void Start(uint32_t ordinal, Id depth)
    {
        if (frame == ordinal && resource == depth) return;
        if (resource != depth) {
            twin.reset();
            readers = {};
        }
        frame = ordinal;
        resource = depth;
        sample = 0;
        width = height = 0;
        cleared = seen = mixed = deferred = false;
        border = 0.f;
        dirty = true;
    }
    void Write(uint64_t raster_sample, float viewport_border, UINT w, UINT h)
    {
        if (!raster_sample || !w || !h ||
            (seen && (sample != raster_sample || border != viewport_border || width != w || height != h))) mixed = true;
        sample = raster_sample;
        width = w;
        height = h;
        border = viewport_border;
        seen = dirty = true;
    }
    void Report(Reader& reader, const char* state, const char* reason)
    {
        if (reader.reason && std::strcmp(reader.reason, reason) == 0) return;
        reader.reason = reason;
        static std::atomic<unsigned> budget{0};
        if (budget.fetch_add(1, std::memory_order_relaxed) >= 256) return;
        na::eventlog::Emit("depth_reads", "variant=depth-reads/twin api=dx11 frame=%u reader=%llx state=%s why=\"%s\"",
                           frame - 1, static_cast<unsigned long long>(reader.key), state, reason);
    }
    // These are reader answers. Applied depth is reported where its view is bound to a draw.
    static bool Given(Reader& reader, bool given)
    {
        if (reader.given == int8_t(given)) return given;
        reader.given = int8_t(given);
        if (!given) na::referee_ledger::Refused(na::referee::Control::DepthCopy, false);
        return given;
    }
    bool Refresh(ID3D11DeviceContext* context, ID3D11Resource* depth, uint64_t key, bool query)
    {
        auto it = std::find_if(readers.begin(), readers.end(), [key](const Reader& r) { return r.key == key; });
        if (it == readers.end()) {
            it = std::min_element(readers.begin(), readers.end(), [](const Reader& a, const Reader& b) {
                return a.frame < b.frame;
            });
            *it = {key};
        }
        auto& reader = *it;
        const bool new_frame = reader.frame != frame;
        reader.frame = frame;
        const auto refuse = [&](const char* reason) {
            reader.blocked = true;
            reader.good = 0;
            Report(reader, "refused", reason);
            return Given(reader, false);
        };
        if (deferred || mixed) return refuse(deferred ? "deferred game work in this frame" : "mixed or unqualified depth writes");
        if (!cleared || !seen) return refuse("waiting for a clear and viewport-jittered scene depth writes");
        if (dirty && query) return refuse("a game raster query is active");
        if (reader.blocked) {
            if (new_frame && reader.good < 3) ++reader.good;
            if (reader.good < 3) {
                Report(reader, "recovering", "waiting for three usable frames from this reader");
                return Given(reader, false);
            }
            reader.blocked = false;
        }
        if (dirty) {
            if (!twin) twin = std::make_unique<DepthReadTwin>();
            float offset[2];
            std::memcpy(offset, &sample, sizeof offset);
            if (!twin->Refresh(context, depth, offset[0], offset[1], border, width, height)) return refuse(twin->Reason());
            dirty = false;
        }
        Report(reader, "on", "current scene depth corrected");
        return Given(reader, true);
    }
};

// The view the scene used on a selected texture (typed format, subresource).
struct ViewUse { uint32_t format = 0, mip = 0, slice = 0; bool texture2d = false; };
// A deferred list keeps the state it was recorded with, even if the game replays it much later.
std::atomic<uint64_t> g_comparison_epoch{0}, g_next_comparison_epoch{0};
bool g_comparison_stale_work = false; // guarded by g_mu
struct Ctx {
    uint64_t comparison_epoch = 0;
    struct WorldJob {
        WorldRaster raster;
        WorldRasterColor trial_color;
        UINT uav_slots = 0; // zero when this world's colour cannot be a UAV
        Id color = 0, depth = 0;
        uint64_t proof = 0;
        UINT level = 0, width = 0, height = 0;
        DXGI_FORMAT color_format{}, depth_format{};
        std::atomic<bool> ready{false};
        std::atomic<bool> refused{false}, proof_current{true};
        uint64_t last_receipt = 0;
        uint32_t after_query_draw = 0, query_free_frames = 0;
        unsigned missed_evaluations = 0;
        CornerCopies corners; // full-size pictures the world reads, made small in a corner (the game's main thread only)
        WorldProbe probe;     // the Referee's eye on the small picture
        WorldProbe visible_probe;
        ComPtr<ID3D11Texture2D> visible_copy;
        ComPtr<ID3D11RenderTargetView> visible_target, private_post_target;
        ComPtr<ID3D11Texture2D> private_post;
        ComPtr<ID3D11ShaderResourceView> private_post_view;
        Id private_post_source = 0;
        uint64_t private_composed = ~uint64_t{0}, private_post_frame = ~uint64_t{0};
        uint64_t private_final_started = ~uint64_t{0}, private_post_started = ~uint64_t{0};
        std::atomic<bool> visible_prepared{false};
        bool visible_ready = false; // published by visible_prepared
        bool visible_requested = false, visible_active = false;
        struct Attachment {
            ComPtr<ID3D11RenderTargetView> native;
            Id resource = 0;
            WorldRasterColor raster;
            std::atomic<bool> prepared{false};
            bool ready = false; // published by prepared
            bool pristine = false; // immediate context only
            float clear[4]{};
        };
        std::vector<std::shared_ptr<Attachment>> attachments;
        bool has_attachment_clears = false, reported_attachment_limit = false;

        void ForgetAttachmentClears() {
            if (!has_attachment_clears) return;
            for (const auto& attachment : attachments) attachment->pristine = false;
            has_attachment_clears = false;
        }
    };
    std::shared_ptr<WorldJob> world;
    bool world_dirty = false, world_color_dirty = false;
    std::array<WorldJob::Attachment*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> world_attachment_writes{};
    UINT world_attachment_count = 0;
    uint64_t world_closed_frame = ~uint64_t{0};
    std::optional<bool> world_uavs;
    // VARIANT: world/targets-stay-bound
    // The small pictures stay bound from one world draw to the next (DrawWorld), so a run of the world's
    // draws pays for the change of targets and viewport once, not twice around every draw. The game's own
    // binding is put back (ReleaseWorldBinding) before the game, or any reader of ours, can see or use it:
    // at every draw that does not go small, wherever the full-size pictures are brought up to date
    // (FinishWorld), and when the bound targets or viewports are asked for.
    struct WorldBound {
        bool on = false;
        bool vp_stale = false;            // the viewports were set again since ours went in: `original` is not theirs
        bool stencil_view_writes = false; // the bound depth view lets stencil be written
        bool depth_written = false, color_written = false;
        UINT slots = 0, auxiliary_count = 0;
        ComPtr<ID3D11RenderTargetView> high[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        ComPtr<ID3D11DepthStencilView> depth;
        ID3D11RenderTargetView* low[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* low_depth = nullptr;
        WorldJob::Attachment* auxiliary[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        std::shared_ptr<WorldJob> job;    // the small pictures' owner, held while they are bound
        D3D11_VIEWPORT original{};
    } world_bound;
    // The full-size pictures the bound pixel shader reads (a copy of the frame for water, depth for soft
    // edges): which slots, and whether the shader finds its place by pixel position. Settled once per
    // binding of shader and views (ScanWorldInputs).
    struct WorldInputUse {
        bool scanned = false, by_position = true;
        bool own_colour = false, own_depth = false; // the world's own picture is among them
        UINT n = 0;
        uint8_t slot[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
        UINT w[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {}, h[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
        uint64_t refused_frame = ~uint64_t{0};
        uint64_t shader = 0;
    } world_inputs;
    std::unordered_set<uint64_t> world_inputs_seen; // shaders with such reads the Referee has been asked to look at
    bool world_inputs_new = false;
    // This frame's count of the world's draws: the rehearsal and the WHY log read it at the frame's end.
    struct WorldTally {
        const char* input_refusal = nullptr;
        uint32_t world_draws = 0, last_query_draw = 0;
        uint32_t went_small = 0, would = 0, breaks = 0, inputs = 0, corners = 0; // ("small" alone is a macro in the Windows headers)
        uint32_t restores = 0; // times the full-size pictures were (or, in a rehearsal, would be) brought up to date mid-frame
        uint32_t binds = 0;    // times the small pictures were bound in place of the game's (world/targets-stay-bound)
        // The game's visibility checks this frame (world/visibility-checks-go-small): opened, of those the ones that
        // counted small draws, small and full-size draws together, one of our transfers, or held the world full size.
        uint32_t checks = 0, checks_small = 0, checks_mixed = 0, checks_spoiled = 0, checks_native = 0;
        uint32_t held[size_t(WorldHold::kCount)] = {};
        bool last_passed = false;
    } tally;
    uint64_t tally_frame = ~uint64_t{0};
    uint64_t world_small_frame = ~uint64_t{0};    // the last frame some draw went to the small pictures
    uint64_t world_private_frame = ~uint64_t{0}, world_private_invalid = ~uint64_t{0};
    uint64_t world_given_up_frame = ~uint64_t{0}; // too many full-size draws between the small ones: the rest stay full size
    uint64_t world_list_frame = ~uint64_t{0};     // a played-back recording wrote the world's pictures
    uint64_t world_run = 0;                       // moves whenever a full-size picture the world reads may have changed
    uint64_t world_own_run = 0;                   // moves whenever the world's own full-size pictures changed
    bool world_depth_dirty = false;               // the small depth holds draws the full-size depth does not have yet
    bool would_dirty = false, would_depth_dirty = false; // the same two, as they would be, while the draws are only counted
    bool would_depth_write = false;               // the draw just counted writes depth
    bool world_stencil_written = false, stencil_writes = false;
    bool pristine_color = false, pristine_depth = false;
    FLOAT clear_rgba[4]{}, clear_z = 1;
    UINT clear_flags = 0; UINT8 clear_s = 0;
    uint64_t world_color_clear = ~uint64_t{0}, world_depth_clear = ~uint64_t{0};
    uint64_t world_frame = ~uint64_t{0};
    uint64_t world_draw_frame = ~uint64_t{0};
    uint32_t world_draws = 0;
    bool game = false; // a context of the game's device
    uint32_t gen = 0;  // the game-device generation that answer was given in
    uint64_t sampler_policy = ~uint64_t{0};
    SamplerShadow sampler_shadow;
    uint64_t texture_policy = ~uint64_t{0};
    Id screen_color = 0, screen_peer = 0;
    ID3D11PixelShader* pixel_shader = nullptr; // context owns the binding
    uint64_t writer_shader = 0;
    bool pixel_shader_known = false;
    bool multisampled = false;
    bool pixel_linked = false;
    std::bitset<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> screen_slots;
    // One scene-size intermediate whose producer has already passed the screen challenge.
    // D3D11 unbinds its input views when it is bound for writing. Track subsequent bindings.
    struct PostPicture {
        Id resource = 0;
        uint64_t incarnation = 0, root_proof = 0, frame = 0;
        std::bitset<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> slots;
    } post;
    PsShadow ps_shadow;                // the game's views behind bound material replacements (textures.hpp)
    bool deferred = false;
    Id rt0 = 0, depth = 0;
    uint8_t rt_count = 0;              // render targets bound together
    bool depth_test = true;
    bool depth_writes = true;          // the bound depth state writes the depth
    bool depth_read_only = false;
    uint32_t raster_queries = 0;
    // VARIANT: world/visibility-checks-go-small
    // The game's own raster-counting queries open on this context.
    struct OpenCheck {
        ID3D11Asynchronous* key = nullptr;
        ComPtr<ID3D11Query> query;
        uint8_t kind = 0;      // 1 a count of pixels, 2 a yes/no predicate, 3 pipeline statistics
        bool native = false;   // counts full-size work: the world's draws keep their full size while it is open
        bool spoiled = false;  // a picture transfer of our own ran inside it and was counted with the game's draws
        uint32_t went_small = 0, full = 0; // the game's draws inside it, by where they went
        float factor = 1.f;    // full-size pixels for each small one, as the small draws inside it were drawn
        uint32_t one = 0;      // referee/one-sample: the most samples a draw counted inside it was held to one of
        uint64_t ours = 0;     // ... and the samples that passes of our own passed inside it
    };
    std::vector<OpenCheck> open_checks;
    uint32_t raster_queries_native = 0;   // of raster_queries, those that hold the world at full size
    uint64_t check_seed_frame = ~uint64_t{0};
    uint32_t check_seeds = 0;             // times this frame the small pictures were filled ahead of a check
    DepthReads depth_reads;
    struct RasterDepthLayer {
        Id resource = 0, depth = 0;
        uint64_t sample = 0;
        uint32_t frame = 0;
        float min_depth = 0, max_depth = 0;
        std::bitset<kDepthSlots> pixel_reads;
    } raster_depth_layer;
    uint32_t target_width = 0, target_height = 0;
    bool depth_layer_target = false, material_layer_target = false;
    bool vpj_shader_depth = false;
    bool vpj_still_mesh = false; // VARIANT: referee/sample-locked-dropout (moved at the Referee's ask)
    bool vpj_overlay = false;    // VARIANT: jitter/scene-overlays (an untested mesh into the scene colour)
    bool side_real_depth = false; // VARIANT: referee/depth-reading-screen-pass: this pass reads the game's own depth
    // VARIANT: jitter/stationary-source-readers: depth-like layers written this frame on the game's own grid
    // (R32_FLOAT targets drawn by draws that did not take the live sample), proven exact copies of them, and
    // which pixel-shader slots read one now.
    struct StationaryLayers { Id resource[4] = {}; uint32_t frame = 0; std::bitset<kDepthSlots> pixel_reads; } stationary;
    uint8_t vpj_still_class = 0; // why an untested scene mesh kept the game's grid (StillClass)
    bool vpj_screen_pass = false; // this draw is a depth-tested screen pass the screen-pass rule left on the game's grid
    uint8_t depth_func = kCompareLess; // the bound state's comparison when it tests AND writes depth, else 0 (default state: LESS, writing)
    Id cb[kCbBindSlots] = {};          // VS slots, then PS slots at kPsCbBase
    uint32_t cb_first[kCbBindSlots] = {}; // *SSetConstantBuffers1 first constant per slot
    float vp_x = 0, vp_y = 0, vp_w = 0, vp_h = 0; // viewport 0
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {}; // the game's own viewports
    UINT vp_n = 0;
    bool vpj_applied = false;          // our offset copies are bound on this context now
    bool vpj_want = false;             // the draw being decided takes the scene's sample (VpjBeforeDraw)
    uint64_t draw_vertices = 0;        // of the draw being decided (DrawEvent), for the screen-pass census
    uint32_t coarse_rate = 0;          // the shading rate we set on this context (0: one per pixel); never cleared by the
                                       // game's state calls (NVAPI keeps it), reset by FinishCommandList
    float vpj_border = 0.f;           // the border the moved viewports were widened by (0: none)
    uint64_t vpj_sample = 0;          // the exact sample they carry
    uint32_t cb_num[kCbBindSlots] = {};   // *SSetConstantBuffers1 constant count per slot (0 = whole buffer)
    std::vector<Event> events;        // deferred recording
    bool events_truncated = false;
    // Deferred recording: every colour target it writes (draws, clears, copies), so the HUD-free
    // picture can tell whether a command list draws into the shown picture (hud_free::OnExecuteList).
    std::vector<Id> list_writes;
    bool list_writes_unknown = false;
    ViewUse rt_view, ds_view;
    std::vector<DeferredUpload> cb_bytes; // (event index, bytes) for CbUpdate events
    // Candidate constant buffers mapped right now, with the size read at Map (a buffer's size never changes).
    // A few at a time, so a short list: a hash table here allocated and freed a node on every Map and Unmap.
    struct MappedCb { Id id = 0; void* data = nullptr; UINT size = 0; };
    struct MappedList {
        std::vector<MappedCb> v;
        MappedCb* find(Id id) { for (auto& m : v) if (m.id == id) return &m; return nullptr; }
        size_t count(Id id) const { for (const auto& m : v) if (m.id == id) return 1; return 0; }
        void put(Id id, void* data, UINT size) { if (auto* m = find(id)) { m->data = data; m->size = size; } else v.push_back({id, data, size}); }
        void erase(Id id) { for (size_t i = 0; i < v.size(); ++i) if (v[i].id == id) { v[i] = v.back(); v.pop_back(); return; } }
        bool empty() const { return v.empty(); }
        void clear() { v.clear(); }
    } mapped;
    // The search for the game's own sample shift (TaaMap, TaaBlocksAtDraw): buffers mapped right now whose writes it wants
    // to see, those the game fills bit by bit, and the range last read of one at each slot.
    MappedList taa_mapped;
    struct TaaRing { Id id = 0; UINT size = 0; uint32_t epoch = 0; };
    std::vector<TaaRing> taa_rings;
    struct TaaRange { Id id = 0; uint32_t first = 0, count = 0, epoch = 0, frame = 0; na::taa::Block::Bytes bytes; };
    TaaRange taa_ranges[kCbBindSlots];
    uint32_t taa_frame = 0, taa_draws = 0; // the scene draws of this frame so far
    na::taa::DrawRun taa_run;              // of a traced frame (TaaDraw)
    // Large constant buffers this context has itself mapped for writing since its state began.
    struct LargeMap { uint32_t size = 0, epoch = 0; bool no_overwrite = false; };
    std::unordered_map<Id, LargeMap> large;
    // The exact range last read for each bound slot, and how long the same range has stayed bound.
    struct ExactSlot { Id id = 0; uint32_t first = 0, count = 0, epoch = 0, frame = 0, repeats = 0; CameraBytes bytes; };
    ExactSlot exact[kCbBindSlots];
    ExactSet exact_set;                     // what the current draw carries
    const void* exact_recorded = nullptr;   // deferred: the set the last recorded entry named
    bool exact_recorded_any = false;
    std::vector<DeferredExact> draw_bytes;  // deferred recording
    // VARIANT: referee/centred-samples: while a target of the multisampled scene is bound, the rasterizer state in the
    // driver is the game's with its samples at the pixel centre. The game's own is kept here and given back on asking.
    UINT centred = 0;                                // the bound target's sample count, 0: the game's own state is bound
    ComPtr<ID3D11RasterizerState> centred_game;      // what the game set (null: the default state)
    ComPtr<ID3D11DepthStencilView> centred_depth;    // the depth drawn that way, to unpack before anything reads it
    // VARIANT: referee/one-sample: while such a target is bound, the blend state in the driver has the first sample's
    // mask. The game's own mask is kept here and given back on asking.
    UINT one_samples = 0;                            // the bound target's sample count, 0: the game's own mask is bound
    UINT one_game_mask = ~0u;
    std::vector<Id> one_bound;                       // the pictures drawn that way now
    std::vector<Id> one_even;                        // pictures whose samples this context has made equal since
    std::unique_ptr<centred::OneSample> one_spread;
    bool one_stencil_noted = false;                  // the bound depth is known to have its stencil written on one sample
    draw_replay::PipelineNote pipeline;               // replay/pipeline-note: cleared where the game sets that state
    bool depth_state_seen = false;                   // depth_test and depth_writes are the bound state's own
    void reset_state()
    {
        pipeline = {};
        one_samples = 0;
        one_game_mask = ~0u;
        one_bound.clear();
        centred = 0;
        centred_game.Reset();
        centred_depth.Reset();
        sampler_policy = ~uint64_t{0};
        sampler_shadow = {};
        texture_policy = ~uint64_t{0};
        ps_shadow.Clear();
        screen_color = screen_peer = 0;
        pixel_shader = nullptr;
        writer_shader = 0;
        pixel_shader_known = false;
        multisampled = pixel_linked = false;
        screen_slots.reset();
        post = {};
        rt0 = depth = 0;
        world_inputs.scanned = false;
        stencil_writes = false;
        rt_view = ds_view = {};
        rt_count = 0;
        raster_depth_layer = {};
        target_width = target_height = 0;
        depth_layer_target = material_layer_target = vpj_shader_depth = vpj_still_mesh = vpj_overlay = side_real_depth = false;
        stationary = {};
        vpj_still_class = 0;
        vpj_screen_pass = false;
        depth_test = true;
        depth_writes = true;
        depth_read_only = false;
        for (auto& mask : depth_reads.slots) mask.reset();
        depth_func = kCompareLess;
        std::memset(cb, 0, sizeof(cb));
        std::memset(cb_first, 0, sizeof(cb_first));
        std::memset(cb_num, 0, sizeof(cb_num));
        vp_x = vp_y = vp_w = vp_h = 0;
        vp_n = 0;
        vpj_applied = false;
    }
};
struct ListRecord {
    uint64_t comparison_epoch = 0;
    std::vector<Event> events;
    std::vector<Id> writes;      // colour targets the recording wrote (draws, clears, copies)
    bool writes_unknown = false; // too many to list
    std::vector<DeferredUpload> cb_bytes;
    std::vector<DeferredExact> draw_bytes;
    uint64_t order = 0;
    uint64_t incarnation = 0;
    bool complete = false;
};

std::mutex g_install_mu;
std::atomic<bool> g_installed{false};
SceneCallback g_cb = nullptr;
void* g_cb_user = nullptr;
TrialReader g_trial_reader = nullptr;
std::atomic<ParitySignal> g_parity_signal{nullptr}; // referee/parity-role-swap

// VARIANT: native11/draw-runs ([diagnostics] dx11_draw_runs, on)
// Many games issue thousands of draws in a row into the same targets with the same depth use and viewport. To the frame
// model such a draw changes counts and nothing else, so while the facts stay the same it is counted here, without the
// lock, and the whole run is filed at once. It compares a draw with the one just before it, never with another frame.
// What keeps it exact: the run is filed and closed by g_mu itself, before whoever takes that lock on the drawing thread
// sees anything it guards; a lock taken by any other thread makes the next draw take the full path; and no run is kept
// where a further draw could be the place the picture is handed over (FrameModel::NextDrawCannotFire).
struct Ctx;
struct DrawRunFacts {
    Id rt0 = 0, depth = 0;
    uint64_t sample = 0, live_sample = 0; // the sample this draw carries, and the one in force
    float x = 0, y = 0, w = 0, h = 0, border = 0;
    uint8_t rt_count = 0, depth_func = 0, still_class = 0;
    bool depth_test = false, shader_depth = false, still_mesh = false, overlay = false, mesh = false, indirect = false, one_viewport = false;
    bool rule_still = false;
    bool operator==(const DrawRunFacts& o) const
    {
        return rt0 == o.rt0 && depth == o.depth && sample == o.sample && live_sample == o.live_sample && x == o.x && y == o.y &&
               w == o.w && h == o.h && border == o.border && rt_count == o.rt_count && depth_func == o.depth_func &&
               still_class == o.still_class && depth_test == o.depth_test && shader_depth == o.shader_depth &&
               still_mesh == o.still_mesh && overlay == o.overlay && mesh == o.mesh && indirect == o.indirect && one_viewport == o.one_viewport &&
               rule_still == o.rule_still;
    }
};
struct DrawRun {
    std::atomic<bool> open{false};      // changed only under g_mu; the drawing thread reads it without
    std::atomic<bool> disturbed{false}; // another thread took g_mu since the run was opened
    std::atomic<DWORD> owner{0};        // the thread the immediate context is being used on
    // The drawing thread's alone (the game serialises its immediate context).
    const Ctx* ctx = nullptr;
    DrawRunFacts facts;
    Event event;                        // the run's first draw, as it was filed
    uint64_t more = 0, vertices = 0, writer = 0; // draws counted since, and the newest one's pixel shader
} g_run;
std::atomic<bool> g_draw_runs{true};
std::atomic<uint64_t> g_runs_draws{0}, g_runs_filed{0}, g_runs_full{0}, g_runs_changed{0}, g_runs_disturbed{0}, g_runs_locked{0}, g_runs_camera{0};
void FileDrawRun(); // under g_mu

class ModelMutex {
public:
    void lock()
    {
        m_.lock();
        if (!g_run.open.load(std::memory_order_relaxed)) return;
        if (g_run.owner.load(std::memory_order_relaxed) != GetCurrentThreadId()) { g_run.disturbed.store(true, std::memory_order_relaxed); return; }
        FileDrawRun();
        g_run.open.store(false, std::memory_order_relaxed);
    }
    void unlock() { m_.unlock(); }
private:
    std::mutex m_;
};
ModelMutex g_mu; // model, lists, camera bytes, references, stats
// The immediate context is used on this thread now. A game may move it between frames (it must serialise the move itself).
void AdoptDrawRun()
{
    if (g_run.open.load(std::memory_order_relaxed) && g_run.owner.load(std::memory_order_relaxed) != GetCurrentThreadId())
        g_run.owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
}
FrameModel g_model = [] { FrameModel m; m.SetRememberRecords(true); return m; }();
ScreenCheck g_screen;
ScreenCheck g_post_screen;
LitScene g_lit;
referee::PlacementTrial g_placement{uint64_t{1} << 57};
referee::StageRecovery g_recovery;
bool ParitySeen(const void* swapchain, const referee::PlacementScope& scope)
{
    const auto seen = g_parity_signal.load(std::memory_order_relaxed);
    return seen && seen(swapchain, scope);
}
referee::PlacementTrial::Scope LightingScope()
{
    return {g_lit.incarnations[0], g_lit.depth_incarnation, g_lit.generation, 0, 0, g_lit.incarnations[1]};
}
std::atomic<Id> g_lit_peer{0};
uint64_t g_last_lit_generation = 0;
std::atomic<bool> g_screen_enabled{false};
std::atomic<bool> g_discover_scale{false};
std::atomic<uint32_t> g_world_level{0};
// The world drawn small (DrawWorld, WorldRouteFrame): this frame's plan, and the books.
std::atomic<bool> g_world_live{false};      // this frame the world's draws really go to the small pictures
std::atomic<bool> g_world_reference{false}; // this frame is drawn at full size and made small afterwards (the Referee's comparison picture)
std::atomic<bool> g_world_private{false};   // draw the comparison candidate beside the game's own picture
std::atomic<uint8_t> g_world_inputs{0};     // referee::WorldInputs for this frame
// VARIANT: world/visibility-checks-go-small
// Off: every raster-counting query holds the world at full size (world/after-visibility-queries).
std::atomic<bool> g_world_checks_small{true};
std::atomic<bool> g_visibility_tagged{false};   // some check of the game's has counted small draws: its answers are looked at
std::atomic<uint64_t> g_visibility_scaled{0};   // answers given back to the game in full-size pixels
std::atomic<uint8_t> g_world_frame_hold{0}; // a reason from outside the draws that holds the whole world (WorldHold)

struct WorldRouteState { // under g_mu
    referee::WorldCheck check;
    referee::WorldRehearsal rehearsal;
    WorldRouteStatus status;
    uint64_t frame_tag = 0, steady_frame = 0, logged_frame = 0, asked_frame = 0, last_small_frame = 0;
    bool frame_small = false, frame_reference = false, frame_inputs = false, live = false;
    bool unqualified_small = false;
    WorldHold logged_why = WorldHold::None;
    WorldRouteStatus::State logged_state = WorldRouteStatus::State::Off;
    bool ledger_usable = false, ledger_looking = false; // what the Referee's ledger was last told
    uint64_t job_color = 0, job_depth = 0, job_proof = 0;
    uint32_t job_level = 0;
} g_route;
uint64_t g_world_probe_seq = 0; // tags do not repeat after retiring a scene
uint64_t g_world_unqualified_ordinal = UINT64_MAX;
// What each level learned about waiting, kept while another level (or none) is asked for: under g_mu.
referee::WorldLevels g_route_levels;
uint64_t WorldScope(uint64_t color, uint64_t depth) { return color * 0x9E3779B97F4A7C15ull ^ depth; }
// The level the books are open for is being left (another level, levels off, another world).
void LeaveWorldLevel(WorldRouteState& r, uint64_t frame)
{
    if (r.job_level) g_route_levels.Leave(r.job_level, WorldScope(r.job_color, r.job_depth), r.check, r.rehearsal, frame);
    r.job_level = 0; r.job_color = r.job_depth = r.job_proof = 0;
}
bool g_was_discovering_scale = false;
std::atomic<bool> g_adaptive_scene{false}; // skip writer tagging on stable frames
std::unordered_map<ID3D11DeviceContext*, std::unique_ptr<Ctx>> g_ctx;
std::map<ID3D11CommandList*, ListRecord> g_lists;
uint64_t g_list_order = 0;
std::atomic<ID3D11Device*> g_device_raw{nullptr};
std::atomic<bool> g_stood_back{false}; // the device that presents is not watched (StandBack)
IDXGISwapChain* g_swap = nullptr; // identity only
uint64_t g_swap_generation = 0; // the same address may be reused after destruction
Id g_backbuffer = 0;              // identity only, never pins a swap-chain buffer
uint64_t g_region_started = 0;    // largest allowed search window for a provisional colour/depth pair
std::atomic<Id> g_sel_color{0};    // readable from any thread
// VARIANT: scene/after-layers (the rule is native11/frame_model.hpp)
std::atomic<Id> g_sel_layer{0};         // the scene is drawn through material layers: their most-drawn target (0 = no layers)
constexpr size_t kWatch = 4;
std::atomic<Id> g_watch[kWatch];        // targets whose reads the frame model needs besides the scene colour

std::atomic<Id> g_cand[kMaxCandidates + 1] = {};
// Only populated by uploads larger than kMaxCbBytes. An empty window
// means the scene has not yet supplied a bounded range for that buffer.
std::unordered_map<Id, CaptureWindows> g_large_cb_windows;
using BindingKey = std::tuple<Id, int, uint32_t, uint32_t>;
std::map<BindingKey, CameraUpload> g_scene_uploads;
struct SplitVote {
    FrameModel::CameraBinding projection{};
    CameraUpload projection_upload;
    Id world_buffer = 0;
    uint32_t draws = 0;
};
std::map<SplitKey, SplitVote> g_split_votes;
struct SplitDraw {
    CameraBytes world, projection;
    BindingKey world_binding, projection_binding;
    SplitVote* vote = nullptr;
};
SplitDraw g_split_draw;
Id g_split_world = 0;
std::atomic<Id> g_split_candidate{0};
std::atomic<bool> g_collect_camera{true};
// VARIANT: camera11/all-uploads-when-buffers-rotate
// Uploads are normally kept only for the buffers the last frame's scene ranked highest. A game
// that takes its constant buffers from a rotating pool binds a different buffer object at the same
// place every frame, so that short list never holds this frame's camera: it is found on a frame
// that keeps every upload and lost on the next, on and on. Seen twice in a row, every upload is
// kept from then on. The camera's place (stage, slot, range) is what stays; the object is not.
bool g_collect_all = false;
uint64_t g_twin_wait_until = 0;   // camera/positioned-twin (across ranges): no twin was found; next look at this frame
uint32_t g_rotation_misses = 0;   // found while keeping everything, then no bytes at all on the short list
bool g_frame_fired = false, g_frame_found = false, g_frame_no_bytes = false; // this frame's boundary
bool g_prev_found_collecting = false;
std::unordered_map<Id, CameraUploads> g_cb_latest;
CameraCopies g_camera_scratch;
CameraCopies::Counts g_copy_counts; // small immediate writes in the same window as SayDrawRecords
// native11/quick-draw-records: where the last scene draw's upload records are, per binding slot. Both maps keep their
// elements in place while others are added, so a pointer holds until something is taken out: every such place calls
// ForgetUploadPlaces. `absent`: the buffer had no kept upload when `added` uploads had ever been first kept.
struct UploadPlace {
    Id cb = 0;
    uint32_t first = 0, count = 0;
    const CameraUploads* latest = nullptr;
    CameraUpload* kept = nullptr;
    bool absent = false;
    uint64_t added = 0;
};
UploadPlace g_upload_place[kCbBindSlots];
uint64_t g_uploads_added = 0;
std::atomic<bool> g_quick_records{true};
// native11/lean-records ([diagnostics] dx11_lean_records, on): per-draw and per-upload work that changes no decision
// is skipped: the per-draw table of exact ranges is built only when the draw has exact ranges, and Unmap takes the
// buffer's kind and size kept at Map instead of asking the driver again. Proof: native11_lean_records in the stats.
std::atomic<bool> g_lean_records{true};
std::atomic<uint64_t> g_lean_tables_skipped{0}, g_lean_desc_skipped{0};
uint64_t g_places_reused = 0, g_places_found = 0;
void ForgetUploadPlaces() { for (auto& p : g_upload_place) p = {}; }
std::unordered_map<Id, uint64_t> g_cb_incarnation; // candidate camera buffers: lifetime id, tagged at upload (live object)
// native11/lean-draw-events ([diagnostics] dx11_lean_draw_events, on): a scene draw files its viewport inside the one
// lock its event takes (it took a lock of its own before), and the sampler policy is asked again after the event only
// when the event handed the picture over (nothing else in it can change that policy). Proof: native11_lean_draw_events
// in the native11_draw_records line.
std::atomic<bool> g_lean_events{true};
std::atomic<uint64_t> g_fires{0}; // hand-overs started (Fire), any thread
std::atomic<uint64_t> g_lean_vp_folded{0}, g_lean_policy_skipped{0};
struct SceneViewport { float x, y, w, h; };
// replay/pipeline-note ([diagnostics] dx11_replay_note, on): draw replay asks the context for state that hardly ever
// changes only after the game has set it again (draw_replay.hpp PipelineNote).
std::atomic<bool> g_replay_note{true};
// native11/camera-narrow ([diagnostics] dx11_camera_narrow, on): see OnPresent.
std::atomic<bool> g_camera_narrow{true};
bool g_cam_at_learned = false;        // this frame's camera was accepted from its learned place (CameraSearch)
bool g_cam_twin_look = false;         // ...and it is a position-less camera the across-ranges twin look checks again
uint32_t g_narrow_stable = 0;         // frames in a row it was
constexpr uint32_t kNarrowAfter = 8;
uint64_t g_narrow_frames = 0, g_wide_frames = 0;
// native11/camera-narrow-relative ([diagnostics] dx11_camera_narrow_relative, on): the same narrowing for a camera kept
// relative to itself (no position in its matrix). The buffers the relative layout's votes came from stay kept too.
std::atomic<bool> g_camera_narrow_relative{true};
uint64_t g_narrow_relative_frames = 0;
constexpr size_t kVoteKeep = 4;
std::array<Id, kVoteKeep> g_vote_buffers{}; // last frame's split votes: their world and projection buffers
bool g_vote_overflow = false;               // more voting buffers than kVoteKeep
// native11/camera-derive-standdown ([diagnostics] dx11_camera_derive_standdown, on): the relative layout's per-draw
// votes (the camera's position derived from each object's world block) stand down after kDeriveStandDownAfter scene
// frames in a row in which they gave no camera, while another route gives a camera with its position. One frame in
// kDeriveRetryEvery, and the frame after a scene change, votes again (that frame keeps every candidate's uploads).
std::atomic<bool> g_derive_standdown{true};
constexpr uint32_t kDeriveStandDownAfter = 120, kDeriveRetryEvery = 120;
uint32_t g_derive_fail_frames = 0;  // scene frames in a row the votes gave no camera
bool g_derive_down = false;         // this frame: no votes, no split pick
bool g_split_won = false;           // this frame's camera came from the votes
bool g_derive_retry_next = false;   // next frame votes again after standing down: it keeps every candidate
uint64_t g_derive_down_frames = 0, g_derive_retries = 0, g_derive_window = 0;

// A fresh acquisition cannot inherit the previous scene's proof that a narrower search was enough.
void ResetCameraSearchBudget()
{
    g_narrow_stable = g_derive_fail_frames = 0;
    g_derive_down = g_split_won = g_derive_retry_next = false;
    g_twin_wait_until = 0;
}

ComPtr<ID3D11Resource> g_color_ref, g_depth_ref;
ViewUse g_color_view, g_depth_view;
float g_scene_vp_x = 0, g_scene_vp_y = 0, g_scene_vp_w = 0, g_scene_vp_h = 0; // scene viewport this frame
uint32_t g_camera_first = 0, g_camera_num = 0; // exact bound range of the selected camera
uint64_t g_stream = 0;                    // SceneFrame::stream; bumps when any input object changes
uint64_t g_stream_key[4] = {};            // colour and depth lifetime ids, camera buffer id and its lifetime id (0 = untagged)
uint64_t g_scene_stream = 0;              // SceneFrame::scene_stream; bumps when the colour or depth object changes, never for a camera
uint64_t g_scene_key[2] = {};             // colour and depth lifetime ids
// VARIANT: camera/optional
// Whether a frame needs a camera to be handed over (input_provider.hpp CameraUse). Off: nothing
// camera-related runs at all, on any thread, so it is read without g_mu.
// The effective camera acquisition mode.
std::atomic<uint8_t> g_camera_use{static_cast<uint8_t>(CameraUse::Required)};
std::atomic<bool> g_eval_paused{false}, g_camera_suspended{false};
std::atomic<void (*)()> g_present_start{nullptr}; // SetPresentStart
std::atomic<void (*)()> g_resize_start{nullptr}; // SetResizeStart
uint32_t g_camera_failures = 0, g_camera_retry_frames = 0;
bool g_frame_delivered = false;
std::atomic<Id> g_last_scene_input{0};
bool g_frame_delivered_lit = false;
constexpr uint32_t kCameraSearchBurst = 8, kCameraRetryFrames = 120;

CameraUse CameraSetting()
{
    return static_cast<CameraUse>(g_camera_use.load(std::memory_order_relaxed));
}
bool CameraTracking()
{
    return !g_eval_paused.load(std::memory_order_relaxed) && !g_camera_suspended.load(std::memory_order_relaxed) &&
           CameraSetting() != CameraUse::Off;
}
// VARIANT: depth/direction-from-depth-writes
// Which end of the selected depth is near, from that depth's own scene writes (depth_direction.hpp).
// Gathered on every frame, under g_mu; used when the frame has no camera to say it.
DepthDirection g_depth_dir;

CameraPick g_camera;
std::atomic<bool> g_rank_scene{true};
camera::scene::Selector g_scene_selector;
// Extra offsets are learned by logical binding, then verified from this
// frame's own bytes. Never keep a pointer into an old upload.
struct PairSlot { camera::scene::Key key{}; CameraPick pick{}; };
std::array<PairSlot,4> g_scene_pairs{};
// VARIANT: camera11/held
// The last camera delivered, kept so a frame or two on which the game's camera could not be read
// still gets DLAA with that camera instead of a gap (a gap resets the temporal history, which shows
// as a flash of the unprocessed picture). The DX12 host holds its camera the same way.
constexpr uint64_t kHoldFrames = 3;
struct HeldCamera {
    bool valid = false;
    CameraPick cam;
    CameraUpload upload;
    uint64_t version = 0, frame = 0;
    std::optional<CameraFacts::RelativePose> split;
    Id cb = 0;
    int slot = -1;
    uint32_t first = 0, num = 0;
    Id color = 0, depth = 0;
};
HeldCamera g_held;

// Under g_mu. A replacement scene gets its own complete search burst. Keep the
// learned upload layout, but no hold, ranking or retry debt from the old targets.
void RestartSceneCameraSearch()
{
    ResetCameraSearchBudget();
    g_camera_failures = g_camera_retry_frames = 0;
    g_camera_suspended.store(false, std::memory_order_relaxed);
    g_prev_found_collecting = false;
    g_rotation_misses = 0;
    g_held.valid = false;
    g_camera = {};
    g_scene_pairs = {};
    g_scene_selector = {};
    const bool tracking = CameraTracking();
    g_collect_camera.store(tracking, std::memory_order_relaxed);
    g_model.SetCameraTracking(tracking);
}

// The relative camera (providers/camera/relative_camera.hpp): where its two ranges sit. Seeded with the
// places one known game uses, replaced by what this game's own draws show when the seed gives no vote.
uint64_t g_frame = 0;
camera::RelativeLayout g_rel_layout = wwii::RelativeSeedLayout();
camera::RelativeLearner g_rel_learner;
bool g_rel_learned = false;  // the layout in use came from this game's draws, not from the seed
uint32_t g_rel_silent = 0;   // consecutive scene frames on which no draw voted under the layout
uint32_t g_rel_wait = 0;     // scene frames before the next learning attempt
camera::NoInverseCamera g_no_inverse; // the shared start and continue rules (the same ones the DX12 host uses)
Selection g_last_selection;
float g_next_jitter[2] = {0, 0};
float g_next_border = .5f;            // with g_next_jitter (SetNextJitter)
std::atomic<float> g_vpj_border{.5f}; // the widening this frame's sample needs; published with g_vpj_sample
bool g_jitter_requested = false;
neural_alias::JitterSample g_jitter{0, 0};
bool g_jitter_active = false;
bool g_jitter_written = false; // this frame's camera upload carried our sample
// Viewport jitter (viewport_jitter.hpp): the route used on the native path. The frame's sample is
// applied to the game's viewports on scene draws, on whichever context records them, so it is read
// without g_mu. While it is the route, the camera-matrix write (JitterUpload) stays out of it.
std::atomic<bool> g_vpj_route{false}; // SetJitterRoute; the host turns it on for the native path
std::atomic<uint64_t> g_vpj_sample{0}; // publish both float axes as one value
// Coarse shading (SetSceneCoarseShading): the rate asked for, and whether this frame's scene is still open.
std::atomic<uint32_t> g_coarse{0};
std::atomic<bool> g_coarse_open{false};
std::atomic<uint64_t> g_coarse_draws{0}, g_coarse_sets{0}, g_coarse_restores{0}, g_coarse_failures{0}, g_coarse_before_lists{0}, g_coarse_frames{0};
std::atomic<Id> g_sel_depth{0};
std::atomic<uint64_t> g_vpj_stopped_after_scene{0};
std::atomic<Id> g_sel_depth2{0}; // the second depth the picture is drawn with (scene/after-layers-second-depth)
std::atomic<uint32_t> g_sel_depth_w{0}, g_sel_depth_h{0};
uint32_t g_vpj_frame_draws = 0; // executed scene draws with a nonzero sample, under g_mu
uint32_t g_vpj_frame_unshifted = 0; // draws into the scene colour left unshifted on a shifted frame, under g_mu
// WHY log, under g_mu: how much of a shifted frame's geometry carried the sample, by vertices, and
// the meshes drawn with the scene depth bound that kept the game's own viewport (DLSS gets no
// sub-pixel samples for those: their edges stay as the game drew them).
uint64_t g_vpj_frame_shifted_vertices = 0, g_vpj_frame_still_vertices = 0;
uint32_t g_vpj_frame_still_meshes = 0, g_vpj_frame_still_untested = 0, g_vpj_frame_shader_depth = 0;
// VARIANT: referee/sample-locked-dropout
// Set by the Referee through SetStillMeshJitter while it tries or keeps its reaction to dropouts.
std::atomic<bool> g_vpj_still_asked{false};
uint32_t g_vpj_frame_still_moved = 0;
// VARIANT: jitter/scene-overlays (on) | jitter/depth-tested-only (off; the Referee's dropout watch takes the
// move back when pixels drop out on the samples after it). core/temporal_jitter.hpp SceneOverlayTakesJitter.
std::atomic<bool> g_vpj_overlays{true};
uint32_t g_vpj_frame_overlay_moved = 0;
// Untested scene meshes that kept the game's grid, by why (counted per frame for the log).
enum StillClass : uint8_t { kStillNone = 0, kStillDeferred, kStillOtherTarget, kStillOwnViewport, kStillRuleOff, kStillOther,
                            kStillStationarySource, kStillFullScreen, kStillClasses };
// VARIANT: referee/coverage-trial: the Referee's class (core/referee_coverage.hpp LeftClass) of a StillClass.
int CoverageClassOf(uint8_t still)
{
    using L = na::referee::LeftClass;
    switch (still) {
    case kStillOtherTarget: return int(L::OtherTarget);
    case kStillOwnViewport: return int(L::OwnViewport);
    case kStillRuleOff: return int(L::RuleOff);
    case kStillStationarySource: return int(L::StationarySource);
    case kStillDeferred: return int(L::Deferred);
    case kStillOther: return int(L::Other);
    case kStillFullScreen: return int(L::FullScreen);
    default: return -1;
    }
}
const char* StillClassName(uint8_t still)
{
    const int c = CoverageClassOf(still);
    return c >= 0 ? na::referee::LeftClassName(unsigned(c)) : "none";
}
// The classes the Referee moves onto the sample (kept, or on trial), the one on trial, and the draw signatures:
// moved during the current trial, and put back by an earlier one (those stay on the game's grid).
std::atomic<uint32_t> g_cov_mask{0};
std::atomic<int> g_cov_trial{-1};
std::mutex g_cov_m;
std::unordered_set<uint64_t> g_cov_trial_sigs, g_cov_still_sigs; // under g_cov_m
uint64_t g_cov_decisions = 0;                                    // under g_cov_m
std::atomic<uint64_t> g_cov_moved{0}, g_cov_kept_still{0};
std::atomic<uint64_t> g_cov_left_total[na::referee::kLeftClasses]{}; // every frame's left-off draws by LeftClass, summed (tests, log)
uint64_t CoverageSignature(const void* pixel_shader, uint64_t vertices, uint8_t still)
{
    return (reinterpret_cast<uintptr_t>(pixel_shader) * 1099511628211ull) ^ (vertices << 8) ^ still;
}
// WHY log (owed 2026-11-27): once a minute, every scene-colour draw of one frame left off the jitter, named.
std::atomic<bool> g_left_name_frame{false};
// WHY log (owed 2026-11-27): our CPU time on the game's thread, timed on one frame in eight (the timer itself costs):
// camera finding and constant-upload keeping (camera), our own work around each draw call (draw_ours, the game's
// draw call itself excluded, which is draw_driver). Reported per timed frame in milliseconds.
// In a timed frame one draw in about sixteen is timed, for all of them (2026-12-24: timing every draw made each eighth
// picture of 11,200 draws 2 to 2.5 ms longer, an uneven rhythm). Work outside a draw call is always timed whole.
std::atomic<bool> g_time_frame{false};
std::atomic<uint64_t> g_tsc_camera{0}, g_tsc_draw_ours{0}, g_tsc_draw_driver{0}, g_timed_frames{0};
// draw_ours split by part (2026-12-08: one number could not say WHICH work around a draw costs the time).
// event = everything DrawEvent does (jitter and coarse shading are inside it and also shown alone);
// forward = passing the draw on, the game's own call included (take draw_driver off), with the screen-reader
// check shown alone; hud = the picture without the interface; replay = Object Replay after the draw.
std::atomic<uint64_t> g_tsc_part_event{0}, g_tsc_part_jitter{0}, g_tsc_part_coarse{0}, g_tsc_part_forward{0},
    g_tsc_part_reader{0}, g_tsc_part_hud{0}, g_tsc_part_replay{0};
// The hand-over (Fire) when a draw hook calls it (the screen-reader check, or the draw event at the scene's end): it is inside
// draw_ours, event and screen_reader, and native11_handover_split counts the same time again. Shown alone so the parts
// can be read without counting it twice (2026-12-19: a CPU breakdown added the two).
std::atomic<uint64_t> g_tsc_part_handover{0};
// In a timed frame: is this thread inside a draw hook, and is that draw one of those timed for the others?
enum class DrawHook : uint8_t { None, NotTimed, Timed };
thread_local DrawHook t_draw_hook = DrawHook::None;
constexpr uint32_t kTimedDrawsApart = 16;
bool TimeThisDraw()
{
    thread_local Turns turns;
    return turns.Next(kTimedDrawsApart);
}
// What a time taken here stands for.
uint64_t Weighed(uint64_t ticks) { return t_draw_hook == DrawHook::Timed ? ticks * kTimedDrawsApart : ticks; }
std::atomic<uint64_t> g_cal_tsc0{0}, g_cal_qpc0{0};
// native11_cpu_frame_split (log only): on the game's Present thread, every frame: the time between its Presents and
// the time it spends blocked inside the real Present. The draw split (driver / ours / camera) is the existing one,
// timed on one frame in eight.
std::atomic<uint64_t> g_cpu_present_tsc{0}, g_cpu_frame_tsc{0}, g_cpu_frames{0}, g_cpu_last_present{0};
// The same clock for a DX11 game presented through our D3D12 proxy chain: that Present never reaches Present_d, so
// the overlay starts and stops it around the real present call ([diagnostics] dx11_proxy_present_clock, on).
// t_present_clock is set while the overlay times this thread's Present, so a nested Present_d never counts it twice.
thread_local uint64_t t_present_clock = 0;
std::atomic<bool> g_proxy_present_clock{true};
std::atomic<uint64_t> g_proxy_clock_frames{0};
void CountPresentStart(uint64_t t0)
{
    const uint64_t last = g_cpu_last_present.exchange(t0, std::memory_order_relaxed);
    if (last && t0 > last) { g_cpu_frame_tsc.fetch_add(t0 - last, std::memory_order_relaxed); g_cpu_frames.fetch_add(1, std::memory_order_relaxed); }
}
struct PresentTimer {
    uint64_t t0 = t_present_clock ? 0 : __rdtsc();
    PresentTimer() { if (t0) CountPresentStart(t0); }
    ~PresentTimer() { if (t0) g_cpu_present_tsc.fetch_add(__rdtsc() - t0, std::memory_order_relaxed); }
};
struct TscScope {
    uint64_t t0;
    std::atomic<uint64_t>& acc;
    explicit TscScope(std::atomic<uint64_t>& a) :
        t0(g_time_frame.load(std::memory_order_relaxed) && t_draw_hook != DrawHook::NotTimed ? __rdtsc() : 0), acc(a) {}
    ~TscScope() { if (t0) acc.fetch_add(Weighed(__rdtsc() - t0), std::memory_order_relaxed); }
};
struct DrawTimer {
    const bool in_timed_frame = g_time_frame.load(std::memory_order_relaxed);
    uint64_t t0 = 0, driver = 0;
    DrawHook outer = DrawHook::None; // a draw made inside another draw's hook goes with that one
    DrawTimer()
    {
        if (!in_timed_frame) return;
        outer = t_draw_hook;
        if (outer == DrawHook::None) t_draw_hook = TimeThisDraw() ? DrawHook::Timed : DrawHook::NotTimed;
        if (t_draw_hook == DrawHook::Timed) t0 = __rdtsc();
    }
    DrawTimer(const DrawTimer&) = delete;
    ~DrawTimer()
    {
        if (!in_timed_frame) return;
        if (t0) {
            const uint64_t all = __rdtsc() - t0;
            g_tsc_draw_ours.fetch_add(Weighed(all > driver ? all - driver : 0), std::memory_order_relaxed);
            g_tsc_draw_driver.fetch_add(Weighed(driver), std::memory_order_relaxed);
        }
        t_draw_hook = outer;
    }
};
struct DriverScope {
    DrawTimer& t;
    uint64_t t0;
    explicit DriverScope(DrawTimer& timer) : t(timer), t0(timer.t0 ? __rdtsc() : 0) {}
    ~DriverScope() { if (t0) t.driver += __rdtsc() - t0; }
};
double TscPerMs()
{
    LARGE_INTEGER q{}, f{};
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    const uint64_t t0 = g_cal_tsc0.load(), q0 = g_cal_qpc0.load();
    if (!t0 || !f.QuadPart || uint64_t(q.QuadPart) <= q0) return 0;
    const double ms = double(uint64_t(q.QuadPart) - q0) * 1000.0 / double(f.QuadPart);
    return ms > 100 ? double(__rdtsc() - t0) / ms : 0;
}
std::atomic<uint64_t> g_left_name_at{0};
uint32_t g_left_named = 0;
// The context's stationary layers of this frame (jitter/stationary-source-readers).
bool StationaryHas(const Ctx* x, Id r);
void StationaryAdd(Ctx* x, Id r);
void StationaryRemove(Ctx* x, Id r);
uint32_t g_vpj_frame_still_by[kStillClasses] = {};
// VARIANT: referee/depth-reading-screen-pass (core/screen_depth_reader.hpp): full-screen passes that read the scene
// depth onto a side picture, left off the sample this frame (game's thread, immediate context), the side pictures
// they painted this frame (their copy-back is the pass that reads one into the scene colour), and totals for the log.
std::atomic<uint32_t> g_side_frame_left{0};
Id g_side_pictures[4] = {};
uint32_t g_side_pictures_frame = 0;
std::atomic<uint64_t> g_side_readers{0}, g_side_copy_backs{0}, g_side_real_depth{0}, g_side_on_sample{0};
constexpr uint64_t kFullScreenPassVertices = 6; // two triangles: more than this is a mesh
std::atomic<uint64_t> g_vpj_unshifted{0};
std::atomic<uint64_t> g_vpj_told{0}; // the sample last handed to the consumer (two floats, pixels)
na::viewport::SceneVotes<false> g_vpj_executed;
std::atomic<uint64_t> g_vpj_mixed_frames{0};
// VARIANT: jitter/screen-pass-on-the-game-grid
// On (default): a depth-tested pass of two triangles or fewer that does not write the depth (a lighting, fog or sky pass drawn over the whole
// picture and tested against the scene depth) keeps the game's own viewport and is shaded per pixel: it reads
// pictures the scene's meshes already drew at this frame's sample, pixel for pixel. Moved with the sample it
// read them displaced; with a level's blocks and offsets over one pixel it read the block before (the tester's WWII
// run of 2026-12-10, Performance: a seam across the picture on half of all frames, one whole block of
// displacement beyond it). Off: such a pass moves with the meshes, as before.
std::atomic<bool> g_vpj_screen_pass_rule{true};
// VARIANT: scene/deliverable-picture-first: the pair the consumer last refused as stored (taken at the frame's end).
std::atomic<Id> g_refused_color{0}, g_refused_depth{0};
std::atomic<uint64_t> g_vpj_screen_pass_still{0}; // such passes left on the game's grid
std::atomic<uint64_t> g_vpj_frames{0}, g_vpj_draws{0}, g_vpj_sets{0}, g_vpj_restores{0}, g_vpj_unknown{0};
std::atomic<uint32_t> g_vpj_last_frame_draws{0};
ProviderStats g_stats;
char g_reason[192] = {};

thread_local bool t_inside = false; // our own and the consumer's calls are not observed
thread_local bool t_in_present = false;
thread_local ID3D11DeviceContext* t_last_ctx = nullptr;
thread_local Ctx* t_last = nullptr;
thread_local uint32_t t_last_gen = 0;
// Which device is "the game's" can change while the game runs (a game may make a second device and
// move to it). Every remembered answer to "is this context the game's?" carries the generation it was
// given in; a new game device makes all of them be asked again.
std::atomic<uint32_t> g_device_gen{1};
std::atomic<uint64_t> g_ctx_rechecked{0}, g_ctx_became_game{0}, g_foreign_calls{0};
// VARIANT: native11/rest-while-off ([diagnostics] dx11_rest_while_off, on)
// While the player has the program switched off nothing reads what the hooks watch, so after a while (RestAtPresent) no
// context is the game's to them: every call goes straight on, as on another device's contexts. Switching on again raises
// g_device_gen: each context then starts afresh, and the immediate one reads back what the game has bound (ReadBack).
std::atomic<bool> g_resting{false}, g_rest_enabled{true}, g_rest_allowed{false};
std::atomic<uint32_t> g_wake_gen{0}; // the generation the last waking began

struct Inside {
    bool was;
    Inside() : was(t_inside) { t_inside = true; }
    ~Inside() { t_inside = was; }
};

// The game sees its own full-size views whenever control returns to it. Materialize
// deferred pixel writes before a consumer or a game write can observe those views.
void ReleaseWorldBinding(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->world_bound.on) return;
    auto& bound = x->world_bound;
    Inside own;
    ID3D11RenderTargetView* high[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    for (UINT i = 0; i < bound.slots; ++i) high[i] = bound.high[i].Get();
    c->OMSetRenderTargets(bound.slots, high, bound.depth.Get());
    // Viewports set since ours went in are the game's (or this frame's sample of them) already.
    if (!bound.vp_stale) c->RSSetViewports(1, &bound.original);
    for (auto& view : bound.high) view.Reset();
    bound.depth.Reset();
    bound.job.reset();
    bound.on = bound.vp_stale = false;
}
// A picture transfer of our own is raster work: inside a visibility check the game has open it is counted
// with the game's draws. The check is marked, its answer can only be too high (seen, never wrongly hidden),
// and the log counts it.
void SpoilOpenChecks(Ctx* x)
{
    if (x) for (auto& check : x->open_checks) check.spoiled = true;
}
void FinishWorld(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x) return;
    ReleaseWorldBinding(c, x);
    if (x->would_dirty) { // counted only: this is where the full-size pictures would be brought up to date
        x->would_dirty = x->would_depth_dirty = false;
        if (x->tally_frame == g_frame) ++x->tally.restores;
    }
    if (!x->world_dirty) return;
    Inside own;
    if (x->world_attachment_count || x->world_color_dirty || x->world_depth_dirty || x->world_stencil_written) SpoilOpenChecks(x);
    if (x->world_attachment_count) {
        for (UINT i = 0; i < x->world_attachment_count; ++i)
            x->world_attachment_writes[i]->raster.Restore(c);
        x->world_attachment_count = 0;
        ++x->world_run; // later reduced readers must rebuild cached copies of these native inputs
    }
    if (x->world_color_dirty || x->world_depth_dirty || x->world_stencil_written)
        x->world->raster.Restore(c, x->world_stencil_written, x->world_color_dirty);
    x->world_stencil_written = false;
    x->world_dirty = x->world_color_dirty = x->world_depth_dirty = false;
    ++x->world_own_run;
    if (x->tally_frame == g_frame) ++x->tally.restores;
}
void TouchWorld(ID3D11DeviceContext* c, Ctx* x, Id id, bool write, bool picture = true)
{
    if (!x) return;
    if (write && picture) ++x->world_run; // a copy, a clear or a full-size draw: a picture the world reads may have changed
    if (!x->world || !id) return;
    if (write && x->world_private_frame == g_frame) {
        auto& job = *x->world;
        if (id == g_backbuffer) job.private_composed = ~uint64_t{0};
        if (job.private_post_source == id) job.private_post_frame = ~uint64_t{0};
        bool changes_candidate = id == job.color || id == job.depth;
        for (const auto& attachment : job.attachments) changes_candidate |= attachment->resource == id;
        if (changes_candidate) x->world_private_invalid = g_frame;
    }
    if (id != x->world->color && id != x->world->depth) {
        if (write && x->world->has_attachment_clears)
            for (const auto& attachment : x->world->attachments)
                if (attachment->resource == id) attachment->pristine = false;
        for (UINT i = 0; i < x->world_attachment_count; ++i)
            if (x->world_attachment_writes[i]->resource == id) { FinishWorld(c, x); break; }
        return;
    }
    FinishWorld(c, x);
    if (write) {
        x->world_frame = ~uint64_t{0};
        ++x->world_own_run;
        if (id == x->world->color) x->pristine_color = false;
        else x->pristine_depth = false;
    }
}

void SetReason(const char* r)
{
    std::snprintf(g_reason, sizeof g_reason, "%s", r);
    g_stats.last_miss = g_reason;
}

Id IdOf(ID3D11Resource* r) { return reinterpret_cast<Id>(r); }

// Lifetime id of a D3D11 object, kept in its private data: an object created at a freed object's
// address has no tag yet and gets a new value, which the pointer alone cannot tell apart.
// {6b0f8a2e-3c1d-4e57-9a40-7d2b51c9e3f1}
const GUID kIncarnationGuid = {0x6b0f8a2e, 0x3c1d, 0x4e57, {0x9a, 0x40, 0x7d, 0x2b, 0x51, 0xc9, 0xe3, 0xf1}};
std::atomic<uint64_t> g_next_incarnation{1};
uint64_t IncarnationOf(ID3D11DeviceChild* o)
{
    if (!o) return 0;
    uint64_t v = 0;
    UINT size = sizeof(v);
    if (SUCCEEDED(o->GetPrivateData(kIncarnationGuid, &size, &v)) && size == sizeof(v) && v) return v;
    v = g_next_incarnation.fetch_add(1, std::memory_order_relaxed);
    o->SetPrivateData(kIncarnationGuid, sizeof(v), &v);
    return v;
}
Id ResourceOfView(ID3D11View* v)
{
    if (!v) return 0;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (!r) return 0;
    const Id id = IdOf(r);
    r->Release();
    return id;
}
// Only a write to this picture makes its small copy stale. Unrelated lighting and particle
// dispatches between raster passes must not force an extra full-size copy on the next draw.
bool WritesWorldUav(ID3D11DeviceContext* c, Ctx* x, bool compute)
{
    if (!x || !x->world || !x->world->uav_slots || (x->world_frame != g_frame && !x->pristine_color)) return false;
    ID3D11UnorderedAccessView* views[D3D11_1_UAV_SLOT_COUNT]{};
    const UINT count = x->world->uav_slots;
    if (compute) c->CSGetUnorderedAccessViews(0, count, views);
    else c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, count, views);
    bool writes = false;
    for (UINT i = 0; i < count; ++i) {
        if (!views[i]) continue;
        writes |= ResourceOfView(views[i]) == x->world->color;
        views[i]->Release();
    }
    return writes;
}

ResourceInfo InfoOf(ID3D11Resource* r, bool depth)
{
    ResourceInfo i;
    i.depth = depth;
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return i;
    D3D11_TEXTURE2D_DESC d{};
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    i.width = d.Width;
    i.height = d.Height;
    i.format = d.Format;
    i.samples = d.SampleDesc.Count;
    return i;
}
bool IsCandidate(Id id)
{
    if (!id || !CameraTracking()) return false;
    if (g_collect_camera.load(std::memory_order_relaxed) ||
        g_split_candidate.load(std::memory_order_relaxed) == id) return true;
    for (auto& c : g_cand)
        if (c.load(std::memory_order_relaxed) == id) return true;
    return false;
}
void ReadBack(ID3D11DeviceContext* c, Ctx* x); // native11/rest-while-off, below
// The Ctx for a context of the game's device (nullptr otherwise, inside our own work, or while resting).
Ctx* Get(ID3D11DeviceContext* c)
{
    if (t_inside || !c || g_resting.load(std::memory_order_acquire)) return nullptr;
    const uint32_t gen = g_device_gen.load(std::memory_order_acquire);
    if (t_last_ctx == c && t_last_gen == gen) {
        if (t_last && t_last->game) return t_last;
        g_foreign_calls.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    ID3D11Device* game = g_device_raw.load(std::memory_order_acquire);
    if (!game) return nullptr;
    std::unique_lock<ModelMutex> l(g_mu);
    auto& slot = g_ctx[c];
    bool woke = false;
    const bool fresh = !slot;
    if (fresh) slot = std::make_unique<Ctx>();
    if (fresh || slot->gen != gen) {
        // Asked again for every new game device: an answer given while another device was the game's
        // (or before this one was announced) must not stand, or a game that moves to a second device
        // is never seen again.
        Inside in;
        ComPtr<ID3D11Device> d;
        c->GetDevice(&d);
        const bool was = slot->game;
        const bool is = d.Get() == game;
        if (!fresh) {
            g_ctx_rechecked.fetch_add(1, std::memory_order_relaxed);
            if (is && !was) g_ctx_became_game.fetch_add(1, std::memory_order_relaxed);
            // What was remembered belongs to the other device's objects.
            slot->reset_state();
            slot->world.reset();
            slot->world_dirty = slot->world_color_dirty = slot->world_depth_dirty = false;
            slot->world_stencil_written = false;
            slot->world_attachment_count = 0;
            slot->pristine_color = slot->pristine_depth = false;
            slot->world_uavs.reset();
            slot->world_frame = slot->world_color_clear = slot->world_depth_clear = ~uint64_t{0};
            slot->depth_reads = {};
            slot->raster_queries = 0;
            slot->raster_queries_native = 0;
            slot->open_checks.clear();
            slot->events.clear();
            slot->cb_bytes.clear();
            slot->mapped.clear();
            slot->large.clear();
            slot->draw_bytes.clear();
            slot->taa_mapped.clear();
            slot->taa_rings.clear();
            for (auto& k : slot->taa_ranges) k = {};
            slot->taa_run.End();
        }
        slot->game = is;
        slot->gen = gen;
        slot->deferred = c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED;
        woke = is && !slot->deferred && gen == g_wake_gen.load(std::memory_order_acquire);
    }
    t_last_ctx = c;
    t_last = slot.get();
    t_last_gen = gen;
    if (slot->game) {
        Ctx* const x = slot.get();
        l.unlock();
        if (woke) ReadBack(c, x);
        return x;
    }
    g_foreign_calls.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

// ---------------------------------------------------------------- originals
using PFN_VSSetCB = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
using PFN_VSSetCB1 = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
using PFN_SetSRV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using PFN_DrawIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PFN_Draw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using PFN_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using PFN_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using PFN_DrawIndirect = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using PFN_DrawAuto = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using PFN_Query = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*);
using PFN_Map = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using PFN_Unmap = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using PFN_OMSetRT = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using PFN_OMSetRTUAV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT,
                                                UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using PFN_OMSetDSS = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
using PFN_RSSetViewports = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using PFN_OMGetRT = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView**);
using PFN_OMGetRTUAV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView**, UINT, UINT,
                                                ID3D11UnorderedAccessView**);
using PFN_RSGetViewports = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT*, D3D11_VIEWPORT*);
using PFN_CopyRegion = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT,
                                                const D3D11_BOX*);
using PFN_CopyResource = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using PFN_UpdateSub = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using PFN_UpdateSub1 = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT, UINT);
using PFN_ClearDSV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using PFN_Resolve = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
using PFN_Execute = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using PFN_ClearState = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using PFN_Finish = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_Resize = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

struct Originals {
    PFN_VSSetCB vs_cb = nullptr, ps_cb = nullptr;
    PFN_VSSetCB1 vs_cb1 = nullptr, ps_cb1 = nullptr;
    void (STDMETHODCALLTYPE *ps_shader)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *clear_rtv)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT*) = nullptr;
    void (STDMETHODCALLTYPE *clear_uav_uint)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const UINT*) = nullptr;
    void (STDMETHODCALLTYPE *clear_uav_float)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const FLOAT*) = nullptr;
    PFN_SetSRV ps_srv = nullptr, cs_srv = nullptr, vs_srv = nullptr;
    PFN_DrawIndexed draw_indexed = nullptr;
    PFN_Draw draw = nullptr;
    PFN_DrawIndexedInstanced draw_indexed_instanced = nullptr;
    PFN_DrawInstanced draw_instanced = nullptr;
    PFN_DrawIndirect draw_indexed_indirect = nullptr, draw_indirect = nullptr;
    PFN_DrawAuto draw_auto = nullptr;
    PFN_Dispatch dispatch = nullptr;
    PFN_DrawIndirect dispatch_indirect = nullptr;
    PFN_Query begin = nullptr, end = nullptr;
    HRESULT (STDMETHODCALLTYPE *get_data)(ID3D11DeviceContext*, ID3D11Asynchronous*, void*, UINT, UINT) = nullptr;
    PFN_Map map = nullptr;
    PFN_Unmap unmap = nullptr;
    PFN_OMSetRT om_rt = nullptr;
    PFN_OMSetRTUAV om_rt_uav = nullptr;
    PFN_OMSetDSS om_dss = nullptr;
    PFN_RSSetViewports rs_vp = nullptr;
    PFN_OMGetRT om_get_rt = nullptr;
    PFN_OMGetRTUAV om_get_rt_uav = nullptr;
    PFN_RSGetViewports rs_get_vp = nullptr;
    void (STDMETHODCALLTYPE *rs_state)(ID3D11DeviceContext*, ID3D11RasterizerState*) = nullptr;
    void (STDMETHODCALLTYPE *rs_get_state)(ID3D11DeviceContext*, ID3D11RasterizerState**) = nullptr;
    void (STDMETHODCALLTYPE *om_blend)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *om_get_blend)(ID3D11DeviceContext*, ID3D11BlendState**, FLOAT*, UINT*) = nullptr;
    PFN_CopyRegion copy_region = nullptr;
    PFN_CopyResource copy_resource = nullptr;
    PFN_UpdateSub update = nullptr;
    PFN_UpdateSub1 update1 = nullptr;
    void (STDMETHODCALLTYPE *copy1)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *discard_resource)(ID3D11DeviceContext1*, ID3D11Resource*) = nullptr;
    void (STDMETHODCALLTYPE *discard_view)(ID3D11DeviceContext1*, ID3D11View*) = nullptr;
    void (STDMETHODCALLTYPE *discard_view1)(ID3D11DeviceContext1*, ID3D11View*, const D3D11_RECT*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *clear_view)(ID3D11DeviceContext1*, ID3D11View*, const FLOAT*, const D3D11_RECT*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *swap_state)(ID3D11DeviceContext1*, ID3DDeviceContextState*, ID3DDeviceContextState**) = nullptr;
    PFN_ClearDSV clear_dsv = nullptr;
    PFN_Resolve resolve = nullptr;
    PFN_Execute execute = nullptr;
    PFN_ClearState clear_state = nullptr;
    PFN_Finish finish = nullptr;
    void (STDMETHODCALLTYPE *gs_shader)(ID3D11DeviceContext*, ID3D11GeometryShader*, ID3D11ClassInstance* const*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *hs_shader)(ID3D11DeviceContext*, ID3D11HullShader*, ID3D11ClassInstance* const*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *ds_shader)(ID3D11DeviceContext*, ID3D11DomainShader*, ID3D11ClassInstance* const*, UINT) = nullptr;
    void (STDMETHODCALLTYPE *so_targets)(ID3D11DeviceContext*, UINT, ID3D11Buffer* const*, const UINT*) = nullptr;
    void (STDMETHODCALLTYPE *predication)(ID3D11DeviceContext*, ID3D11Predicate*, BOOL) = nullptr;
};
Originals g_o[2]; // immediate-context class, deferred-context class
PFN_Present g_present = nullptr;
PFN_Present1 g_present1 = nullptr;
PFN_Resize g_resize = nullptr;

void OneSampleWhole(Ctx* x, ID3D11Resource* r); // referee/one-sample, below
void OneSampleCounted(Ctx* x);
inline const Originals& O(ID3D11DeviceContext* c, Ctx* x)
{
    if (x) return g_o[x->deferred ? 1 : 0];
    // Where the two kinds have functions of their own, the function table a context carries says which kind it is:
    // the driver is asked once per table and thread, not once per call.
    thread_local const void* table = nullptr;
    thread_local const Originals* kind = nullptr;
    const void* const now = *reinterpret_cast<const void* const*>(c);
    if (now == table) return *kind;
    Inside in;
    const Originals& o = g_o[c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? 1 : 0];
    if (g_o[0].draw_indexed != g_o[1].draw_indexed && g_o[0].map != g_o[1].map) { table = now; kind = &o; }
    return o;
}
// native11/rest-while-off: the calls a game makes thousands of times a picture leave by their first line while resting.
inline const Originals* Resting(ID3D11DeviceContext* c)
{
    return c && g_resting.load(std::memory_order_acquire) ? &O(c, nullptr) : nullptr;
}

// ---------------------------------------------------------------- the boundary
// Order rejected candidates by how far they passed the WWII layout checks.
// Count only the strongest result at a missed boundary, not every bound buffer.
enum class PoseCheck { NoPacket, Extent, Repeat, Origin, Shape, Native, Legacy, Generic, NoInverse, Started, Continued };

// `learned_binding`: these bytes are the range the learned camera was found at.
CameraPick PickForScene(const std::vector<uint8_t>& bytes, const CameraPick& learned, bool learned_binding,
                        uint32_t width, uint32_t height, uint64_t frame, PoseCheck& check)
{
    // The general rules first: the learned place re-read, then a view-projection with its inverse.
    // A camera learned without an inverse stays the camera only while it still fills the scene picture.
    CameraPick pick;
    const bool viewport_pair = CameraSetting() == CameraUse::Optional && g_vpj_route.load(std::memory_order_relaxed);
    if (CheckLearned(bytes, learned, &pick, learned_binding) &&
        (!viewport_pair || camera::scene::Fits(pick.vp, width, height)) &&
        (!pick.derived_inverse || camera::MatchesSceneAspect(pick.vp, width, height))) {
        // VARIANT: camera/positioned-twin (the rule is providers/camera/camera_admission.hpp)
        camera::Candidate twin;
        if (pick.derived_inverse && camera::IsCameraRelative(pick.vp) &&
            camera::PositionedTwin(bytes.data(), bytes.size(), pick.vp, width, height, twin)) {
            pick.offset = twin.byte_offset;
            pick.layout = twin.layout;
            pick.vp = twin.matrix;
            pick.reversed = twin.reversed;
        }
        pick.withhold = false;
        check = pick.derived_inverse ? PoseCheck::NoInverse : PoseCheck::Generic;
        return pick;
    }
    pick = FindCamera(bytes, frame, viewport_pair ? width : 0, viewport_pair ? height : 0);
    if (pick.found) {
        check = PoseCheck::Generic;
        return pick;
    }
    // VARIANT: camera11/packed
    // Then the known packed layouts (adapters/wwii): a camera-relative packet that carries the
    // world origin and redundant witnesses instead of an inverse. An adapter only adds a
    // candidate the general rules could not prove; it never replaces one they found.
    wwii::SceneCamera scene;
    const char* why = nullptr;
    if (wwii::DecodeSceneCamera(bytes, static_cast<uint32_t>(bytes.size()), width, height, scene, &why)) {
        pick = {};
        pick.found = pick.reversed = pick.camera_relative = true;
        pick.vp = scene.vp;
        pick.raster_jitter_qualified = scene.raster_jitter_qualified;
        check = scene.raster_jitter_qualified ? PoseCheck::Legacy : PoseCheck::Native;
        return pick;
    }
    if (std::strcmp(why, "vp_shape") == 0) check = PoseCheck::Shape;
    else if (std::strcmp(why, "vp_repeat") == 0) check = PoseCheck::Repeat;
    else if (std::strncmp(why, "origin", 6) == 0 || std::strcmp(why, "empty_origin") == 0) check = PoseCheck::Origin;
    else if (std::strcmp(why, "extent") == 0) check = PoseCheck::Extent;
    return {};
}

std::vector<uint8_t> BoundCameraBytes(const uint8_t* bytes, size_t size, uint32_t first, uint32_t count)
{
    const size_t offset = size_t(first) * 16;
    if (!bytes || offset >= size) return {};
    const size_t length = count ? std::min(size_t(count) * 16, size - offset) : size - offset;
    return {bytes + offset, bytes + offset + length};
}
// Large-buffer snapshots must contain the entire shader-visible range.
// Normal uploads retain their existing range semantics.
bool UploadRange(const CameraUpload& upload, uint32_t first, uint32_t count, size_t& start, size_t& length)
{
    if (!upload.bytes || first < upload.first_constant) return false;
    if (!SplitBoundRange(upload.bytes->size(), first - upload.first_constant, count, start, length)) return false;
    return !upload.windowed || (count && length == size_t(count) * 16);
}

void LearnLargeCbWindows()
{
    if (g_large_cb_windows.empty()) return;
    decltype(g_large_cb_windows) next;
    const auto& selection = g_model.Current();
    auto bindings = g_model.SceneCameraBindings();
    // Prefer the binding that supplied a qualified camera. Remaining ranges
    // must be used by a meaningful share of scene draws, not one object draw.
    const auto camera = [&](const auto& binding) {
        return binding.buffer == selection.camera_cb && binding.slot == selection.camera_slot &&
               binding.first == g_camera_first && binding.count == g_camera_num;
    };
    std::stable_partition(bindings.begin(), bindings.end(), camera);
    for (const auto& binding : bindings) {
        if (next.size() >= kMaxCandidates && !next.count(binding.buffer)) continue;
        if (!binding.count || binding.count > kLargeCbWindowBytes / 16 ||
            binding.first > UINT32_MAX / 16 - binding.count ||
            !g_large_cb_windows.count(binding.buffer) ||
            (!camera(binding) && binding.draws * uint64_t{4} < g_model.SceneDrawsThisFrame())) continue;
        const uint32_t begin = binding.first * 16;
        const uint32_t length = binding.count * 16;
        const uint32_t padding = std::min(kLargeCbDriftBytes, (kLargeCbWindowBytes - length) / 2);
        const uint32_t window_begin = begin > padding ? begin - padding : 0;
        const uint32_t trailing = std::min(padding, UINT32_MAX - begin - length);
        next[binding.buffer].Remember({window_begin, begin + length + trailing - window_begin});
    }
    // The same ring can alternate between disjoint regions. Keep recent
    // windows behind this frame's strongest evidence, within the copy budget.
    for (auto& [id, windows] : next) {
        const auto& previous = g_large_cb_windows.at(id);
        for (size_t i = 0; i < previous.count; ++i) windows.Remember(previous.ranges[i]);
    }
    g_large_cb_windows.swap(next);
}

CaptureWindows CameraWindows(Id id)
{
    std::lock_guard<ModelMutex> l(g_mu);
    const auto it = g_large_cb_windows.find(id);
    if (it != g_large_cb_windows.end()) return it->second;
    if (g_large_cb_windows.size() < 64) g_large_cb_windows.try_emplace(id);
    return {};
}

const CameraUpload* UploadFrom(const CameraUploads& uploads, uint32_t version, uint32_t first, uint32_t count);
const CameraUpload* UploadForDraw(Id id, uint32_t first, uint32_t count)
{
    const auto found = g_cb_latest.find(id);
    if (found == g_cb_latest.end()) return nullptr;
    return UploadFrom(found->second, g_model.CbVersion(id), first, count);
}

const CameraUpload* UploadFrom(const CameraUploads& uploads, uint32_t version, uint32_t first, uint32_t count)
{
    if (uploads.primary.version != version) return nullptr;
    if (!uploads.primary.windowed) return &uploads.primary;
    size_t start = 0, length = 0;
    if (UploadRange(uploads.primary, first, count, start, length)) return &uploads.primary;
    for (const auto& upload : uploads.additional)
        if (UploadRange(upload, first, count, start, length)) return &upload;
    return &uploads.primary; // retains provenance for diagnostics, but range admission will reject it
}

bool SplitCamera(uint32_t w, uint32_t h, CameraPick& pick, const CameraUpload*& upload,
                 uint64_t& version, std::optional<CameraFacts::RelativePose>& pose)
{
    // VARIANT: camera/relative (the rule itself is providers/camera/relative_camera.hpp)
    auto chosen = g_split_votes.cend();
    camera::Matrix vp{};
    const SplitVerdict verdict = ChooseSplitCamera(
        g_rel_layout, g_split_votes, [](const SplitVote& vote) { return vote.draws; }, w, h,
        g_model.SceneDrawsThisFrame(), chosen, vp);
    if (chosen != g_split_votes.cend()) pick.vp = vp;
    switch (verdict) {
    case SplitVerdict::Chosen: break;
    case SplitVerdict::NoVotes: ++g_stats.split_no_votes; break;
    case SplitVerdict::NoProjection: ++g_stats.split_no_projection; break;
    case SplitVerdict::FewDraws: ++g_stats.split_few_draws; break;
    case SplitVerdict::NoMajority: ++g_stats.split_no_majority; break;
    case SplitVerdict::SmallShare: ++g_stats.split_small_share; break;
    }
    if (verdict != SplitVerdict::Chosen) return false;
    const SplitKey* best_key = &chosen->first;
    const SplitVote* best = &chosen->second;
    const auto& b = best->projection;
    pose = CameraFacts::RelativePose{pick.vp, {best_key->second[0], best_key->second[1], best_key->second[2]}};
    pick.found = pick.camera_relative = true;
    pick.reversed = g_rel_layout.reversed;
    pick.raster_jitter_qualified = false;
    g_camera = pick;
    g_model.SetCamera(b.buffer, b.slot);
    g_camera_first = b.first;
    g_camera_num = b.count;
    g_split_world = best->world_buffer;
    upload = &best->projection_upload;
    version = b.version;
    return true;
}

// VARIANT: camera/no-inverse
// The game uploads no inverse beside its camera, so the inverse-pair rule can never find it. The
// shared rules (providers/camera/camera_admission.hpp, the same ones the DX12 host uses) admit a
// view-projection that continues the last main camera, or one that keeps its place and moves like
// one camera over consecutive scene frames. Only the list of bound ranges is DX11's own.
// The ranges this scene's draws bound, as the shared camera rules take them (best-ranked first).
void SceneBlocks(const std::vector<FrameModel::CameraBinding>& bindings, std::vector<camera::AdmissionBlock>& blocks,
                 std::vector<size_t>& source, std::vector<const CameraUpload*>& uploads)
{
    for (size_t i = 0; i < bindings.size() && blocks.size() < camera::NoInverseCamera::kMaxBlocks; ++i) {
        const auto& b = bindings[i];
        const auto it = g_scene_uploads.find({b.buffer, b.slot, b.first, b.count});
        if (it == g_scene_uploads.end() || it->second.version != b.version || !it->second.bytes) continue;
        size_t start = 0, length = 0;
        if (!UploadRange(it->second, b.first, b.count, start, length)) continue;
        camera::AdmissionBlock block;
        // The place as the shaders see it: stage and slot, and the bound range. Never the buffer.
        block.slot.binding = static_cast<uint64_t>(b.slot);
        block.slot.range = (uint64_t(b.first) << 32) | b.count;
        block.slot.size = length;
        block.bytes = it->second.bytes->data() + start;
        block.size = length;
        blocks.push_back(block);
        source.push_back(i);
        uploads.push_back(&it->second);
    }
}
bool AdmitWithoutInverse(const std::vector<FrameModel::CameraBinding>& bindings, uint32_t w, uint32_t h, CameraPick* out,
                         const CameraUpload** upload_out, uint64_t* version_out, PoseCheck& result)
{
    std::vector<camera::AdmissionBlock> blocks;
    std::vector<size_t> source;                       // blocks[i] came from bindings[source[i]]
    std::vector<const CameraUpload*> uploads; // ... and these kept bytes
    SceneBlocks(bindings, blocks, source, uploads);
    const camera::Admission a = g_no_inverse.Admit(blocks, w, h, g_frame);
    if (a.how == camera::Admitted::None) {
        switch (a.why) {
        case camera::NotAdmitted::Admitted: break;
        case camera::NotAdmitted::PositionGame: ++g_stats.start_position_game; break;
        case camera::NotAdmitted::NoCandidate: ++g_stats.start_no_candidate; break;
        case camera::NotAdmitted::InverseGame: ++g_stats.start_inverse_game; break;
        case camera::NotAdmitted::Waiting: ++g_stats.start_waiting; break;
        }
        return false;
    }
    const auto& b = bindings[source[a.block]];
    CameraPick pick;
    pick.found = pick.derived_inverse = true;
    pick.offset = a.candidate.byte_offset; // inside the bound range, as CheckLearned re-reads it
    pick.layout = a.candidate.layout;
    pick.vp = a.candidate.matrix;
    pick.reversed = a.candidate.reversed;
    result = a.how == camera::Admitted::Started ? PoseCheck::Started : PoseCheck::Continued;
    g_camera = pick;
    g_model.SetCamera(b.buffer, b.slot);
    g_camera_first = b.first;
    g_camera_num = b.count;
    *out = pick;
    *upload_out = uploads[a.block];
    *version_out = b.version;
    return true;
}

// The camera for this frame (under g_mu): the learned block re-read, else a search of the candidates.
bool CameraSearch(CameraPick* out, const CameraUpload** upload_out, uint64_t* version_out,
                  PoseCheck& result, std::optional<CameraFacts::RelativePose>& split_pose)
{
    g_cam_at_learned = g_cam_twin_look = false;
    const Selection& s = g_model.Current();
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : s.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : s.color_info.height;
    // Prefer the stable split source when viewport jitter owns raster positioning.
    const auto split = [&] {
        if (g_derive_down) return false; // native11/camera-derive-standdown: no votes were taken this frame
        if (!SplitCamera(w, h, *out, *upload_out, *version_out, split_pose)) return false;
        result = PoseCheck::Native;
        g_split_won = true;
        return true;
    };
    const bool viewport = g_vpj_route.load(std::memory_order_relaxed);
    if (viewport && split()) return true;
    auto bindings = g_model.SceneCameraBindings();
    // Best-ranked first: the ranges most scene draws read.
    std::stable_sort(bindings.begin(), bindings.end(), [](const auto& l, const auto& r) { return l.draws > r.draws; });
    // Prefer the learned place, but never substitute its last frame's bytes.
    // VARIANT: camera/learned-place (the rule is providers/camera/camera_admission.hpp)
    std::vector<camera::BoundRange> ranges;
    ranges.reserve(bindings.size());
    for (const auto& b : bindings) ranges.push_back({b.buffer, b.slot, b.first, b.count, b.draws});
    const int learned_index = camera::LearnedRange(ranges, s.camera_cb, s.camera_slot, g_camera_first, g_camera_num);
    uint32_t learned_first = 0, learned_count = 0;
    Id learned_buffer = 0;
    int learned_slot = -1;
    if (learned_index >= 0) {
        const auto& b = bindings[static_cast<size_t>(learned_index)];
        learned_buffer = b.buffer; learned_slot = b.slot; learned_first = b.first; learned_count = b.count;
    }
    const auto is_learned = [&](const auto& b) {
        return learned_index >= 0 && b.buffer == learned_buffer && b.slot == learned_slot &&
               b.first == learned_first && b.count == learned_count;
    };
    std::stable_partition(bindings.begin(), bindings.end(), is_learned);
    // VARIANT: camera/one-block-one-name
    // Games bind the block that holds the camera to the vertex and to the pixel stage. Where every frame fills another buffer
    // there is no learned range, and which of the two slots is looked at first changes from frame to frame; taken for two
    // cameras, each change dropped the camera's motion for a frame (half of the frames in one game's log). The same matrix is
    // one camera: it keeps the slot it was last read from while it is bound there too, as the same block or as a copy.
    struct Found { CameraPick pick; const FrameModel::CameraBinding* binding; const CameraUpload* upload; PoseCheck check; };
    const int last_slot = s.camera_slot;
    const auto same_block = [](const FrameModel::CameraBinding& l, const FrameModel::CameraBinding& r) {
        return l.buffer == r.buffer && l.first == r.first && l.count == r.count && l.version == r.version;
    };
    const auto named = [&](Found f) {
        const auto matrix = [&](const FrameModel::CameraBinding& b, const CameraUpload& upload) -> const uint8_t* {
            size_t start = 0, length = 0;
            return UploadRange(upload, b.first, b.count, start, length) && f.pick.offset + 64 <= length ? upload.bytes->data() + start + f.pick.offset : nullptr;
        };
        if (f.binding->slot == last_slot) return f;
        for (const auto& o : bindings) {
            if (o.slot != last_slot || o.count != f.binding->count) continue;
            const auto it = g_scene_uploads.find({o.buffer, o.slot, o.first, o.count});
            const bool kept = it != g_scene_uploads.end() && it->second.version == o.version && it->second.bytes;
            if (!same_block(o, *f.binding)) {
                if (f.pick.camera_relative) continue; // its matrix alone does not name it
                const uint8_t* const here = matrix(*f.binding, *f.upload);
                const uint8_t* const there = kept ? matrix(o, it->second) : nullptr;
                if (!here || !there || std::memcmp(here, there, 64)) continue;
            }
            f.binding = &o;
            if (kept) f.upload = &it->second;
            break;
        }
        return f;
    };
    const auto accept = [&](const Found& found) {
        const Found f = named(found);
        const auto& at = *f.binding;
        g_cam_at_learned = is_learned(at);
        g_cam_twin_look = (f.check == PoseCheck::Generic || f.check == PoseCheck::NoInverse) && camera::IsCameraRelative(f.pick.vp);
        result = f.check;
        g_camera = f.pick;
        g_model.SetCamera(at.buffer, at.slot);
        g_camera_first = at.first;
        g_camera_num = at.count;
        *out = f.pick;
        *upload_out = f.upload;
        *version_out = at.version;
    };
    // VARIANT: camera/scene-pair-ranking
    // Always keep the verified split path and the positioned-twin search.
    // Compare up to four ordinary candidates, bounded even in draw-heavy games.
    const bool rank = viewport && CameraSetting() == CameraUse::Optional && g_rank_scene.load(std::memory_order_relaxed);
    std::array<Found,4> finalists{};
    std::array<camera::scene::Choice,4> choices{};
    unsigned n = 0, extra = 0;
    const bool discover = !g_camera.found || g_camera.withhold || g_frame % 60 == 0;
    const auto enter = [&](const Found& found) {
        const Found f = named(found);
        const auto& b = *f.binding;
        for (unsigned i = 0; i < n; ++i) if (finalists[i].binding == f.binding && finalists[i].pick.offset == f.pick.offset) return; // a copy of it
        finalists[n] = f;
        choices[n++] = {{static_cast<uint64_t>(b.slot), b.first, b.count, f.pick.offset}, f.pick.vp, b.draws,
                        is_learned(b) && g_camera.found && g_camera.offset == f.pick.offset};
    };
    std::optional<Found> relative_first;
    for (const auto& b : bindings) {
        if (std::any_of(finalists.begin(), finalists.begin() + n, [&](const Found& f) { return same_block(*f.binding, b); })) continue;
        if (n && (n == choices.size() || ++extra > 6)) break;
        const auto in_range = [&](const PairSlot& prior) {
            return prior.pick.found && prior.key.slot == static_cast<uint64_t>(b.slot) &&
                   prior.key.start == b.first && prior.key.count == b.count;
        };
        if (n && !discover && std::none_of(g_scene_pairs.begin(), g_scene_pairs.end(), in_range)) continue;
        const auto it = g_scene_uploads.find({b.buffer, b.slot, b.first, b.count});
        if (it == g_scene_uploads.end() || it->second.version != b.version || !it->second.bytes) continue;
        const auto& upload = it->second;
        size_t start = 0, length = 0;
        if (!UploadRange(upload, b.first, b.count, start, length)) continue;
        const std::vector<uint8_t> bound(upload.bytes->data() + start, upload.bytes->data() + start + length);
        PoseCheck check = PoseCheck::NoPacket;
        const CameraPick p = PickForScene(bound, g_camera, is_learned(b), w, h, g_frame + 1, check);
        if (!p.found) {
            if (!relative_first) result = std::max(result, check);
            continue;
        }
        if (rank && !relative_first && check == PoseCheck::Generic && !camera::IsCameraRelative(p.vp)) {
            enter({p, &b, &upload, check});
            // A different offset in the same binding can be the world view.
            if (n < choices.size() && bound.size() >= 256) {
                CameraPick other{};
                for (const auto& prior : g_scene_pairs)
                    if (in_range(prior) && prior.pick.offset != p.offset &&
                        CheckLearned(bound, prior.pick, &other)) break;
                if (!other.found && (discover || !is_learned(b)))
                    other = FindCamera(bound, g_frame + 1, w, h, p.offset);
                if (other.found && camera::scene::Fits(other.vp, w, h) && !camera::IsCameraRelative(other.vp))
                    enter({other, &b, &upload, check});
            }
            continue;
        }
        if (n) continue;
        // VARIANT: camera/positioned-twin (across ranges)
        // A game may upload its camera twice in different ranges: once with its position and once
        // relative to the camera. Which range most draws read changes with what is on screen, so
        // the first one found can flip between the two from frame to frame, and each flip looks
        // like a camera cut (p45020: 754 cuts in 55 s, history reset on two frames of every three).
        // A position-less camera found by the general rules is therefore kept aside while the rest
        // of the scene's ranges are looked through for the same camera with its position.
        const bool general = check == PoseCheck::Generic || check == PoseCheck::NoInverse;
        if (!relative_first && general && g_frame >= g_twin_wait_until && camera::IsCameraRelative(p.vp)) {
            relative_first = Found{p, &b, &upload, check};
            continue;
        }
        if (relative_first) {
            if (!camera::IsPositionedTwin(p.vp, relative_first->pick.vp)) continue;
            ++g_stats.twin_across_ranges;
        }
        accept(Found{p, &b, &upload, check});
        return true;
    }
    if (n) {
        const auto decision = g_scene_selector.Pick(camera::scene::Retired(true), g_scene_stream, g_frame, w, h, choices.data(), n);
        g_scene_pairs = {};
        for (unsigned i = 0; i < n; ++i) g_scene_pairs[i] = {choices[i].key, finalists[i].pick};
        auto winner = finalists[decision.index];
        winner.pick.withhold = decision.withhold;
        if (decision.withhold != g_camera.withhold || decision.index)
            na::eventlog::Emit("camera_scene_vote", "api=dx11 frame=%llu candidates=%u selected=%u sites=%u withheld=%d",
                               (unsigned long long)g_frame, n, decision.index, decision.sites, decision.withhold ? 1 : 0);
        accept(winner);
        return true;
    }
    if (relative_first) {
        // No range holds it with a position: the game has only the relative one. Not looked for
        // again for a while, so such a game pays for the wider search about once a second.
        g_twin_wait_until = g_frame + 64;
        accept(*relative_first);
        return true;
    }
    if (!viewport && split()) return true;
    if (AdmitWithoutInverse(bindings, w, h, out, upload_out, version_out, result)) return true;
    g_camera = {};
    g_model.SetCamera(0, -1);
    return false;
}
// VARIANT: camera/relative (learning where the two ranges sit)
// At the scene boundary. Runs only while the game lacks a camera position and the layout in use has
// given no vote for several scene frames, so a game whose layout works pays nothing here.
void LearnRelativeLayout(bool found, const CameraPick& cam)
{
    if (g_derive_down) return; // the votes stood down: their silence says nothing about the layout
    g_rel_silent = g_split_votes.empty() ? g_rel_silent + 1 : 0;
    if (g_rel_learner.armed()) {
        camera::RelativeLayout learned;
        if (g_rel_learner.Finish(g_model.SceneDrawsThisFrame(), learned)) {
            g_rel_layout = learned;
            g_rel_learned = true;
            g_rel_silent = 0;
            ++g_stats.relative_learned;
            na::eventlog::Emit("native11_relative",
                               "learned frame=%llu world{slot=%d places=%u at=%u,%u form=%d} projection{slot=%d size=%u at=%u copies=%u layout=%s reversed=%d}",
                               static_cast<unsigned long long>(g_frame), static_cast<int>(learned.world_binding), learned.witnesses,
                               learned.witness[0].offset, learned.witness[1].offset, static_cast<int>(learned.witness[0].form),
                               static_cast<int>(learned.projection_binding), learned.projection_size, learned.projection_offset,
                               learned.projection_copies, learned.projection_layout == camera::Layout::RowMajor ? "row" : "column",
                               learned.reversed ? 1 : 0);
        } else {
            ++g_stats.relative_learn_failed; // a projection, but no world range witnessed a position on enough draws
            g_rel_wait = 64;
        }
        return;
    }
    if (g_rel_wait) { --g_rel_wait; return; }
    const bool lacks_position = !found || (cam.derived_inverse && camera::IsCameraRelative(cam.vp));
    if (!lacks_position) return;
    if (g_rel_learned) {
        // A learned layout that stops giving votes: back to the seed first. It costs nothing to
        // try, and learning starts again from it if it stays silent too.
        if (g_rel_silent < 2) return;
        g_rel_layout = wwii::RelativeSeedLayout();
        g_rel_learned = false;
        g_rel_silent = 0;
        return;
    }
    if (g_rel_silent < 8) return;
    const Selection& s = g_model.Current();
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : s.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : s.color_info.height;
    std::vector<camera::AdmissionBlock> blocks;
    std::vector<size_t> source;
    std::vector<const CameraUpload*> uploads;
    SceneBlocks(g_model.SceneCameraBindings(), blocks, source, uploads);
    if (g_rel_learner.FindProjection(blocks, w, h)) return;
    g_rel_wait = 64; // not a camera-relative scene, or no block that says which matrix is this frame's
    if (g_rel_learner.ambiguous()) {
        ++g_stats.relative_ambiguous;
        na::eventlog::Emit("native11_relative", "projection_ambiguous frame=%llu: blocks hold several different camera-relative scene projections and none holds exactly one",
                           static_cast<unsigned long long>(g_frame));
    }
}

// VARIANT: camera11/held (when it applies)
// True when this frame's scene draws bound the held camera's buffer at that slot with at least one
// range that could not be read here. That is the only miss a held camera covers: the game drew
// with constants we could not see, at the place its camera comes from. A frame on which every such
// range was read and none gave a camera (contradicting positions, a matrix that does not fit the
// picture) is evidence, and stays a miss.
bool HeldCameraUnreadable(Id buffer, int slot)
{
    for (const auto& b : g_model.SceneCameraBindings()) {
        if (b.buffer != buffer || b.slot != slot) continue;
        const auto it = g_scene_uploads.find({b.buffer, b.slot, b.first, b.count});
        if (it == g_scene_uploads.end() || it->second.version != b.version || !it->second.bytes) return true;
        size_t start = 0, length = 0;
        if (!UploadRange(it->second, b.first, b.count, start, length)) return true;
    }
    return false;
}

bool CameraNow(CameraPick* out, const CameraUpload** upload_out, uint64_t* version_out,
               PoseCheck& result, std::optional<CameraFacts::RelativePose>& split_pose)
{
    const bool found = CameraSearch(out, upload_out, version_out, result, split_pose);
    LearnRelativeLayout(found, *out);
    if (!found) return false;
    // What the shared rules need to know about this game, whichever rule found the camera.
    if (out->camera_relative) g_no_inverse.PositionWitnessed(); // the game shows where the camera is
    g_no_inverse.Remember(out->vp, result == PoseCheck::Generic, g_frame);
    return true;
}

void CountPoseCheck(PoseCheck result)
{
    switch (result) {
    case PoseCheck::NoPacket: ++g_stats.pose_no_packet; break;
    case PoseCheck::Extent: ++g_stats.pose_extent; break;
    case PoseCheck::Repeat: ++g_stats.pose_repeat; break;
    case PoseCheck::Origin: ++g_stats.pose_origin; break;
    case PoseCheck::Shape: ++g_stats.pose_shape; break;
    case PoseCheck::Native: ++g_stats.pose_native; break;
    case PoseCheck::Legacy: ++g_stats.pose_legacy; break;
    case PoseCheck::Generic: ++g_stats.pose_generic; break;
    case PoseCheck::NoInverse: ++g_stats.pose_no_inverse; break;
    case PoseCheck::Started: ++g_stats.pose_started; break;
    case PoseCheck::Continued: ++g_stats.pose_continued; break;
    }
}

// Diagnostics for a camera miss (under g_mu), at most every 5 s: what the scene draws read and why
// each candidate was turned down, so one run names the failing link.
// One summary event, plus one event per candidate with the first 1 KB of its bound bytes in hex
// for the first four rounds and then once a minute (offline match against the WWII layouts).
uint64_t g_cam_diag_tick = 0;
uint32_t g_cam_diag_rounds = 0;
void DiagnoseCameraMiss()
{
    const uint64_t now = GetTickCount64();
    if (g_cam_diag_tick && now - g_cam_diag_tick < 5000) return;
    g_cam_diag_tick = now;
    const bool dump = g_cam_diag_rounds < 4 || g_cam_diag_rounds % 12 == 0;
    ++g_cam_diag_rounds;
    const Selection& s = g_model.Current();
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : s.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : s.color_info.height;
    const auto cands = g_model.SceneCameraBindings();
    na::eventlog::Emit("native11_cam",
                       "frame=%llu colour=%ux%u fmt=%u depth=%ux%u fmt=%u scene_vp=%.0fx%.0f+%.0f+%.0f decode_wh=%ux%u scene_draws=%u "
                       "cb_bindings=%zu ranked=%zu searched=%zu kept_buffers=%zu draw_snapshots=%zu learned_cb=%d large_mapped_buffers=%zu",
                       static_cast<unsigned long long>(g_frame), s.color_info.width, s.color_info.height, s.color_info.format,
                       s.depth_info.width, s.depth_info.height, s.depth_info.format, g_scene_vp_w, g_scene_vp_h, g_scene_vp_x,
                       g_scene_vp_y, w, h, g_model.SceneDrawsThisFrame(), g_model.CbSceneBindings(), g_model.RankedCandidates(),
                       cands.size(), g_cb_latest.size(), g_scene_uploads.size(), s.camera_cb ? 1 : 0, g_large_cb_windows.size());
    int rank = 0;
    for (const auto& c : cands) {
        if (++rank > 12) break;
        const uint32_t first = c.first, count = c.count, draws = c.draws, versions = 1;
        const uint32_t version = c.version;
        const bool used = true;
        const auto latest = g_cb_latest.find(c.buffer);
        const size_t kept = latest == g_cb_latest.end() ? 0 : (latest->second.primary.bytes ? latest->second.primary.bytes->size() : 0);
        const uint32_t latest_version = latest == g_cb_latest.end() ? 0 : latest->second.primary.version;
        const CameraUpload* upload = nullptr;
        const char* source = "no_draw_snapshot";
        const auto snap = g_scene_uploads.find({c.buffer, c.slot, c.first, c.count});
        if (snap != g_scene_uploads.end() && snap->second.version == version && snap->second.bytes) {
            upload = &snap->second; source = "scene_draw";
        }
        const char* why = "-";
        const char* generic = "-";
        size_t bound_len = 0;
        std::vector<uint8_t> bound;
        if (upload) {
            size_t start = 0, length = 0;
            if (UploadRange(*upload, first, count, start, length))
                bound.assign(upload->bytes->data() + start, upload->bytes->data() + start + length);
            bound_len = bound.size();
            if (bound.empty()) why = "range_outside_kept_bytes";
            else {
                wwii::SceneCamera scene;
                wwii::DecodeSceneCamera(bound, static_cast<uint32_t>(bound.size()), w, h, scene, &why);
                const CameraPick p = FindCamera(bound, g_frame + 1);
                generic = p.found ? "vp+inverse" : "none";
            }
        }
        const int stage_ps = c.slot >= kPsCbBase;
        na::eventlog::Emit("native11_cam",
                           "cand=%d cb=%llx stage=%s slot=%d draws=%u versions=%u used=%d bind_first=%u bind_count=%u kept=%zu "
                           "version=%u latest_version=%u bytes=%s bound=%zu wwii_decode=%s generic=%s captured_first=%u",
                           rank, static_cast<unsigned long long>(c.buffer), stage_ps ? "ps" : "vs",
                           stage_ps ? c.slot - kPsCbBase : c.slot, draws, versions, used ? 1 : 0, first, count, kept, version,
                           latest_version, source, bound_len, why, generic, upload ? upload->first_constant : 0u);
        if (dump && !bound.empty()) {
            static const char hex[] = "0123456789abcdef";
            const size_t n = (std::min)(bound.size(), size_t(1024));
            std::string text(n * 2, '0');
            for (size_t i = 0; i < n; ++i) { text[2 * i] = hex[bound[i] >> 4]; text[2 * i + 1] = hex[bound[i] & 15]; }
            na::eventlog::Emit("native11_cam_bytes", "cand=%d cb=%llx len=%zu hex=%s", rank,
                               static_cast<unsigned long long>(c.buffer), bound.size(), text.c_str());
        }
    }
}

// Hands this frame's scene to the consumer, before the game's first read of the scene colour (or
// before the list / HUD draw that holds it). Under g_mu (`lk`), on the immediate context's thread,
// before the read is forwarded. g_mu is let go during the callback so the game's other threads never
// wait behind it; the facts handed over are copies or references we hold.
void ReadWorldProbe(ID3D11DeviceContext* c, WorldProbe& probe)
{
    Inside own;
    uint64_t tag = 0;
    referee::WorldGrid cells;
    if (!probe.Poll(c, tag, cells)) return;
    using V = referee::WorldCheck::Verdict;

    const V verdict = g_route.check.Sampled(tag, cells, GetTickCount64());
    if (verdict == V::None) return;
    if (g_route.check.WithdrewChoice())
        referee_ledger::WorldInquiry(g_route.check, false, "choice withdrawn", "the delivered world failed its comparison");
    if (verdict == V::Passed) {
        g_route.steady_frame = g_frame;
        referee_ledger::WorldInquiry(g_route.check, false, "settled", "the world matched its reference pictures");
    } else if (verdict == V::NextInputs) {
        referee_ledger::WorldInquiry(g_route.check, false, "check chosen", "try the next remaining input recipe with the same comparison");
    }

    na::eventlog::Emit("native11_world_check", "frame=%llu verdict=%s inputs=%s differs=%.3f moved=%.3f looks=%u",
        (unsigned long long)g_frame,
        verdict == V::Passed ? (g_route.check.Coarse() ? "right(coarse comparison, view moving)" : "right") :
        verdict == V::Inconclusive ? "waiting-for-comparable-pictures" :
        verdict == V::Retry ? "look-again" : verdict == V::NextInputs ? "wrong:next-inputs" : "wrong:every-way",
        referee::Name(g_route.check.Inputs()), g_route.check.LastFraction(), g_route.check.LastMotion(), g_route.check.Looks());
}

// ---- Where one whole frame's graphics time goes (native11/gpu_frame_split.hpp; log only) ----------------
struct FrameSplit {
    gpu_split::Split split;
    std::atomic<bool> on{true};
    bool handed = false;               // this frame's scene has been handed over
    uint64_t next_tick = 0, frame = 0; // Present only, under g_mu
    uint32_t level = 0, seen_level = ~0u, runs = 0, width = 0, height = 0;
    ID3D11Device* device = nullptr;    // identity only: queries belong to it
} g_split;
constexpr uint32_t kSplitRuns = 120;       // frames timed in one run of the game
constexpr uint64_t kSplitFirstMs = 8000;   // after the scene is first known, and after the level changes
constexpr uint64_t kSplitApartMs = 10000;
// native11_cpu_frame_split: one line every 10 s, from the totals since the line before.
struct CpuSplitMark {
    uint64_t tick = 0, present = 0, frame = 0, frames = 0, driver = 0, ours = 0, camera = 0, timed = 0;
    uint64_t calls[uint32_t(CallKind::Count)]{}, ticks[uint32_t(CallKind::Count)]{};
} g_cpu_mark;

gpu_split::Part SplitPartOf(const Ctx* x)
{
    using gpu_split::Part;
    if (g_split.handed) return Part::AfterDraws;
    const Id depth = g_sel_depth.load(std::memory_order_relaxed), second = g_sel_depth2.load(std::memory_order_relaxed);
    const bool scene_depth = x->depth && (x->depth == depth || (second && x->depth == second));
    if (!x->rt0) return scene_depth ? Part::SceneDepth : Part::Shadow;
    if (x->depth && !scene_depth) return Part::Shadow;
    if (x->coarse_rate || (!g_coarse.load(std::memory_order_relaxed) && x->vpj_want)) return Part::Scene;
    if (!x->depth_test && x->draw_vertices && x->draw_vertices <= kFullScreenPassVertices) return Part::Screen;
    if (x->rt_count > 1) return Part::SeveralTargets;
    if (x->rt0 != g_sel_color.load(std::memory_order_relaxed)) return Part::OtherTarget;
    return x->depth_test ? Part::OtherScene : Part::NoDepthTest;
}
void SplitMark(ID3D11DeviceContext* c, gpu_split::Part part)
{
    Inside in;
    g_split.split.Mark(c, part);
}
void SplitCompute(ID3D11DeviceContext* c)
{
    if (!g_split.split.Active() || t_inside) return;
    if (const Ctx* x = Get(c); x && !x->deferred) SplitMark(c, g_split.handed ? gpu_split::Part::AfterCompute : gpu_split::Part::Compute);
}
// At the game's Present, before anything of ours: the timed frame ends, or an earlier one is read.
void SplitPresent(ID3D11Device* device)
{
    auto& s = g_split;
    if (s.device != device) { s.split.Forget(); s.device = device; }
    if (s.split.Idle()) return;
    Inside in;
    ComPtr<ID3D11DeviceContext> c;
    device->GetImmediateContext(&c);
    if (s.split.Active()) { s.split.End(c.Get()); return; }
    gpu_split::Split::Result r;
    if (!s.split.Poll(c.Get(), r)) return;
    if (r.failed) {
        na::eventlog::Emit("native11_gpu_frame_split", "frame=%llu not measured why=\"%s\"", static_cast<unsigned long long>(s.frame), r.failed);
        return;
    }
    na::eventlog::Emit("native11_gpu_frame_split",
        "frame=%llu block_rate=%u scene=%ux%u whole_ms=%.3f frame_apart_ms=%.3f marks=%u %s "
        "why=\"the parts add up to the card's whole frame; scene_in_blocks is what the level makes cheaper (at DLAA: what it would), "
        "other_target, no_depth_test, several_targets and other_scene are scene work still shaded per pixel, by reason; many corners and few pixels "
        "means geometry, which no level changes; a part also holds the copies, clears and idle moments that follow it\"",
        static_cast<unsigned long long>(s.frame), s.level, s.width, s.height, r.whole_ms, r.apart_ms, r.marks, gpu_split::Describe(r).c_str());
    const auto m = [](uint64_t v) { return double(v) / 1e6; };
    na::eventlog::Emit("native11_pipeline_stats",
        "frame=%llu block_rate=%u scene=%ux%u whole{ia_vertices_m=%.3f ia_primitives_m=%.3f vs_m=%.3f ps_m=%.3f clip_in_m=%.3f clip_out_m=%.3f cs_m=%.3f} "
        "scene_in_blocks{ia_vertices_m=%.3f ia_primitives_m=%.3f vs_m=%.3f ps_m=%.3f clip_in_m=%.3f clip_out_m=%.3f} "
        "why=\"the card's own counters (D3D11 pipeline statistics) over the same timed frame as native11_gpu_frame_split; vs below ia_vertices "
        "means vertices reused from the card's cache; clip_out well below clip_in means most triangles are thrown away before any pixel\"",
        static_cast<unsigned long long>(s.frame), s.level, s.width, s.height, m(r.counters.ia_vertices), m(r.counters.ia_primitives), m(r.counters.vs),
        m(r.counters.ps), m(r.counters.c_invocations), m(r.counters.c_primitives), m(r.counters.cs), m(r.scene.ia_vertices), m(r.scene.ia_primitives),
        m(r.scene.vs), m(r.scene.ps), m(r.scene.c_invocations), m(r.scene.c_primitives));
}
// Every 10 s: where the game's Present thread spends a frame, from the totals since the last line.
void CpuSplitLine()
{
    auto& k = g_cpu_mark;
    const uint64_t now = GetTickCount64();
    if (!k.tick) { k.tick = now; return; }
    if (now - k.tick < kSplitApartMs) return;
    const double tsc_ms = TscPerMs();
    const uint64_t present = g_cpu_present_tsc.load(), frame = g_cpu_frame_tsc.load(), frames = g_cpu_frames.load();
    const uint64_t driver = g_tsc_draw_driver.load(), ours = g_tsc_draw_ours.load(), camera = g_tsc_camera.load(), timed = g_timed_frames.load();
    if (tsc_ms > 0 && frames > k.frames && timed > k.timed) {
        const double n = double(frames - k.frames), nt = double(timed - k.timed);
        const double frame_ms = double(frame - k.frame) / tsc_ms / n, present_ms = double(present - k.present) / tsc_ms / n;
        const double driver_ms = double(driver - k.driver) / tsc_ms / nt, ours_ms = double(ours - k.ours) / tsc_ms / nt;
        const double camera_ms = double(camera - k.camera) / tsc_ms / nt;
        const double rest = frame_ms - present_ms - driver_ms - ours_ms - camera_ms;
        char other[320];
        double other_ms = 0;
        for (uint32_t i = 0, at = 0; i < std::size(k.calls); ++i) {
            const double kind_ms = double(g_call_totals[i].ticks.load(std::memory_order_relaxed) - k.ticks[i]) / tsc_ms / nt;
            other_ms += kind_ms;
            const int w = std::snprintf(other + at, sizeof other - at, "%s%s=%.0f/%.3f", i ? " " : "", kCallNames[i],
                                        double(g_call_totals[i].calls.load(std::memory_order_relaxed) - k.calls[i]) / nt, kind_ms);
            if (w > 0) at = (std::min)(at + uint32_t(w), uint32_t(sizeof other) - 1);
        }
        na::eventlog::Emit("native11_cpu_frame_split",
            "block_rate=%u scene=%ux%u frames=%llu frame_ms=%.3f fps=%.1f in_present_ms=%.3f draw_calls_driver_ms=%.3f our_draw_hooks_ms=%.3f "
            "our_camera_ms=%.3f game_and_other_calls_ms=%.3f our_other_hooks_ms=%.3f other_calls{%s} timed_frames=%llu present_clock=%s proxy_frames=%llu "
            "why=\"the game's Present thread per frame, averaged over the last 10 s: frame_ms and in_present_ms (blocked inside the real Present) "
            "from every frame; draw_calls_driver_ms (inside the game's draw calls), our_draw_hooks_ms and our_camera_ms from one frame in eight; "
            "game_and_other_calls_ms is the rest: the game's own work plus every non-draw D3D11 call (state, Map, copies) and our hooks on them; "
            "our_other_hooks_ms is our work in front of those calls and other_calls{kind=calls a frame/ms} its parts, from the same frames "
            "(uploads hold the camera's part too while a camera is looked for)\"",
            g_coarse.load(std::memory_order_relaxed), g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(frames - k.frames), frame_ms, frame_ms > 0 ? 1000.0 / frame_ms : 0.0, present_ms, driver_ms, ours_ms,
            camera_ms, rest, other_ms, other, static_cast<unsigned long long>(timed - k.timed),
            g_proxy_clock_frames.load(std::memory_order_relaxed) ? "dx11_proxy_overlay" : "present_hook",
            static_cast<unsigned long long>(g_proxy_clock_frames.load(std::memory_order_relaxed)));
    }
    k = {now, present, frame, frames, driver, ours, camera, timed, {}, {}};
    for (uint32_t i = 0; i < std::size(k.calls); ++i) {
        k.calls[i] = g_call_totals[i].calls.load(std::memory_order_relaxed);
        k.ticks[i] = g_call_totals[i].ticks.load(std::memory_order_relaxed);
    }
}
// At the end of the same Present: maybe time the next frame.
void SplitFrame(ID3D11Device* device, bool scene_known)
{
    auto& s = g_split;
    s.handed = false;
    if (s.on.load(std::memory_order_relaxed) && scene_known) CpuSplitLine();
    if (!s.on.load(std::memory_order_relaxed) || !scene_known || s.runs >= kSplitRuns || !s.split.Idle()) return;
    const uint64_t now = GetTickCount64();
    const uint32_t level = g_coarse.load(std::memory_order_relaxed);
    if (level != s.seen_level) { s.seen_level = level; s.next_tick = now + kSplitFirstMs; return; }
    if (now < s.next_tick) return;
    s.next_tick = now + kSplitApartMs;
    ++s.runs;
    s.frame = g_frame;
    s.level = level;
    s.width = g_sel_depth_w.load(std::memory_order_relaxed);
    s.height = g_sel_depth_h.load(std::memory_order_relaxed);
    Inside in;
    ComPtr<ID3D11DeviceContext> c;
    device->GetImmediateContext(&c);
    if (!s.split.Begin(device, c.Get()))
        na::eventlog::Emit("native11_gpu_frame_split", "frame=%llu not measured why=\"the graphics card gave no timestamp queries\"", static_cast<unsigned long long>(s.frame));
}

// The game's own temporal anti-aliasing, observed only (core/temporal_aa.hpp): nothing here changes what the
// game or NeuralAlias draws. In a window of consecutive traced frames, every draw that can be a pass over the screen
// (core MayBePass, DrawRun) and every dispatch of the immediate context is recorded with the pictures it reads and
// writes, every copy with its source and destination, and every other draw only by the target it writes. Deferred
// contexts are counted as unseen. The constant blocks of the scene draws (g_taa_blocks) are searched for a jittered and
// an unjittered matrix of the same camera.
std::mutex g_taa_m; // after g_mu when both are taken
na::taa::FrameRecord g_taa_rec;
na::taa::TemporalPasses g_taa_passes;
na::taa::GameShift g_taa_shift;
na::taa::Schedule g_taa_schedule{4};
std::atomic<bool> g_taa_tracing{false};
uint64_t g_taa_frame = 0;
uint64_t g_taa_said_key = 0;
uint32_t g_taa_said = 0;
std::vector<na::taa::MatrixSpot> g_taa_spots;
constexpr uint64_t kTaaViewportPlace = 1; // the game's scene viewport, given to the number search as if it were a buffer
uint64_t g_taa_camera_reads = 0, g_taa_camera_us = 0, g_taa_camera_us_max = 0; // the camera search's own cost
uint64_t g_taa_camera_frame = 0; // the last frame whose camera bytes were searched (g_mu)
// The constant blocks the search looks at, seen as the game writes them. Its own, not the camera search's records: that
// one may be narrowed to one buffer, asleep or off.
std::mutex g_taa_blocks_m; // a leaf: no other lock is taken while it is held
na::taa::BlockWatch g_taa_blocks;
std::vector<na::taa::Block> g_taa_blocks_read; // g_mu

// DLAA working with the game's own TAA (core/temporal_aa.hpp Way: under it, over it or in its place; the game keeps its
// history and its own sample shift). No switch: engaged by itself whenever the game's sample shift is known, decided at
// Present for the next frame. All g_mu, except g_taa_way (also read by the draw hooks) and the thread_local marks.
na::taa::RouteOne g_taa_route;
na::taa::RoutePlan g_taa_plan;
na::taa::PictureBook g_taa_book;       // what the pictures of the game's temporal passes were found to hold
na::taa::CameraShiftCheck g_taa_cam_check;
std::atomic<uint8_t> g_taa_way{0};     // g_taa_plan.way, for this frame
std::atomic<uint32_t> g_taa_share{0};  // what TaaOwnSample answers from: the way | the game's shift is known << 8 | the picture is the pass's own << 9 | its cycle << 16
uint64_t g_taa_finished_by = 0;        // the pass whose own output DLAA was given (SampleAsk::finished), until another is found
na::taa::ShiftForecast g_taa_forecast; // of the game's shift, for our own sample
na::taa::FillReport g_taa_fill;        // what the log says of it
struct TaaOwnPlan {                    // the sample chosen last with it, for the frame `frame` (as g_taa_frame counts)
    uint64_t frame = 0;
    float x = 0.f, y = 0.f;
    double game[2] = {0, 0};
    bool fills = false;
} g_taa_own;
uint64_t g_taa_shift_state = 0;        // what was known of the game's shift when the route was chosen: chosen again when that changes
bool g_taa_pass_known = false;         // the last window saw a pass that blends the game's frames
bool g_taa_off = false;                // DLAA is switched off, and all of this rests (TaaRest)
na::taa::RouteLedger g_taa_ledger;     // the books, the same as DX12's (core/temporal_aa.hpp)
na::taa::RouteNotice g_taa_notice;     // the two pop-ups, the same as DX12's
na::taa::RefereeFloor g_taa_floor;     // taking the pass's place is a change of the picture: the Referee allows, keeps or takes it back
bool g_taa_book_changed = false;       // a comparison was settled: the route is chosen again at Present
uint64_t g_taa_dlaa_frame = 0;         // the last frame DLAA delivered any way
bool g_taa_frame_written = false;      // DLAA's picture went into the pass's output on this frame
bool g_taa_frame_covered = false;      // over what the pass wrote (it ran)
bool g_taa_frame_under = false;        // or into the scene picture before the pass, told the game's shift
bool g_taa_scene_ready = false;        // the scene picture was drawn on this frame when the pass came (or the frame ended)
std::atomic<bool> g_taa_replaced{false}; // the pass was left out (set at the operation itself, read at Present)
uint64_t g_taa_last_qpc = 0; // the last present, for the real frame interval (the five-FPS limit)
// For the menu (its own leaf lock: the menu never takes g_mu): what DLAA does about the game's TAA, set at each present.
std::mutex g_taa_status_m;
na::taa::RouteStatus g_taa_status;
// The game's temporal pass as bound when DLAA is put in or over its place: Fire takes everything from here.
struct TaaPlace {
    ComPtr<ID3D11Resource> out[na::taa::PictureCheck::kMaxSlots]; // DLAA's picture goes into the first, then is copied to the others
    uint32_t outs = 0, out_format = 0;
    uint32_t x = 0, y = 0, w = 0, h = 0; // the part of the output the pass writes
    ComPtr<ID3D11Resource> input;        // the picture it blends
    uint32_t in_format = 0;
    bool input_is_scene = true, cover = false;
};
thread_local TaaPlace* t_taa_place = nullptr; // this Fire is at the game's temporal pass
thread_local bool t_taa_delivered = false;    // and DLAA's picture went into its output
// The pass's shader while there is something to do at it (a way in its place, its pictures to be compared), for the
// draw and dispatch hooks: the low 40 bits are the shader object's address, so other shaders are told apart for nothing.
std::atomic<uint64_t> g_taa_pass_ps{0}, g_taa_pass_cs{0};
bool TaaMaybe(const std::atomic<uint64_t>& pass, const void* shader)
{
    const uint64_t id = pass.load(std::memory_order_relaxed);
    return id && ((id ^ reinterpret_cast<uint64_t>(shader)) & ((uint64_t(1) << 40) - 1)) == 0;
}
// g_mu held, this frame: the operations of the pass seen so far, and whether the scene was handed over at it. A frame
// with neither delivery nor refusal says which of these it lacked (the window line's last_no_handover).
uint32_t g_taa_parts_seen = 0;
bool g_taa_pass_read = false, g_taa_pass_fired = false;
// Small boxes of the game's pictures on their way back from the graphics card (core/temporal_aa_pictures.hpp): of a
// temporal pass, to see that it holds the picture, or of the scene picture, to measure how far it moved. Only while there
// is something to find out; read when ready, never waited for.
struct TaaBoxes {
    ComPtr<ID3D11Texture2D> copy;
    DXGI_FORMAT made = DXGI_FORMAT_UNKNOWN;
    uint32_t format = 0, w = 0, h = 0; // of the picture; w 0: not taken
};
struct TaaShot {
    enum class Of : uint8_t { Nothing, Pass, Scene } of = Of::Nothing;
    uint64_t frame = 0, key = 0;
    double ours[2] = {0, 0};
    TaaBoxes input, scene, out[na::taa::PictureCheck::kMaxSlots];
};
std::array<TaaShot, 8> g_taa_shots;
na::taa::PictureCheck g_taa_check;
// While DLAA goes in or over the pass's place, the scene is handed over only there: every other hand-over waits. A
// frame whose pass never comes gets no DLAA, and after a few of those DLAA goes back to the ordinary hand-over.
bool TaaHoldsHandover() { return g_taa_way.load(std::memory_order_relaxed) >= uint8_t(na::taa::Way::Cover); }

uint64_t TaaShaderId(ID3D11DeviceChild* shader)
{
    // Pointer and lifetime id together: a shader created at a freed shader's address is another shader.
    return shader ? (reinterpret_cast<uint64_t>(shader) ^ (IncarnationOf(shader) << 40)) : 0;
}
// How many unordered views compute can bind on `c`'s device (64 from feature level 11.1, else 8).
UINT TaaUavSlots(ID3D11DeviceContext* c)
{
    ComPtr<ID3D11Device> d;
    c->GetDevice(&d);
    return d && d->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
}
na::taa::Surface TaaSurface(ID3D11Resource* r, uint32_t view_format, char binding)
{
    na::taa::Surface s;
    if (!r) return s;
    const ResourceInfo i = InfoOf(r, false);
    s.id = uint64_t(IdOf(r));
    s.w = i.width;
    s.h = i.height;
    s.format = view_format ? view_format : i.format;
    s.binding = binding;
    return s;
}
na::taa::Surface TaaSurface(ID3D11ShaderResourceView* v)
{
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    v->GetDesc(&d);
    const auto s = TaaSurface(r, uint32_t(d.Format), 's');
    if (r) r->Release();
    return s;
}
na::taa::Surface TaaSurface(ID3D11RenderTargetView* v)
{
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    v->GetDesc(&d);
    const auto s = TaaSurface(r, uint32_t(d.Format), 'r');
    if (r) r->Release();
    return s;
}
na::taa::Surface TaaSurface(ID3D11UnorderedAccessView* v)
{
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
    v->GetDesc(&d);
    const auto s = TaaSurface(r, uint32_t(d.Format), 'u');
    if (r) r->Release();
    return s;
}
// The pictures and buffers the bound operation writes, in the order the trace records them and the shared rules number
// them (`slots`): a draw's targets and then its pixel shader's unordered views, a dispatch's unordered views.
struct TaaBound {
    na::taa::Surface surface;       // id 0: a buffer
    ComPtr<ID3D11Resource> resource;
    bool plain = false;             // the whole of a single-sample picture's first level
};
void TaaWrites(ID3D11DeviceContext* c, Ctx* x, bool compute, std::vector<TaaBound>& out)
{
    out.clear();
    const auto unordered = [&](ID3D11UnorderedAccessView* v) {
        if (!v) return;
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        v->GetDesc(&d);
        TaaBound b;
        if (d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D) {
            b.surface = TaaSurface(v);
            v->GetResource(&b.resource);
            b.plain = d.Texture2D.MipSlice == 0 && InfoOf(b.resource.Get(), false).samples == 1;
        }
        out.push_back(std::move(b));
        v->Release();
    };
    if (compute) {
        ID3D11UnorderedAccessView* uav[D3D11_1_UAV_SLOT_COUNT] = {};
        c->CSGetUnorderedAccessViews(0, TaaUavSlots(c), uav);
        for (auto* v : uav) unordered(v);
        return;
    }
    ID3D11RenderTargetView* rtv[8] = {};
    O(c, x).om_get_rt(c, 8, rtv, nullptr); // the real call: the game-facing one gives back world bindings
    for (auto* v : rtv) {
        if (!v) continue;
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        v->GetDesc(&d);
        TaaBound b;
        b.surface = TaaSurface(v);
        v->GetResource(&b.resource);
        b.plain = d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice == 0 && InfoOf(b.resource.Get(), false).samples == 1;
        out.push_back(std::move(b));
        v->Release();
    }
    ID3D11UnorderedAccessView* uav[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uav);
    for (auto* v : uav) unordered(v);
}
void TaaRecordWrites(ID3D11DeviceContext* c, Ctx* x, bool compute) // g_taa_m held, inside a begun operation
{
    static thread_local std::vector<TaaBound> writes;
    TaaWrites(c, x, compute, writes);
    for (const auto& w : writes) {
        if (w.surface.id) g_taa_rec.Write(w.surface); // pictures as pictures
        else g_taa_rec.OtherWrites(1);                // buffers only counted
    }
    writes.clear();
}
// `vertices` 0: an indirect draw, whose size is unknown.
void TaaDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices)
{
    if (!x || !g_taa_tracing.load(std::memory_order_relaxed)) return;
    using Take = na::taa::DrawRun::Take;
    const Take take = x->taa_run.Draw({g_exact_frame.load(std::memory_order_relaxed), 0, 0, uint64_t(x->rt0), uint64_t(x->depth), x->rt_count},
                                      na::taa::MayBePass(vertices, x->depth && x->depth_test));
    if (take == Take::Skip || (x->deferred && take == Take::Target)) return;
    std::lock_guard<std::mutex> l(g_taa_m);
    if (!g_taa_tracing.load(std::memory_order_relaxed)) return;
    if (x->deferred) { ++g_taa_rec.unseen; return; }
    if (take == Take::Target) {
        na::taa::Surface t;
        t.id = uint64_t(x->rt0);
        g_taa_rec.TargetWritten(t);
        return;
    }
    ID3D11PixelShader* ps = nullptr;
    c->PSGetShader(&ps, nullptr, nullptr);
    const uint64_t shader = TaaShaderId(ps);
    if (ps) ps->Release();
    if (!g_taa_rec.Begin(na::taa::OpKind::Draw, shader, SceneHanded())) return;
    g_taa_rec.Vertices(vertices);
    ID3D11ShaderResourceView* srv[32] = {};
    c->PSGetShaderResources(0, 32, srv);
    for (auto* v : srv)
        if (v) { g_taa_rec.Read(TaaSurface(v)); v->Release(); }
    TaaRecordWrites(c, x, false);
}
void TaaDispatch(ID3D11DeviceContext* c)
{
    if (!g_taa_tracing.load(std::memory_order_relaxed) || t_inside) return;
    Ctx* x = Get(c);
    if (!x) return;
    x->taa_run.End();
    std::lock_guard<std::mutex> l(g_taa_m);
    if (!g_taa_tracing.load(std::memory_order_relaxed)) return;
    if (x->deferred) { ++g_taa_rec.unseen; return; }
    ID3D11ComputeShader* cs = nullptr;
    c->CSGetShader(&cs, nullptr, nullptr);
    const uint64_t shader = TaaShaderId(cs);
    if (cs) cs->Release();
    if (!g_taa_rec.Begin(na::taa::OpKind::Dispatch, shader, SceneHanded())) return;
    ID3D11ShaderResourceView* srv[32] = {};
    c->CSGetShaderResources(0, 32, srv);
    for (auto* v : srv)
        if (v) { g_taa_rec.Read(TaaSurface(v)); v->Release(); }
    TaaRecordWrites(c, x, true);
}
void TaaCopy(Ctx* x, ID3D11Resource* dst, ID3D11Resource* src)
{
    if (!x || t_inside || !g_taa_tracing.load(std::memory_order_relaxed)) return;
    x->taa_run.End();
    std::lock_guard<std::mutex> l(g_taa_m);
    if (!g_taa_tracing.load(std::memory_order_relaxed)) return;
    if (x->deferred) { ++g_taa_rec.unseen; return; }
    if (!g_taa_rec.Begin(na::taa::OpKind::Copy, 0, SceneHanded())) return;
    g_taa_rec.Read(TaaSurface(src, 0, 'c'));
    g_taa_rec.Write(TaaSurface(dst, 0, 'c'));
}

bool IsConstantBuffer(ID3D11Resource* r, UINT* size);
// The game maps a buffer: noted when the search wants to see what it writes. Mapped without overwriting, it fills the
// buffer bit by bit: the range a draw uses is then read at the draw.
void TaaMap(Ctx* x, ID3D11Resource* r, D3D11_MAP type, void* data)
{
    const Id id = IdOf(r);
    UINT size = 0;
    if (type == D3D11_MAP_READ || !data || !g_taa_blocks.MayKeep(id) || !IsConstantBuffer(r, &size)) {
        if (!x->taa_mapped.empty()) x->taa_mapped.erase(id);
        return;
    }
    const bool adds = type == D3D11_MAP_WRITE_NO_OVERWRITE;
    x->taa_mapped.put(id, adds ? nullptr : data, size);
    auto ring = std::find_if(x->taa_rings.begin(), x->taa_rings.end(), [&](const Ctx::TaaRing& k) { return k.id == id; });
    if (ring == x->taa_rings.end()) {
        if (!adds) return;
        if (x->taa_rings.size() >= 16) x->taa_rings.clear();
        ring = x->taa_rings.insert(x->taa_rings.end(), Ctx::TaaRing{id, size, 0});
    }
    ring->size = size;
    if (!adds) ++ring->epoch; // what was in it is gone
}
uint64_t TaaContext(const Ctx* x) { return x->deferred ? reinterpret_cast<uintptr_t>(x) : 0; }
// Whether the next draw of the scene on this context is one that is looked at (TaaBlocksAtDraw).
bool TaaNextSampled(const Ctx* x)
{
    return x->taa_frame != g_exact_frame.load(std::memory_order_relaxed) || na::taa::BlockWatch::Samples(x->taa_draws);
}
// Before the unmap reaches the driver, after our own shift went in: what the game wrote.
void TaaUnmap(Ctx* x, Id id)
{
    const auto* m = x->taa_mapped.find(id);
    if (!m) return;
    if (m->data) {
        std::lock_guard<std::mutex> l(g_taa_blocks_m);
        g_taa_blocks.Upload(TaaContext(x), id, m->data, m->size, TaaNextSampled(x));
    }
    x->taa_mapped.erase(id);
}
// The game updates a buffer from its own memory, whole or a part of it.
void TaaUpdate(Ctx* x, ID3D11Resource* r, const D3D11_BOX* box, const void* src)
{
    if (!x || !r || !src || !g_taa_blocks.On()) return;
    const Id id = IdOf(r);
    UINT size = 0;
    if (!g_taa_blocks.MayKeep(id) || !IsConstantBuffer(r, &size)) return;
    const UINT from = box ? std::min(box->left, size) : 0, to = box ? std::min(box->right, size) : size;
    if (from >= to) return;
    std::lock_guard<std::mutex> l(g_taa_blocks_m);
    g_taa_blocks.Upload(TaaContext(x), id, src, to - from, TaaNextSampled(x), from);
}
// The range bound at slot `s` of a buffer the game fills bit by bit, read now: later in the frame it may hold something
// else. Once for as long as the same range stays bound.
na::taa::Block::Bytes TaaRangeAtDraw(ID3D11DeviceContext* c, Ctx* x, int s, uint32_t frame)
{
    const Id id = x->cb[s];
    const uint32_t first = x->cb_first[s], count = x->cb_num[s];
    if (!count || x->taa_mapped.count(id) || x->mapped.count(id)) return {};
    const auto ring = std::find_if(x->taa_rings.begin(), x->taa_rings.end(), [&](const Ctx::TaaRing& k) { return k.id == id; });
    if (ring == x->taa_rings.end() || (uint64_t(first) + count) * 16 > ring->size) return {};
    Ctx::TaaRange& k = x->taa_ranges[s];
    if (k.bytes && k.id == id && k.first == first && k.count == count && k.epoch == ring->epoch && k.frame == frame) return k.bytes;
    k = {id, first, count, ring->epoch, frame, {}};
    auto* buffer = reinterpret_cast<ID3D11Buffer*>(id); // bound on this context now, so alive
    Inside in;
    D3D11_BUFFER_DESC d{};
    buffer->GetDesc(&d); // the object at this address must still be the buffer the game mapped
    D3D11_MAPPED_SUBRESOURCE m{};
    if (d.Usage != D3D11_USAGE_DYNAMIC || !(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || d.ByteWidth != ring->size ||
        FAILED(O(c, x).map(c, buffer, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)) || !m.pData) {
        x->taa_rings.erase(ring); // not until the game maps it this way again
        return {};
    }
    const auto* from = static_cast<const uint8_t*>(m.pData) + size_t(first) * 16;
    k.bytes = std::make_shared<const std::vector<uint8_t>>(from, from + std::min<size_t>(size_t(count) * 16, na::taa::GameNumbers::kMaxBytes));
    O(c, x).unmap(c, buffer, 0);
    return k.bytes;
}
// A draw of the scene, on the frames the search looks at: which constant buffers it has bound (a few draws of a frame
// tell: a camera's is bound for nearly all of them).
void TaaBlocksAtDraw(ID3D11DeviceContext* c, Ctx* x)
{
    const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
    if (x->taa_frame != frame) { x->taa_frame = frame; x->taa_draws = 0; }
    if (!na::taa::BlockWatch::Samples(x->taa_draws++)) return;
    const uint64_t wanted = g_taa_blocks.Slots();
    const bool reading = g_taa_blocks.Reading();
    na::taa::BlockWatch::Bind binds[kCbBindSlots];
    static_assert(kCbBindSlots <= 64);
    size_t n = 0;
    for (int s = 0; s < kCbBindSlots; ++s) {
        if (!x->cb[s] || !(wanted >> s & 1)) continue;
        auto& b = binds[n++];
        b.buffer = uint64_t(x->cb[s]);
        b.slot = uint32_t(s);
        b.first = x->cb_first[s];
        b.count = x->cb_num[s];
        if (reading) b.exact = TaaRangeAtDraw(c, x, s, frame);
    }
    if (!n) return;
    std::lock_guard<std::mutex> l(g_taa_blocks_m);
    g_taa_blocks.Draw(TaaContext(x), binds, n);
}

// The game's shift for `frame` from the constant blocks this frame's scene draws used so far (g_mu held). Once per
// frame: at the hand-over, or at Present when there was none.
void TaaCamera(uint64_t frame)
{
    if (g_taa_camera_frame == frame || g_eval_paused.load(std::memory_order_relaxed)) return;
    g_taa_camera_frame = frame;
    const Selection& sel = g_model.Current();
    const uint32_t w = sel.color_info.width, h = sel.color_info.height;
    if (!w || !h || !g_taa_shift.WantAny(frame)) return;
    LARGE_INTEGER t0{}, t1{}, hz{};
    QueryPerformanceCounter(&t0);
    g_taa_spots.clear();
    {
        std::lock_guard<std::mutex> l(g_taa_blocks_m);
        g_taa_blocks.Blocks(g_taa_blocks_read);
    }
    for (const auto& b : g_taa_blocks_read) {
        const uint8_t* bytes = b.bytes->data() + b.offset;
        if (g_taa_shift.numbers.WantPlace(b.place, frame)) g_taa_shift.numbers.Constants(frame, b.place, bytes, b.size, w, h);
        if (g_taa_shift.cameras.WantPlace(b.place, frame)) na::taa::FindSpots(bytes, std::min<size_t>(b.size, na::taa::GameNumbers::kMaxBytes), b.place, g_taa_spots);
    }
    g_taa_blocks_read.clear(); // the bytes are the game's; none are held for longer than this
    {   // A game may also move its viewport itself by a part of a pixel.
        const float corner[2] = {g_scene_vp_x, g_scene_vp_y};
        if (g_taa_shift.numbers.WantPlace(kTaaViewportPlace, frame)) g_taa_shift.numbers.Constants(frame, kTaaViewportPlace, corner, sizeof corner, w, h);
    }
    // Our own shift is in the game's matrices only on the matrix route (JitterUpload rewrites the camera upload).
    const bool ours = g_jitter_active && g_jitter_written && !g_vpj_route.load(std::memory_order_relaxed);
    g_taa_shift.cameras.Frame(frame, g_taa_spots, w, h, ours, ours ? g_jitter.x_pixels : 0.0, ours ? g_jitter.y_pixels : 0.0);
    double seen[2];
    if (g_taa_shift.Current(frame, &seen[0], &seen[1])) g_taa_forecast.Seen(frame, seen[0], seen[1]);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&hz);
    if (hz.QuadPart > 0) {
        const uint64_t us = uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / hz.QuadPart);
        g_taa_camera_us += us;
        g_taa_camera_us_max = std::max(g_taa_camera_us_max, us);
        ++g_taa_camera_reads;
    }
}

// What the pictures of a temporal pass hold is known: the route is chosen again at the present (g_mu held).
void TaaSettlePictures(uint64_t key, const na::taa::PictureAnswer& a)
{
    if (g_taa_book.Set(key, a, g_taa_frame)) g_taa_book_changed = true;
    na::eventlog::Emit("taa_pictures", "api=dx11 frame=%llu pass=%llu pictures=%s slots=%x frames=%u middle_difference=%.3f why=\"%s\"",
                       static_cast<unsigned long long>(g_taa_frame), static_cast<unsigned long long>(g_taa_route.shader),
                       a.kind == na::taa::PictureAnswer::Kind::Same ? "same" : "different", a.slots, g_taa_check.samples(), g_taa_check.last().median, a.why);
}
// The boxes of one picture to CPU-readable memory (our own calls: under Inside).
bool TaaTakeBoxes(ID3D11DeviceContext* c, ID3D11Resource* r, uint32_t view_format, TaaBoxes& b)
{
    b.w = b.h = 0;
    ComPtr<ID3D11Texture2D> picture;
    if (!c || !r || FAILED(r->QueryInterface(IID_PPV_ARGS(&picture)))) return false;
    D3D11_TEXTURE2D_DESC d{};
    picture->GetDesc(&d);
    if (d.SampleDesc.Count != 1 || !na::taa::TexelBytes(view_format) || !na::taa::PicturesFit(d.Width, d.Height)) return false;
    ComPtr<ID3D11Device> device, owner;
    c->GetDevice(&device);
    if (b.copy) b.copy->GetDevice(&owner);
    if (!b.copy || b.made != d.Format || owner.Get() != device.Get()) {
        D3D11_TEXTURE2D_DESC atlas{};
        atlas.Width = na::taa::kAtlasW;
        atlas.Height = na::taa::kAtlasH;
        atlas.MipLevels = atlas.ArraySize = atlas.SampleDesc.Count = 1;
        atlas.Format = d.Format;
        atlas.Usage = D3D11_USAGE_STAGING;
        atlas.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        b.copy.Reset();
        if (FAILED(device->CreateTexture2D(&atlas, nullptr, &b.copy))) return false;
        b.made = d.Format;
    }
    for (uint32_t i = 0; i < na::taa::kBoxes; ++i) {
        const auto p = na::taa::PlaceOf(i, d.Width, d.Height);
        const D3D11_BOX box{p.x, p.y, 0, p.x + na::taa::kBoxSize, p.y + na::taa::kBoxSize, 1};
        c->CopySubresourceRegion(b.copy.Get(), 0, p.ax, p.ay, 0, r, 0, &box);
    }
    b.format = view_format;
    b.w = d.Width;
    b.h = d.Height;
    return true;
}
TaaShot* TaaFreeShot()
{
    for (auto& s : g_taa_shots) if (s.of == TaaShot::Of::Nothing) return &s;
    return nullptr;
}
// The scene picture as the game drew it, before DLAA, on the frames its movement is measured on (g_mu held).
void TaaSceneBoxes(ID3D11DeviceContext* c, ID3D11Resource* color, const TextureFacts& facts, const RasterFacts& raster)
{
    const uint64_t frame = g_taa_frame + 1;
    if (!g_taa_shift.numbers.Measuring(frame)) return;
    TaaShot* s = facts.mip || facts.array_slice ? nullptr : TaaFreeShot();
    Inside own;
    if (!s || !TaaTakeBoxes(c, color, facts.view_format, s->scene)) { g_taa_shift.numbers.Lost(frame); return; }
    s->of = TaaShot::Of::Scene;
    s->frame = frame;
    s->ours[0] = raster.applied ? raster.jitter_px[0] : 0.0;
    s->ours[1] = raster.applied ? raster.jitter_px[1] : 0.0;
}
// At present: what has arrived, oldest first (g_mu held).
void TaaReadShots()
{
    using Of = TaaShot::Of;
    if (std::none_of(g_taa_shots.begin(), g_taa_shots.end(), [](const TaaShot& s) { return s.of != Of::Nothing; })) return;
    Inside own;
    for (;;) {
        TaaShot* s = nullptr;
        for (auto& x : g_taa_shots) if (x.of != Of::Nothing && (!s || x.frame < s->frame)) s = &x;
        if (!s) return;
        ComPtr<ID3D11DeviceContext> c;
        TaaBoxes* const all[] = {&s->input, &s->scene, &s->out[0], &s->out[1], &s->out[2], &s->out[3]};
        static_assert(na::taa::PictureCheck::kMaxSlots == 4);
        na::taa::Boxes read[6];
        bool waiting = false, lost = false;
        for (size_t i = 0; i < 6 && !waiting; ++i) {
            if (!all[i]->w) continue;
            if (!c) {
                ComPtr<ID3D11Device> device;
                all[i]->copy->GetDevice(&device);
                device->GetImmediateContext(&c);
            }
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = c->Map(all[i]->copy.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) { waiting = true; break; }
            if (FAILED(hr)) { lost = true; break; }
            if (!na::taa::ReadBoxes(read[i], m.pData, m.RowPitch, all[i]->format, all[i]->w, all[i]->h)) lost = true;
            c->Unmap(all[i]->copy.Get(), 0);
        }
        if (waiting && g_taa_frame < s->frame + 120) return;
        if (s->of == Of::Scene) {
            if (lost || waiting || !read[1].ok()) g_taa_shift.numbers.Lost(s->frame);
            else g_taa_shift.numbers.Picture(s->frame, std::move(read[1]), s->ours[0], s->ours[1]);
        } else if (lost || waiting || !read[0].ok()) g_taa_check.Lost();
        else {
            const na::taa::Boxes* outs[na::taa::PictureCheck::kMaxSlots] = {};
            for (uint32_t k = 0; k < na::taa::PictureCheck::kMaxSlots; ++k) if (read[2 + k].ok()) outs[k] = &read[2 + k];
            na::taa::PictureAnswer a;
            if (g_taa_check.Add(s->key, read[0], outs, na::taa::PictureCheck::kMaxSlots, read[1].ok() ? &read[1] : nullptr, a))
                TaaSettlePictures(s->key, a);
        }
        s->of = Of::Nothing;
        for (auto* b : all) b->w = b->h = 0;
    }
}

// The game's own TAA at the hand-over (g_mu held). Every frame with a camera also tells the camera check whether the
// camera the motion path reads holds the game's shift. On an engaged frame `f` is told the whole of the sample shift that
// is in the picture, the game's with what there is of ours, and at the game's temporal pass (t_taa_place) the picture that
// pass blends and the one it writes. Returns why not (nullptr: this frame is handed over that way).
const char* TaaAtFire(SceneFrame& f, const CameraPick* cam)
{
    using na::taa::Way;
    const uint64_t frame = g_taa_frame + 1;
    TaaCamera(frame);
    double sx = 0, sy = 0;
    const bool read = g_taa_shift.Current(frame, &sx, &sy);
    if (read && cam) {
        // The camera's matrix as read holds our own sample only on the matrix route, when it was written this frame.
        const bool ours = g_jitter_written && !g_vpj_route.load(std::memory_order_relaxed);
        g_taa_cam_check.Add(cam->vp, sx + (ours ? g_jitter.x_pixels : 0.0), sy + (ours ? g_jitter.y_pixels : 0.0),
                            f.color.width, f.color.height);
    }
    const Way way = Way(g_taa_way.load(std::memory_order_relaxed));
    if (way == Way::None) return "not engaged";
    const TaaPlace* const place = t_taa_place;
    if (!place && way != Way::Under) return "the scene was handed over before the game's temporal pass";
    if (place && way == Way::Under) return "the way changed";
    // Really drawn small on this frame (as on DX12), not merely a level asked for: the levels are shown in other ways too,
    // and every hand-over at the pass was refused at Quality and Performance.
    if (place && g_world_live.load(std::memory_order_relaxed)) return "the game's 3D picture is drawn small";
    if (!read) sx = sy = 0;
    if (!read && g_taa_route.game_shifts) {
        g_taa_ledger.NoShift();
        if (place) return "the game's sample shift was not read on this frame";
    }
    const auto holds = g_taa_cam_check.holds();
    if (place) {
        if (cam && read && holds == na::taa::CameraShiftCheck::Holds::Unknown) return "it is not known yet whether the camera holds the game's shift";
        const Selection& sel = g_model.Current();
        const auto facts = [](TextureFacts& t, ID3D11Resource* r, const ResourceInfo& info, uint32_t format) {
            {
                Inside in;
                t.incarnation = IncarnationOf(r);
            }
            t.resource = IdOf(r);
            t.d3d11_resource = r;
            t.width = info.width;
            t.height = info.height;
            t.format = info.format;
            t.view_format = format ? format : info.format;
            t.samples = info.samples;
            t.mip = t.array_slice = 0;
        };
        if (!place->input_is_scene) {
            // The pass blends a picture made from the scene picture: DLAA takes that one. Whose history it is stays the
            // scene's (its object ids are kept: a game may use another picture each frame).
            const ResourceInfo info = InfoOf(place->input.Get(), false);
            if (info.samples != 1 || info.width != sel.color_info.width || info.height != sel.color_info.height)
                return "the picture the temporal pass blends has another size than the scene picture";
            const auto id = f.color.resource;
            const auto incarnation = f.color.incarnation;
            facts(f.color, place->input.Get(), info, place->in_format);
            f.color.resource = id;
            f.color.incarnation = incarnation;
        }
        facts(f.taa_output, place->out[0].Get(), InfoOf(place->out[0].Get(), false), place->out_format);
        f.taa_output.active_x = place->x;
        f.taa_output.active_y = place->y;
        f.taa_output.active_w = place->w;
        f.taa_output.active_h = place->h;
        if (!na::taa::SizesFit(f.color.active_w, f.color.active_h, place->w, place->h))
            return "the temporal pass writes a picture of a size DLSS cannot make from the scene picture";
        if (f.taa_output.width == f.color.width && f.taa_output.height == f.color.height && (place->w != f.color.active_w || place->h != f.color.active_h))
            return "the temporal pass writes another part of the picture than the scene is drawn in";
    }
    f.taa_way = uint32_t(way);
    // One shift for the picture, ours and the game's together. The camera path takes out of the camera only what its
    // matrix holds (correct motion once). A picture that comes out of the game's pass has the shift resolved already.
    const bool resolved = !place && g_taa_route.Writes(uint64_t(f.color.resource));
    if (resolved) g_taa_finished_by = g_taa_route.shader;
    auto& r = f.raster;
    const float game[2] = {resolved ? 0.f : static_cast<float>(sx), resolved ? 0.f : static_cast<float>(sy)};
    if (g_taa_own.fills && g_taa_own.frame == frame && read && r.applied && !resolved) // where the two came out together, beside the place ours was chosen for
        g_taa_forecast.Landed(frame, (std::max)(std::fabs(double(r.jitter_px[0] - g_taa_own.x) + game[0] - g_taa_own.game[0]),
                                                std::fabs(double(r.jitter_px[1] - g_taa_own.y) + game[1] - g_taa_own.game[1])));
    const bool in_camera = read && holds == na::taa::CameraShiftCheck::Holds::Yes;
    for (int k = 0; k < 2; ++k) {
        r.game_px[k] = game[k];
        r.jitter_px[k] = (r.applied ? r.jitter_px[k] : 0.f) + game[k];
        if (in_camera) r.camera_px[k] += static_cast<float>(k ? sy : sx);
    }
    // The replayed positions of its draws hold the game's shift, unless it moves its viewport instead.
    const bool by_viewport = !g_taa_shift.FromCameras() && g_taa_shift.numbers.place() == kTaaViewportPlace;
    if (read)
        for (int k = 0; k < 2; ++k) (by_viewport ? r.viewport_px : r.held_px)[k] += static_cast<float>(k ? sy : sx);
    if (!read && g_taa_route.game_shifts) r.in_positions = true; // and what they hold is not known on this frame
    r.applied = r.applied || (read && !resolved); // also on a frame whose sample sits on the pixel centre
    f.camera.jitter_applied = r.applied;
    std::memcpy(f.camera.jitter_px, r.jitter_px, sizeof(f.camera.jitter_px));
    return nullptr;
}

void Fire(ID3D11DeviceContext* immediate, std::unique_lock<ModelMutex>& lk, Boundary boundary, bool verified_reader = false,
          ID3D11Resource* lit_color = nullptr, ViewUse lit_view = {}, uint64_t lit_proof = 0, ScaledReaderFacts scaled = {})
{
    g_fires.fetch_add(1, std::memory_order_relaxed);
    diag::handover::Scope split; // log only: where this call's time goes (diag/handover_split.hpp)
    // Log only: the hand-over's share of the draw parts, and what it is to take off the bind that set it off.
    struct InDraw {
        const uint64_t t0 = g_time_frame.load(std::memory_order_relaxed) ? __rdtsc() : 0;
        ~InDraw()
        {
            if (!t0) return;
            const uint64_t all = __rdtsc() - t0;
            t_call_aside += all;
            if (t_draw_hook == DrawHook::Timed) g_tsc_part_handover.fetch_add(Weighed(all), std::memory_order_relaxed);
        }
    } in_draw;
    ++g_stats.fired;
    SetSceneHanded(true); // whatever the outcome below, the game's scene draws for this frame are over
    if (g_split.split.Active() && immediate) SplitMark(immediate, gpu_split::Part::Ours);
    g_split.handed = true;
    if (!g_cb) return SetReason("No consumer is attached.");
    if (g_model.Current().screen_region && !verified_reader)
        return SetReason("Waiting for the active scene rectangle to reach the screen.");
    // CameraNow may learn the camera for this very callback.
    const Selection& sel = g_model.Current();
    if (boundary == Boundary::BeforeHud && IdOf(g_color_ref.Get()) != sel.color && immediate) {
        // A picture drawn straight onto the screen is not held between frames (see OnPresent). The
        // draw about to happen is into the picture, so the context has it bound: take it from there.
        if (auto held = g_ctx.find(immediate); held != g_ctx.end()) ReleaseWorldBinding(immediate, held->second.get());
        Inside in;
        ComPtr<ID3D11RenderTargetView> bound;
        immediate->OMGetRenderTargets(1, &bound, nullptr);
        ComPtr<ID3D11Resource> picture;
        if (bound) bound->GetResource(&picture);
        if (picture && IdOf(picture.Get()) == sel.color) g_color_ref = picture;
    }
    if ((!lit_color && (!g_color_ref || IdOf(g_color_ref.Get()) != sel.color)) || !g_depth_ref || IdOf(g_depth_ref.Get()) != sel.depth) {
        ++g_stats.missed;
        return SetReason("The scene colour or depth is not held from a live game view yet.");
    }
    CameraPick cam;
    const CameraUpload* upload = nullptr;
    uint64_t version = 0;
    PoseCheck pose_check = PoseCheck::NoPacket;
    std::optional<CameraFacts::RelativePose> split_pose;
    // VARIANT: camera/optional
    // A camera is looked for exactly as before unless the host said never to (Off). What changes is
    // what a frame without one means: Required, a miss (as before); Optional and Off, the frame is
    // handed over all the same with camera_known = false, and nothing below reads a camera.
    const auto use = CameraTracking() ? CameraSetting() : CameraUse::Off;
    bool found = false;
    if (use != CameraUse::Off) {
        found = CameraNow(&cam, &upload, &version, pose_check, split_pose);
        CountPoseCheck(pose_check);
    }
    g_frame_fired = true;
    g_frame_found = found;
    g_frame_no_bytes = use != CameraUse::Off && !found && pose_check == PoseCheck::NoPacket;
    bool held = false;
    bool have_camera = found;
    if (use == CameraUse::Off) {
        g_held.valid = false;
        ++g_stats.camera_off;
    } else if (!found) {
        DiagnoseCameraMiss();
        // At most kHoldFrames in a row, and only for the same scene textures.
        if (!g_held.valid || g_frame <= g_held.frame || g_frame - g_held.frame > kHoldFrames ||
            g_held.color != sel.color || g_held.depth != sel.depth ||
            !HeldCameraUnreadable(g_held.cb, g_held.slot)) {
            g_held.valid = false;
            ++g_stats.camera_missing;
            if (use == CameraUse::Required)
                return SetReason("No supported camera was found in the scene's constant buffers.");
            ++g_stats.camera_absent; // handed over without one
        } else {
            held = true;
            have_camera = true;
            ++g_stats.camera_held;
            cam = g_held.cam;
            upload = &g_held.upload;
            version = g_held.version;
            split_pose = g_held.split;
            // The learned place stays learned: the next frame re-reads it first.
            g_camera = cam;
            g_model.SetCamera(g_held.cb, g_held.slot);
            g_camera_first = g_held.first;
            g_camera_num = g_held.num;
        }
    } else {
        ++g_stats.camera_found;
    }
    if (split_pose) ++g_stats.pose_split;
    const Selection cam_sel = g_model.Current(); // CameraNow may have just chosen (or changed) the camera buffer
    if (have_camera) {
        // WHY log: one line whenever the kind of camera in use changes (which rule, which place in
        // the block, with or without a position), so a run that alternates between cameras shows it.
        static uint64_t last_signature = ~uint64_t{0};
        static uint32_t logged = 0;
        const bool relative = camera::IsCameraRelative(cam.vp);
        const uint64_t signature = (uint64_t(static_cast<int>(pose_check)) << 48) ^ (uint64_t(cam.offset) << 8) ^
                                   (uint64_t(cam_sel.camera_slot + 1) << 2) ^ (relative ? 2u : 0u) ^ (held ? 1u : 0u);
        if (signature != last_signature && logged < 2000) {
            last_signature = signature;
            ++logged;
            camera::VpGeometry geo{};
            camera::DecomposeViewProjection(cam.vp, geo);
            na::eventlog::Emit("native11_pick",
                               "frame=%llu rule=%d held=%d slot=%d first=%u count=%u offset=%llu relative=%d position=%.1f,%.1f,%.1f exact=%d",
                               static_cast<unsigned long long>(g_frame), static_cast<int>(pose_check), held ? 1 : 0,
                               cam_sel.camera_slot, g_camera_first, g_camera_num, static_cast<unsigned long long>(cam.offset),
                               relative ? 1 : 0, geo.position[0], geo.position[1], geo.position[2],
                               upload->windowed && upload->first_constant == g_camera_first ? 1 : 0);
        }
    }
    if (have_camera && !held) {
        g_held.valid = true;
        g_held.cam = cam;
        g_held.upload = *upload;
        g_held.version = version;
        g_held.split = split_pose;
        g_held.cb = cam_sel.camera_cb;
        g_held.slot = cam_sel.camera_slot;
        g_held.first = g_camera_first;
        g_held.num = g_camera_num;
        g_held.color = sel.color;
        g_held.depth = sel.depth;
        g_held.frame = g_frame;
    }
    SceneFrame f;
    f.presentation_source = g_swap;
    f.frame = g_frame;
    const auto texture = [](TextureFacts& t, ID3D11Resource* r, const ResourceInfo& info, const ViewUse& view) {
        const float vx = g_scene_vp_x, vy = g_scene_vp_y, vw = g_scene_vp_w, vh = g_scene_vp_h;
        t.resource = IdOf(r);
        {
            Inside in;
            t.incarnation = IncarnationOf(r);
        }
        t.d3d11_resource = r;
        t.width = info.width;
        t.height = info.height;
        t.format = info.format;
        t.samples = info.samples;
        t.view_format = view.format ? view.format : info.format;
        t.mip = view.mip;
        t.array_slice = view.slice;
        const uint32_t mw = std::max(1u, info.width >> view.mip), mh = std::max(1u, info.height >> view.mip);
        t.active_x = vx > 0.f ? std::min(mw - 1, static_cast<uint32_t>(vx + 0.5f)) : 0;
        t.active_y = vy > 0.f ? std::min(mh - 1, static_cast<uint32_t>(vy + 0.5f)) : 0;
        t.active_w = vw >= 1.f ? std::min(mw - t.active_x, static_cast<uint32_t>(vw + 0.5f)) : mw - t.active_x;
        t.active_h = vh >= 1.f ? std::min(mh - t.active_y, static_cast<uint32_t>(vh + 0.5f)) : mh - t.active_y;
    };
    // Our own references for the callback's duration (nothing another thread does can free them).
    const ComPtr<ID3D11Resource> color(lit_color ? lit_color : g_color_ref.Get()), depth = g_depth_ref;
    texture(f.color, color.Get(), sel.color_info, lit_color ? lit_view : g_color_view);
    texture(f.depth, depth.Get(), sel.depth_info, g_depth_view);
    {
        // VARIANT: depth/direction-from-depth-writes
        // Which end of the depth is near. The evidence of the depth's own writes is weighed on every
        // frame; a frame with a camera keeps the camera's answer (as before), a frame without one
        // uses what the writes have proven, and is not handed over while nothing is proven.
        DepthVerdict verdict = DepthVerdict::NoWrites;
        const DepthCompare proven = g_depth_dir.Decide(f.depth.incarnation, &verdict);
        const DepthEvidence& ev = g_depth_dir.Last();
        {
            // WHY log: one line whenever the answer or the reason for it changes, with the evidence.
            static uint64_t last_signature = ~uint64_t{0};
            static uint32_t logged = 0;
            const uint64_t signature = (f.depth.incarnation << 8) ^ (uint64_t(static_cast<int>(proven)) << 4) ^
                                       uint64_t(static_cast<int>(verdict)) ^ (have_camera ? 0x80u : 0u) ^
                                       (have_camera && cam.reversed ? 0x40u : 0u);
            if (signature != last_signature && logged < 400) {
                last_signature = signature;
                ++logged;
                na::eventlog::Emit("native11_depth",
                                   "frame=%llu direction=%s verdict=%s writes{near_is_less=%u near_is_greater=%u equal=%u other=%u} "
                                   "clears=%u clear=%.6g clear_mixed=%d flips=%llu camera=%s",
                                   static_cast<unsigned long long>(g_frame),
                                   proven == DepthCompare::NearIsLess ? "near_is_less" : proven == DepthCompare::NearIsGreater ? "near_is_greater" : "unproven",
                                   DepthVerdictName(verdict), ev.less, ev.greater, ev.equal, ev.other, ev.clears, ev.clear,
                                   ev.clear_mixed ? 1 : 0, static_cast<unsigned long long>(g_depth_dir.Flips()),
                                   !have_camera ? "none" : cam.reversed ? "says_near_is_greater" : "says_near_is_less");
            }
        }
        if (have_camera) {
            f.reversed_depth = cam.reversed;
            if (proven != DepthCompare::None && (proven == DepthCompare::NearIsGreater) != cam.reversed)
                ++g_stats.depth_camera_disagrees;
        } else if (proven == DepthCompare::None) {
            ++g_stats.depth_unproven;
            ++g_stats.missed;
            static char why[192];
            std::snprintf(why, sizeof why,
                          "No camera, and the depth direction is not proven yet from the scene's own depth writes (%s: %u and %u writing draws either way, %u clears).",
                          DepthVerdictName(verdict), ev.less, ev.greater, ev.clears);
            return SetReason(why);
        } else {
            f.reversed_depth = proven == DepthCompare::NearIsGreater;
        }
    }
    f.camera_known = have_camera;
    std::vector<uint8_t> camera_bytes; // the callback runs without g_mu
    if (have_camera) {
        camera_bytes = *upload->bytes;
        f.camera.buffer = cam_sel.camera_cb;
        f.camera.vs_slot = cam_sel.camera_slot >= 0 && cam_sel.camera_slot < kPsCbBase ? cam_sel.camera_slot : -1;
        f.camera.ps_slot = cam_sel.camera_slot >= kPsCbBase ? cam_sel.camera_slot - kPsCbBase : -1;
        f.camera.first_constant = g_camera_first;
        f.camera.held = held;
        f.camera.num_constants = g_camera_num;
        f.camera.version = version;
        f.camera.bytes_first_constant = upload->first_constant;
        f.camera.split_pose = split_pose;
        if (cam.derived_inverse) f.camera.no_inverse_pose = cam.vp;
        else if (!cam.camera_relative && !split_pose && g_vpj_route.load(std::memory_order_relaxed) && use == CameraUse::Optional) {
            f.camera.paired_pose = cam.vp;
            f.camera.paired_offset = cam.offset;
            f.camera.withhold_pair = !held && cam.withhold && g_rank_scene.load(std::memory_order_relaxed);
        }
        f.camera.bytes = camera_bytes.data();
        f.camera.size = static_cast<uint32_t>(camera_bytes.size());
    }
    const bool vpj_route = g_vpj_route.load(std::memory_order_relaxed);
    const auto& raster = g_vpj_executed.Result();
    if (vpj_route && (raster.mixed_translation || raster.mixed_border)) ++g_vpj_mixed_frames;
    // The raster sample is a fact about how the scene was drawn. Only the matrix route needs a camera
    // (it writes the sample into one); the viewport route never does.
    f.raster.viewport = vpj_route;
    f.raster.shader_depth_aligned = vpj_route && g_vpj_frame_shader_depth != 0;
    f.raster.still_meshes_moved = vpj_route ? g_vpj_frame_still_moved : 0;
    f.raster.qualified = vpj_route || (have_camera && f.camera.vs_slot >= 0 && cam.raster_jitter_qualified);
    f.raster.border = vpj_route ? raster.border : 0.f;
    f.raster.mixed_translation = vpj_route && raster.mixed_translation;
    f.raster.applied = vpj_route ? raster.packed != 0 : (f.raster.qualified && g_jitter_written);
    if (vpj_route) {
        static_assert(sizeof(f.raster.jitter_px) == sizeof(raster.packed));
        std::memcpy(f.raster.jitter_px, &raster.packed, sizeof(f.raster.jitter_px));
        std::memcpy(f.raster.viewport_px, f.raster.jitter_px, sizeof(f.raster.viewport_px));
    } else if (f.raster.applied) {
        f.raster.jitter_px[0] = f.raster.camera_px[0] = static_cast<float>(g_jitter.x_pixels);
        f.raster.jitter_px[1] = f.raster.camera_px[1] = static_cast<float>(g_jitter.y_pixels);
        f.raster.in_positions = true;
    }
    // The same facts where the camera's readers have always found them.
    f.camera.raster_jitter_qualified = f.raster.qualified;
    f.camera.viewport_jitter = f.raster.viewport;
    f.camera.viewport_border = f.raster.border;
    f.camera.jitter_applied = f.raster.applied;
    std::memcpy(f.camera.jitter_px, f.raster.jitter_px, sizeof(f.camera.jitter_px));
    if (!lit_color && immediate) TaaSceneBoxes(immediate, color.Get(), f.color, f.raster);
    // DLAA with the game's own TAA (TaaAtFire). In or over the pass's place, a frame that cannot take it hands nothing
    // over: the game's own pass runs on its own picture, exactly as the game draws it.
    TaaPlace* const taa_place = t_taa_place;
    const char* const taa_why = lit_color ? "the scene picture is a lighting picture" : TaaAtFire(f, have_camera ? &cam : nullptr);
    if (taa_why && TaaHoldsHandover()) {
        g_taa_ledger.Refused(g_taa_frame + 1, taa_why);
        static char taa_reason[240];
        std::snprintf(taa_reason, sizeof taa_reason, "The game's own TAA runs this frame: %s.", taa_why);
        return SetReason(taa_reason);
    }
    {
        // WHY log: what the consumer is told the jitter was, beside what the scene draws carried.
        // The first frames of a session, then a burst of sixteen about every ten seconds, so one
        // whole jitter cycle is on record each time.
        // After the first 1,500 lines, one a minute for the rest of the run (owed 2026-11-27: the 0f63301 run's
        // detail stopped at 19:55, three and a half hours before the end).
        static uint32_t logged = 0;
        static uint64_t burst_tick = 0, burst_left = 48, late_tick = 0;
        const uint64_t now = GetTickCount64();
        if (!burst_left && now - burst_tick >= 10000) burst_left = 16;
        const bool late = logged >= 1500 && now - late_tick >= 60000;
        if (((burst_left && logged < 1500) || late) && (f.camera.jitter_applied || vpj_route)) {
            if (late) late_tick = now;
            else if (!--burst_left) burst_tick = now;
            ++logged;
            float shift[2]{};
            std::memcpy(shift, &raster.packed, sizeof shift);
            na::eventlog::Emit("native11_jitter",
                               "frame=%llu route=%s told_px=%.4f,%.4f viewport_shift_px=%.4f,%.4f applied=%d shifted_draws=%u "
                               "unshifted_colour_draws=%u scene_draws=%u held=%d scene=%.0fx%.0f depth=%ux%u "
                               "shifted_vertices=%llu still_meshes{draws=%u untested=%u vertices=%llu} aligned_shader_depth_draws=%u "
                               "referee_still_meshes{asked=%d moved_draws=%u} variant=%s overlays_moved=%u "
                               "still_by{deferred=%u other_target=%u own_viewport=%u rule_off=%u stationary_source=%u tested_or_other=%u}",
                               static_cast<unsigned long long>(g_frame), vpj_route ? "viewport" : "matrix",
                               f.camera.jitter_px[0], f.camera.jitter_px[1], shift[0], shift[1], f.camera.jitter_applied ? 1 : 0,
                               g_vpj_frame_draws, g_vpj_frame_unshifted, g_model.SceneDrawsThisFrame(), held ? 1 : 0,
                               g_scene_vp_w, g_scene_vp_h, g_sel_depth_w.load(std::memory_order_relaxed),
                               g_sel_depth_h.load(std::memory_order_relaxed),
                               static_cast<unsigned long long>(g_vpj_frame_shifted_vertices), g_vpj_frame_still_meshes,
                               g_vpj_frame_still_untested, static_cast<unsigned long long>(g_vpj_frame_still_vertices),
                               g_vpj_frame_shader_depth, g_vpj_still_asked.load(std::memory_order_relaxed) ? 1 : 0,
                               g_vpj_frame_still_moved,
                               g_vpj_overlays.load(std::memory_order_relaxed) ? "jitter/scene-overlays" : "jitter/depth-tested-only",
                               g_vpj_frame_overlay_moved, g_vpj_frame_still_by[kStillDeferred], g_vpj_frame_still_by[kStillOtherTarget],
                               g_vpj_frame_still_by[kStillOwnViewport], g_vpj_frame_still_by[kStillRuleOff], g_vpj_frame_still_by[kStillStationarySource],
                               g_vpj_frame_still_by[kStillNone] + g_vpj_frame_still_by[kStillOther]);
        }
        uint64_t told = 0;
        std::memcpy(&told, f.camera.jitter_px, sizeof told);
        g_vpj_told.store(told, std::memory_order_relaxed);
    }
    if (have_camera) {
        // WHY log: the delivered camera's path. A camera read from one source moves smoothly; one
        // that hops between two sources steps back and forth.
        static bool have = false;
        static double last_pos[3]{}, last_step[3]{};
        camera::VpGeometry geo{};
        if (camera::DecomposeViewProjection(cam.vp, geo)) {
            if (have) {
                double step[3], len2 = 0, prev2 = 0, dot = 0;
                for (int j = 0; j < 3; ++j) {
                    step[j] = geo.position[j] - last_pos[j];
                    len2 += step[j] * step[j];
                    prev2 += last_step[j] * last_step[j];
                    dot += step[j] * last_step[j];
                }
                if (len2 > 2500.0) ++g_stats.camera_jumps;
                else if (len2 > 1e-6) {
                    ++g_stats.camera_steps;
                    if (prev2 > 1e-6 && dot < -0.5 * std::sqrt(len2 * prev2)) ++g_stats.camera_reversals;
                }
                for (int j = 0; j < 3; ++j) last_step[j] = len2 > 2500.0 ? 0.0 : step[j];
            }
            for (int j = 0; j < 3; ++j) last_pos[j] = geo.position[j];
            have = true;
        }
    }
    f.boundary = boundary;
    f.screen_proof = lit_color ? lit_proof : verified_reader ? g_screen.Proof() : 0;
    f.scaled_reader = scaled;
    if (scaled.target && f.screen_proof) {
        static uint64_t reported = 0;
        if (reported != f.screen_proof) {
            reported = f.screen_proof;
            na::eventlog::Emit("native11_scaled_reader",
                "frame=%llu proof=%llu scene=%ux%u target=%llu extent=%ux%u display_size=%u shader=%llu ps_slot=%u",
                (unsigned long long)f.frame, (unsigned long long)f.screen_proof, sel.color_info.width, sel.color_info.height,
                (unsigned long long)scaled.target, scaled.width, scaled.height, unsigned(scaled.display_size),
                (unsigned long long)scaled.shader, scaled.slot);
        }
    }
    if (g_trial_reader && g_screen_enabled.load(std::memory_order_relaxed)) {
        const auto lighting = LightingScope();
        const bool trial = g_placement.Matches(lighting);
        if (trial && !g_placement.AllowsStageRecovery()) {
            if (g_placement.UsesCandidate() == bool(lit_color)) f.trial_ticket = g_placement.Ticket(g_frame);
        } else if (bool(lit_color) == trial) {
            referee::StageRecovery::Scene scene{lit_color ? lighting.color : f.color.incarnation,
                f.depth.incarnation, f.color.active_w, f.color.active_h,
                f.color.mip, f.depth.mip, f.color.array_slice, f.depth.array_slice, f.color.active_x, f.color.active_y};
            if (lit_color) scene.generation = lighting.generation;
            g_recovery.SetScene(scene);
            f.trial_ticket = g_recovery.Ticket(g_frame);
            f.recovery_tool = g_recovery.ToolInUse();
            f.recovery_configuration = g_recovery.Configuration();
            if (lit_color) {
                f.recovery_region = g_placement.RecoveryRegion();
                f.recovery_floor = g_placement.RecoveryFloor();
            }
        }
    }
    f.scene_draws = g_model.SceneDrawsThisFrame();
    // The camera buffer is only named by pointer here (it may be gone), so its lifetime id is the one
    // tagged when the game last uploaded to it.
    // A buffer selected before its first candidate upload has no tag yet: its first tag is not a change.
    uint64_t cam_inc = 0;
    if (have_camera && cam_sel.camera_cb) {
        auto it = g_cb_incarnation.find(cam_sel.camera_cb);
        if (it != g_cb_incarnation.end()) cam_inc = it->second;
    }
    // The scene's own identity (colour and depth objects). A camera buffer that changes, appears or
    // goes is not a change of scene: it moves `stream` below, which only the camera's consumer reads.
    const uint64_t lit_generation = lit_color ? g_lit.generation : 0;
    const uint64_t history_color = lit_color ? 0 : f.color.incarnation;
    f.scene_changed = !g_scene_stream || g_last_lit_generation != lit_generation ||
                      history_color != g_scene_key[0] || f.depth.incarnation != g_scene_key[1];
    g_last_lit_generation = lit_generation;
    if (f.scene_changed) ++g_scene_stream;
    g_scene_key[0] = history_color;
    g_scene_key[1] = f.depth.incarnation;
    f.scene_stream = g_scene_stream;
    // VARIANT: camera11/all-uploads-when-buffers-rotate
    // A game that binds a different buffer object every frame gives a new camera buffer on every
    // frame; that says nothing about the scene, and counting it as a change of inputs made DLSS
    // drop its history each frame (p40940: reset on 30 of 30 captured frames). A real cut is
    // still found from the camera's own path.
    // A frame handed over without a camera neither changes nor forgets the camera's key: the same
    // camera buffer met again afterwards is not a change of inputs.
    const bool camera_changed = have_camera && !g_collect_all &&
        (cam_sel.camera_cb != g_stream_key[2] || (cam_inc && g_stream_key[3] && cam_inc != g_stream_key[3]));
    f.selection_changed = !g_stream || f.scene_changed || history_color != g_stream_key[0] || f.depth.incarnation != g_stream_key[1] ||
                          camera_changed;
    if (f.selection_changed) ++g_stream;
    g_stream_key[0] = history_color;
    g_stream_key[1] = f.depth.incarnation;
    if (have_camera) {
        g_stream_key[2] = cam_sel.camera_cb;
        if (cam_inc || f.selection_changed) g_stream_key[3] = cam_inc;
    }
    f.stream = g_stream;
    g_last_selection = cam_sel;
    std::shared_ptr<Ctx::WorldJob> world;
    auto world_ctx = g_ctx.find(immediate);
    if (!lit_color && !taa_place && world_ctx != g_ctx.end()) {
        auto* x = world_ctx->second.get();
        FinishWorld(immediate, x);
        x->world_closed_frame = g_frame;
        world = x->world;
        // The worker publishes both the raster and the probe together.
        const bool ready = world && world->ready.load(std::memory_order_acquire);
        const bool ours = world && world->proof == f.screen_proof && world->color == f.color.resource && world->depth == f.depth.resource;
        if (ours) world->last_receipt = g_frame;
        // Delivered small: some draw went to the small pictures, or this is the Referee's comparison picture
        // (drawn at full size by plan, its draws all able to go small).
        const bool drawn_small = x->world_small_frame == g_frame && !x->world_inputs_new;
        const bool candidate = g_route.check.PrivateCandidate() && x->world_private_frame == g_frame &&
                               x->world_private_invalid != g_frame;
        if (ready && ours && candidate && world->visible_active) g_route.frame_inputs = x->tally.inputs != 0;
        if (ready && ours && candidate && !world->visible_active) {
            const uint64_t tag = ++g_world_probe_seq;
            if (world->probe.Note(immediate, tag)) {
                g_route.check.Drawn(referee::WorldCheck::Frame::Private, tag, x->tally.inputs != 0);
                x->world_inputs_new = false;
            }
        }
        const bool comparison = !drawn_small && g_world_reference.load(std::memory_order_relaxed) && x->tally_frame == g_frame && x->tally.would;
        if (ready && ours && (drawn_small || comparison) && world->level == g_world_level.load()) {
            Inside own;
            // The full-size pictures are the newer ones (the comparison picture, or full-size draws after the
            // last small one): the small pictures are made from them, so DLSS is given the whole frame.
            if (x->world_frame != g_frame) world->raster.Seed(immediate);
            g_route.frame_small = drawn_small;
            g_route.unqualified_small = drawn_small && !g_route.check.Steady();
            g_route.frame_reference = comparison;
            g_route.frame_inputs = x->tally.inputs != 0;
            if (!world->visible_active && g_route.check.WantsSample() && referee_ledger::MayLook(g_route.check.HasQualified())) {
                const uint64_t tag = ++g_world_probe_seq;
                if (world->probe.Note(immediate, tag)) g_route.frame_tag = tag;
            }
            if (drawn_small) {
                f.native_output = f.color;
                f.world_level = world->level;
                f.world_draws = x->world_draws;
                const auto lower = [&](TextureFacts& facts, ID3D11Texture2D* low) {
                    D3D11_TEXTURE2D_DESC desc{};
                    low->GetDesc(&desc);
                    facts.format = desc.Format;
                    facts.resource = IdOf(low);
                    facts.incarnation = IncarnationOf(low);
                    facts.d3d11_resource = low;
                    facts.active_w = facts.width = desc.Width;
                    facts.active_h = facts.height = desc.Height;
                };
                lower(f.color, world->raster.Color());
                lower(f.depth, world->raster.Depth());
                for (int axis = 0; axis < 2; ++axis) {
                    const float ratio = axis ? float(f.color.height) / f.native_output.height : float(f.color.width) / f.native_output.width;
                    f.raster.jitter_px[axis] *= ratio;
                    f.camera.jitter_px[axis] *= ratio;
                }
            }
        }
        if (ready && !world->visible_active) ReadWorldProbe(immediate, world->probe);
    }
    const SceneCallback cb = g_cb;
    void* user = g_cb_user;
    split.draws = f.scene_draws;
    Ctx* const reader = world_ctx != g_ctx.end() ? world_ctx->second.get() : nullptr;
    lk.unlock();
    diag::handover::Lap(diag::handover::Provider);
    bool ok = false;
    {
        Inside in; // the consumer's D3D11 calls on the game's context are not observed
        ok = cb(user, immediate, f);
    }
    OneSampleWhole(reader, color.Get());
    diag::handover::Lap(diag::handover::Rest);
    lk.lock();
    split.delivered = ok;
    if (ok) g_taa_dlaa_frame = g_taa_frame + 1;
    if (taa_place && !taa_why) {
        // Delivered: the pass's output holds DLAA's picture. Refused: the evaluator left the output untouched and the
        // game's own result stands.
        if (ok) t_taa_delivered = g_taa_frame_written = true;
        else g_taa_ledger.EvalRefused(g_taa_frame + 1);
    } else if (ok && !taa_why) g_taa_frame_under = true;
    if (!ok && f.world_level && world) {
        // Restore already placed the spatial result. A rejecting evaluator cannot repeatedly
        // reduce the next frame; the ordinary renderer and the other resolution routes resume.
        if (++world->missed_evaluations >= 3) {
            world->refused.store(true, std::memory_order_release);
            world->ready.store(false, std::memory_order_release);
        }
    }
    if (ok && f.world_level && world) world->missed_evaluations = 0;
    if (!ok) ++g_stats.missed;
    else if (g_frame == f.frame) {
        g_frame_delivered = true;
        g_last_scene_input.store(f.color.resource, std::memory_order_relaxed);
        g_frame_delivered_lit = lit_proof != 0;
        if (g_screen_enabled.load(std::memory_order_relaxed)) {
            if (lit_proof) {
                g_lit.screen.NoteDelivery(true, f.scene_draws);
                const auto deliveries = g_lit.screen.Delivered();
                if (deliveries <= 2 || (deliveries & (deliveries - 1)) == 0)
                    na::eventlog::Emit("native11_lit_role", "frame=%llu role_deliveries=%llu scene_stream=%llu",
                        (unsigned long long)f.frame, (unsigned long long)deliveries, (unsigned long long)f.scene_stream);
            } else g_screen.NoteDelivery(verified_reader, f.scene_draws);
        }
    }
}

CameraUpload CaptureUpload(const void* data, size_t size, uint32_t first_constant, bool windowed)
{
    const auto* begin = static_cast<const uint8_t*>(data);
    return {0, std::make_shared<const std::vector<uint8_t>>(begin, begin + size), first_constant, windowed};
}

void SaveCameraUpload(Id resource, uint32_t version, CameraUploads uploads)
{
    uploads.primary.version = version;
    for (auto& upload : uploads.additional) upload.version = version;
    const auto [it, first_kept] = g_cb_latest.insert_or_assign(resource, std::move(uploads));
    g_uploads_added += first_kept;
}
// WHY log, once per frame under g_mu: how often a scene draw's records were where the draw before it had left them.
void SayDrawRecords()
{
    static uint32_t frames = 0, windows = 0;
    if (++frames < 600) return;
    frames = 0;
    const auto [reused, found] = g_model.TakeRecordCounts();
    const bool on = g_quick_records.load(std::memory_order_relaxed);
    if (windows < 2 || windows % 30 == 0 || (g_copy_counts.copied && windows % 5 == 0))
        na::eventlog::Emit("native11_draw_records", "on=%d frames=600 binding_records{reused=%llu looked_up=%llu} upload_records{reused=%llu looked_up=%llu} "
                           "native11_lean_records{on=%d empty_tables_skipped=%llu driver_size_asks_skipped=%llu small_immediate_copies{total=%llu reused_storage=%llu}} "
                           "native11_lean_draw_events{on=%d viewports_in_event_lock=%llu sampler_asks_skipped=%llu} why=\"%s\"",
                           on ? 1 : 0, static_cast<unsigned long long>(reused), static_cast<unsigned long long>(found),
                           static_cast<unsigned long long>(g_places_reused), static_cast<unsigned long long>(g_places_found),
                           g_lean_records.load(std::memory_order_relaxed) ? 1 : 0,
                           static_cast<unsigned long long>(g_lean_tables_skipped.load(std::memory_order_relaxed)),
                           static_cast<unsigned long long>(g_lean_desc_skipped.load(std::memory_order_relaxed)),
                           static_cast<unsigned long long>(g_copy_counts.copied), static_cast<unsigned long long>(g_copy_counts.reused),
                           g_lean_events.load(std::memory_order_relaxed) ? 1 : 0,
                           static_cast<unsigned long long>(g_lean_vp_folded.load(std::memory_order_relaxed)),
                           static_cast<unsigned long long>(g_lean_policy_skipped.load(std::memory_order_relaxed)),
                           on ? "a scene draw with the same buffer and range in a slot as the draw before it updates the same record without searching for it; any other binding is looked up in full"
                              : "switched off ([diagnostics] dx11_quick_draw_records=0): every slot of every scene draw is looked up");
    if (windows < 3 || windows % 5 == 0) {
        const auto take = [](std::atomic<uint64_t>& n) { return static_cast<unsigned long long>(n.exchange(0, std::memory_order_relaxed)); };
        na::eventlog::Emit("native11_draw_runs", "on=%d draws_counted_only=%llu in_runs=%llu full_records=%llu "
                           "full_because{facts_changed=%llu something_else_looked=%llu another_thread_looked=%llu} not_offered_camera_search_on=%llu "
                           "why=\"since the last line: a draw with the same targets, depth use, viewport and jitter as the draw before it is only counted, "
                           "and the run is filed before anything reads the frame's record\"",
                           g_draw_runs.load(std::memory_order_relaxed) ? 1 : 0, take(g_runs_draws), take(g_runs_filed), take(g_runs_full),
                           take(g_runs_changed), take(g_runs_locked), take(g_runs_disturbed), take(g_runs_camera));
    }
    ++windows;
    g_places_reused = g_places_found = 0;
    g_copy_counts = {};
}
// `ws` and `ps`: the slots the relative layout names for the world range and the projection range.
void RememberSplitDraw(const Event& e, int ws, int ps, const CameraUpload& world, const CameraUpload& projection)
{
    const BindingKey world_binding{e.cb[ws], ws, e.cb_first[ws], e.cb_count[ws]};
    const BindingKey projection_binding{e.cb[ps], ps, e.cb_first[ps], e.cb_count[ps]};
    if (world.bytes != g_split_draw.world || projection.bytes != g_split_draw.projection ||
        world_binding != g_split_draw.world_binding || projection_binding != g_split_draw.projection_binding) {
        g_split_draw = {world.bytes, projection.bytes, world_binding, projection_binding, nullptr};
        SplitKey key{};
        size_t start = 0, length = 0;
        if (!UploadRange(world, e.cb_first[ws], e.cb_count[ws], start, length) ||
            !UploadRange(projection, e.cb_first[ps], e.cb_count[ps], start, length)) return;
        if (!MakeSplitKey(g_rel_layout, world.bytes->data(), world.bytes->size(), e.cb_first[ws] - world.first_constant, e.cb_count[ws],
                          projection.bytes->data(), projection.bytes->size(), e.cb_first[ps] - projection.first_constant, e.cb_count[ps], key)) return;
        auto [it, inserted] = g_split_votes.try_emplace(key);
        if (inserted) {
            it->second.projection = {e.cb[ps], ps, e.cb_first[ps], e.cb_count[ps], projection.version, 0};
            it->second.projection_upload = projection;
            it->second.world_buffer = e.cb[ws];
        }
        g_split_draw.vote = &it->second;
    }
    if (g_split_draw.vote) ++g_split_draw.vote->draws;
}

// Pin the immutable upload actually used by each scene range. A later upload
// or a different binding in the same ring cannot erase this draw's evidence.
void RememberSceneUploads(const Event& e, const std::vector<ExactRange>* exact = nullptr)
{
    if (e.kind != Kind::Draw || !CameraTracking() || !g_model.IsSceneDraw(e)) return;
    TscScope timed(g_tsc_camera);
    const bool quick = g_quick_records.load(std::memory_order_relaxed);
    // Ranges read at this very draw stand for the draw's own upload version. The table (28 entries, each holding a
    // shared pointer) is built only for a draw that has exact ranges: built and torn down on every scene draw it cost
    // about a twentieth of the game thread's time on the 1,800-draw stand-in, and an empty table answers nothing.
    std::optional<std::array<CameraUpload, kCbBindSlots>> exact_upload;
    if ((exact && !exact->empty()) || !g_lean_records.load(std::memory_order_relaxed)) exact_upload.emplace();
    else g_lean_tables_skipped.fetch_add(1, std::memory_order_relaxed);
    if (exact && exact_upload) {
        for (const auto& r : *exact) {
            if (r.slot < 0 || r.slot >= kCbBindSlots || !r.upload.bytes || !e.cb[r.slot] ||
                r.upload.first_constant != e.cb_first[r.slot] ||
                r.upload.bytes->size() != size_t(e.cb_count[r.slot]) * 16) continue;
            (*exact_upload)[r.slot] = r.upload;
            (*exact_upload)[r.slot].version = g_model.CbVersion(e.cb[r.slot]);
        }
    }
    const auto upload_for = [&](int slot) -> const CameraUpload* {
        if (exact_upload && (*exact_upload)[slot].bytes) return &(*exact_upload)[slot];
        if (!quick) return UploadForDraw(e.cb[slot], e.cb_first[slot], e.cb_count[slot]);
        UploadPlace& p = g_upload_place[slot];
        if (p.cb != e.cb[slot]) { p = {}; p.cb = e.cb[slot]; }
        if (!p.latest && !(p.absent && p.added == g_uploads_added)) {
            const auto it = g_cb_latest.find(p.cb);
            p.absent = it == g_cb_latest.end();
            p.added = g_uploads_added;
            if (!p.absent) p.latest = &it->second;
        }
        return p.latest ? UploadFrom(*p.latest, g_model.CbVersionAt(slot, p.cb), e.cb_first[slot], e.cb_count[slot]) : nullptr;
    };
    const CameraUpload* split[2]{};
    const int ws = static_cast<int>(g_rel_layout.world_binding), ps = static_cast<int>(g_rel_layout.projection_binding);
    // While the layout is being learned: this draw takes part if it binds the projection range found.
    const bool learning = g_rel_learner.armed();
    const int lp = learning ? static_cast<int>(g_rel_learner.projection_binding()) : -1;
    bool learn_draw = false;
    for (int slot = 0; slot < kCbBindSlots; ++slot) {
        if (!e.cb[slot]) continue;
        const auto* upload = upload_for(slot);
        if (!upload || !upload->bytes) continue;
        UploadPlace& p = g_upload_place[slot];
        if (quick && p.kept && p.cb == e.cb[slot] && p.first == e.cb_first[slot] && p.count == e.cb_count[slot]) {
            CameraUpload& kept = *p.kept;
            if (kept.version != upload->version || kept.bytes != upload->bytes || kept.first_constant != upload->first_constant ||
                kept.windowed != upload->windowed) kept = *upload;
            ++g_places_reused;
        } else {
            CameraUpload& kept = g_scene_uploads[{e.cb[slot], slot, e.cb_first[slot], e.cb_count[slot]}];
            kept = *upload;
            if (quick) {
                if (p.cb != e.cb[slot]) { p = {}; p.cb = e.cb[slot]; }
                p.first = e.cb_first[slot];
                p.count = e.cb_count[slot];
                p.kept = &kept;
            }
            ++g_places_found;
        }
        if (slot == ws) split[0] = upload;
        else if (slot == ps) split[1] = upload;
        if (slot == lp) {
            size_t start = 0, length = 0;
            learn_draw = UploadRange(*upload, e.cb_first[slot], e.cb_count[slot], start, length) &&
                         length == g_rel_learner.projection_size();
        }
    }
    if (split[0] && split[1] && !g_derive_down) RememberSplitDraw(e, ws, ps, *split[0], *split[1]);
    if (!learn_draw) return;
    for (int slot = 0; slot < kCbSlots; ++slot) { // vertex ranges: a world transform is a vertex input
        if (slot == lp || !e.cb[slot]) continue;
        const auto* upload = upload_for(slot);
        size_t start = 0, length = 0;
        if (!upload || !UploadRange(*upload, e.cb_first[slot], e.cb_count[slot], start, length)) continue;
        g_rel_learner.NoteDraw(static_cast<uint64_t>(slot), upload->bytes->data() + start, length);
    }
}
// Called in immediate draw order and while replaying executed command lists.
void NoteViewportDraw(const Event& e, uint64_t live_sample, uint32_t n, uint64_t vertices)
{
    if (!g_vpj_route.load(std::memory_order_relaxed) || e.kind != Kind::Draw) return;
    // WHY log: draws into the scene colour that kept the game's own viewport on a frame whose
    // depth-tested scene draws were shifted (full-screen and untested passes).
    if (!e.viewport_sample && g_vpj_executed.Result().packed && e.rt0 && e.rt0 == g_sel_color.load(std::memory_order_relaxed)) {
        g_vpj_frame_unshifted += n;
        if (e.still_class == kStillFullScreen && live_sample) g_vpj_frame_still_by[kStillFullScreen] += n;
        if (g_left_name_frame.load(std::memory_order_relaxed) && g_left_named < 32) {
            ++g_left_named;
            const bool live = live_sample != 0;
            na::eventlog::Emit("native11_left_draw",
                "frame=%llu class=%s vertices=%llu depth_test=%d depth_bound=%s rt_count=%u deferred_list=%d why=\"%s\"",
                static_cast<unsigned long long>(g_frame), !live ? "after_handover" : e.still_class ? StillClassName(e.still_class) : "tested_or_other",
                static_cast<unsigned long long>(e.vertices), e.depth_test ? 1 : 0,
                !e.depth ? "none" : e.depth == g_sel_depth.load(std::memory_order_relaxed) ? "scene" : "other", unsigned(e.rt_count),
                e.still_class == kStillDeferred ? 1 : 0,
                !live ? "drawn into the scene colour after the hand-over: not part of what DLSS resolves, left on the game's grid by design"
                : e.still_class == kStillFullScreen ? "a full-screen pass (the coverage trial tries it last)"
                : e.still_class ? "an untested scene mesh the overlay rule left on the game's grid (the coverage trial may move its class)"
                : "kept the game's viewport for another reason");
        }
    }
    if (e.viewport_sample) {
        g_vpj_frame_shader_depth += e.viewport_shader_depth ? n : 0u;
        g_vpj_frame_still_moved += e.viewport_still_mesh ? n : 0u;
        g_vpj_frame_overlay_moved += e.viewport_overlay ? n : 0u;
        g_vpj_frame_shifted_vertices += vertices;
    } else if (live_sample && e.depth && e.vertices > kFullScreenPassVertices &&
               (e.depth == g_sel_depth.load(std::memory_order_relaxed) || e.depth == g_sel_depth2.load(std::memory_order_relaxed))) {
        // The sample is still live (the picture has not been handed over) and this mesh did not take it.
        g_vpj_frame_still_meshes += n;
        g_vpj_frame_still_untested += e.depth_test ? 0u : n;
        g_vpj_frame_still_vertices += vertices;
        g_vpj_frame_still_by[e.still_class < kStillClasses ? e.still_class : kStillOther] += n;
    }
    if ((!e.depth_test && !e.viewport_shader_depth) || !g_model.IsSceneDraw(e)) return;
    // A screen pass the rule left on the game's grid is not a scene mesh drawn with another sample: it has no
    // vote. With its vote every jittered frame read as drawn with two samples, measured motion was preferred
    // and object replay dropped, frame after frame. DX12 counts only the draws that took the sample.
    if (e.viewport_rule_still && !e.viewport_sample) return;
    g_vpj_executed.Include({e.viewport_sample, e.viewport_border, false, false, n});
    if (e.viewport_sample) g_vpj_frame_draws += n;
}
void NoteViewportDraw(const Event& e) { NoteViewportDraw(e, g_vpj_sample.load(std::memory_order_relaxed), 1, e.vertices); }

// Depth direction evidence (depth_direction.hpp), in immediate draw order and while replaying
// executed command lists, under g_mu: writes into the selected depth and its clears. Draws after
// the scene was handed over are the HUD's and are not evidence about the scene.
void NoteDepthDirection(const Event& e, uint32_t n = 1)
{
    const Id depth = g_model.Current().depth;
    if (!depth) return;
    if (e.kind == Kind::Draw) {
        if (e.depth == depth && e.depth_func && !g_frame_fired) g_depth_dir.NoteWrite(e.depth_func, n);
    } else if (e.kind == Kind::ClearDepth && e.resource == depth && !g_frame_fired) {
        g_depth_dir.NoteClear(e.clear_depth);
    }
}

// ---------------------------------------------------------------- events
void StopViewportJitterAfterScene();
void PainterFinish(ID3D11DeviceContext* c);
// A depth/blend variant of the same shader can occupy another pass.
uint64_t PlacementWriter(const Event& e, uint64_t shader)
{
    return shader ? (shader << 8) | (uint64_t(e.depth_test) << 7) | (uint64_t(e.depth_func) << 3) | std::min<uint8_t>(7, e.rt_count) : 0;
}
void TrackPlacementWrite(const Event& e, const Ctx* live = nullptr)
{
    if (e.kind == Kind::Draw && g_lit.Learned() && g_lit.Peer(e.rt0)) {
        auto& view = g_lit.written[e.rt0 == g_lit.members[1]];
        view = {};
        if (live && e.depth == g_lit.depth && !live->rt_view.mip && !live->rt_view.slice &&
            live->vp_n == 1 && live->vp_x == 0.f && live->vp_y == 0.f &&
            live->vp_w > 0.f && live->vp_h > 0.f) {
            view = {UINT(live->vp_w), UINT(live->vp_h), live->rt_view.format,
                    live->ds_view.format, live->ds_view.mip, live->ds_view.slice};
        }
    }
    // The lighting read has already been admitted with live, intact depth.
    // Clearing depth in a later pass cannot change the color it read.
    if (g_lit.observed_member &&
        ((e.kind == Kind::Draw && g_lit.Peer(e.rt0)) || (e.kind == Kind::ColorWrite && g_lit.Peer(e.resource)))) {
        g_lit.screen.Write(0);
        const auto index = g_lit.observed_member == g_lit.members[1];
        if (g_lit.observed_proven) g_lit.Revoke(g_lit.proofs[index], g_frame);
        g_lit.observed_member = g_lit.observed_write = 0;
    }
    if (!g_screen.Adaptive() || !g_screen_enabled.load(std::memory_order_relaxed)) return;
    const auto& scene = g_model.Current();
    if (!scene.valid()) return;
    if (e.kind == Kind::Draw && (e.rt0 == scene.color || g_model.IsSceneDraw(e))) {
        g_screen.Write(PlacementWriter(e, e.placement_writer));
    } else if ((e.kind == Kind::ColorWrite && e.resource == scene.color) ||
               (e.kind == Kind::ClearDepth && e.resource == scene.depth)) {
        g_screen.Write(0);
    }
}

// The draws counted since the run's first one, filed together: what Emit does for a draw, `more` times over. The parts it
// leaves out do the same thing however often they run (the scene's viewport, the lit pair's written view).
void FileDrawRun()
{
    const uint64_t n = g_run.more, vertices = g_run.vertices;
    if (!n) return;
    g_run.more = g_run.vertices = 0;
    const Event& e = g_run.event;
    const auto& scene = g_model.Current();
    if (g_screen.Adaptive() && g_screen_enabled.load(std::memory_order_relaxed) && scene.valid() &&
        (e.rt0 == scene.color || g_model.IsSceneDraw(e)))
        g_screen.WriteRepeats(n, PlacementWriter(e, g_run.writer));
    g_model.FeedRepeats(e, n, vertices);
    NoteViewportDraw(e, g_run.facts.live_sample, static_cast<uint32_t>(n), vertices);
    NoteDepthDirection(e, static_cast<uint32_t>(n));
    g_runs_draws.fetch_add(n, std::memory_order_relaxed);
    g_runs_filed.fetch_add(1, std::memory_order_relaxed);
}

void Emit(Ctx* x, ID3D11DeviceContext* c, const Event& e, CameraUploads uploads = {}, const ExactSet& exact = {},
          bool pixel_read = false, const SceneViewport* scene_vp = nullptr, const DrawRunFacts* run = nullptr)
{
    if (x->deferred) {
        if (x->events.size() >= kMaxListEvents) {
            x->events_truncated = true;
            return;
        }
        x->events.push_back(e);
        if (e.kind == Kind::Draw && (exact.get() != x->exact_recorded || !x->exact_recorded_any) &&
            (exact || x->exact_recorded)) {
            x->draw_bytes.emplace_back(x->events.size() - 1, exact);
            x->exact_recorded = exact.get();
            x->exact_recorded_any = true;
        }
        if (e.kind == Kind::CbUpdate && uploads.primary.bytes)
            x->cb_bytes.emplace_back(x->events.size() - 1, std::move(uploads));
        return;
    }
    AdoptDrawRun();
    std::unique_lock<ModelMutex> l(g_mu);
    const auto& scene = g_model.Current();
    if (scene_vp && e.depth == scene.depth) { // a scene draw's viewport, filed first as under its own lock before
        g_scene_vp_x = scene_vp->x;
        g_scene_vp_y = scene_vp->y;
        g_scene_vp_w = scene_vp->w;
        g_scene_vp_h = scene_vp->h;
    }
    // VARIANT: point/native11-screen-verified
    const bool screen_enabled = g_screen_enabled.load(std::memory_order_relaxed);
    const bool screen_verified = pixel_read && screen_enabled && g_screen.Verified(scene.color, scene.depth);
    // Let discovery run alongside normal delivery until a proven reader can
    // take its place. A search with no suitable reader must not claim the frame.
    // VARIANT: point/native11-adaptive-reader
    const bool adaptive_read = pixel_read && screen_enabled && g_screen.ReservesPixelRead() &&
        scene.color != g_backbuffer && scene.color_info.samples == 1;
    const auto reserve_lit = [&] { return screen_enabled && g_lit.steer && g_lit.Predicted(g_model); };
    if (TaaHoldsHandover()) {
        // The hand-over waits for the game's temporal pass (TaaBeforePass).
        g_taa_scene_ready = g_taa_scene_ready || (e.kind == Kind::Read && g_model.ShouldFireBeforeRead(e.resource)) ||
                            (e.kind == Kind::Draw && g_model.ShouldFireBeforeDraw(e));
    } else if (e.kind == Kind::Read && !screen_verified && !adaptive_read && g_model.ShouldFireBeforeRead(e.resource) && !reserve_lit()) {
        if (pixel_read && screen_enabled) {
            g_screen.SetScene(scene.color, scene.depth);
            g_screen.NoteOrdinalPixel(g_model.SceneDrawsThisFrame());
        }
        g_model.MarkFired();
        PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
        Fire(c, l, Boundary::BeforeRead);
        StopViewportJitterAfterScene();
    } else if (e.kind == Kind::Draw && g_model.ShouldFireBeforeDraw(e) && !reserve_lit()) {
        g_model.MarkFired();
        PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
        Fire(c, l, Boundary::BeforeHud);
        StopViewportJitterAfterScene();
    }
    TrackPlacementWrite(e, x);
    const uint32_t v = g_model.Feed(e);
    RememberSceneUploads(e, exact.get());
    NoteViewportDraw(e);
    NoteDepthDirection(e);
    if (e.kind == Kind::CbUpdate && uploads.primary.bytes)
        SaveCameraUpload(e.resource, v, std::move(uploads));
    if (run && g_model.NextDrawCannotFire(e)) {
        g_run.ctx = x;
        g_run.facts = *run;
        g_run.event = e;
        g_run.more = g_run.vertices = 0;
        g_run.owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_run.disturbed.store(false, std::memory_order_relaxed);
        g_run.open.store(true, std::memory_order_relaxed);
    }
}

// Viewport jitter, before a game draw is forwarded: a depth-tested draw into the scene depth gets
// the game's viewports moved by this frame's sample; any other draw gets the game's own back.
// The picture has been handed over: what the game draws after that (marks and HUD that still test
// the scene depth) is not part of what DLSS resolves, so it must not move with the sample.
// Bound offset copies go back to the game's own viewports at the next draw.
void StopViewportJitterAfterScene()
{
    g_coarse_open.store(false, std::memory_order_relaxed); // the scene is handed over: nothing after it is shaded in blocks
    if (g_vpj_sample.load(std::memory_order_relaxed)) {
        g_vpj_sample.store(0, std::memory_order_release);
        g_vpj_stopped_after_scene.fetch_add(1, std::memory_order_relaxed);
    }
}
// A scene can write a depth-like texture as colour and test against that
// same raster later in its mesh shaders, with hardware depth testing off.
// Move these readers only when their producer actually took this sample.
void VpjBeforeDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices = 0)
{
    const uint64_t sample = g_vpj_sample.load(std::memory_order_acquire);
    const bool on = sample != 0;
    x->vpj_shader_depth = x->vpj_still_mesh = false;
    x->vpj_want = false;
    x->vpj_screen_pass = false;
    if (!on && !x->vpj_applied) return;
    Id scene_depth = g_sel_depth.load(std::memory_order_relaxed);
    // VARIANT: scene/after-layers-second-depth
    // The scene goes on with a second depth buffer: draws tested against it take the same sample.
    if (const Id second = g_sel_depth2.load(std::memory_order_relaxed); second && x->depth == second && scene_depth) scene_depth = second;
    // Every depth-tested draw into the scene depth moves, whatever colour target is bound: a depth
    // prepass (no colour target) and the colour passes tested against it must rasterise at the same
    // sub-pixel position, or the later passes fail their depth test over whole surfaces
    // (p42728: triangles dropped to black, differently for each sample).
    const auto& layer = x->raster_depth_layer;
    if (on && !x->deferred && !x->depth_test && vertices > kFullScreenPassVertices &&
        x->material_layer_target && x->rt_count > 1 && scene_depth && x->depth == scene_depth &&
        layer.depth == scene_depth && layer.sample == sample && layer.pixel_reads.any() &&
        layer.frame == g_exact_frame.load(std::memory_order_relaxed)) {
        x->vpj_shader_depth = x->vp_n == 1 && x->vp_x == 0.f && x->vp_y == 0.f &&
            x->vp_w == float(x->target_width) && x->vp_h == float(x->target_height) &&
            x->target_width == g_sel_depth_w.load(std::memory_order_relaxed) &&
            x->target_height == g_sel_depth_h.load(std::memory_order_relaxed) &&
            layer.min_depth == x->vps[0].MinDepth && layer.max_depth == x->vps[0].MaxDepth;
    }
    // VARIANT: referee/sample-locked-dropout
    // The Referee saw pixels drop out on some samples: while it asks, a scene mesh no rule above
    // moved takes the full sample as well (any target; never a full-screen pass). Immediate context
    // only: there the sample is cleared the moment the picture is handed over, so nothing after the
    // scene moves; a deferred recording has no such order until it is executed.
    if (on && !x->deferred && !x->vpj_shader_depth && g_vpj_still_asked.load(std::memory_order_relaxed)) {
        neural_alias::StillMesh mesh;
        mesh.asked = mesh.active = true;
        mesh.tests_depth = x->depth_test;
        mesh.scene_depth_bound = scene_depth && x->depth == scene_depth;
        mesh.mesh = vertices > kFullScreenPassVertices;
        mesh.scene_viewport = x->vp_n == 1 && x->vp_x == 0.f && x->vp_y == 0.f &&
            x->vp_w == float(g_sel_depth_w.load(std::memory_order_relaxed)) &&
            x->vp_h == float(g_sel_depth_h.load(std::memory_order_relaxed));
        x->vpj_still_mesh = neural_alias::StillMeshTakesJitter(mesh);
    }
    // VARIANT: jitter/scene-overlays: An untested mesh drawn into the scene's own colour picture through
    // the scene viewport, while the sample is in force (immediate context: the sample is cleared at the
    // hand-over), is scene content laid over the terrain: it takes the sample like the depth-tested draws.
    x->vpj_overlay = false;
    x->vpj_still_class = kStillNone;
    if (on && !x->depth_test && !x->vpj_shader_depth && !x->vpj_still_mesh && scene_depth && x->depth == scene_depth &&
        vertices > kFullScreenPassVertices) {
        neural_alias::SceneOverlay o;
        o.enabled = g_vpj_overlays.load(std::memory_order_relaxed);
        o.active = !x->deferred;
        o.scene_depth_bound = true;
        o.mesh = true;
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        o.scene_colour = colour && x->rt0 == colour;
        o.reads_stationary_layer = x->stationary.frame == g_exact_frame.load(std::memory_order_relaxed) && x->stationary.pixel_reads.any();
        o.scene_viewport = x->vp_n == 1 && x->vp_x == 0.f && x->vp_y == 0.f &&
            x->vp_w == float(g_sel_depth_w.load(std::memory_order_relaxed)) &&
            x->vp_h == float(g_sel_depth_h.load(std::memory_order_relaxed));
        x->vpj_overlay = neural_alias::SceneOverlayTakesJitter(o);
        if (!x->vpj_overlay)
            x->vpj_still_class = x->deferred ? kStillDeferred : !o.scene_colour ? kStillOtherTarget : !o.scene_viewport ? kStillOwnViewport
                               : !o.enabled ? kStillRuleOff : o.reads_stationary_layer ? kStillStationarySource : kStillOther;
    }
    // A full-screen pass into the scene colour while the sample is in force (before the hand-over): left still by
    // design; the Referee's coverage trial may try it, last.
    bool force = false;
    if (on && !x->depth_test && !x->vpj_shader_depth && !x->vpj_still_mesh && !x->vpj_overlay && vertices && vertices <= kFullScreenPassVertices) {
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        if (colour && x->rt0 == colour) x->vpj_still_class = kStillFullScreen;
    }
    // VARIANT: referee/depth-reading-screen-pass (core/screen_depth_reader.hpp): a full-screen pass with no scene depth
    // tested that reads the scene depth onto a side picture (fog, atmosphere), and the pass that copies that picture
    // back into the scene colour. Two Referee classes try them: the game's real depth, or the sample.
    x->side_real_depth = false;
    if (on && !x->deferred && !x->vpj_shader_depth && !x->vpj_still_mesh && !x->vpj_overlay && vertices &&
        vertices <= kFullScreenPassVertices) {
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
        if (g_side_pictures_frame != frame) { g_side_pictures_frame = frame; for (auto& p : g_side_pictures) p = 0; }
        na::referee::ScreenDepthReader r;
        r.sample_live = r.screen_pass = true;
        r.tests_scene_depth = scene_depth && x->depth == scene_depth && x->depth_test;
        r.reads_scene_depth = x->depth_reads.slots[static_cast<size_t>(DepthStage::Pixel)].any();
        r.writes_scene_colour = colour && x->rt0 == colour;
        r.has_target = x->rt0 != 0;
        r.scene_size = x->target_width && x->target_width == g_sel_depth_w.load(std::memory_order_relaxed) &&
                       x->target_height == g_sel_depth_h.load(std::memory_order_relaxed);
        const bool reader = na::referee::IsSideDepthReader(r);
        bool copy_back = false;
        if (!reader && r.writes_scene_colour && g_side_pictures[0]) {
            na::referee::SideCopyBack cb;
            cb.sample_live = cb.screen_pass = cb.writes_scene_colour = true;
            constexpr UINT kSlots = 16;
            ID3D11ShaderResourceView* views[kSlots] = {};
            Inside in;
            c->PSGetShaderResources(0, kSlots, views);
            for (auto* view : views) {
                if (!view) continue;
                const Id id = ResourceOfView(view);
                view->Release();
                for (const Id p : g_side_pictures) cb.reads_side_picture = cb.reads_side_picture || (p && p == id);
            }
            copy_back = na::referee::IsSideCopyBack(cb);
        }
        if (reader) {
            bool known = false;
            for (const Id p : g_side_pictures) known = known || p == x->rt0;
            for (auto& p : g_side_pictures) if (!known && !p) { p = x->rt0; known = true; }
        }
        if (reader || copy_back) {
            using L = na::referee::LeftClass;
            const uint32_t mask = g_cov_mask.load(std::memory_order_acquire);
            const int trial = g_cov_trial.load(std::memory_order_relaxed);
            bool real = (mask >> unsigned(L::DepthReaderRealDepth)) & 1u, sample_on = (mask >> unsigned(L::DepthReaderOnSample)) & 1u;
            // Put back by an earlier trial: that pass stays as the game drew it, the class goes on for the others.
            const auto still = [&](L cls) {
                const uint64_t sig = CoverageSignature(x->pixel_shader, vertices, uint8_t(0x40u + unsigned(cls)));
                std::lock_guard<std::mutex> lock(g_cov_m);
                if (g_cov_still_sigs.count(sig)) { g_cov_kept_still.fetch_add(1, std::memory_order_relaxed); return true; }
                if (trial == int(cls)) g_cov_trial_sigs.insert(sig);
                return false;
            };
            if (real && still(L::DepthReaderRealDepth)) real = false;
            if (sample_on && still(L::DepthReaderOnSample)) sample_on = false;
            const auto act = na::referee::SideReaderActs(real, sample_on, copy_back);
            x->side_real_depth = act.real_depth;
            if (act.on_sample) {
                force = true;
                x->vpj_still_class = kStillNone;
                g_cov_moved.fetch_add(1, std::memory_order_relaxed);
                g_side_on_sample.fetch_add(1, std::memory_order_relaxed);
            } else if (reader) {
                g_side_frame_left.fetch_add(1, std::memory_order_relaxed);
            }
            if (act.real_depth) g_side_real_depth.fetch_add(1, std::memory_order_relaxed);
            (reader ? g_side_readers : g_side_copy_backs).fetch_add(1, std::memory_order_relaxed);
        }
    }
    // VARIANT: referee/coverage-trial: the classes the Referee moves onto the sample, draw signature by draw signature.
    if (on && x->vpj_still_class != kStillNone) {
        const uint32_t mask = g_cov_mask.load(std::memory_order_acquire);
        const int cls = CoverageClassOf(x->vpj_still_class);
        if (cls >= 0 && (mask >> unsigned(cls)) & 1u) {
            const uint64_t sig = CoverageSignature(x->pixel_shader, vertices, x->vpj_still_class);
            std::lock_guard<std::mutex> lock(g_cov_m);
            if (g_cov_still_sigs.count(sig)) {
                g_cov_kept_still.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (g_cov_trial.load(std::memory_order_relaxed) == cls) g_cov_trial_sigs.insert(sig);
                g_cov_moved.fetch_add(1, std::memory_order_relaxed);
                if (x->vpj_still_class == kStillFullScreen) force = true;
                else x->vpj_overlay = true;
                x->vpj_still_class = kStillNone;
            }
        }
    }
    const bool tests_scene_depth = x->depth_test || x->vpj_shader_depth || x->vpj_still_mesh || x->vpj_overlay;
    const bool scene = on && scene_depth && x->depth == scene_depth && tests_scene_depth;
    if (scene && !x->vp_n) g_vpj_unknown.fetch_add(1, std::memory_order_relaxed);
    // It reads the scene depth in its pixel shader (bound for reading, or tested through a read-only view):
    // that is what makes it a pass over the scene's pictures and not a small mesh such as a pane of glass.
    const bool reads_scene_depth = x->depth_read_only || x->depth_reads.slots[static_cast<size_t>(DepthStage::Pixel)].any();
    const bool screen_pass = on && x->depth_test && !x->depth_writes && reads_scene_depth && !x->vpj_shader_depth && !x->vpj_still_mesh && !force && vertices &&
        vertices <= kFullScreenPassVertices && scene_depth && x->depth == scene_depth &&
        g_vpj_screen_pass_rule.load(std::memory_order_relaxed);
    if (screen_pass) g_vpj_screen_pass_still.fetch_add(1, std::memory_order_relaxed);
    x->vpj_screen_pass = screen_pass;
    const bool want = (!screen_pass && WantsViewportJitter(on, x->depth, scene_depth, tests_scene_depth, x->vp_n)) ||
                      (on && x->vp_n && (force || (x->vpj_overlay && x->depth != scene_depth)));
    x->vpj_want = want;
    const UINT n = x->vp_n;
    if (want) {
        g_vpj_draws.fetch_add(1, std::memory_order_relaxed);
    } else if (!x->vpj_applied) {
        return;
    }
    if (want && x->vpj_applied && x->vpj_sample == sample) return;
    float offset[2]{};
    static_assert(sizeof(offset) == sizeof(sample));
    std::memcpy(offset, &sample, sizeof(offset));
    D3D11_VIEWPORT v[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    if (want) {
        ViewportRect r[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        for (UINT i = 0; i < n; ++i) r[i] = {x->vps[i].TopLeftX, x->vps[i].TopLeftY, x->vps[i].Width, x->vps[i].Height};
        x->vpj_border = JitterViewports(r, n, offset[0], offset[1],
            g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed),
            g_vpj_border.load(std::memory_order_relaxed));
        for (UINT i = 0; i < n; ++i) {
            v[i] = x->vps[i];
            v[i].TopLeftX = r[i].x;
            v[i].TopLeftY = r[i].y;
            v[i].Width = r[i].w;
            v[i].Height = r[i].h;
        }
        x->vpj_applied = true;
        x->vpj_sample = sample;
        g_vpj_sets.fetch_add(1, std::memory_order_relaxed);
    } else {
        x->vpj_applied = false;
        if (!n) return; // nothing known to hand back; the game sets its own before relying on them
        for (UINT i = 0; i < n; ++i) v[i] = x->vps[i];
        g_vpj_restores.fetch_add(1, std::memory_order_relaxed);
    }
    x->world_bound.vp_stale = true;
    O(c, x).rs_vp(c, n, v); // the original: not a change of the game's viewports
}

// The ranges of large no-overwrite buffers this draw binds, read now. A range is read once it has
// stayed bound for a second scene draw (per-object constants change every draw and are left alone;
// the constants a whole view shares stay), and again after a discard or a new frame.
ExactSet ExactForDraw(ID3D11DeviceContext* c, Ctx* x)
{
    if (x->large.empty()) return {};
    const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
    bool changed = false;
    int want[kCbBindSlots];
    int wanted = 0;
    for (int s = 0; s < kCbBindSlots; ++s) {
        Ctx::ExactSlot& k = x->exact[s];
        const Id id = x->cb[s];
        const uint32_t first = x->cb_first[s], count = x->cb_num[s];
        const auto it = id ? x->large.find(id) : x->large.end();
        if (it == x->large.end() || !it->second.no_overwrite || !count || count > kExactMaxConstants ||
            first > UINT16_MAX || (uint64_t(first) + count) * 16 > it->second.size || x->mapped.count(id)) {
            if (k.id) { changed = changed || k.bytes; k = {}; }
            continue;
        }
        if (k.id == id && k.first == first && k.count == count && k.epoch == it->second.epoch && k.frame == frame) {
            if (k.bytes) continue;
            if (++k.repeats >= 1) want[wanted++] = s;
            continue;
        }
        changed = changed || k.bytes;
        k = {};
        k.id = id; k.first = first; k.count = count; k.epoch = it->second.epoch; k.frame = frame;
    }
    // One mapping per buffer per draw serves every slot that waits on it.
    for (int i = 0; i < wanted; ++i) {
        Ctx::ExactSlot& k = x->exact[want[i]];
        if (k.bytes) continue;
        auto* buffer = reinterpret_cast<ID3D11Buffer*>(k.id); // bound on this context now, so alive
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = E_FAIL;
        {
            Inside in;
            // The object at this address must still be the buffer the game mapped (same kind and size).
            D3D11_BUFFER_DESC d{};
            buffer->GetDesc(&d);
            const auto known = x->large.find(k.id);
            if (known != x->large.end() && d.Usage == D3D11_USAGE_DYNAMIC && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) &&
                d.ByteWidth == known->second.size)
                hr = O(c, x).map(c, buffer, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m);
        }
        if (FAILED(hr) || !m.pData) {
            g_exact_failed.fetch_add(1, std::memory_order_relaxed);
            x->large.erase(k.id); // this context cannot map it this way now; the kept windows remain
            k = {};
            continue;
        }
        const auto* base = static_cast<const uint8_t*>(m.pData);
        for (int j = i; j < wanted; ++j) {
            Ctx::ExactSlot& o = x->exact[want[j]];
            if (o.id != k.id || o.bytes) continue;
            o.bytes = std::make_shared<const std::vector<uint8_t>>(base + size_t(o.first) * 16,
                                                                 base + (size_t(o.first) + o.count) * 16);
            g_exact_reads.fetch_add(1, std::memory_order_relaxed);
            changed = true;
        }
        {
            Inside in;
            O(c, x).unmap(c, buffer, 0);
        }
    }
    if (changed) {
        auto set = std::make_shared<std::vector<ExactRange>>();
        for (int s = 0; s < kCbBindSlots; ++s) {
            const Ctx::ExactSlot& k = x->exact[s];
            if (k.bytes) set->push_back({s, CameraUpload{0, k.bytes, k.first, true}});
        }
        if (set->empty()) x->exact_set.reset(); else x->exact_set = std::move(set);
    }
    if (x->exact_set) g_exact_draws.fetch_add(1, std::memory_order_relaxed);
    return x->exact_set;
}

// Coarse shading before a game draw (SetSceneCoarseShading): the draws that take the scene's sample are
// the draws shaded in blocks, one rule with the DX12 route (observe/producers.cpp); with no sample this
// frame, the depth-tested draws into the scene depth until the scene is handed over.
void CoarseApply(ID3D11DeviceContext* c, Ctx* x, uint32_t rate)
{
    Inside in;
    ID3D11Device* dev = g_device_raw.load(std::memory_order_acquire);
    if (coarse::Apply(c, dev, rate, x->vp_n, g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed))) {
        x->coarse_rate = rate;
        (rate ? g_coarse_sets : g_coarse_restores).fetch_add(1, std::memory_order_relaxed);
    } else {
        g_coarse_failures.fetch_add(1, std::memory_order_relaxed);
        if (!rate) x->coarse_rate = 0; // nothing more can be done about it
    }
}
void CentredTargets(ID3D11DeviceContext* c, Ctx* x, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv); // below
void CoarseBeforeDraw(ID3D11DeviceContext* c, Ctx* x)
{
    const uint32_t rate = g_coarse.load(std::memory_order_relaxed);
    if (!rate && !x->coarse_rate) return;
    bool want = false;
    if (rate && g_coarse_open.load(std::memory_order_relaxed)) {
        if (g_vpj_sample.load(std::memory_order_relaxed)) want = x->vpj_want;
        else {
            const Id scene_depth = g_sel_depth.load(std::memory_order_relaxed);
            want = scene_depth && x->depth == scene_depth && x->depth_test && x->vp_n;
        }
    }
    const uint32_t r = want ? rate : 0;
    if (r) g_coarse_draws.fetch_add(1, std::memory_order_relaxed);
    if (r && x->centred) { // the level was chosen with these targets bound: their samples go back to where they were first
        ComPtr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        ComPtr<ID3D11DepthStencilView> dsv;
        ID3D11RenderTargetView* raw[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        {
            Inside own;
            c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw, &dsv);
        }
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) rtvs[i].Attach(raw[i]);
        CentredTargets(c, x, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw, dsv.Get());
    }
    if (r != x->coarse_rate) CoarseApply(c, x, r);
}

// ---- The Referee asks who painted (core/referee_painter.hpp) -------------------------------------------
// One frame, when the coverage trial has edges that ignore the jitter and no class of draws left to try:
// every pass in draw order with its targets, depth use, viewport, jitter state and the pictures it reads, and
// on a few lines of the scene picture which pass changed each pixel and which changed it last, by distance.
// The game's immediate context only (a recorded list's draws are not seen one by one); a few times a run.
struct PainterProbe {
    std::atomic<bool> asked{false};
    uint64_t seen = 0;
    bool active = false;
    unsigned runs = 0;
    uint64_t last_tick = 0, frame = 0;
    na::referee::painter::Recorder rec;
    ComPtr<ID3D11Resource> colour, depth;
    ComPtr<ID3D11Texture2D> lines;
    UINT colour_sub = 0, width = 0, height = 0, bpp = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT rows[na::referee::painter::kRows] = {};
    const char* why_no_pixels = nullptr;
} g_painter;
constexpr unsigned kPainterRuns = 3;          // frames looked at in one run of the game
constexpr uint64_t kPainterApartMs = 20000;   // and no closer together than this

void PainterAsk(uint64_t count)
{
    if (count == g_painter.seen) return;
    g_painter.seen = count;
    if (count) g_painter.asked.store(true, std::memory_order_relaxed);
}
UINT PainterBytes(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: return 4;
    default: return 0;
    }
}
// Called where a frame's sample is set (Present).
void PainterFrame(bool sample_live)
{
    auto& p = g_painter;
    if (p.active) { // the frame before never handed its scene over: say what was seen
        ComPtr<ID3D11DeviceContext> immediate;
        if (ID3D11Device* dev = g_device_raw.load(std::memory_order_acquire)) dev->GetImmediateContext(&immediate);
        PainterFinish(immediate.Get());
    }
    if (!sample_live || p.runs >= kPainterRuns || !p.asked.load(std::memory_order_relaxed)) return;
    const uint64_t tick = GetTickCount64();
    if (p.runs && tick - p.last_tick < kPainterApartMs) return;
    p.asked.store(false, std::memory_order_relaxed);
    p.last_tick = tick;
    ++p.runs;
    p.frame = g_frame;
    p.rec.Begin();
    p.colour.Reset();
    p.depth.Reset();
    p.lines.Reset();
    p.width = p.height = p.bpp = 0;
    p.why_no_pixels = nullptr;
    p.active = true;
}
// The lines of the scene picture as they are now, into `slot`. Caller is Inside.
void PainterKeep(ID3D11DeviceContext* c, unsigned slot)
{
    auto& p = g_painter;
    if (!p.lines || !p.colour) return;
    for (unsigned r = 0; r < na::referee::painter::kRows; ++r) {
        const D3D11_BOX box{0, p.rows[r], 0, p.width, p.rows[r] + 1, 1};
        c->CopySubresourceRegion(p.lines.Get(), 0, 0, slot * na::referee::painter::kRows + r, 0, p.colour.Get(), p.colour_sub, &box);
    }
}
// The scene colour bound to this draw: the picture whose lines are followed. Caller is Inside.
void PainterColour(ID3D11DeviceContext* c)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    ComPtr<ID3D11RenderTargetView> view;
    c->OMGetRenderTargets(1, &view, nullptr);
    if (!view) { p.why_no_pixels = "the scene colour's view could not be read back from the game"; return; }
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture))) { p.why_no_pixels = "the scene colour is not a flat picture"; return; }
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    view->GetDesc(&vd);
    UINT mip = 0, slice = 0;
    if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) mip = vd.Texture2D.MipSlice;
    else if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) { mip = vd.Texture2DArray.MipSlice; slice = vd.Texture2DArray.FirstArraySlice; }
    else { p.why_no_pixels = "the scene colour has several samples per pixel or is not a flat picture"; return; }
    if (d.SampleDesc.Count != 1 || mip != 0) { p.why_no_pixels = "the scene colour has several samples per pixel or is drawn into a smaller level"; return; }
    const UINT bpp = PainterBytes(d.Format);
    if (!bpp || d.Height < 16) { p.why_no_pixels = "the scene colour's number format is not one the probe reads"; p.format = d.Format; return; }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = d.Width;
    sd.Height = pt::kRows * pt::kMaxSlots;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!dev || FAILED(dev->CreateTexture2D(&sd, nullptr, &p.lines))) { p.why_no_pixels = "no memory for the lines of the scene picture"; p.lines.Reset(); return; }
    p.colour = resource;
    p.colour_sub = D3D11CalcSubresource(0, slice, d.MipLevels);
    p.width = d.Width;
    p.height = d.Height;
    p.bpp = bpp;
    p.format = d.Format;
    constexpr float at[pt::kRows] = {.30f, .40f, .48f, .56f, .66f}; // around the horizon, where far and near meet
    for (unsigned r = 0; r < pt::kRows; ++r) p.rows[r] = (std::min)(UINT(float(d.Height) * at[r]), d.Height - 1);
}
void PainterBeforeDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    if (!p.active || !x || x->deferred || t_inside) return;
    const Id colour = g_sel_color.load(std::memory_order_relaxed), depth = g_sel_depth.load(std::memory_order_relaxed);
    const Id second = g_sel_depth2.load(std::memory_order_relaxed);
    pt::PassKey k;
    k.target = x->rt0;
    k.depth = x->depth;
    k.target_w = x->target_width;
    k.target_h = x->target_height;
    if (x->vp_n) {
        const auto& v = x->vps[0];
        const float own[6] = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth};
        std::memcpy(k.viewport, own, sizeof own);
    }
    k.target_kind = !x->rt0 ? pt::Target::None : colour && x->rt0 == colour ? pt::Target::SceneColour : pt::Target::Other;
    k.depth_kind = !x->depth ? pt::Depth::None : depth && x->depth == depth ? pt::Depth::Scene
                 : second && x->depth == second ? pt::Depth::Second : pt::Depth::Other;
    k.targets = x->rt_count;
    k.still_class = x->vpj_still_class;
    k.depth_test = x->depth_test;
    k.depth_read_only = x->depth_read_only;
    k.depth_write = x->depth_test && x->depth_writes && !x->depth_read_only;
    k.mesh = vertices > kFullScreenPassVertices;
    k.on_sample = x->vpj_applied;
    k.sample_live = g_vpj_sample.load(std::memory_order_relaxed) != 0;
    Inside in;
    const pt::Step step = p.rec.Note(k, vertices);
    if (k.target_kind == pt::Target::SceneColour && !p.colour && !p.why_no_pixels) PainterColour(c);
    if (k.depth_kind == pt::Depth::Scene && !p.depth) {
        ComPtr<ID3D11DepthStencilView> view;
        c->OMGetRenderTargets(0, nullptr, &view);
        if (view) view->GetResource(&p.depth);
    }
    if (step.keep) PainterKeep(c, step.slot);
    // The pictures this draw's pixel shader reads that something draws into.
    constexpr UINT kSlots = 24;
    ID3D11ShaderResourceView* views[kSlots] = {};
    c->PSGetShaderResources(0, kSlots, views);
    for (auto* view : views) {
        if (!view) continue;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        view->Release();
        ComPtr<ID3D11Texture2D> texture;
        if (!resource || FAILED(resource.As(&texture))) continue;
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        if (!(d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))) continue;
        p.rec.AddRead({IdOf(resource.Get()), d.Width, d.Height, (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0});
    }
}
// The depth on the followed lines, as the scene left it. Caller is Inside. Empty when it cannot be read.
std::vector<float> PainterDepthLines(ID3D11DeviceContext* c, DXGI_FORMAT& format)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    std::vector<float> out;
    ComPtr<ID3D11Texture2D> texture;
    if (!p.depth || !p.width || FAILED(p.depth.As(&texture))) return out;
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    format = d.Format;
    UINT stride = 0;
    enum { Float32, Unorm24, Unorm16 } kind = Float32;
    switch (d.Format) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: stride = 4; break;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: stride = 8; break;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: stride = 4; kind = Unorm24; break;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: stride = 2; kind = Unorm16; break;
    default: return out;
    }
    if (d.SampleDesc.Count != 1 || !d.Width || !d.Height) return out;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> copy;
    if (!dev || FAILED(dev->CreateTexture2D(&sd, nullptr, &copy))) return out;
    c->CopyResource(copy.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return out;
    out.resize(size_t(pt::kRows) * p.width);
    for (unsigned r = 0; r < pt::kRows; ++r) {
        const UINT y = (std::min)(UINT(uint64_t(p.rows[r]) * d.Height / p.height), d.Height - 1);
        const auto* row = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        for (UINT i = 0; i < p.width; ++i) {
            const UINT sx = (std::min)(UINT(uint64_t(i) * d.Width / p.width), d.Width - 1);
            const uint8_t* at = row + size_t(sx) * stride;
            float v = 0;
            if (kind == Float32) std::memcpy(&v, at, 4);
            else if (kind == Unorm24) { uint32_t u = 0; std::memcpy(&u, at, 4); v = float(u & 0xffffffu) / 16777215.f; }
            else { uint16_t u = 0; std::memcpy(&u, at, 2); v = float(u) / 65535.f; }
            out[size_t(r) * p.width + i] = v;
        }
    }
    c->Unmap(copy.Get(), 0);
    return out;
}
void PainterFinish(ID3D11DeviceContext* c)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    if (!p.active) return;
    diag::handover::PainterScope timed;
    p.active = false;
    Inside in;
    const bool immediate = c && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    const pt::Step step = p.rec.End();
    if (!immediate && !p.why_no_pixels) p.why_no_pixels = "the scene was handed over from a recorded list";
    if (immediate && step.keep) PainterKeep(c, step.slot);
    const auto& passes = p.rec.Passes();
    const unsigned slots = p.rec.Slots();
    std::vector<uint8_t> lines;
    std::vector<float> depth;
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    if (immediate && p.lines && slots > 1) {
        depth = PainterDepthLines(c, depth_format);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(c->Map(p.lines.Get(), 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
            const size_t row_bytes = size_t(p.width) * p.bpp;
            lines.resize(size_t(slots) * pt::kRows * row_bytes);
            for (size_t row = 0; row < size_t(slots) * pt::kRows; ++row)
                std::memcpy(lines.data() + row * row_bytes, static_cast<const uint8_t*>(m.pData) + row * m.RowPitch, row_bytes);
            c->Unmap(p.lines.Get(), 0);
        } else if (!p.why_no_pixels) p.why_no_pixels = "the lines of the scene picture could not be read back";
    } else if (!p.why_no_pixels) p.why_no_pixels = "nothing was drawn into the scene colour on the game's own context while the sample was live";
    const pt::Report rep = pt::Analyse(passes, lines.empty() ? nullptr : lines.data(), slots, p.width, p.bpp, depth.empty() ? nullptr : depth.data());
    const auto tag = [](uint64_t id) { return unsigned((id >> 4) & 0xffffffu); };
    const unsigned long long frame = static_cast<unsigned long long>(p.frame);
    na::eventlog::Emit("native11_painter",
        "frame=%llu look=%u_of_%u passes=%zu more_passes=%d kept_pictures=%u colour=%06x %ux%u format=%u depth_format=%u depth_known=%d reversed=%d "
        "lines_y=%u,%u,%u,%u,%u pixels{background=%u farthest=%u far=%u middle=%u near=%u} pixels_followed=%d why=\"%s\"",
        frame, p.runs, kPainterRuns, passes.size(), p.rec.Overflow() ? 1 : 0, slots, tag(g_sel_color.load(std::memory_order_relaxed)), p.width, p.height,
        unsigned(p.format), unsigned(depth_format), rep.depth_known ? 1 : 0, rep.reversed ? 1 : 0, p.rows[0], p.rows[1], p.rows[2], p.rows[3], p.rows[4],
        rep.band_pixels[0], rep.band_pixels[1], rep.band_pixels[2], rep.band_pixels[3], rep.band_pixels[4], lines.empty() ? 0 : 1,
        lines.empty() ? (p.why_no_pixels ? p.why_no_pixels : "no pixels") :
        "the Referee's coverage trial has edges that ignore the jitter and no class of draws left to try: this frame's passes in draw order, "
        "and who painted the far and the near pixels");
    const auto pct = [&](uint32_t n, unsigned band) { return rep.band_pixels[band] ? 100.f * float(n) / float(rep.band_pixels[band]) : 0.f; };
    for (size_t i = 0; i < passes.size(); ++i) {
        const pt::Pass& a = passes[i];
        const pt::PassKey& k = a.key;
        char reads[320] = "";
        int at = 0;
        for (unsigned r = 0; r < a.n_reads && at < int(sizeof reads) - 40; ++r)
            at += std::snprintf(reads + at, sizeof reads - size_t(at), "%s%06x:%ux%u%s%s", r ? "," : "", tag(a.reads[r].id), a.reads[r].w, a.reads[r].h,
                                a.reads[r].depth ? ":depth" : "", a.reads[r].id == g_sel_depth.load(std::memory_order_relaxed) ? ":scene_depth"
                                : a.reads[r].id == g_sel_color.load(std::memory_order_relaxed) ? ":scene_colour" : "");
        char share[320] = "not_followed";
        if (a.slot >= 1 && !lines.empty()) {
            const auto& s = rep.shares[i];
            std::snprintf(share, sizeof share, "painted_pct{background=%.1f farthest=%.1f far=%.1f middle=%.1f near=%.1f} "
                          "last_pct{background=%.1f farthest=%.1f far=%.1f middle=%.1f near=%.1f}",
                          pct(s.painted[0], 0), pct(s.painted[1], 1), pct(s.painted[2], 2), pct(s.painted[3], 3), pct(s.painted[4], 4),
                          pct(s.last[0], 0), pct(s.last[1], 1), pct(s.last[2], 2), pct(s.last[3], 3), pct(s.last[4], 4));
        }
        na::eventlog::Emit("native11_painter_pass",
            "frame=%llu pass=%zu target=%s:%06x %ux%u targets=%u depth=%s:%06x test=%d write=%d read_only=%d kind=%s draws=%u vertices=%llu "
            "jitter=%s class=%s viewport=%.1f,%.1f,%.1f,%.1f depth_range=%.4f,%.4f reads=[%s%s] %s",
            frame, i, k.target_kind == pt::Target::SceneColour ? "scene_colour" : k.target_kind == pt::Target::Other ? "other" : "none", tag(k.target),
            k.target_w, k.target_h, unsigned(k.targets),
            k.depth_kind == pt::Depth::Scene ? "scene" : k.depth_kind == pt::Depth::Second ? "second" : k.depth_kind == pt::Depth::Other ? "other" : "none",
            tag(k.depth), k.depth_test ? 1 : 0, k.depth_write ? 1 : 0, k.depth_read_only ? 1 : 0, k.mesh ? "mesh" : "screen", a.draws,
            static_cast<unsigned long long>(a.vertices), k.on_sample ? "on_sample" : k.sample_live ? "game_grid" : "after_handover",
            k.still_class ? StillClassName(k.still_class) : "none", k.viewport[0], k.viewport[1], k.viewport[2], k.viewport[3], k.viewport[4], k.viewport[5],
            reads, a.more_reads ? ",more" : "", share);
    }
    // In one line: the pass that most often had the last word on each distance.
    if (!lines.empty()) {
        char last[400] = "";
        int at = 0;
        for (unsigned b = 0; b < pt::kBands && at < int(sizeof last) - 60; ++b) {
            size_t best = 0;
            uint32_t most = 0;
            for (size_t i = 0; i < passes.size(); ++i) if (rep.shares[i].last[b] > most) { most = rep.shares[i].last[b]; best = i; }
            if (!most) continue;
            at += std::snprintf(last + at, sizeof last - size_t(at), "%s%s=pass_%zu(%.0f%%,%s)", at ? " " : "", pt::BandName(b), best, pct(most, b),
                                passes[best].key.on_sample ? "on_sample" : "game_grid");
        }
        na::eventlog::Emit("native11_painter", "frame=%llu last_word{%s}", frame, last);
    }
    p.colour.Reset();
    p.depth.Reset();
    p.lines.Reset();
}

struct PsFacts { uint64_t slots[2] = {}, fetched[2] = {}, sampled[2] = {}; uint8_t known = 0, position = 0, discards = 0; };
const GUID kPsFactsGuid = {0x6b0a61d4, 0x3f0e, 0x4c7f, {0x9a, 0x51, 0x2e, 0x7c, 0x10, 0x6d, 0x88, 0x31}};

// ---- Census of the game's full-screen passes (log only; changes nothing the game draws) -----------------
// VARIANT: diag/screen-pass-census
// Question it answers, for any game: before the scene is handed over, how many milliseconds of the graphics card
// go to full-screen passes (lighting, fog, shadowing: two triangles or fewer), and how does each read the scene's
// pictures? A pass that only FETCHES them at its own pixel gets, shaded in blocks, exactly the kept pixel
// (card test 2026-12-16: bit-identical on DX11 and DX12); one that reads them through a sampler lands a pixel
// off. The log line sizes what shading those passes in blocks could save before any of it is built.
// One frame about every 30 s is timed, with a pair of timestamps around each such draw on the game's own
// context; results are read a few frames later without waiting.
struct PassCensus {
    enum : uint8_t { Idle, Active, Waiting };
    static constexpr unsigned kMax = 96;
    enum : uint8_t { ReadsUnknown, ReadsFetched, ReadsSampled, ReadsNone };
    struct Rec { uint8_t reads, depth_tested, scene_colour, in_blocks, discards, vertices; float area; };
    std::atomic<bool> want_start{false}, want_close{false};
    std::atomic<uint8_t> state{Idle};
    std::atomic<uint32_t> seq{0};
    unsigned n = 0, polls = 0, runs = 0;
    uint32_t polled_seq = 0, level = 0;
    uint64_t next_tick = 0, skipped = 0, frame = 0;
    ComPtr<ID3D11Query> disjoint, stamp[kMax * 2];
    Rec rec[kMax];
} g_census;
constexpr unsigned kCensusRuns = 60;          // frames timed in one run of the game
constexpr uint64_t kCensusFirstMs = 15000;    // the first one this long after the scene is first known
constexpr uint64_t kCensusApartMs = 30000;

void CensusFrame(bool sample_live)
{
    auto& s = g_census;
    s.seq.fetch_add(1, std::memory_order_relaxed);
    const uint8_t st = s.state.load(std::memory_order_relaxed);
    if (st == PassCensus::Active) { s.want_close.store(true, std::memory_order_relaxed); return; }
    if (st != PassCensus::Idle || !sample_live || s.runs >= kCensusRuns) return;
    const uint64_t now = GetTickCount64();
    if (!s.next_tick) { s.next_tick = now + kCensusFirstMs; return; }
    if (now < s.next_tick) return;
    s.next_tick = now + kCensusApartMs;
    s.want_start.store(true, std::memory_order_relaxed);
}
uint8_t CensusReads(ID3D11DeviceContext* c, uint8_t& discards)
{
    discards = 0;
    Inside in;
    ComPtr<ID3D11PixelShader> shader;
    c->PSGetShader(&shader, nullptr, nullptr);
    if (!shader) return PassCensus::ReadsNone;
    PsFacts facts;
    UINT size = sizeof facts;
    if (FAILED(shader->GetPrivateData(kPsFactsGuid, &size, &facts)) || size != sizeof facts || !facts.known) return PassCensus::ReadsUnknown;
    discards = facts.discards;
    const UINT scene_w = g_sel_depth_w.load(std::memory_order_relaxed), scene_h = g_sel_depth_h.load(std::memory_order_relaxed);
    constexpr UINT kSlots = 64;
    ID3D11ShaderResourceView* views[kSlots] = {};
    c->PSGetShaderResources(0, kSlots, views);
    bool fetched = false, sampled = false;
    for (UINT i = 0; i < kSlots; ++i) {
        if (!views[i]) continue;
        ComPtr<ID3D11Resource> r;
        views[i]->GetResource(&r);
        views[i]->Release();
        ComPtr<ID3D11Texture2D> t;
        if (!r || FAILED(r.As(&t))) continue;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.Width != scene_w || d.Height != scene_h) continue; // only the scene's own pictures decide
        const uint64_t bit = uint64_t{1} << i;
        if (facts.sampled[0] & bit) sampled = true;
        if (facts.fetched[0] & bit) fetched = true;
    }
    return sampled ? PassCensus::ReadsSampled : fetched ? PassCensus::ReadsFetched : PassCensus::ReadsNone;
}
// Once per draw on the game's own context: starts, closes and reads a timed frame.
void CensusTick(ID3D11DeviceContext* c, Ctx* x)
{
    auto& s = g_census;
    if (x->deferred) return;
    const uint8_t st = s.state.load(std::memory_order_relaxed);
    if (st == PassCensus::Idle) {
        if (!s.want_start.load(std::memory_order_relaxed) || !s.want_start.exchange(false, std::memory_order_relaxed)) return;
        ID3D11Device* dev = g_device_raw.load(std::memory_order_acquire);
        if (!dev) return;
        Inside in;
        if (!s.disjoint) {
            D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            if (FAILED(dev->CreateQuery(&d, &s.disjoint))) { s.runs = kCensusRuns; return; }
            d.Query = D3D11_QUERY_TIMESTAMP;
            for (auto& q : s.stamp) if (FAILED(dev->CreateQuery(&d, &q))) { s.disjoint.Reset(); s.runs = kCensusRuns; return; }
        }
        c->Begin(s.disjoint.Get());
        s.n = 0; s.skipped = 0;
        s.level = g_coarse.load(std::memory_order_relaxed);
        s.frame = g_frame;
        s.state.store(PassCensus::Active, std::memory_order_relaxed);
        return;
    }
    if (st == PassCensus::Active) {
        if (!s.want_close.load(std::memory_order_relaxed) || !s.want_close.exchange(false, std::memory_order_relaxed)) return;
        Inside in;
        c->End(s.disjoint.Get());
        s.polls = 0;
        s.state.store(PassCensus::Waiting, std::memory_order_relaxed);
        return;
    }
    const uint32_t seq = s.seq.load(std::memory_order_relaxed);
    if (seq == s.polled_seq) return; // once a frame
    s.polled_seq = seq;
    Inside in;
    const auto give_up = [&](const char* why) {
        na::eventlog::Emit("native11_screen_passes", "frame=%llu not measured: %s", static_cast<unsigned long long>(s.frame), why);
        s.state.store(PassCensus::Idle, std::memory_order_relaxed);
    };
    if (++s.polls > 600) { give_up("the graphics card did not return the timestamps"); return; }
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (c->GetData(s.disjoint.Get(), &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    uint64_t t[PassCensus::kMax * 2] = {};
    for (unsigned i = 0; i < s.n * 2; ++i)
        if (c->GetData(s.stamp[i].Get(), &t[i], sizeof(uint64_t), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    ++s.runs;
    if (dj.Disjoint || !dj.Frequency) { give_up("the card's clock was interrupted during the frame"); return; }
    // Sums by how the pass reads the scene's pictures (targets of the scene's size), and the rest.
    double all = 0, by_reads[4] = {}, smaller = 0, tested = 0, in_blocks = 0, discarding = 0;
    unsigned count_reads[4] = {}, count_smaller = 0;
    struct Top { double ms = 0; unsigned i = 0; } top[3];
    for (unsigned i = 0; i < s.n; ++i) {
        const auto& r = s.rec[i];
        const double ms = t[2 * i + 1] > t[2 * i] ? double(t[2 * i + 1] - t[2 * i]) * 1000.0 / double(dj.Frequency) : 0.0;
        all += ms;
        if (r.area < 0.99f) { smaller += ms; ++count_smaller; }
        else {
            by_reads[r.reads & 3] += ms; ++count_reads[r.reads & 3];
            if (r.depth_tested) tested += ms;
            if (r.discards) discarding += ms;
        }
        if (r.in_blocks) in_blocks += ms;
        Top cand{ms, i};
        for (auto& k : top) if (cand.ms > k.ms) std::swap(cand, k);
    }
    char tops[420] = "";
    int at = 0;
    static const char* const kReads[4] = {"unknown_program", "fetched", "sampled", "no_scene_picture"};
    for (const auto& k : top) {
        if (k.ms <= 0 || at > int(sizeof tops) - 130) continue;
        const auto& r = s.rec[k.i];
        at += std::snprintf(tops + at, sizeof tops - size_t(at), "%s{ms=%.3f reads=%s target=%s size=%.0f%% depth_tested=%u discards=%u in_blocks=%u order=%u}",
                            at ? " " : "", k.ms, kReads[r.reads & 3], r.scene_colour ? "scene_colour" : "side_picture", r.area * 100.f,
                            unsigned(r.depth_tested), unsigned(r.discards), unsigned(r.in_blocks), k.i);
    }
    na::eventlog::Emit("native11_screen_passes",
        "frame=%llu block_rate=%u passes=%u not_counted=%llu ms_all=%.3f scene_size{fetched=%.3f/%u sampled=%.3f/%u no_scene_picture=%.3f/%u unknown_program=%.3f/%u "
        "of_which_depth_tested=%.3f of_which_discarding=%.3f} smaller_targets=%.3f/%u already_in_blocks=%.3f biggest %s "
        "(why: fetched passes are exact when shaded in blocks, sampled ones land a pixel off; ms is what each kind costs per pixel now)",
        static_cast<unsigned long long>(s.frame), s.level, s.n, static_cast<unsigned long long>(s.skipped), all,
        by_reads[PassCensus::ReadsFetched], count_reads[PassCensus::ReadsFetched], by_reads[PassCensus::ReadsSampled], count_reads[PassCensus::ReadsSampled],
        by_reads[PassCensus::ReadsNone], count_reads[PassCensus::ReadsNone], by_reads[PassCensus::ReadsUnknown], count_reads[PassCensus::ReadsUnknown],
        tested, discarding, smaller, count_smaller, in_blocks, tops);
    s.state.store(PassCensus::Idle, std::memory_order_relaxed);
}
// Around one game draw: -1, or the place of its pair of timestamps.
int CensusBefore(ID3D11DeviceContext* c, Ctx* x)
{
    auto& s = g_census;
    if (s.state.load(std::memory_order_relaxed) != PassCensus::Active || !x || x->deferred) return -1;
    if (!g_vpj_sample.load(std::memory_order_relaxed)) return -1; // the scene has been handed over
    if (!x->draw_vertices || x->draw_vertices > kFullScreenPassVertices || !x->rt0) return -1;
    if (s.n >= PassCensus::kMax) { ++s.skipped; return -1; }
    const uint32_t scene_w = g_sel_depth_w.load(std::memory_order_relaxed), scene_h = g_sel_depth_h.load(std::memory_order_relaxed);
    if (!scene_w || !scene_h) return -1;
    auto& r = s.rec[s.n];
    r = {};
    r.reads = CensusReads(c, r.discards);
    const Id scene_depth = g_sel_depth.load(std::memory_order_relaxed), colour = g_sel_color.load(std::memory_order_relaxed);
    r.depth_tested = scene_depth && x->depth == scene_depth && x->depth_test;
    r.scene_colour = colour && x->rt0 == colour;
    r.in_blocks = x->coarse_rate != 0;
    r.vertices = static_cast<uint8_t>(x->draw_vertices);
    r.area = float(double(x->target_width) * double(x->target_height) / (double(scene_w) * double(scene_h)));
    Inside in;
    c->End(s.stamp[s.n * 2].Get());
    return static_cast<int>(s.n++);
}
void CensusAfter(ID3D11DeviceContext* c, int at)
{
    if (at < 0) return;
    Inside in;
    c->End(g_census.stamp[size_t(at) * 2 + 1].Get());
}

// Bind, map and query calls can precede input. Only actual work on
// the bound immediate context ends the observed simulation window.
Ctx* DrawEvent(ID3D11DeviceContext* c, uint64_t vertices, bool indirect)
{
    if (!t_inside) na::latency::GameGraphics(c);
    Ctx* x = Get(c);
    if (!x) return nullptr;
    x->draw_vertices = vertices;
    TaaDraw(c, x, indirect ? 0 : vertices); // an indirect draw's size is unknown here: only its target counts
    CensusTick(c, x);
    TscScope timed_event(g_tsc_part_event);
    { TscScope timed(g_tsc_part_jitter); VpjBeforeDraw(c, x, vertices); }
    { TscScope timed(g_tsc_part_coarse); CoarseBeforeDraw(c, x); }
    PainterBeforeDraw(c, x, vertices);
    const auto refresh_samplers = [&] {
        const uint64_t policy = SamplerPolicyKey();
        if (x->sampler_policy != policy) {
            RefreshSamplers(c);
            x->sampler_policy = policy;
        }
        // Material textures published or withdrawn since this context last bound: re-bind what it holds.
        const uint64_t textures = TexturePolicyKey();
        if (x->texture_policy != textures) {
            RefreshTextures(c, x->ps_shadow, O(c, x).ps_srv);
            x->texture_policy = textures;
        }
    };
    refresh_samplers();
    const bool camera_tracking = CameraTracking();
    const bool picture_draw = x->rt0 && x->rt0 == g_sel_color.load(std::memory_order_relaxed);
    const bool layer_draw = x->depth_test && x->rt0 && x->rt0 == g_sel_layer.load(std::memory_order_relaxed) &&
                            x->depth == g_sel_depth.load(std::memory_order_relaxed);
    const auto taa_blocks = [&] { // the game's own TAA: every scene draw's constant blocks count, also one of a run
        if (g_taa_blocks.On() && (layer_draw || (picture_draw && x->depth && x->depth == g_sel_depth.load(std::memory_order_relaxed)))) TaaBlocksAtDraw(c, x);
    };
    const auto placement_writer = [&]() -> uint64_t {
        if ((!picture_draw && !layer_draw) || !g_adaptive_scene.load(std::memory_order_relaxed)) return 0;
        if (!x->pixel_shader_known) {
            Inside in;
            ComPtr<ID3D11PixelShader> shader;
            c->PSGetShader(&shader, nullptr, nullptr);
            x->pixel_shader = shader.Get();
            x->pixel_shader_known = true;
        }
        if (!x->writer_shader && x->pixel_shader) {
            Inside in;
            x->writer_shader = IncarnationOf(x->pixel_shader);
        }
        return x->writer_shader;
    };
    const bool lean = g_lean_events.load(std::memory_order_relaxed);
    // VARIANT: native11/draw-runs
    DrawRunFacts facts;
    const bool runs = lean && !x->deferred && !camera_tracking && g_draw_runs.load(std::memory_order_relaxed) &&
                      !g_left_name_frame.load(std::memory_order_relaxed);
    if (runs) {
        facts.rt0 = x->rt0;
        facts.depth = x->depth;
        facts.live_sample = g_vpj_sample.load(std::memory_order_relaxed);
        facts.sample = x->vpj_applied ? x->vpj_sample : 0;
        facts.border = x->vpj_applied ? x->vpj_border : 0.f;
        facts.x = x->vp_x; facts.y = x->vp_y; facts.w = x->vp_w; facts.h = x->vp_h;
        facts.rt_count = x->rt_count;
        facts.depth_func = x->depth_read_only ? 0 : x->depth_func;
        facts.still_class = x->vpj_still_class;
        facts.depth_test = x->depth_test;
        facts.shader_depth = x->vpj_shader_depth;
        facts.still_mesh = x->vpj_still_mesh && x->vpj_applied;
        facts.overlay = x->vpj_overlay && x->vpj_applied;
        facts.mesh = vertices > kFullScreenPassVertices;
        facts.indirect = indirect;
        facts.one_viewport = x->vp_n == 1;
        facts.rule_still = x->vpj_screen_pass && !x->vpj_applied;
        AdoptDrawRun();
        if (!g_run.open.load(std::memory_order_relaxed)) g_runs_locked.fetch_add(1, std::memory_order_relaxed);
        else if (g_run.disturbed.load(std::memory_order_relaxed)) g_runs_disturbed.fetch_add(1, std::memory_order_relaxed);
        else if (g_run.ctx != x || !(g_run.facts == facts)) g_runs_changed.fetch_add(1, std::memory_order_relaxed);
        else {
            taa_blocks();
            g_run.writer = placement_writer();
            g_run.vertices += vertices;
            ++g_run.more;
            return x; // it cannot have handed the picture over: the sampler and texture policies stand
        }
        g_runs_full.fetch_add(1, std::memory_order_relaxed);
    } else if (camera_tracking && !x->deferred) g_runs_camera.fetch_add(1, std::memory_order_relaxed);
    Event e;
    e.kind = Kind::Draw;
    e.rt0 = x->rt0;
    e.rt_count = x->rt_count;
    e.depth = x->depth;
    e.depth_test = x->depth_test;
    e.depth_func = x->depth_read_only ? 0 : x->depth_func;
    e.vertices = vertices;
    e.indirect = indirect;
    if (x->vp_n == 1) {
        e.viewport_w = x->vp_w;
        e.viewport_h = x->vp_h;
    }
    e.viewport_sample = x->vpj_applied ? x->vpj_sample : 0;
    e.viewport_border = x->vpj_applied ? x->vpj_border : 0.f;
    e.viewport_shader_depth = x->vpj_shader_depth;
    e.viewport_still_mesh = x->vpj_still_mesh && x->vpj_applied;
    e.viewport_overlay = x->vpj_overlay && x->vpj_applied;
    e.still_class = x->vpj_still_class;
    e.viewport_rule_still = x->vpj_screen_pass && !x->vpj_applied;
    if (camera_tracking) {
        TscScope timed(g_tsc_camera);
        std::memcpy(e.cb, x->cb, sizeof(e.cb));
        for (int i = 0; i < kCbBindSlots; ++i) {
            e.cb_first[i] = static_cast<uint16_t>(x->cb_first[i]);
            e.cb_count[i] = static_cast<uint16_t>(x->cb_num[i]);
        }
    }
    e.placement_writer = placement_writer();
    SceneViewport scene_vp{x->vp_x, x->vp_y, x->vp_w, x->vp_h};
    const bool fold_vp = lean && !x->deferred && (picture_draw || layer_draw);
    if (fold_vp) g_lean_vp_folded.fetch_add(1, std::memory_order_relaxed);
    if (!lean && !x->deferred && (picture_draw || layer_draw)) {
        // Scene-draw facts the frame model does not keep: viewport extent and the camera's offset binding.
        std::lock_guard<ModelMutex> l(g_mu);
        const Selection& s = g_model.Current();
        if (e.depth == s.depth) {
            g_scene_vp_x = x->vp_x;
            g_scene_vp_y = x->vp_y;
            g_scene_vp_w = x->vp_w;
            g_scene_vp_h = x->vp_h;
        }
    }
    ExactSet exact;
    if ((picture_draw || layer_draw) && camera_tracking) { TscScope timed(g_tsc_camera); exact = ExactForDraw(c, x); } // camera bytes: not read when no camera is looked for
    taa_blocks();
    const uint64_t fires = g_fires.load(std::memory_order_relaxed);
    Emit(x, c, e, {}, exact, false, fold_vp ? &scene_vp : nullptr, runs ? &facts : nullptr);
    if (!x->deferred) {
        // This draw may be the first after the scene (the HUD rules hand over inside Emit). An event that started no
        // hand-over changes neither the sampler policy nor the textures; asking again then gives the same answer.
        if (!lean || g_fires.load(std::memory_order_relaxed) != fires) refresh_samplers();
        else g_lean_policy_skipped.fetch_add(1, std::memory_order_relaxed);
    }
    return x;
}
// The scene colour first met through a read, before any bind as a render target: its view as read.
ViewUse SrvUse(ID3D11ShaderResourceView* v)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    v->GetDesc(&d);
    ViewUse u;
    u.format = d.Format;
    u.texture2d = d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D;
    if (u.texture2d) u.mip = d.Texture2D.MostDetailedMip;
    else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) { u.mip = d.Texture2DArray.MostDetailedMip; u.slice = d.Texture2DArray.FirstArraySlice; }
    else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY) u.slice = d.Texture2DMSArray.FirstArraySlice;
    return u;
}
// Reads of the scene colour, and of the few other targets the frame model watches (a material
// layer's read is what shows that the scene goes on in another target).
bool Watched(Id r, Id color)
{
    if (!r) return false;
    if (r == color) return true;
    for (const auto& w : g_watch)
        if (w.load(std::memory_order_relaxed) == r) return true;
    return false;
}
void ReadEvents(ID3D11DeviceContext* c, DepthStage stage, UINT start, UINT n, ID3D11ShaderResourceView* const* views)
{
    Ctx* x = Get(c);
    if (!x) return;
    auto& depth_slots = x->depth_reads.slots[static_cast<size_t>(stage)];
    const bool track_depth = !x->deferred && g_depth_reads_enabled.load(std::memory_order_relaxed);
    const bool screen = !x->deferred && stage == DepthStage::Pixel && g_screen_enabled.load(std::memory_order_relaxed);
    if (!track_depth && !views && !screen) return;
    const Id depth = track_depth ? g_sel_depth.load(std::memory_order_relaxed) : 0;
    const Id color = g_sel_color.load(std::memory_order_relaxed);
    const Id peer = screen ? g_lit_peer.load(std::memory_order_relaxed) : 0;
    if (screen && (x->screen_color != color || x->screen_peer != peer)) {
        x->screen_color = color;
        x->screen_peer = peer;
        x->screen_slots.reset();
    }
    if (!depth && !color && !g_watch[0].load(std::memory_order_relaxed)) return;
    Id sent[kWatch + 1] = {};
    size_t sent_n = 0;
    for (UINT i = 0; i < n; ++i) {
        Id r = 0;
        if (views && views[i]) {
            Inside in;
            r = ResourceOfView(views[i]);
        }
        if (screen && start < x->screen_slots.size() && i < x->screen_slots.size() - start)
            x->screen_slots.set(start + i, r && (r == color || r == peer));
        if (screen && x->post.resource && start < x->post.slots.size() && i < x->post.slots.size() - start)
            x->post.slots.set(start + i, r == x->post.resource);
        if (track_depth && start < kDepthSlots && i < kDepthSlots - start)
            depth_slots.set(start + i, r && r == depth);
        if (stage == DepthStage::Pixel && !x->deferred && x->stationary.frame == g_exact_frame.load(std::memory_order_relaxed) &&
            start < kDepthSlots && i < kDepthSlots - start) {
            bool reads = false;
            if (r && StationaryHas(x, r)) {
                const auto use = SrvUse(views[i]);
                reads = use.texture2d && use.format == DXGI_FORMAT_R32_FLOAT && !use.mip;
            }
            x->stationary.pixel_reads.set(start + i, reads);
        }
        if (stage == DepthStage::Pixel && x->raster_depth_layer.resource && start < kDepthSlots && i < kDepthSlots - start) {
            bool reads_layer = false;
            if (r == x->raster_depth_layer.resource) {
                const auto use = SrvUse(views[i]);
                reads_layer = use.texture2d && use.format == DXGI_FORMAT_R32_FLOAT && !use.mip;
            }
            x->raster_depth_layer.pixel_reads.set(start + i, reads_layer);
        }
        if (!r || sent_n == kWatch + 1) continue;
        if (!Watched(r, color)) continue;
        bool again = false;
        for (size_t k = 0; k < sent_n; ++k) again = again || sent[k] == r;
        if (again) continue; // one read of a target per bind call is enough
        if (r == color && !x->deferred) {
            std::lock_guard<ModelMutex> l(g_mu);
            if (IdOf(g_color_ref.Get()) != r) {
                g_color_ref.Reset();
                Inside in;
                views[i]->GetResource(&g_color_ref);
                // The view of the picture before this one must not describe it; the next bind as a
                // render target says how the game writes it.
                g_color_view = SrvUse(views[i]);
            }
        }
        Event e;
        e.kind = Kind::Read;
        e.resource = r;
        Emit(x, c, e, {}, {}, stage == DepthStage::Pixel);
        if (sent_n < kWatch + 1) sent[sent_n++] = r;
        if (sent_n == kWatch + 1 && !track_depth && !screen) return;
    }
}
// VARIANT: referee/centred-samples (native11/centred_samples.hpp).
void CentredUnpack(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->centred || !x->centred_depth) return;
    Inside own;
    centred::Unpack(c, x->centred_depth.Get(), x->centred);
}
// The game's own rasterizer state back in the driver.
void CentredRelease(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->centred) return;
    CentredUnpack(c, x);
    Inside own;
    c->RSSetState(x->centred_game.Get());
    x->centred = 0;
    x->centred_game.Reset();
    x->centred_depth.Reset();
}
void CentredState(ID3D11DeviceContext* c, Ctx* x)
{
    Inside own;
    ID3D11RasterizerState* const ours = centred::StateFor(c, x->centred_game.Get(), x->centred);
    c->RSSetState(ours ? ours : x->centred_game.Get());
}
// VARIANT: referee/one-sample (native11/centred_samples.hpp). Pictures that were drawn on their first sample alone,
// by any context: a list can be recorded before the one that draws the picture it reads, so the first read of each
// recording makes the samples equal whether or not it is known to be needed.
// `stencil`: a draw wrote its stencil while held to one sample; it stays so for the picture's life (lists are recorded
// out of order, so "since the last copy" cannot be known).
struct OneDrawn { uint64_t incarnation = 0; DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN; bool depth = false, stencil = false; };
// Whether samples are placed now: not while a level shades in blocks (centred_samples.hpp says why).
bool PlacesSamples() { return !g_coarse.load(std::memory_order_relaxed) && centred::CanPlace(); }
std::mutex g_one_m;
std::unordered_map<Id, OneDrawn> g_one;
std::atomic<bool> g_one_any{false};
void OneSampleMask(ID3D11DeviceContext* c, UINT mask)
{
    Inside own;
    ComPtr<ID3D11BlendState> blend;
    FLOAT factor[4];
    UINT was = 0;
    c->OMGetBlendState(&blend, factor, &was);
    if (was != mask) c->OMSetBlendState(blend.Get(), factor, mask);
}
void OneSampleRelease(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->one_samples) return;
    OneSampleMask(c, x->one_game_mask);
    x->one_samples = 0;
    x->one_bound.clear();
}
// Passes of our own just ran on this thread: the game's open counts of visible samples counted them.
void OneSampleCounted(Ctx* x)
{
    const uint64_t ours = centred::TakeCounted();
    if (x && ours) for (auto& check : x->open_checks) check.ours += ours;
}
// `r` is about to be read, or drawn with all its samples: its first sample goes into the others.
void OneSampleRead(ID3D11DeviceContext* c, Ctx* x, ID3D11Resource* r)
{
    if (!x || !r || !g_one_any.load(std::memory_order_acquire)) return;
    const Id id = IdOf(r);
    // Equal since the last draw on it (OneSampleDrawn), by an earlier read or by the finished picture put back.
    if (std::find(x->one_even.begin(), x->one_even.end(), id) != x->one_even.end()) return;
    OneDrawn drawn;
    const bool bound = std::find(x->one_bound.begin(), x->one_bound.end(), id) != x->one_bound.end();
    Inside own;
    {
        std::lock_guard<std::mutex> l(g_one_m);
        const auto it = g_one.find(id);
        if (it == g_one.end()) return;
        if (it->second.incarnation != IncarnationOf(r)) { g_one.erase(it); return; } // another picture at a freed one's address
        drawn = it->second;
        // Switched off, or samples are placed now: this was the last time it is needed.
        if (!bound && !x->deferred && (!game_msaa::Working() || PlacesSamples())) g_one.erase(it);
    }
    if (!x->one_spread) x->one_spread = std::make_unique<centred::OneSample>();
    // The pass switches a level's block shading off on this context; said here, so that the next draw sets it again.
    if (x->coarse_rate) CoarseApply(c, x, 0);
    const bool spread = x->one_spread->Spread(c, r, drawn.view, drawn.depth, drawn.stencil);
    OneSampleCounted(x);
    if (!spread) {
        na::eventlog::Emit("game_msaa", "api=dx11 one sample could not be copied into the others: depth=%d format=%u: the game's MSAA stays on",
                           drawn.depth ? 1 : 0, static_cast<unsigned>(drawn.view));
        game_msaa::Impossible();
    }
    x->one_even.push_back(id);
}
// The hand-over left the finished picture in every sample of `r`: the read that caused it copies nothing.
void OneSampleWhole(Ctx* x, ID3D11Resource* r)
{
    OneSampleCounted(x); // the hand-over's own passes
    if (!centred::TakeWhole(r) || !x || !g_one_any.load(std::memory_order_acquire)) return;
    const Id id = IdOf(r);
    if (std::find(x->one_even.begin(), x->one_even.end(), id) == x->one_even.end()) x->one_even.push_back(id);
}
// The game is about to draw on what is bound: only the first sample of those pictures will be right again.
void OneSampleDrawn(Ctx* x)
{
    if (!x || !x->one_samples) return;
    for (auto& check : x->open_checks) check.one = (std::max)(check.one, x->one_samples);
    if (x->stencil_writes && !x->one_stencil_noted) {
        x->one_stencil_noted = true;
        std::lock_guard<std::mutex> l(g_one_m);
        for (const Id id : x->one_bound)
            if (const auto it = g_one.find(id); it != g_one.end() && it->second.depth) it->second.stencil = true;
    }
    if (x->one_even.empty()) return;
    for (const Id id : x->one_bound) x->one_even.erase(std::remove(x->one_even.begin(), x->one_even.end(), id), x->one_even.end());
}
// `scene`: the scene's colour alone; else everything but it. The first read of the scene's colour hands the scene over,
// and what comes back is whole: that one is looked at after the read has been told to the model. True: it is among them.
bool OneSampleReads(ID3D11DeviceContext* c, UINT n, ID3D11ShaderResourceView* const* views, bool scene = false)
{
    if (!views || !g_one_any.load(std::memory_order_acquire)) return false;
    Ctx* x = Get(c);
    if (!x) return false;
    const Id color = g_sel_color.load(std::memory_order_relaxed);
    bool found = false;
    for (UINT i = 0; i < n; ++i) {
        if (!views[i]) continue;
        ComPtr<ID3D11Resource> r;
        views[i]->GetResource(&r);
        const bool is = color && IdOf(r.Get()) == color;
        found |= is;
        if (is == scene) OneSampleRead(c, x, r.Get());
    }
    return found;
}
void OneSampleTargets(ID3D11DeviceContext* c, Ctx* x, UINT samples, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
    x->one_bound.clear();
    const auto drawn = [&](ID3D11View* view, DXGI_FORMAT format, bool depth) {
        ComPtr<ID3D11Resource> r;
        view->GetResource(&r);
        const Id id = IdOf(r.Get());
        x->one_bound.push_back(id);
        OneDrawn now{IncarnationOf(r.Get()), format, depth};
        std::lock_guard<std::mutex> l(g_one_m);
        if (g_one.size() >= 256 && !g_one.count(id)) g_one.clear(); // pictures long gone
        if (const auto was = g_one.find(id); was != g_one.end() && was->second.incarnation == now.incarnation) now.stencil = was->second.stencil;
        g_one[id] = now;
    };
    x->one_stencil_noted = false;
    Inside own;
    if (rtvs) for (UINT i = 0; i < n; ++i) {
        if (!rtvs[i]) continue;
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        rtvs[i]->GetDesc(&d);
        drawn(rtvs[i], d.Format, false);
    }
    if (dsv && !x->depth_read_only) drawn(dsv, DXGI_FORMAT_UNKNOWN, true);
    g_one_any.store(true, std::memory_order_release);
    if (!x->one_samples) {
        ComPtr<ID3D11BlendState> blend;
        FLOAT factor[4];
        c->OMGetBlendState(&blend, factor, &x->one_game_mask);
    }
    x->one_samples = samples;
    OneSampleMask(c, centred::OneSample::Mask(x->one_game_mask, samples));
}
// Pictures drawn on one sample that are now to be drawn with all of them.
void OneSampleLeave(ID3D11DeviceContext* c, Ctx* x, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
    OneSampleRelease(c, x);
    if (!g_one_any.load(std::memory_order_acquire)) return;
    const auto even = [&](ID3D11View* view) {
        if (!view) return;
        ComPtr<ID3D11Resource> r;
        view->GetResource(&r);
        OneSampleRead(c, x, r.Get());
    };
    if (rtvs) for (UINT i = 0; i < n; ++i) even(rtvs[i]);
    even(dsv);
}
// After the game's targets are bound (TrackTargets has their sizes in the model's terms).
void CentredTargets(ID3D11DeviceContext* c, Ctx* x, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
    if (!x || !game_msaa::Ever()) return;
    UINT samples = 0;
    if (game_msaa::Working()) {
        Inside own;
        const auto of = [](ID3D11View* view) -> UINT {
            if (!view) return 0;
            ComPtr<ID3D11Resource> resource;
            view->GetResource(&resource);
            const ResourceInfo info = InfoOf(resource.Get(), false);
            return info.samples > 1 && info.samples <= 16 && game_msaa::Wanted(info.width, info.height) ? info.samples : 0;
        };
        if (rtvs) for (UINT i = 0; i < n && !samples; ++i) samples = of(rtvs[i]);
        if (!samples) samples = of(dsv);
    }
    const bool place = samples && PlacesSamples();
    if (samples) centred::Placing(place);
    if (samples && !place) {
        CentredRelease(c, x);
        OneSampleTargets(c, x, samples, n, rtvs, dsv);
        game_msaa::NoteCentred(samples);
        return;
    }
    OneSampleLeave(c, x, n, rtvs, dsv);
    if (!samples) { CentredRelease(c, x); return; }
    ID3D11DepthStencilView* const drawn = x->depth_read_only ? nullptr : dsv;
    if (x->centred_depth.Get() != drawn) {
        CentredUnpack(c, x); // it leaves the drawing here: the next thing may read it
        x->centred_depth = drawn;
    }
    if (x->centred != samples) {
        if (x->coarse_rate) CoarseApply(c, x, 0);
        if (!x->centred) {
            Inside own;
            c->RSGetState(x->centred_game.ReleaseAndGetAddressOf());
        }
        x->centred = samples;
        CentredState(c, x);
    }
    if (game_msaa::Working()) game_msaa::NoteCentred(samples);
}
void ReadResource(ID3D11DeviceContext* c, ID3D11Resource* src)
{
    Ctx* x = Get(c);
    if (!x || !src) return;
    const Id r = IdOf(src);
    if (x->centred && r == x->depth) CentredUnpack(c, x);
    const Id color = g_sel_color.load(std::memory_order_relaxed);
    if (r != color) OneSampleRead(c, x, src); // the scene's colour: after the read is told, as in OneSampleReads
    if (Watched(r, color)) {
        Event e;
        e.kind = Kind::Read;
        e.resource = r;
        Emit(x, c, e);
    }
    if (r == color) OneSampleRead(c, x, src);
}
void CbUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, const void* bytes, size_t size, const CaptureWindows* windows = nullptr)
{
    Ctx* x = Get(c);
    if (!x) return;
    const Id id = IdOf(r);
    const bool keep = bytes && size && IsCandidate(id);
    uint64_t inc = 0;
    if (keep) {
        Inside in;
        inc = IncarnationOf(r);
    }
    const auto remember_lifetime = [&] {
        if (g_cb_incarnation.size() > 256) g_cb_incarnation.clear();
        g_cb_incarnation[id] = inc;
    };
    // Lean records: a small immediate write has no draw or read boundary, so only its version (in order, also for
    // writes with no bytes kept) and its bytes are filed, in reusable storage that no one else holds any more.
    if (!x->deferred && !windows && size <= CameraCopies::kMaxBytes && g_lean_records.load(std::memory_order_relaxed)) {
        std::lock_guard<ModelMutex> l(g_mu);
        const uint32_t v = g_model.FeedCbUpdate(id);
        if (keep) {
            remember_lifetime();
            CameraUploads uploads;
            uploads.primary.bytes = g_camera_scratch.Copy(bytes, size, g_copy_counts);
            SaveCameraUpload(id, v, std::move(uploads));
        }
        return;
    }
    Event e;
    e.kind = Kind::CbUpdate;
    e.resource = id;
    if (keep) {
        std::lock_guard<ModelMutex> l(g_mu);
        remember_lifetime();
    }
    CameraUploads uploads;
    if (keep && windows) {
        const auto* data = static_cast<const uint8_t*>(bytes);
        for (size_t i = 0; i < windows->count; ++i) {
            const auto window = windows->ranges[i];
            if (window.begin >= size) continue;
            CameraUpload upload = CaptureUpload(data + window.begin, std::min<size_t>(window.size, size - window.begin),
                                                window.begin / 16, true);
            if (!uploads.primary.bytes) uploads.primary = std::move(upload);
            else uploads.additional.push_back(std::move(upload));
        }
    } else if (keep) {
        uploads.primary = CaptureUpload(bytes, std::min(size, kMaxCbBytes), 0, false);
    }
    Emit(x, c, e, std::move(uploads));
}
bool IsConstantBuffer(ID3D11Resource* r, UINT* size)
{
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
    *size = d.ByteWidth;
    return true;
}

// Jitter (B3): rewrites the main camera's ViewProjection (and its inverse) in the game's own upload,
// before the GPU sees it. Only the camera whose aspect matches the scene (not shadow or reflection
// cameras). The sample comes from SetNextJitter (the backend's sequence).
bool JitterUpload(void* bytes, size_t size, Id cb)
{
    if (!bytes) return false;
    CameraPick learned;
    uint32_t w = 0, h = 0, first = 0, count = 0;
    neural_alias::JitterSample sample{0, 0};
    {
        std::lock_guard<ModelMutex> l(g_mu);
        if (g_vpj_route.load(std::memory_order_relaxed)) return false; // jitter goes through the viewports; never both
        if (!CameraTracking()) return false;
        const auto& selection = g_model.Current();
        // A PS-only pose can reconstruct camera motion. Rewriting it cannot
        // move the scene's raster samples and must not be reported as jitter.
        if (!g_jitter_active || cb != selection.camera_cb || !g_camera.found || !g_camera.raster_jitter_qualified ||
            selection.camera_slot < 0 || selection.camera_slot >= kPsCbBase) return false;
        first = g_camera_first;
        count = g_camera_num;
        learned = g_camera;
        w = g_model.Current().color_info.width;
        h = g_model.Current().color_info.height;
        sample = g_jitter;
    }
    if (!w || !h) return false;
    size = std::min(size, kMaxCbBytes);
    const auto v = BoundCameraBytes(static_cast<const uint8_t*>(bytes), size, first, count);
    CameraPick now;
    wwii::SceneCamera relative;
    if (learned.camera_relative) {
        if (!wwii::DecodeSceneCamera(v, static_cast<uint32_t>(v.size()), w, h, relative) ||
            !relative.raster_jitter_qualified) return false;
        now = learned;
        now.offset = relative.vp_offset;
        now.layout = na::camera::Layout::ColumnMajor;
        now.vp = relative.vp;
    } else if (!CheckLearned(v, learned, &now)) {
        return false;
    }
    na::camera::VpGeometry geo{};
    if (!na::camera::DecomposeViewProjection(now.vp, geo)) return false;
    const double aspect = geo.sy / geo.sx, screen = double(w) / h;
    if (std::fabs(aspect - screen) > 0.01 * screen) return false; // not the main camera
    const auto jittered = neural_alias::jitter_projection(now.vp, sample, w, h);
    auto* dst = static_cast<uint8_t*>(bytes) + size_t(first) * 16;
    size = v.size();
    if (now.camera_relative) {
        // Only the witnessed current projection(s). Leave the previous camera,
        // depth reconstruction matrices and world origin as the game wrote them.
        StoreMatrix(dst, size, now.offset, now.layout, jittered);
        if (relative.vp_duplicate) StoreMatrix(dst, size, relative.vp_duplicate, now.layout, jittered);
    } else {
        na::camera::Matrix inv{};
        if (!na::camera::Invert(jittered, inv)) return false;
        StoreMatrix(dst, size, now.offset, now.layout, jittered);
        const int64_t io = static_cast<int64_t>(now.offset) + now.inverse_delta;
        if (!now.derived_inverse && io >= 0) StoreMatrix(dst, size, static_cast<uint64_t>(io), now.layout, inv);
    }
    std::lock_guard<ModelMutex> l(g_mu);
    ++g_stats.jitter_written;
    g_jitter_written = true;
    return true;
}

// ---------------------------------------------------------------- detours
// Constant-buffer binds of one stage (`base` = 0 for VS, kPsCbBase for PS).
void NoteCbs(Ctx* x, int base, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first, const UINT* num)
{
    if (!x) return;
    for (UINT i = 0; i < n && start + i < static_cast<UINT>(kCbSlots); ++i) {
        const int s = base + static_cast<int>(start + i);
        x->cb[s] = b ? IdOf(b[i]) : 0;
        x->cb_first[s] = b && first ? first[i] : 0;
        x->cb_num[s] = b && first && num ? num[i] : 0;
    }
}
void STDMETHODCALLTYPE VSSetConstantBuffers_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11Buffer* const* b)
{
    if (const auto* o = Resting(c)) { o->vs_cb(c, start, n, b); return; }
    CallTimer timer(CallKind::Constants, t_inside);
    Ctx* x = Get(c);
    NoteCbs(x, 0, start, n, b, nullptr, nullptr);
    timer.Pass();
    O(c, x).vs_cb(c, start, n, b);
}
void STDMETHODCALLTYPE VSSetConstantBuffers1_d(ID3D11DeviceContext1* c, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first,
                                               const UINT* num)
{
    if (const auto* o = Resting(c)) { o->vs_cb1(c, start, n, b, first, num); return; }
    CallTimer timer(CallKind::Constants, t_inside);
    Ctx* x = Get(c);
    NoteCbs(x, 0, start, n, b, first, num);
    timer.Pass();
    O(c, x).vs_cb1(c, start, n, b, first, num);
}
void STDMETHODCALLTYPE PSSetConstantBuffers_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11Buffer* const* b)
{
    if (const auto* o = Resting(c)) { o->ps_cb(c, start, n, b); return; }
    CallTimer timer(CallKind::Constants, t_inside);
    Ctx* x = Get(c);
    NoteCbs(x, kPsCbBase, start, n, b, nullptr, nullptr);
    timer.Pass();
    O(c, x).ps_cb(c, start, n, b);
}
void STDMETHODCALLTYPE PSSetConstantBuffers1_d(ID3D11DeviceContext1* c, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first,
                                               const UINT* num)
{
    if (const auto* o = Resting(c)) { o->ps_cb1(c, start, n, b, first, num); return; }
    CallTimer timer(CallKind::Constants, t_inside);
    Ctx* x = Get(c);
    NoteCbs(x, kPsCbBase, start, n, b, first, num);
    timer.Pass();
    O(c, x).ps_cb1(c, start, n, b, first, num);
}
void STDMETHODCALLTYPE PSSetShader_d(ID3D11DeviceContext* c, ID3D11PixelShader* shader,
                                     ID3D11ClassInstance* const* instances, UINT count)
{
    if (const auto* o = Resting(c)) { o->ps_shader(c, shader, instances, count); return; }
    CallTimer timer(CallKind::Shaders, t_inside);
    Ctx* x = Get(c);
    if (x) x->pixel_linked = count != 0;
    if (x && (!x->pixel_shader_known || x->pixel_shader != shader)) {
        x->pixel_shader = shader;
        x->pixel_shader_known = true;
        x->writer_shader = 0;
        x->world_inputs.scanned = false;
    }
    timer.Pass();
    O(c, x).ps_shader(c, shader, instances, count);
}

void STDMETHODCALLTYPE PSSetShaderResources_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    if (const auto* o = Resting(c)) { o->ps_srv(c, start, n, v); return; }
    CallTimer timer(CallKind::Textures, t_inside);
    const bool scene = OneSampleReads(c, n, v);
    ReadEvents(c, DepthStage::Pixel, start, n, v);
    if (scene) OneSampleReads(c, n, v, true);
    // Material textures: a published replacement is bound in place of the game's view (textures.hpp).
    ID3D11ShaderResourceView* swapped[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
    Ctx* x = Get(c); // null inside our own work and on other devices' contexts: bound as given
    if (x) x->world_inputs.scanned = false;
    const auto* bind = x ? SwapTextures(c, x->ps_shadow, start, n, v, swapped) : v;
    timer.Pass();
    O(c, x).ps_srv(c, start, n, bind);
    if (bind != v) EndTextureSwap(n, v, bind);
}
void STDMETHODCALLTYPE CSSetShaderResources_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    CallTimer timer(CallKind::Textures, t_inside);
    const bool scene = OneSampleReads(c, n, v);
    ReadEvents(c, DepthStage::Compute, start, n, v);
    if (scene) OneSampleReads(c, n, v, true);
    timer.Pass();
    O(c, t_inside ? nullptr : Get(c)).cs_srv(c, start, n, v);
}
void STDMETHODCALLTYPE VSSetShaderResources_d(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    if (const auto* o = Resting(c)) { o->vs_srv(c, start, n, v); return; }
    CallTimer timer(CallKind::Textures, t_inside);
    const bool scene = OneSampleReads(c, n, v);
    ReadEvents(c, DepthStage::Vertex, start, n, v);
    if (scene) OneSampleReads(c, n, v, true);
    timer.Pass();
    O(c, t_inside ? nullptr : Get(c)).vs_srv(c, start, n, v);
}
Id DepthReadsSource(Ctx* state)
{
    return state && !state->deferred && g_depth_reads_enabled.load(std::memory_order_relaxed) &&
        g_vpj_route.load(std::memory_order_relaxed) ? g_sel_depth.load(std::memory_order_relaxed) : 0;
}

// ---- The game's visibility checks while the world is drawn small ------------------------------------
// VARIANT: world/visibility-checks-go-small
// A game asks the card how many pixels of an object passed the depth test (an occlusion query) and uses the
// answer to decide what to draw. Drawn small, an object covers fewer pixels, so the answer is given back to
// the game in full-size pixels: the count times the full-size pixels each small one stands for, as a game
// with its own render scale does. A yes/no answer needs no change. Pipeline statistics count more than
// pixels and keep the world at full size while they are open (world/after-visibility-queries).
// {3f6a2c81-9d5b-4e0a-b7c4-52e18f0d6a93}
const GUID kVisibilityTagGuid = {0x3f6a2c81, 0x9d5b, 0x4e0a, {0xb7, 0xc4, 0x52, 0xe1, 0x8f, 0x0d, 0x6a, 0x93}};
// `ours`: samples that passes of our own passed while the count was open (referee/one-sample); taken off before scaling.
struct VisibilityTag { float factor; uint8_t kind, spoiled; uint16_t spare; uint32_t ours; };

// 0 not raster work, 1 a count of pixels, 2 a yes/no predicate, 3 pipeline statistics.
uint8_t RasterQueryKind(ID3D11Asynchronous* object, ComPtr<ID3D11Query>* out = nullptr)
{
    ComPtr<ID3D11Query> query;
    if (!object || FAILED(object->QueryInterface(IID_PPV_ARGS(&query)))) return 0;
    D3D11_QUERY_DESC desc{};
    query->GetDesc(&desc);
    const uint8_t kind = desc.Query == D3D11_QUERY_OCCLUSION ? 1 : desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE ? 2 :
                         desc.Query == D3D11_QUERY_PIPELINE_STATISTICS ? 3 : 0;
    if (kind && out) *out = query;
    return kind;
}
void SeedWorldBeforeChecks(ID3D11DeviceContext* c, Ctx* x);
inline void WorldTallyNow(Ctx* x)
{
    if (x->tally_frame != g_frame) { x->tally = {}; x->tally_frame = g_frame; }
}
// One of the game's draws ran while its checks were open: where it went decides what the count means.
void NoteCheckedDraw(Ctx* x, bool went_small)
{
    float factor = 1.f;
    if (went_small && x->world && x->world->width && x->world->height)
        factor = float(double(x->world->raster.native_width) * x->world->raster.native_height /
                       (double(x->world->width) * x->world->height));
    for (auto& check : x->open_checks) {
        if (check.native) continue;
        if (went_small) { ++check.went_small; check.factor = factor; }
        else ++check.full;
    }
}
void CloseCheck(Ctx* x, const Ctx::OpenCheck& check)
{
    if (check.native || !check.query) return;
    WorldTallyNow(x);
    if (check.spoiled) ++x->tally.checks_spoiled;
    if (check.went_small) {
        ++x->tally.checks_small;
        if (check.full) ++x->tally.checks_mixed;
        const VisibilityTag tag{check.factor, check.kind, uint8_t(check.spoiled ? 1 : 0), 0, 0};
        check.query->SetPrivateData(kVisibilityTagGuid, sizeof tag, &tag);
        g_visibility_tagged.store(true, std::memory_order_relaxed);
    } else if (g_visibility_tagged.load(std::memory_order_relaxed)) {
        check.query->SetPrivateData(kVisibilityTagGuid, 0, nullptr); // counted at full size this time
    }
}

void STDMETHODCALLTYPE Begin_d(ID3D11DeviceContext* c, ID3D11Asynchronous* object)
{
    Ctx* x = Get(c);
    if (x && !x->deferred) {
        ComPtr<ID3D11Query> query;
        if (const uint8_t kind = RasterQueryKind(object, &query)) {
            auto& open = x->open_checks;
            // Begun again without an End: the count starts over, and so does what is known of it.
            for (size_t i = 0; i < open.size(); ++i) {
                if (open[i].key != object) continue;
                if (x->raster_queries) --x->raster_queries;
                if (open[i].native && x->raster_queries_native) --x->raster_queries_native;
                open.erase(open.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
            Ctx::OpenCheck check;
            check.key = object;
            check.query = query;
            check.kind = kind;
            check.native = kind == 3 || !g_world_checks_small.load(std::memory_order_relaxed);
            if (check.native) FinishWorld(c, x);  // it counts full-size work: the full-size pictures hold the frame so far
            else SeedWorldBeforeChecks(c, x);     // the small pictures are made current before the count starts
            ++x->raster_queries;
            if (check.native) ++x->raster_queries_native;
            WorldTallyNow(x);
            ++x->tally.checks;
            if (check.native) ++x->tally.checks_native;
            open.push_back(std::move(check));
        }
    }
    O(c, x).begin(c, object);
}

void STDMETHODCALLTYPE End_d(ID3D11DeviceContext* c, ID3D11Asynchronous* object)
{
    Ctx* x = Get(c);
    O(c, x).end(c, object);
    if (!x || x->deferred) return;
    auto& open = x->open_checks;
    for (size_t i = open.size(); i-- > 0;) {
        if (open[i].key != object) continue;
        Ctx::OpenCheck check = std::move(open[i]);
        open.erase(open.begin() + static_cast<std::ptrdiff_t>(i));
        if (x->raster_queries) --x->raster_queries;
        if (check.native && x->raster_queries_native) --x->raster_queries_native;
        CloseCheck(x, check);
        // VARIANT: referee/one-sample: the card counted one sample where the game expects all of them, for the draws
        // that were held to one sample while this count was open (not for whatever is bound now), and it counted the
        // passes of our own that ran inside it. A count that held both kinds of draws is scaled as a whole: it can
        // only come out larger, which shows a thing that might have been hidden, never hides one.
        if (check.kind == 1 && check.query && !check.went_small) {
            if (check.one > 1 || check.ours) {
                const VisibilityTag tag{float((std::max)(check.one, 1u)), check.kind, 0, 0,
                                        static_cast<uint32_t>((std::min)(check.ours, uint64_t{0xffffffffu}))};
                check.query->SetPrivateData(kVisibilityTagGuid, sizeof tag, &tag);
                g_visibility_tagged.store(true, std::memory_order_relaxed);
            } else if (g_visibility_tagged.load(std::memory_order_relaxed)) {
                check.query->SetPrivateData(kVisibilityTagGuid, 0, nullptr);
            }
        }
        return;
    }
}

// The answer the game reads. Only a count that was taken on the small pictures is changed.
HRESULT STDMETHODCALLTYPE GetData_d(ID3D11DeviceContext* c, ID3D11Asynchronous* object, void* data, UINT size, UINT flags)
{
    Ctx* x = Get(c);
    const HRESULT hr = O(c, x).get_data(c, object, data, size, flags);
    if (hr != S_OK || !x || !object || !data || size != sizeof(UINT64) ||
        !g_visibility_tagged.load(std::memory_order_relaxed)) return hr;
    VisibilityTag tag{};
    UINT bytes = sizeof tag;
    if (FAILED(object->GetPrivateData(kVisibilityTagGuid, &bytes, &tag)) || bytes != sizeof tag || tag.kind != 1 ||
        (!(tag.factor > 1.f) && !tag.ours)) return hr;
    UINT64 count = 0;
    std::memcpy(&count, data, sizeof count);
    if (count) {
        count = count > tag.ours ? count - tag.ours : 0;
        if (count && tag.factor > 1.f) count = (std::max)(UINT64{1}, UINT64(double(count) * double(tag.factor) + 0.5));
        std::memcpy(data, &count, sizeof count);
    }
    g_visibility_scaled.fetch_add(1, std::memory_order_relaxed);
    return hr;
}

std::mutex g_depth_permit_mutex;
std::atomic<Id> g_depth_permitted{0};

void RetireDepthPermit(const char* why, Id keep = 0, bool setting_changed = false)
{
    std::lock_guard lock(g_depth_permit_mutex);
    const Id previous = g_depth_permitted.load(std::memory_order_relaxed);
    if (previous && previous != keep) {
        g_depth_permitted.store(0, std::memory_order_release);
        referee_ledger::Judge(referee::Control::DepthCopy, false, 0, false, false);
        na::eventlog::Emit("referee_change", "control=depth_copy lane=dx11 why=\"%s\"", why);
    }
    if (setting_changed) referee_ledger::NewUserSetting(referee::Control::DepthCopy, 0);
}

// Refusals belong to a reader and its current frame. The other readers of
// this same depth can still use their corrected views when valid.
bool PermitDepthUse(Id depth)
{
    if (g_depth_permitted.load(std::memory_order_acquire) == depth) return true;
    std::lock_guard lock(g_depth_permit_mutex);
    if (g_depth_permitted.load(std::memory_order_relaxed) == depth) return true;
    if (!g_depth_reads_enabled.load(std::memory_order_relaxed) || !g_vpj_route.load(std::memory_order_relaxed) ||
        depth != g_sel_depth.load(std::memory_order_relaxed) ||
        !referee_ledger::BeginChange(referee::Control::DepthCopy, 0, 0,
            "a game reader has a current corrected depth view")) return false;
    g_depth_permitted.store(depth, std::memory_order_release);
    referee_ledger::Judge(referee::Control::DepthCopy, false, 1, false, false);
    return true;
}

class DepthBindings {
public:
    DepthBindings(ID3D11DeviceContext* context, Ctx* state, Id depth, bool compute)
        : context_(context), state_(state)
    {
        if (!depth || (state->depth == depth && !state->depth_read_only)) return;
        auto& reads = state->depth_reads;
        reads.Start(g_exact_frame.load(std::memory_order_relaxed), depth);
        Inside own;
        if (compute) Bind(DepthStage::Compute);
        else {
            Bind(DepthStage::Pixel);
            Bind(DepthStage::Vertex);
        }
    }
    ~DepthBindings()
    {
        if (!count_) return;
        Inside own;
        while (count_) {
            const auto& saved = slots_[--count_];
            Set(saved.stage, saved.slot, saved.view);
            saved.view->Release();
        }
    }
    DepthBindings(const DepthBindings&) = delete;
    DepthBindings& operator=(const DepthBindings&) = delete;

private:
    void Set(DepthStage stage, UINT slot, ID3D11ShaderResourceView* view)
    {
        const auto& original = O(context_, state_);
        const auto set = stage == DepthStage::Pixel ? original.ps_srv :
                         stage == DepthStage::Vertex ? original.vs_srv : original.cs_srv;
        set(context_, slot, 1, &view);
    }
    void Bind(DepthStage stage)
    {
        auto& reads = state_->depth_reads;
        const auto& mask = reads.slots[static_cast<size_t>(stage)];
        if (mask.none()) return;
        uint64_t shader = 0;
        for (UINT slot = 0; slot < kDepthSlots; ++slot) {
            if (!mask.test(slot)) continue;
            ComPtr<ID3D11ShaderResourceView> original;
            if (stage == DepthStage::Pixel) context_->PSGetShaderResources(slot, 1, &original);
            else if (stage == DepthStage::Vertex) context_->VSGetShaderResources(slot, 1, &original);
            else context_->CSGetShaderResources(slot, 1, &original);
            if (!original) continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            original->GetDesc(&view);
            const bool whole = view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ||
                (view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && view.Texture2D.MostDetailedMip == 0 &&
                 (view.Texture2D.MipLevels == 1 || view.Texture2D.MipLevels == UINT(-1)));
            if (!whole ||
                (view.Format != DXGI_FORMAT_R32_FLOAT && view.Format != DXGI_FORMAT_R16_UNORM &&
                 view.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS && view.Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS))
                continue;
            ComPtr<ID3D11Resource> resource;
            original->GetResource(&resource);
            if (IdOf(resource.Get()) != reads.resource) continue;
            if (!shader) {
                if (stage == DepthStage::Pixel) {
                    ComPtr<ID3D11PixelShader> current;
                    context_->PSGetShader(&current, nullptr, nullptr);
                    shader = IncarnationOf(current.Get());
                } else if (stage == DepthStage::Vertex) {
                    ComPtr<ID3D11VertexShader> current;
                    context_->VSGetShader(&current, nullptr, nullptr);
                    shader = IncarnationOf(current.Get());
                } else {
                    ComPtr<ID3D11ComputeShader> current;
                    context_->CSGetShader(&current, nullptr, nullptr);
                    shader = IncarnationOf(current.Get());
                }
                if (!shader) return;
            }
            const uint64_t key = (shader << 11) | (uint64_t(stage) << 9) |
                (uint64_t(state_->depth == reads.resource) << 8) | slot;
            if (!reads.Refresh(context_, resource.Get(), key, state_->raster_queries != 0)) continue;
            if (auto* twin = reads.twin->ViewFor(original.Get())) {
                if (!PermitDepthUse(reads.resource)) return;
                Set(stage, slot, twin);
                slots_[count_++] = {stage, slot, original.Detach()};
            }
        }
    }
    struct Slot { DepthStage stage; UINT slot; ID3D11ShaderResourceView* view; };
    ID3D11DeviceContext* context_;
    Ctx* state_;
    Slot slots_[kDepthSlots * 2];
    size_t count_ = 0;
};

template<class Forward>
void ForwardDepthRead(ID3D11DeviceContext* context, Ctx* state, bool dispatch, Forward forward)
{
    const Id depth = DepthReadsSource(state);
    if (!depth) { forward(); return; }
    auto& reads = state->depth_reads;
    const bool has_binding = dispatch ? reads.slots[static_cast<size_t>(DepthStage::Compute)].any() :
        (reads.slots[static_cast<size_t>(DepthStage::Pixel)] | reads.slots[static_cast<size_t>(DepthStage::Vertex)]).any();
    // A draw moved onto the sample reads the scene's own depth: both are on the same grid.
    // VARIANT: referee/depth-reading-screen-pass: a pass the Referee hands the game's real depth reads it unchanged.
    if (has_binding && (dispatch || !(state->vpj_shader_depth || state->vpj_still_mesh || state->side_real_depth)) &&
        (state->depth != depth || state->depth_read_only)) {
        DepthBindings bindings(context, state, depth, dispatch);
        forward();
    } else forward();
    if (!dispatch && state->depth == depth && !state->depth_read_only && state->depth_func) {
        reads.Start(g_exact_frame.load(std::memory_order_relaxed), depth);
        const auto width = g_sel_depth_w.load(std::memory_order_relaxed);
        const auto height = g_sel_depth_h.load(std::memory_order_relaxed);
        const auto valid = [](float dimension, UINT target) {
            return target && dimension >= float(target) * .98f && dimension <= float(target) &&
                dimension == float(static_cast<UINT>(dimension));
        };
        const bool picture = state->vp_n == 1 && state->vp_x == 0.f && state->vp_y == 0.f &&
            valid(state->vp_w, width) && valid(state->vp_h, height);
        reads.Write(state->vpj_applied ? state->vpj_sample : 0, state->vpj_applied ? state->vpj_border : 0.f,
                    picture ? static_cast<UINT>(state->vp_w) : 0, picture ? static_cast<UINT>(state->vp_h) : 0);
    }
}

// The game's temporal pass, on its way to the game's own call (only an operation with its shader comes here: TaaMaybe).
struct TaaPassNow {
    bool cover = false;                  // DLAA's picture goes over what it writes, right after it
    bool compare = false;                // its pictures are compared after it
    TaaPlace place;
    std::vector<TaaBound> writes;
    ComPtr<ID3D11Resource> scene;        // the scene picture, when the pass blends another one
    uint32_t scene_format = 0;
};
// DLAA is handed the scene here, whatever reader the screen check learned (to that check, a pass writing its pictures in
// turn is another reader every frame). g_mu held. True: DLAA's picture is in the pass's output.
bool TaaFireAtPass(ID3D11DeviceContext* c, std::unique_lock<ModelMutex>& lock, TaaPlace* place)
{
    g_model.MarkFired();
    g_taa_pass_fired = true;
    PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
    t_taa_delivered = false;
    {
        struct AtPlace {
            explicit AtPlace(TaaPlace* p) { t_taa_place = p; }
            ~AtPlace() { t_taa_place = nullptr; } // also when Fire throws: the next hand-over is not at this pass
        } at(place);
        Fire(c, lock, Boundary::BeforeRead);
    }
    StopViewportJitterAfterScene();
    if (!place || !t_taa_delivered) return false;
    Inside own;
    const D3D11_BOX part{place->x, place->y, 0, place->x + place->w, place->y + place->h, 1};
    for (uint32_t i = 1; i < place->outs; ++i) c->CopySubresourceRegion(place->out[i].Get(), 0, place->x, place->y, 0, place->out[0].Get(), 0, &part);
    return true;
}
// True: DLAA's picture stands in for this operation, leave it out.
bool TaaBeforePass(ID3D11DeviceContext* c, Ctx* x, const void* shader, bool compute, TaaPassNow& now)
{
    using na::taa::Way;
    if (!x || x->deferred || !shader || t_inside) return false;
    std::unique_lock<ModelMutex> lock(g_mu);
    const auto& r = g_taa_route;
    if (!r.shader || r.compute != compute) return false;
    const Way way = Way(g_taa_way.load(std::memory_order_relaxed));
    const auto& sel = g_model.Current();
    const uint64_t scene = uint64_t(sel.color), frame = g_taa_frame + 1;
    TaaPlace& place = now.place;
    bool its = false, multisampled = false;
    {
        Inside own;
        if (TaaShaderId(static_cast<ID3D11DeviceChild*>(const_cast<void*>(shader))) != r.shader) return false;
        TaaWrites(c, x, compute, now.writes);
        for (const auto& w : now.writes) its = its || r.Writes(w.surface.id, w.surface.w, w.surface.h, w.surface.format);
        if (!its) return false;
        ID3D11ShaderResourceView* srv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
        if (compute) c->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srv);
        else c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srv);
        for (auto* v : srv) {
            if (!v) continue;
            const auto t = TaaSurface(v);
            const bool is_scene = scene && t.id == scene && !r.Writes(scene);
            if (is_scene) { now.scene.Reset(); v->GetResource(&now.scene); now.scene_format = t.format; }
            if ((is_scene && r.input_is_scene) || (r.Blends(t.id) && !place.input)) {
                place.input.Reset();
                v->GetResource(&place.input);
                place.in_format = t.format;
                place.input_is_scene = is_scene;
                multisampled = InfoOf(place.input.Get(), false).samples != 1;
            }
            v->Release();
        }
        if (!place.input && now.scene) { place.input = now.scene; place.in_format = now.scene_format; place.input_is_scene = true; }
        if (place.input_is_scene) now.scene.Reset();
    }
    ++g_taa_parts_seen;
    if (!place.input) return false;
    g_taa_pass_read = true;
    const bool last_part = g_taa_parts_seen == r.parts;
    const bool waiting = !g_model.FiredThisFrame() && sel.valid() && g_model.SceneDrawsThisFrame() && IdOf(g_color_ref.Get()) == sel.color;
    g_taa_scene_ready = g_taa_scene_ready || waiting;
    if ((r.check || r.confirm) && last_part) {
        if (multisampled) TaaSettlePictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "it blends a multisampled picture"});
        else now.compare = g_taa_check.Wants(r.picture_key, frame);
    }
    if (way == Way::Under) {
        // The pass is about to read the scene picture and DLAA has not had it yet: now is the last moment.
        if (waiting && place.input_is_scene && !sel.screen_region) TaaFireAtPass(c, lock, nullptr);
        return false;
    }
    if (way < Way::Cover || !last_part || g_model.FiredThisFrame()) return false;
    const auto refuse = [&](const char* why) { g_taa_ledger.Refused(frame, why); return false; };
    if (!sel.valid()) return refuse("the scene picture is not known on this frame");
    for (uint32_t k = 0; k < now.writes.size() && k < 32; ++k) {
        if (!(r.slots >> k & 1)) continue;
        const auto& w = now.writes[k];
        if (!w.surface.id || !w.plain) return refuse("the temporal pass writes a part of a larger resource");
        if (place.outs && (w.surface.w != InfoOf(place.out[0].Get(), false).width || w.surface.h != InfoOf(place.out[0].Get(), false).height ||
                           InfoOf(w.resource.Get(), false).format != InfoOf(place.out[0].Get(), false).format)) continue;
        if (place.outs >= na::taa::PictureCheck::kMaxSlots) break;
        if (!place.outs) place.out_format = w.surface.format;
        place.out[place.outs++] = w.resource;
    }
    if (!place.outs) return refuse("the picture the temporal pass writes is not bound where it was");
    const ResourceInfo out = InfoOf(place.out[0].Get(), false);
    place.w = out.width;
    place.h = out.height;
    if (!compute && x->vp_n) {
        const auto whole = [](float v) { return static_cast<uint32_t>(v > 0.f ? v + 0.5f : 0.f); };
        place.x = std::min(whole(x->vp_x), out.width - 1);
        place.y = std::min(whole(x->vp_y), out.height - 1);
        place.w = std::min(std::max(1u, whole(x->vp_w)), out.width - place.x);
        place.h = std::min(std::max(1u, whole(x->vp_h)), out.height - place.y);
    } else if (compute && out.width == sel.color_info.width && out.height == sel.color_info.height && g_scene_vp_w >= 1.f && g_scene_vp_h >= 1.f) {
        // A dispatch has no viewport: of a picture the scene's size it writes the part the scene is drawn in.
        place.x = std::min(uint32_t(std::max(0.f, g_scene_vp_x) + 0.5f), out.width - 1);
        place.y = std::min(uint32_t(std::max(0.f, g_scene_vp_y) + 0.5f), out.height - 1);
        place.w = std::min(uint32_t(g_scene_vp_w + 0.5f), out.width - place.x);
        place.h = std::min(uint32_t(g_scene_vp_h + 0.5f), out.height - place.y);
    }
    // The game counts the pixels this pass draws, or it writes more than was seen, or its pictures are looked at on this
    // frame: it has to run.
    const bool counted = std::any_of(x->open_checks.begin(), x->open_checks.end(), [](const Ctx::OpenCheck& q) { return q.kind != 3; });
    if (way == Way::Cover || counted || now.compare || now.writes.size() != 1) {
        now.cover = place.cover = true;
        return false;
    }
    if (!TaaFireAtPass(c, lock, &place)) return false;
    g_taa_replaced.store(true, std::memory_order_relaxed);
    return true;
}
// The pictures the pass read and wrote on this frame, for the comparison (g_mu held).
void TaaSendPictures(ID3D11DeviceContext* c, TaaPassNow& now)
{
    TaaShot* s = TaaFreeShot();
    if (!s) return;
    const auto& r = g_taa_route;
    Inside own;
    const bool taken = TaaTakeBoxes(c, now.place.input.Get(), now.place.in_format, s->input) && (!now.scene || TaaTakeBoxes(c, now.scene.Get(), now.scene_format, s->scene));
    uint32_t outs = 0;
    for (uint32_t k = 0; taken && k < now.writes.size() && k < na::taa::PictureCheck::kMaxSlots; ++k) {
        const auto& w = now.writes[k];
        if (w.plain && w.surface.w == r.w && w.surface.h == r.h && TaaTakeBoxes(c, w.resource.Get(), w.surface.format, s->out[k])) ++outs;
    }
    if (!outs) {
        s->input.w = s->scene.w = 0;
        if (g_taa_check.Unread(r.picture_key, g_taa_frame + 1))
            TaaSettlePictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "its pictures could not be read (their size, colour format or memory)", true});
        return;
    }
    s->of = TaaShot::Of::Pass;
    s->frame = g_taa_frame + 1;
    s->key = r.picture_key;
    g_taa_check.Sent(s->key, s->frame);
}
// After the pass has run.
void TaaAfterPass(ID3D11DeviceContext* c, TaaPassNow& now)
{
    if (!now.cover && !now.compare) return;
    std::unique_lock<ModelMutex> lock(g_mu);
    if (now.compare) TaaSendPictures(c, now); // before DLAA's picture goes over what it wrote
    if (now.cover && !g_model.FiredThisFrame() && TaaFireAtPass(c, lock, &now.place)) g_taa_frame_covered = true;
}
// A dispatch, before and after the game's own call (`forward`: leaves it out when told so).
template<class Forward>
void TaaAroundDispatch(ID3D11DeviceContext* c, Forward forward)
{
    if (!g_taa_pass_cs.load(std::memory_order_relaxed) || t_inside) { forward(false); return; }
    ComPtr<ID3D11ComputeShader> shader;
    c->CSGetShader(&shader, nullptr, nullptr);
    if (!TaaMaybe(g_taa_pass_cs, shader.Get())) { forward(false); return; }
    TaaPassNow now;
    const bool left_out = TaaBeforePass(c, Get(c), shader.Get(), true, now);
    forward(left_out);
    TaaAfterPass(c, now);
}

ScreenCheck::Mark CheckScreenReader(ID3D11DeviceContext* c, Ctx* x)
{
    // While DLAA goes in or over the game's temporal pass, the hand-over is that pass's own (TaaBeforePass), and the
    // screen check neither fires nor learns from a pass whose result DLAA's picture stands in for.
    if (TaaHoldsHandover()) return {};
    if (!x || x->deferred || x->rt_count != 1 || !x->rt0 || (x->depth && x->depth_test) ||
        (x->screen_slots.none() && x->post.slots.none()) || x->vp_n != 1 ||
        !g_screen_enabled.load(std::memory_order_relaxed)) return {};

    std::unique_lock<ModelMutex> lock(g_mu);
    const auto& scene = g_model.Current();
    const auto draws = g_model.SceneDrawsThisFrame();
    ResourceInfo output{};
    if (!g_model.InfoOf(x->rt0, output) || output.samples != 1 || scene.color_info.samples != 1) return {};
    const bool native_output = g_model.IsDisplayExtent(output);
    const bool same_size_post = output.width == scene.color_info.width && output.height == scene.color_info.height;
    const bool scale_search = g_discover_scale.load(std::memory_order_relaxed);
    const bool scaled = scale_search && (g_model.IsDisplayExtent(scene.color_info) || g_model.IsReducedPicture(scene.color_info)) &&
        (native_output || same_size_post) &&
        !x->vp_x && !x->vp_y && x->vp_w == float(output.width) && x->vp_h == float(output.height);
    const bool inspect = scaled || scene.screen_region || g_screen.MayInspect();
    const Id lit = scene.screen_region ? 0 : g_lit.Predicted(g_model);
    const uint64_t lit_write = lit ? g_model.LitWrite(g_lit.Peer(lit), lit) : 0;
    const bool missed_ordinal = !scene.screen_region && !g_model.FiredThisFrame() && g_model.LearnedPointKind() == 1 &&
        !g_screen.Adaptive() && !g_screen.Verified(scene.color, scene.depth);
    if ((!inspect && !missed_ordinal && !lit_write) || !draws || !scene.valid() || scene.color != x->screen_color || x->rt0 == scene.color ||
        scene.color == g_backbuffer || !g_swap || x->raster_queries ||
        IdOf(g_color_ref.Get()) != scene.color || g_color_view.mip || g_color_view.slice) return {};
    // A compositor may draw the active picture into an alignment-padded target.
    // Qualify that reader by its on-screen pixels, with a bounded extent check.
    const auto close_extent = [](uint32_t a, uint32_t b) {
        return a && b && uint64_t((std::min)(a, b)) * 100 >= uint64_t((std::max)(a, b)) * 98;
    };
    const auto& source_size = scene.color_info;
    const bool direct_region = scene.screen_region && x->rt0 == g_backbuffer &&
        referee::PaddedLayouts(source_size.width, source_size.height, output.width, output.height) != 0;
    if (!scaled && !direct_region && (!close_extent(output.width, source_size.width) ||
                           !close_extent(output.height, source_size.height))) return {};
    const auto covers_picture = [](float viewport, uint32_t extent) {
        // Alignment padding can leave a few unused rows in a full-size texture.
        // The exact presented pixels still qualify the reader.
        return viewport <= float(extent) && viewport >= .98f * float(extent);
    };
    const bool full_view = !x->vp_x && !x->vp_y &&
        covers_picture(x->vp_w, output.width) && covers_picture(x->vp_h, output.height);
    const bool centered_view = direct_region && x->vp_w == float(source_size.width) &&
        x->vp_h == float(source_size.height) &&
        std::fabs(2.f * x->vp_x + x->vp_w - float(output.width)) <= 1.f &&
        std::fabs(2.f * x->vp_y + x->vp_h - float(output.height)) <= 1.f;
    if (!full_view && !centered_view) return {};

    Inside own;
    ComPtr<ID3D11Predicate> predicate;
    BOOL predicate_value = FALSE;
    c->GetPredication(&predicate, &predicate_value);
    if (predicate) return {};
    if (scaled) {
        ComPtr<ID3D11RasterizerState> raster;
        c->RSGetState(&raster);
        D3D11_RASTERIZER_DESC rs{};
        if (raster) raster->GetDesc(&rs);
        if (rs.ScissorEnable) {
            UINT count = 1;
            D3D11_RECT clip{};
            c->RSGetScissorRects(&count, &clip);
            if (!count || clip.left > 0 || clip.top > 0 ||
                clip.right < LONG(output.width) || clip.bottom < LONG(output.height)) return {};
        }
    }
    ComPtr<ID3D11PixelShader> shader;
    c->PSGetShader(&shader, nullptr, nullptr);
    if (!shader) return {};
    ComPtr<ID3D11RenderTargetView> target;
    if (x->world_bound.on) target = x->world_bound.high[0]; // the small pictures are bound in its place (world/targets-stay-bound)
    else c->OMGetRenderTargets(1, &target, nullptr);
    if (!target) return {};
    D3D11_RENDER_TARGET_VIEW_DESC target_view{};
    target->GetDesc(&target_view);
    if (target_view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || target_view.Texture2D.MipSlice) return {};
    ComPtr<ID3D11Resource> destination;
    target->GetResource(&destination);
    if (IdOf(destination.Get()) != x->rt0) return {};
    const bool follow_post = scaled && native_output && x->post.resource && x->post.frame == g_frame &&
        x->post.root_proof && x->post.root_proof == g_screen.Proof();
    for (UINT slot = 0; slot < x->screen_slots.size(); ++slot) {
        if (!x->screen_slots.test(slot) && !(follow_post && x->post.slots.test(slot))) continue;
        ComPtr<ID3D11ShaderResourceView> view;
        c->PSGetShaderResources(slot, 1, &view); // the runtime may have automatically unbound it
        if (!view) continue;
        const Id bound = ResourceOfView(view.Get());
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        view->GetDesc(&desc);
        if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Texture2D.MostDetailedMip) continue;
        if (follow_post && bound == x->post.resource) {
            ComPtr<ID3D11Resource> source;
            view->GetResource(&source);
            if (IncarnationOf(source.Get()) != x->post.incarnation) continue;
            g_post_screen.SetScene(x->post.incarnation, x->post.root_proof);
            ScreenCheck::Reader end{IncarnationOf(destination.Get()), IncarnationOf(shader.Get()), slot, uint32_t(target_view.Format)};
            end.scaled = true;
            if (g_post_screen.Matches(end)) {
                g_post_screen.NoteDelivery(true, draws);
                static uint64_t reported = 0;
                if (reported != g_post_screen.Proof()) {
                    reported = g_post_screen.Proof();
                    na::eventlog::Emit("native11_scaled_compositor",
                        "frame=%llu upstream_proof=%llu proof=%llu input=%llu target=%llu extent=%ux%u shader=%llu ps_slot=%u",
                        (unsigned long long)g_frame, (unsigned long long)x->post.root_proof, (unsigned long long)reported,
                        (unsigned long long)x->post.incarnation, (unsigned long long)end.output, output.width, output.height,
                        (unsigned long long)end.shader, slot);
                }
            } else if (!g_screen.AwaitingSamples() && !g_lit.screen.AwaitingSamples()) {
                ComPtr<ID3D11Texture2D> texture;
                if (SUCCEEDED(source.As(&texture))) {
                    auto mark = g_post_screen.Begin(c, end, texture.Get(), desc.Format, g_frame, draws);
                    if (mark.source) return mark;
                }
            }
            continue;
        }
        if (bound != scene.color && bound != lit) continue;
        if (lit_write && bound == lit && !g_lit.Peer(x->rt0) && IdOf(g_depth_ref.Get()) == g_lit.depth &&
            g_color_view.format == static_cast<uint32_t>(desc.Format) &&
            x->vp_w == g_scene_vp_w && x->vp_h == g_scene_vp_h && !g_scene_vp_x && !g_scene_vp_y) {
            ComPtr<ID3D11Resource> source;
            view->GetResource(&source);
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(source.As(&texture))) continue;
            D3D11_TEXTURE2D_DESC td{};
            texture->GetDesc(&td);
            if (td.MipLevels != 1 || td.ArraySize != 1 || td.SampleDesc.Count != 1) continue;
            ScreenCheck::Reader reader{IncarnationOf(destination.Get()), IncarnationOf(shader.Get()), slot, uint32_t(target_view.Format),
                                       IncarnationOf(source.Get()), IncarnationOf(g_depth_ref.Get())};
            if (!g_lit.ObserveView(lit == g_lit.members[1], reader.color, reader.depth,
                    {UINT(x->vp_w), UINT(x->vp_h), UINT(desc.Format), g_depth_view.format, g_depth_view.mip, g_depth_view.slice}))
                continue;
            auto& probe = g_lit.screen;
            if (probe.Select(reader, true)) {
                const auto member = lit == g_lit.members[1];
                static unsigned logged_readers = 0;
                if (g_lit.proofs[member] != probe.Proof() && logged_readers < 32) {
                    ++logged_readers;
                    na::eventlog::Emit("native11_lit_role",
                        "frame=%llu draw_event=%llu proof=%llu source=%03x destination=%03x shader=%llu slot=%u",
                        (unsigned long long)g_frame, (unsigned long long)g_model.FrameEventCount(),
                        (unsigned long long)probe.Proof(), unsigned((lit >> 4) & 0xfff),
                        unsigned((x->rt0 >> 4) & 0xfff), (unsigned long long)reader.shader, reader.slot);
                }
                g_lit.proofs[member] = probe.Proof();
                g_lit.observed_member = lit;
                g_lit.observed_write = lit_write;
                g_lit.observed_proven = true;
                if (g_lit.steer && !g_model.FiredThisFrame()) {
                    g_model.MarkFired();
                    PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
                    Fire(c, lock, Boundary::BeforeRead, false, source.Get(), SrvUse(view.Get()), probe.Proof());
                    StopViewportJitterAfterScene();
                    g_lit.observed_proven = g_frame_delivered;
                }
                if (g_lit.steer) return {};
            } else if (!g_screen.AwaitingSamples() && !g_post_screen.AwaitingSamples()) {
                auto mark = probe.Begin(c, reader, texture.Get(), desc.Format, g_frame, draws);
                if (mark.source) {
                    g_lit.observed_member = lit;
                    g_lit.observed_write = lit_write;
                    g_lit.observed_proven = false;
                    return mark;
                }
            }
        }
        if (bound != scene.color || (!inspect && !missed_ordinal) || (lit && g_lit.steer)) continue;
        g_screen.SetScene(scene.color, scene.depth);
        if (missed_ordinal) g_screen.NoteActualPixel(draws);
        if (!inspect) return {};
        ScreenCheck::Reader reader{IncarnationOf(destination.Get()), IncarnationOf(shader.Get()), slot, uint32_t(target_view.Format)};
        reader.scaled = scaled;
        const ScaledReaderFacts scaled_facts = scaled ?
            ScaledReaderFacts{reader.output, reader.shader, slot, output.width, output.height, native_output} : ScaledReaderFacts{};
        if (g_screen.Adaptive()) {
            reader.color = IncarnationOf(g_color_ref.Get());
            if (IdOf(g_depth_ref.Get()) != scene.depth) return {};
            reader.depth = IncarnationOf(g_depth_ref.Get());
            if (!g_screen.Learn(reader, output.width, output.height)) return {};
            if (!g_screen.Select(reader, !g_model.FiredThisFrame())) {
                ComPtr<ID3D11Texture2D> source;
                if (FAILED(g_color_ref.As(&source))) return {};
                if (!g_lit.screen.AwaitingSamples() && !g_post_screen.AwaitingSamples())
                    return g_screen.Begin(c, reader, source.Get(), DXGI_FORMAT(g_color_view.format), g_frame, draws);
                continue;
            }
        } else if (g_screen.Verified(scene.color, scene.depth)) {
            if (!g_screen.Matches(reader)) continue;
        } else {
            ComPtr<ID3D11Texture2D> source;
            if (FAILED(g_color_ref.As(&source))) return {};
            if (!g_lit.screen.AwaitingSamples() && !g_post_screen.AwaitingSamples())
                return g_screen.Begin(c, reader, source.Get(), DXGI_FORMAT(g_color_view.format), g_frame, draws);
            continue;
        }
        if (scaled && same_size_post && x->rt0 != g_backbuffer && g_screen.Proof()) {
            ComPtr<ID3D11Texture2D> intermediate;
            D3D11_TEXTURE2D_DESC image{};
            if (SUCCEEDED(destination.As(&intermediate))) intermediate->GetDesc(&image);
            if ((image.BindFlags & D3D11_BIND_SHADER_RESOURCE) && !(image.BindFlags & D3D11_BIND_UNORDERED_ACCESS) &&
                image.Usage == D3D11_USAGE_DEFAULT && !image.CPUAccessFlags && image.ArraySize == 1 && image.MipLevels == 1) {
                x->post = {};
                x->post.resource = x->rt0;
                x->post.incarnation = reader.output;
                x->post.root_proof = g_screen.Proof();
                x->post.frame = g_frame;
            }
        }
        if (g_model.FiredThisFrame()) return {};
        g_model.MarkFired();
        PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
        Fire(c, lock, Boundary::BeforeRead, true, nullptr, {}, 0, scaled_facts);
        StopViewportJitterAfterScene();
        return {};
    }
    return {};
}

// ---- The world drawn small -------------------------------------------------------------------------
// The game's own world draws are sent to smaller colour and depth pictures with a scaled viewport
// (world_raster.hpp); DLSS brings the picture back to full size before the game's reader draws it.
//
// How games draw a world, and what each needs here:
//   * colour and depth together, one draw after another: the plain case;
//   * a depth pass first (no colour bound), then colour testing against it: both go to the small pictures,
//     or the colour pass would test small depth against full-size depth;
//   * colour with no depth bound (sky, fog, a full-screen layer): goes to the small colour;
//   * depth tested but not written while a shader reads it (soft edges): the small depth through a
//     read-only view;
//   * a draw that reads a full-size picture of the frame (water bending what is behind it, soft edges,
//     screen-space shading): the picture is first made small into the corner of a full-size copy when the
//     shader finds its place by pixel position, or given as it is when it addresses it 0..1; the Referee
//     looks at the result and changes the way when the picture comes out wrong (referee_world_check.hpp);
//   * a part viewport or a scissor rectangle: scaled with the picture;
//   * a few draws that cannot go small (several targets, a visibility query, a predicated draw) between
//     the others: the full-size pictures are brought up to date, the draw runs as the game issued it, and
//     the small pictures are refilled from the result. More than kWorldBreaks of those in a frame and the
//     world keeps its full size, with the reason counted.
// Every world draw is counted (small, would-be small, held and why) so the log, RESULTS and the menu can
// say WHY the smaller picture is not being delivered.
constexpr uint32_t kWorldBreaks = 6;
// Each time another picture's draw sits between the world's draws, the full-size pictures are brought up
// to date first (a whole-screen copy). More of those in a frame than this and drawing small would cost
// what it saves: the world keeps its full size.
constexpr uint32_t kWorldRestores = 8;
enum : uint32_t { kCreatePixelShader = 15 }; // ID3D11Device

const char* WorldHoldName(WorldHold why)
{
    static const char* const names[] = {"none", "preparing", "helper-program", "no-render-size", "reader", "on-screen", "other-size", "picture-kind",
        "no-world-draws", "recorded-lists", "several-targets", "viewports", "uavs", "predicated", "full-size-input", "interleaved", "picture-check",
        "uncompared", "evaluator", "shelved"};
    static_assert(sizeof names / sizeof names[0] == size_t(WorldHold::kCount), "one name per reason");
    return size_t(why) < size_t(WorldHold::kCount) ? names[size_t(why)] : "?";
}

// What a pixel shader reads, from its own reflection data when the game creates it: which texture slots it
// really uses (a view left bound by an earlier pass is not a read), and whether it uses its pixel position.
using CreatePixelShaderFn = HRESULT (STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
CreatePixelShaderFn g_create_ps = nullptr;
std::atomic<uint64_t> g_ps_known{0}, g_ps_unknown{0};
// A one-sample target needs only the centroid program. Keep the original bytes
// with that program, and prepare its MSAA variant only when a draw needs it.
const GUID kMsaaSource = {0xc601d5c7, 0xb8d1, 0x4ff6, {0x96, 0x11, 0x77, 0x59, 0x21, 0x1c, 0x59, 0x26}};
struct MsaaSource final : IUnknown {
    std::atomic<ULONG> refs{1};
    enum Phase { Cold, Making, Ready, Failed };
    std::atomic<Phase> phase{Cold};
    std::vector<uint8_t> bytes;
    ComPtr<ID3D11PixelShader> native;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs;
        if (!left) delete this;
        return left;
    }
    static ComPtr<MsaaSource> Get(ID3D11PixelShader* shader) {
        ComPtr<MsaaSource> source;
        UINT size = sizeof(IUnknown*);
        if (FAILED(shader->GetPrivateData(kMsaaSource, &size, source.GetAddressOf()))) return {};
        return source;
    }
    static bool Remember(ID3D11PixelShader* shader, const void* code, SIZE_T size) {
        // D3D11 can reuse an object. Two programs can become identical
        // after rewriting. Never borrow another program's MSAA variant.
        if (const auto prior = Get(shader))
            return prior->bytes.size() == size && !std::memcmp(prior->bytes.data(), code, size);
        ComPtr<MsaaSource> source;
        try {
            source.Attach(new MsaaSource);
            const auto* p = static_cast<const uint8_t*>(code);
            source->bytes.assign(p, p + size);
        } catch (...) { return false; }
        return SUCCEEDED(shader->SetPrivateDataInterface(kMsaaSource, source.Get()));
    }
    ID3D11PixelShader* ForDraw(ID3D11PixelShader* game) {
        Phase expected = phase.load(std::memory_order_acquire);
        if (expected == Ready) return native.Get();
        if (expected != Cold || !phase.compare_exchange_strong(expected, Making)) return nullptr;
        ComPtr<ID3D11Device> device;
        game->GetDevice(&device);
        // The job owns the source and device, never the drawing context.
        // A full queue is transient. A rejected program is not retried per draw.
        try {
            if (background::Submit([source = ComPtr<MsaaSource>(this), device, held = ComPtr<ID3D11PixelShader>(game)] {
                OwnWorkScope own;
                const auto hr = device->CreatePixelShader(source->bytes.data(), source->bytes.size(),
                                                          nullptr, &source->native);
                const bool ok = SUCCEEDED(hr) && source->native && source->native.Get() != held.Get();
                if (!ok) source->native.Reset(); // never retain the owner through its own private data
                source->phase.store(ok ? Ready : Failed, std::memory_order_release);
            })) return nullptr;
        } catch (...) {}
        phase.store(Cold, std::memory_order_release);
        return nullptr;
    }
};
std::atomic<uint64_t> g_ps_on_surface{0}, g_ps_on_surface_same{0}, g_ps_on_surface_refused{0};
HRESULT STDMETHODCALLTYPE CreatePixelShader_d(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, ID3D11PixelShader** out)
{
    HRESULT hr = E_FAIL;
    bool made = false;
    if (out && code && size && !linkage && !t_inside && na::dxbc::g_shade_on_surface.load(std::memory_order_relaxed) &&
        !(dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) {
        std::vector<uint8_t> on_surface;
        const na::dxbc::Centroid how = na::dxbc::CentroidInputs(code, size, &on_surface);
        if (how == na::dxbc::Centroid::Changed || how == na::dxbc::Centroid::ChangedPartly) {
            ComPtr<ID3D11PixelShader> shader;
            hr = g_create_ps(dev, on_surface.data(), on_surface.size(), nullptr, &shader);
            made = SUCCEEDED(hr) && shader && MsaaSource::Remember(shader.Get(), code, size);
            if (made) *out = shader.Detach();
            (made ? g_ps_on_surface : g_ps_on_surface_refused).fetch_add(1, std::memory_order_relaxed);
        } else if (how == na::dxbc::Centroid::Unchanged) g_ps_on_surface_same.fetch_add(1, std::memory_order_relaxed);
    }
    if (!made) hr = g_create_ps(dev, code, size, linkage, out);
    if (FAILED(hr) || !out || !*out || !code || !size || t_inside) return hr;
    // Only the world drawn small reads these facts. While it is switched off (world_small_offered=0) the game's
    // shaders are not read at all, so loading and mid-play shader creation carry none of this work; a shader
    // made while it was off counts every bound view when it is switched on later (ScanWorldInputs).
    if (!settings::Get().world_small_offered.load(std::memory_order_relaxed)) return hr;
    PsFacts facts;
    // The program itself is read first (it works on shaders whose description data was stripped); what the
    // description data says is added to it.
    na::dxbc::PixelInputs read;
    if (na::dxbc::ReadPixelInputs(code, size, read)) {
        facts.known = 1;
        facts.slots[0] = read.slots[0]; facts.slots[1] = read.slots[1];
        facts.position = read.position ? 1 : 0;
        facts.fetched[0] = read.fetched[0]; facts.fetched[1] = read.fetched[1];
        facts.sampled[0] = read.sampled[0]; facts.sampled[1] = read.sampled[1];
        facts.discards = read.discards ? 1 : 0;
    }
    ComPtr<ID3D11ShaderReflection> reflection;
    D3D11_SHADER_DESC d{};
    if (SUCCEEDED(D3DReflect(code, size, IID_PPV_ARGS(&reflection))) && SUCCEEDED(reflection->GetDesc(&d))) {
        for (UINT i = 0; i < d.BoundResources; ++i) {
            D3D11_SHADER_INPUT_BIND_DESC b{};
            if (FAILED(reflection->GetResourceBindingDesc(i, &b)) || b.Type != D3D_SIT_TEXTURE) continue;
            for (UINT k = 0; k < (std::max)(b.BindCount, 1u) && b.BindPoint + k < 128; ++k)
                facts.slots[(b.BindPoint + k) >> 6] |= uint64_t{1} << ((b.BindPoint + k) & 63);
        }
        for (UINT i = 0; i < d.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p{};
            if (SUCCEEDED(reflection->GetInputParameterDesc(i, &p)) && p.SystemValueType == D3D_NAME_POSITION && (p.ReadWriteMask & 3))
                facts.position = 1;
        }
    }
    (facts.known ? g_ps_known : g_ps_unknown).fetch_add(1, std::memory_order_relaxed);
    (*out)->SetPrivateData(kPsFactsGuid, sizeof facts, &facts);
    return hr;
}

// The full-size pictures the bound pixel shader reads. Called inside our own work.
void ScanWorldInputs(ID3D11DeviceContext* c, Ctx* x, const Ctx::WorldJob& job)
{
    auto& use = x->world_inputs;
    // Only the first n slots are live. Scanning a new binding overwrites them.
    use.n = 0;
    use.shader = 0;
    use.own_depth = use.own_colour = false;
    use.refused_frame = ~uint64_t{0};
    use.scanned = true;
    ComPtr<ID3D11PixelShader> shader;
    c->PSGetShader(&shader, nullptr, nullptr);
    if (!shader) return;
    PsFacts facts;
    UINT size = sizeof facts;
    if (FAILED(shader->GetPrivateData(kPsFactsGuid, &size, &facts)) || size != sizeof facts) facts = {}; // made before our hook: every bound view counts
    use.shader = IncarnationOf(shader.Get());
    use.by_position = !facts.known || facts.position;
    ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
    for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
        auto* view = views[i];
        if (!view) continue;
        if (!facts.known || ((facts.slots[i >> 6] >> (i & 63)) & 1)) {
            ComPtr<ID3D11Resource> resource;
            view->GetResource(&resource);
            ComPtr<ID3D11Texture2D> texture;
            if (resource && SUCCEEDED(resource.As(&texture))) {
                D3D11_TEXTURE2D_DESC desc{};
                texture->GetDesc(&desc);
                // A picture of the frame has the screen's size, or a half or a quarter of it (shading and fog
                // are often drawn at those), and is drawn or copied into: art loaded once (immutable,
                // CPU-written, or mipped without being a target) only happens to have such a size.
                const UINT nw = job.raster.native_width, nh = job.raster.native_height;
                UINT part = 0;
                for (UINT k : {1u, 2u, 4u})
                    if ((desc.Width == nw / k || desc.Width == (nw + k - 1) / k) && (desc.Height == nh / k || desc.Height == (nh + k - 1) / k)) { part = k; break; }
                const bool target = (desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) != 0;
                const bool drawn = desc.Usage == D3D11_USAGE_DEFAULT && (target || (part == 1 && desc.MipLevels == 1));
                if (drawn && part) {
                    use.w[use.n] = (std::max)(1u, UINT((uint64_t(desc.Width) * job.width + nw / 2) / nw));
                    use.h[use.n] = (std::max)(1u, UINT((uint64_t(desc.Height) * job.height + nh / 2) / nh));
                    use.slot[use.n++] = uint8_t(i);
                    const Id id = IdOf(texture.Get());
                    if (id == job.color) use.own_colour = true;
                    if (id == job.depth) use.own_depth = true;
                }
            }
        }
        view->Release();
    }
}

Ctx::WorldJob::Attachment* FindWorldAttachment(Ctx::WorldJob& job, ID3D11RenderTargetView* view,
                                                Id resource, UINT slot, bool main_color)
{
    for (const auto& candidate : job.attachments)
        if (candidate->native.Get() == view)
            return candidate->prepared.load(std::memory_order_acquire) && candidate->ready ? candidate.get() : nullptr;
    // The game may stream material targets. Bound the private textures kept per scene/level.
    constexpr size_t kMaxAttachments = 2 * D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    if (job.attachments.size() >= kMaxAttachments) {
        if (!job.reported_attachment_limit) {
            job.reported_attachment_limit = true;
            na::eventlog::Emit("native11_world_attachment", "prepared=0 why=scene attachment cache full");
        }
        return nullptr;
    }
    auto candidate = std::make_shared<Ctx::WorldJob::Attachment>();
    candidate->native = view;
    candidate->resource = resource;
    const UINT w = job.width, h = job.height, nw = job.raster.native_width, nh = job.raster.native_height;
    if (!background::Submit([candidate, w, h, nw, nh, slot, main_color] {
        OwnWorkScope own;
        const char* why = candidate->raster.Prepare(candidate->native.Get(), nw, nh, w, h);
        candidate->ready = !why;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        candidate->native->GetDesc(&rv);
        ComPtr<ID3D11Resource> source;
        candidate->native->GetResource(&source);
        ComPtr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC td{};
        if (source && SUCCEEDED(source.As(&texture))) texture->GetDesc(&td);
        na::eventlog::Emit("native11_world_attachment",
            "variant=world/raster-multiple-targets slot=%u main_colour_bound=%d prepared=%d format=%u view=%u size=%ux%u mips=%u layers=%u samples=%u bind=0x%x misc=0x%x why=\"%s\"",
            slot, int(main_color), int(!why), unsigned(td.Format), unsigned(rv.Format), td.Width, td.Height,
            td.MipLevels, td.ArraySize, td.SampleDesc.Count, td.BindFlags, td.MiscFlags, why ? why : "");
        candidate->prepared.store(true, std::memory_order_release);
    })) return nullptr;
    job.attachments.push_back(std::move(candidate));
    return nullptr;
}

bool WorldHasUavs(ID3D11DeviceContext* c, Ctx& x)
{
    if (!x.world_uavs.has_value()) {
        ComPtr<ID3D11Device> device;
        c->GetDevice(&device);
        const UINT slots = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1
            ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
        ID3D11UnorderedAccessView* views[D3D11_1_UAV_SLOT_COUNT]{};
        c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, slots, views);
        x.world_uavs = false;
        for (UINT i = 0; i < slots; ++i) if (views[i]) {
            x.world_uavs = true;
            views[i]->Release();
        }
    }
    return *x.world_uavs;
}

enum class WorldDraw : uint8_t { NotWorld, Would, Small, Private, Held };
template<class Forward>
WorldDraw DrawWorld(ID3D11DeviceContext* c, Ctx* x, Forward& forward, bool repeatable)
{
    if (!x || !x->world || x->deferred) return WorldDraw::NotWorld;
    auto& job = *x->world;
    const bool first_color = x->rt0 == job.color, depth = x->depth == job.depth;
    // After the reader has drawn, the pictures are the game's again for the rest of the frame.
    if ((!first_color && !depth) || x->world_closed_frame == g_frame) return WorldDraw::NotWorld;
    if (x->tally_frame != g_frame) { x->tally = {}; x->tally_frame = g_frame; }
    ++x->tally.world_draws;
    const bool private_now = g_world_private.load(std::memory_order_relaxed);
    const auto held = [&](WorldHold why) {
        if (private_now && x->world_private_frame == g_frame) x->world_private_invalid = g_frame;
        ++x->tally.held[size_t(why)];
        if (x->tally.last_passed) {
            x->tally.last_passed = false;
            if (++x->tally.breaks > kWorldBreaks) x->world_given_up_frame = g_frame;
        }
        return WorldDraw::Held;
    };
    if (job.refused.load(std::memory_order_acquire)) return held(job.missed_evaluations >= 3 ? WorldHold::Evaluator : WorldHold::PictureKind);
    if (!job.ready.load(std::memory_order_acquire) || job.level != g_world_level.load()) return held(WorldHold::Preparing);
    if (g_frame - job.last_receipt > 1 || !job.proof_current.load(std::memory_order_relaxed) ||
        g_sel_color.load() != job.color || g_sel_depth.load() != job.depth) return held(WorldHold::Reader);
    if (x->depth && !depth) return held(WorldHold::SeveralTargets);
    if (x->vp_n != 1) return held(WorldHold::Viewports);
    if (x->raster_queries_native) {
        x->tally.last_query_draw = x->tally.world_draws;
        return held(WorldHold::Interleaved); // this query counts full-size work (world/visibility-checks-go-small lets the others pass)
    }
    // A repeatedly interrupted prefix can stay native while a long, contiguous
    // suffix earns its own screen rehearsal. Every actual query still runs native.
    if (x->tally.world_draws <= job.after_query_draw) return held(WorldHold::Interleaved);
    if (x->world_given_up_frame == g_frame) return held(WorldHold::Interleaved);
    Inside own;
    if (WorldHasUavs(c, *x)) return held(WorldHold::Uavs);
    ComPtr<ID3D11Predicate> pred; BOOL value;
    c->GetPredication(&pred, &value);
    if (pred) return held(WorldHold::Predicated);
    if (private_now) {
        if (!repeatable || x->raster_queries || x->world_private_invalid == g_frame)
            return held(WorldHold::Interleaved);
        ID3D11Buffer* streams[D3D11_SO_BUFFER_SLOT_COUNT]{};
        c->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, streams);
        bool writes_stream = false;
        for (auto* stream : streams) if (stream) { writes_stream = true; stream->Release(); }
        if (writes_stream) return held(WorldHold::Interleaved);
    }
    constexpr UINT kTargets = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    auto& bound = x->world_bound;
    const bool live_now = g_world_live.load(std::memory_order_relaxed);
    if (bound.on) {
        // The small pictures are still bound from the draw before (world/targets-stay-bound). Whatever puts
        // the game's own back is done before this draw relies on them: another level's pictures, or this
        // draw reading the world's own full-size picture, which must first hold the frame so far.
        if (bound.job != x->world) ReleaseWorldBinding(c, x);
        else {
            if (!x->world_inputs.scanned) ScanWorldInputs(c, x, job);
            const auto& reads = x->world_inputs;
            if (live_now ? (reads.own_depth && x->world_depth_dirty) || (reads.own_colour && x->world_dirty)
                         : (reads.own_depth && x->would_depth_dirty) || (reads.own_colour && x->would_dirty)) FinishWorld(c, x);
        }
    }
    ID3D11RenderTargetView* high[kTargets]{};
    ID3D11RenderTargetView* low[kTargets]{};
    ComPtr<ID3D11RenderTargetView> refs[kTargets];
    ComPtr<ID3D11DepthStencilView> depth_view;
    ID3D11DepthStencilView* low_depth = nullptr;
    bool depth_written = false, color_written = false, stencil_view_writes = false;
    UINT bound_slots = 0, auxiliary_count = 0;
    Ctx::WorldJob::Attachment* auxiliary[kTargets]{};
    if (bound.on) {
        // The game has not bound other targets since (its doing so puts its own back first): what was
        // settled for this binding holds for this draw.
        bound_slots = bound.slots;
        for (UINT i = 0; i < bound_slots; ++i) low[i] = bound.low[i];
        depth_view = bound.depth;
        low_depth = bound.low_depth;
        depth_written = bound.depth_written;
        color_written = bound.color_written;
        stencil_view_writes = bound.stencil_view_writes;
        auxiliary_count = bound.auxiliary_count;
        for (UINT i = 0; i < auxiliary_count; ++i) auxiliary[i] = bound.auxiliary[i];
    } else {
        // Read the complete OM binding so holes keep their shader output slot.
        const UINT slots = first_color && x->rt_count == 1 ? 1 : kTargets;
        c->OMGetRenderTargets(slots, high, &depth_view);
        for (UINT i = 0; i < slots; ++i) refs[i].Attach(high[i]);

        bool attachments_ready = true;
        // VARIANT: world/raster-multiple-targets
        for (UINT i = 0; i < slots; ++i) {
            if (!high[i]) continue;
            bound_slots = i + 1;
            const Id resource = ResourceOfView(high[i]);
            if (resource == job.color) {
                D3D11_RENDER_TARGET_VIEW_DESC cv{};
                high[i]->GetDesc(&cv);
                if (cv.Format != job.color_format || cv.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
                    cv.Texture2D.MipSlice) return held(WorldHold::PictureKind);
                low[i] = job.raster.Target();
                color_written = true;
            } else {
                if (!resource || resource == g_backbuffer) return held(WorldHold::SeveralTargets);
                auto* target = FindWorldAttachment(job, high[i], resource, i, first_color);
                if (!target) {
                    attachments_ready = false;
                    continue;
                }
                low[i] = target->raster.Target();
                auxiliary[auxiliary_count++] = target;
            }
        }
        if (!attachments_ready) return held(WorldHold::SeveralTargets);
        if (auxiliary_count && !job.visible_active) {
            const bool failed = job.visible_prepared.load(std::memory_order_acquire) && !job.visible_ready;
            return held(failed ? WorldHold::SeveralTargets : WorldHold::Preparing);
        }
        if (first_color && !color_written) return held(WorldHold::PictureKind);
        if (!bound_slots && !depth) return held(WorldHold::PictureKind);
        if (!depth && depth_view) return held(WorldHold::SeveralTargets);
        if (depth) {
            D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
            if (!depth_view) return held(WorldHold::PictureKind);
            depth_view->GetDesc(&dv);
            if (ResourceOfView(depth_view.Get()) != job.depth || dv.Format != job.depth_format || dv.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D ||
                dv.Texture2D.MipSlice) return held(WorldHold::PictureKind);
            low_depth = job.raster.DepthView(dv.Flags);
            if (!low_depth) return held(WorldHold::PictureKind);
            depth_written = !(dv.Flags & D3D11_DSV_READ_ONLY_DEPTH);
            stencil_view_writes = !(dv.Flags & D3D11_DSV_READ_ONLY_STENCIL);
        }
    }
    const bool stencil_written = x->stencil_writes && stencil_view_writes;
    if (!x->world_inputs.scanned) ScanWorldInputs(c, x, job);
    auto& use = x->world_inputs;
    const auto policy = static_cast<referee::WorldInputs>(g_world_inputs.load(std::memory_order_relaxed));
    const bool corner = use.n && (policy == referee::WorldInputs::Corner || (policy == referee::WorldInputs::ByShader && use.by_position));
    if (corner && use.refused_frame == g_frame) return held(WorldHold::FullSizeInput);
    if (private_now && ((use.own_depth || use.own_colour) && x->world_private_frame == g_frame))
        return held(WorldHold::FullSizeInput);
    // A newly seen input binding doesn't inherit the old verdict. Count it
    // in rehearsal and execute the game's draw at full size.
    uint64_t input_signature = use.shader;
    for (unsigned i = 0; i < use.n; ++i) {
        input_signature = (input_signature ^ use.slot[i]) * 1099511628211ull;
        input_signature = (input_signature ^ use.w[i]) * 1099511628211ull;
        input_signature = (input_signature ^ use.h[i]) * 1099511628211ull;
    }
    const bool new_inputs = live_now && !private_now &&
        (x->world_inputs_new || !x->world_inputs_seen.count(input_signature));
    if (new_inputs) x->world_inputs_new = true;
    const bool live = (live_now || private_now) && !new_inputs;
    // The world's own depth or colour read as a picture (soft edges read the depth): the full-size one must
    // hold this frame so far before it is read or made small. Only when it is behind: a run of such draws
    // that do not write depth brings it up to date once.
    if (live ? (use.own_depth && x->world_depth_dirty) || (use.own_colour && x->world_dirty)
             : (use.own_depth && x->would_depth_dirty) || (use.own_colour && x->would_dirty)) FinishWorld(c, x);
    ID3D11ShaderResourceView* sources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
    ID3D11ShaderResourceView* copies[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
    const uint64_t corner_fills_before = job.corners.fills;
    const auto release_sources = [&] {
        if (corner) for (UINT i = 0; i < use.n; ++i) if (sources[i]) sources[i]->Release();
    };
    if (corner) {
        for (UINT i = 0; i < use.n; ++i) c->PSGetShaderResources(use.slot[i], 1, &sources[i]);
        for (UINT i = 0; i < use.n; ++i) {
            const char* why = nullptr;
            copies[i] = nullptr;
            if (!sources[i]) continue;
            const Id id = ResourceOfView(sources[i]);
            const uint64_t run = id == job.color || id == job.depth ? x->world_own_run : x->world_run;
            if (live) copies[i] = job.corners.Get(c, sources[i], use.w[i], use.h[i], run, g_frame, &why);
            if (live ? !copies[i] : !job.corners.Can(sources[i], use.w[i], use.h[i], g_frame, &why)) {
                x->tally.input_refusal = why;
                use.refused_frame = g_frame;
                release_sources();
                return held(WorldHold::FullSizeInput);
            }
        }
    }
    if (corner && job.corners.fills != corner_fills_before) SpoilOpenChecks(x); // a corner copy was filled inside a check
    if (use.n) {
        ++x->tally.inputs;
        if (corner) ++x->tally.corners;
    }
    x->tally.last_passed = true;
    if (!live) {
        // A rehearsal frame, or the Referee's comparison picture: counted, drawn as the game issued it.
        release_sources();
        ++x->tally.would;
        x->would_depth_write = depth_written;
        return WorldDraw::Would;
    }
    if (private_now) {
        if (x->world_inputs_seen.size() > 8192) {
            release_sources();
            return held(WorldHold::Reader);
        }
        x->world_inputs_seen.insert(input_signature);
    }
    D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT rect_count = 0;
    {
        ComPtr<ID3D11RasterizerState> state;
        c->RSGetState(&state);
        D3D11_RASTERIZER_DESC rs{};
        if (state) state->GetDesc(&rs);
        if (rs.ScissorEnable) {
            rect_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            c->RSGetScissorRects(&rect_count, rects);
        }
    }
    if (!x->world_dirty && x->world_frame != g_frame) {
        const bool has_stencil = job.depth_format == DXGI_FORMAT_D24_UNORM_S8_UINT || job.depth_format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        if (x->pristine_color && x->pristine_depth && (!has_stencil || (x->clear_flags & D3D11_CLEAR_STENCIL))) {
            c->ClearRenderTargetView(job.raster.Target(), x->clear_rgba);
            c->ClearDepthStencilView(job.raster.DepthView(), x->clear_flags, x->clear_z, x->clear_s);
        } else { job.raster.Seed(c); SpoilOpenChecks(x); } // what the full-size pictures hold (an earlier pass, a full-size draw) comes along
    }
    const auto seed_attachment = [&](Ctx::WorldJob::Attachment* attachment) {
        if (attachment->pristine) {
            c->ClearRenderTargetView(attachment->raster.Target(), attachment->clear);
            attachment->pristine = false;
        } else {
            attachment->raster.Seed(c);
            SpoilOpenChecks(x);
        }
    };
    if (private_now) {
        if (x->world_private_frame != g_frame) x->world_attachment_count = 0;
        auto& writes = x->world_attachment_writes;
        for (UINT i = 0; i < auxiliary_count; ++i) {
            auto* attachment = auxiliary[i];
            const auto end = writes.begin() + x->world_attachment_count;
            if (std::find(writes.begin(), end, attachment) != end) continue;
            if (x->world_attachment_count == writes.size()) {
                release_sources();
                return held(WorldHold::SeveralTargets);
            }
            seed_attachment(attachment);
            writes[x->world_attachment_count++] = attachment;
        }
    } else if (!x->world_attachment_count) {
        for (UINT i = 0; i < auxiliary_count; ++i) {
            seed_attachment(auxiliary[i]);
            x->world_attachment_writes[i] = auxiliary[i];
        }
        x->world_attachment_count = auxiliary_count;
    }
    x->world_stencil_written |= stencil_written;
    x->pristine_color = x->pristine_depth = false;
    const float sx = float(job.width) / job.raster.native_width, sy = float(job.height) / job.raster.native_height;
    if (rect_count) {
        D3D11_RECT scaled[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        for (UINT i = 0; i < rect_count; ++i)
            scaled[i] = {LONG(std::floor(rects[i].left * sx)), LONG(std::floor(rects[i].top * sy)),
                         LONG(std::ceil(rects[i].right * sx)), LONG(std::ceil(rects[i].bottom * sy))};
        c->RSSetScissorRects(rect_count, scaled);
    }
    if (x->coarse_rate) CoarseApply(c, x, 0);
    // The viewports as they are now are the game's (with this frame's sample when it is on) whenever
    // ours are not in: at the first draw of a run, and after they were set again during it.
    const bool place_viewport = !bound.on || bound.vp_stale;
    if (place_viewport) { UINT count = 1; c->RSGetViewports(&count, &bound.original); }
    if (!bound.on) {
        c->OMSetRenderTargets(bound_slots, low, low_depth);
        bound.slots = bound_slots;
        for (UINT i = 0; i < kTargets; ++i) {
            if (i < bound_slots) bound.high[i] = refs[i];
            else bound.high[i].Reset();
            bound.low[i] = i < bound_slots ? low[i] : nullptr;
        }
        bound.depth = depth_view;
        bound.low_depth = low_depth;
        bound.depth_written = depth_written;
        bound.color_written = color_written;
        bound.stencil_view_writes = stencil_view_writes;
        bound.auxiliary_count = auxiliary_count;
        for (UINT i = 0; i < kTargets; ++i) bound.auxiliary[i] = i < auxiliary_count ? auxiliary[i] : nullptr;
        bound.job = x->world;
        bound.on = true;
        ++x->tally.binds;
    }
    if (place_viewport) {
        auto scaled_view = bound.original;
        scaled_view.TopLeftX *= sx; scaled_view.Width *= sx;
        scaled_view.TopLeftY *= sy; scaled_view.Height *= sy;
        c->RSSetViewports(1, &scaled_view);
        bound.vp_stale = false;
    }
    if (corner) for (UINT i = 0; i < use.n; ++i) if (copies[i]) c->PSSetShaderResources(use.slot[i], 1, &copies[i]);
    forward();
    if (corner) for (UINT i = 0; i < use.n; ++i) if (copies[i]) c->PSSetShaderResources(use.slot[i], 1, &sources[i]);
    release_sources();
    // The small pictures and their viewport stay in for the next draw of the run (ReleaseWorldBinding).
    if (rect_count) c->RSSetScissorRects(rect_count, rects);
    x->world_frame = g_frame;
    if (private_now) {
        ReleaseWorldBinding(c, x);
        x->world_private_frame = g_frame;
        ++x->tally.would;
        return WorldDraw::Private;
    }
    x->world_small_frame = g_frame;
    x->world_dirty = true;
    x->world_color_dirty |= color_written;
    if (depth_written) x->world_depth_dirty = true;
    if (x->world_draw_frame != g_frame) { x->world_draw_frame = g_frame; x->world_draws = 0; }
    ++x->world_draws;
    ++x->tally.went_small;
    return WorldDraw::Small;
}


// VARIANT: world/visibility-checks-go-small
// The game is about to open a visibility check. Filling the
// small pictures from the full-size ones is raster work of our own, and inside the check it would be
// counted with the game's draws. So when the world's pictures are bound and the small ones are behind,
// they are filled here, before the count starts. A few times a frame at most: a frame that keeps putting
// the full-size pictures ahead between its checks is held at full size by the count of those returns.
constexpr uint32_t kCheckSeeds = 8;
void SeedWorldBeforeChecks(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->world || x->deferred) return;
    auto& job = *x->world;
    if (x->rt0 != job.color && x->depth != job.depth) return; // the world's pictures are not the ones bound
    if (x->world_closed_frame == g_frame || x->world_given_up_frame == g_frame) return;
    if (x->world_dirty || x->world_frame == g_frame) return;  // the small pictures hold the frame so far
    if (!g_world_live.load(std::memory_order_relaxed)) return;
    if (job.refused.load(std::memory_order_acquire) || !job.ready.load(std::memory_order_acquire) ||
        job.level != g_world_level.load()) return;
    if (g_frame - job.last_receipt > 1 || !job.proof_current.load(std::memory_order_relaxed) ||
        g_sel_color.load() != job.color || g_sel_depth.load() != job.depth) return;
    if (x->check_seed_frame != g_frame) { x->check_seed_frame = g_frame; x->check_seeds = 0; }
    if (x->check_seeds >= kCheckSeeds) return;
    ++x->check_seeds;
    Inside own;
    const bool has_stencil = job.depth_format == DXGI_FORMAT_D24_UNORM_S8_UINT || job.depth_format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (x->pristine_color && x->pristine_depth && (!has_stencil || (x->clear_flags & D3D11_CLEAR_STENCIL))) {
        c->ClearRenderTargetView(job.raster.Target(), x->clear_rgba);
        c->ClearDepthStencilView(job.raster.DepthView(), x->clear_flags, x->clear_z, x->clear_s);
    } else job.raster.Seed(c);
    x->pristine_color = x->pristine_depth = false;
    x->world_frame = g_frame; // current, and nothing small drawn yet: the first small draw finds them filled
}

// The frame that just ended is entered in the books (was the world delivered small, and if not, WHY),
// and the coming frame is planned: counted only, drawn small, or drawn at full size for the Referee's
// comparison. Under g_mu, on the presenting thread.
void WorldRouteFrame(uint64_t ended)
{
    using State = WorldRouteStatus::State;
    auto& r = g_route;
    auto& st = r.status;
    const uint32_t asked = g_world_level.load();
    const auto outside = WorldHold(g_world_frame_hold.exchange(0, std::memory_order_relaxed));
    if (!asked) {
        if (st.state != State::Off) {
            na::eventlog::Emit("native11_world_route", "state=off small_frames=%llu comparison_frames=%llu held_frames=%llu looks=%u",
                (unsigned long long)st.small_frames, (unsigned long long)st.reference_frames, (unsigned long long)st.held_frames, r.check.Looks());
            LeaveWorldLevel(r, ended);
            referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false);
            r = {};
        }
        g_world_live.store(false, std::memory_order_relaxed);
        g_world_reference.store(false, std::memory_order_relaxed);
        g_world_private.store(false, std::memory_order_relaxed);
        referee_ledger::Withdraw(referee::Control::WorldRoute, 0);
        return;
    }
    Ctx* owner = nullptr;
    for (auto& entry : g_ctx)
        if (entry.second->world && !entry.second->deferred) owner = entry.second.get();
    auto* job = owner ? owner->world.get() : nullptr;
    {   // The way of giving inputs that held up in an earlier launch of this game is looked at first (a hint).
        static const auto remembered = referee::memory::PreferredWorldInputs(false);
        if (remembered) r.check.Prefer(*remembered, true);
    }
    if (st.level != asked) {
        referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false, false);
        referee_ledger::NewUserSetting(referee::Control::WorldRoute, 0);
        r.ledger_usable = r.ledger_looking = false;
    }
    // Another level, another world or another proven reader: counted and looked at afresh. What the level
    // being left learned about waiting is kept for the way back (referee::WorldLevels), so going through the
    // levels and back does not try a world that just failed again at once.
    if (st.level != asked || !r.asked_frame) { LeaveWorldLevel(r, ended); r.check.Reset(); r.rehearsal.Reset(); r.asked_frame = ended; r.last_small_frame = 0; r.live = false; st.level = asked; }
    if (job && (job->color != r.job_color || job->depth != r.job_depth || job->proof != r.job_proof || job->level != r.job_level)) {
        // The prepared resources can arrive a frame or more after the requested level changed.
        // They start their own qualification; a retired layout's cooldown cannot delay it.
        referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false, false);
        referee_ledger::NewUserSetting(referee::Control::WorldRoute, 0);
        r.ledger_usable = r.ledger_looking = false;
        // An active route that lost its reader must requalify even if the old targets reappear.
        if (r.live) r.rehearsal.Frame(false);
        LeaveWorldLevel(r, ended);
        r.live = false;
        r.job_color = job->color; r.job_depth = job->depth; r.job_proof = job->proof; r.job_level = job->level;
        if (g_route_levels.Enter(job->level, WorldScope(job->color, job->depth), r.check, r.rehearsal, ended))
            na::eventlog::Emit("native11_world_levels", "level=%u resumed=1 failed=%d rest_frames=%u rested=%u clean_run_needed=%u why=\"this level was used before on the same world: its waiting times are kept, the picture is looked at afresh\"",
                job->level, r.check.Failed() ? 1 : 0, r.check.RestFrames(), r.check.Rested(), r.rehearsal.Needed());
    }
    WorldHold why = WorldHold::None;
    bool clean = false;
    Ctx::WorldTally tally{};
    // No world to draw small yet. With no reason given from outside, the picture has not been handed over at
    // all: after ten seconds that is said, not "preparing" for ever.
    if (!job) why = outside != WorldHold::None ? outside : ended - r.asked_frame < 600 ? WorldHold::Preparing : WorldHold::Reader;
    else {
        if (owner->tally_frame == ended) tally = owner->tally;
        WorldHold most = WorldHold::None;
        for (size_t i = 1; i < size_t(WorldHold::kCount); ++i)
            if (tally.held[i] && (most == WorldHold::None || tally.held[i] > tally.held[size_t(most)])) most = WorldHold(i);
        if (job->refused.load(std::memory_order_acquire)) why = job->missed_evaluations >= 3 ? WorldHold::Evaluator : WorldHold::PictureKind;
        else if (!job->ready.load(std::memory_order_acquire)) why = WorldHold::Preparing;
        else if (!(tally.went_small + tally.would))
            why = most != WorldHold::None ? most : owner->world_list_frame == ended ? WorldHold::RecordedLists : outside != WorldHold::None ? outside : WorldHold::NoWorldDraws;
        else if (tally.breaks > kWorldBreaks || tally.restores > kWorldRestores) why = most != WorldHold::None ? most : WorldHold::Interleaved;
        else if (job->last_receipt != ended) why = WorldHold::Reader;
        else clean = true;
        if (tally.last_query_draw) {
            job->query_free_frames = 0;
            // A shorter frame can put its entire post-query tail below last frame's cutoff.
            // No draws pass in that case, so the break counter alone can never move the cutoff back.
            const bool prefix_hid_tail = job->after_query_draw >= tally.world_draws &&
                                         tally.held[size_t(WorldHold::Interleaved)] && !tally.would && !tally.went_small;
            if ((tally.breaks > kWorldBreaks || tally.restores > kWorldRestores || prefix_hid_tail) &&
                tally.world_draws - tally.last_query_draw >= 8 && job->after_query_draw != tally.last_query_draw &&
                !r.check.Failed() && referee_ledger::BeginWorld(r.check, false)) {
                // VARIANT: world/after-visibility-queries
                job->after_query_draw = tally.last_query_draw;
                // The new span is covered by the comparison we just reserved.
                na::eventlog::Emit("native11_world_span", "frame=%llu native_prefix=%u trailing_draws=%u",
                    (unsigned long long)ended, job->after_query_draw, tally.world_draws - tally.last_query_draw);
            }
        } else if (job->after_query_draw && tally.world_draws && ++job->query_free_frames >= 8 &&
                   !r.check.Failed() && referee_ledger::BeginWorld(r.check, false)) {
            job->after_query_draw = job->query_free_frames = 0;
        }
        owner->world->corners.Trim(ended);
    }
    r.rehearsal.Frame(clean);
    // The frame that ended, for the Referee.
    const bool delivered = r.frame_small || r.frame_reference;
    r.check.Drawn(r.frame_small ? referee::WorldCheck::Frame::Small : referee::WorldCheck::Frame::Reference, delivered ? r.frame_tag : 0, r.frame_inputs);
    if (r.frame_small) {
        ++st.small_frames;
        r.last_small_frame = ended;
        // Inputs first encountered in the sampled candidate are covered by
        // that check. A later draw with a new signature will ask again.
        if (owner && r.frame_tag && r.check.Looking()) owner->world_inputs_new = false;
    }
    else if (r.frame_reference) { ++st.reference_frames; r.last_small_frame = ended; }
    else ++st.held_frames;
    r.frame_small = r.frame_reference = r.frame_inputs = r.unqualified_small = false;
    r.frame_tag = 0;
    if (r.check.Rest())
        na::eventlog::Emit("native11_world_check", "frame=%llu verdict=look-again-after-rest next_rest_frames=%u",
            (unsigned long long)ended, r.check.RestFrames());
    if (r.check.Failed()) why = r.check.Inconclusive() ? WorldHold::Uncompared : WorldHold::PictureCheck;
    if (referee_ledger::Expired(referee::Control::WorldRoute, 0)) {
        r.check.Reset();
        referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false);
        na::eventlog::Emit("referee_inquiry", "path=native11 event=\"choice withdrawn\" why=\"the comparison expired; draw at native size\"");
    }
    r.live = job && r.rehearsal.Live() && !r.check.Failed();
    if (r.live) {
        // Nothing drawn small goes unjudged: the first small frame, a shader that reads a full-size picture met
        // for the first time, and a picture once let through because the view was moving.
        if (!r.check.Steady() && !r.check.Looking()) r.live = referee_ledger::BeginWorld(r.check, false);
        else if (r.check.Steady() && (owner->world_inputs_new || (r.check.Unjudged() && ended - r.steady_frame > 600))) {
            if (owner->world_inputs_new) {
                // A newly seen reader changes the recipe's scope, so both
                // its new evidence and the native-size fallback start here.
                r.check.Requalify();
                referee_ledger::Judge(referee::Control::WorldRoute, false, 0, false, false, false);
                referee_ledger::NewUserSetting(referee::Control::WorldRoute, 0);
                r.ledger_usable = r.ledger_looking = false;
                owner->world_inputs_new = false;
                r.live = referee_ledger::BeginWorld(r.check, false);
            } else referee_ledger::BeginWorld(r.check, false);
        }
    } else {
        referee_ledger::Withdraw(referee::Control::WorldRoute, 0);
    }
    g_world_live.store(r.live && r.check.Steady(), std::memory_order_relaxed);
    g_world_reference.store(r.live && r.check.Next() == referee::WorldCheck::Frame::Reference, std::memory_order_relaxed);
    // The comparison consumes GPU work as soon as the first scratch draw is
    // recorded. Reserve it here, even if an observed dependency later invalidates it.
    g_world_private.store(r.live && r.check.PrivateCandidate() && referee_ledger::MayLook(r.check.HasQualified()),
                          std::memory_order_relaxed);
    g_world_inputs.store(uint8_t(r.check.Inputs()), std::memory_order_relaxed);
    // What the menu and the log are told.
    const bool small_now = !r.check.Failed() && (delivered || (st.small_frames + st.reference_frames && ended - r.last_small_frame < 30));
    st.state = small_now ? (r.check.Looking() ? State::Checking : State::Small)
             : (why == WorldHold::Preparing || why == WorldHold::None || ended - r.asked_frame < 240) && !r.check.Failed() ? State::Preparing : State::Held;
    st.why = small_now ? WorldHold::None : why;
    st.small_draws = tally.went_small; st.held_draws = 0; st.breaks = tally.breaks;
    for (size_t i = 1; i < size_t(WorldHold::kCount); ++i) st.held_draws += tally.held[i];
    st.looks = r.check.Looks();
    st.inputs = referee::Name(r.check.Inputs());
    st.corner_fills = job ? job->corners.fills : 0;
    const bool usable = st.state == State::Small || st.state == State::Checking;
    const bool was_usable = r.logged_state == State::Small || r.logged_state == State::Checking;
    // The menu briefly preserves its status across interruptions. It is
    // not proof that the current layout is applying the previous recipe.
    const bool route_live = r.live && r.check.Steady();
    const bool route_trial = r.live && r.check.Looking();
    if (route_live != r.ledger_usable || route_trial != r.ledger_looking) {
        r.ledger_usable = route_live;
        r.ledger_looking = route_trial;
        na::referee_ledger::Judge(na::referee::Control::WorldRoute, false,
            route_live ? 1u + unsigned(r.check.Inputs()) : 0u, route_trial, false, !r.check.Coarse());
    }
    const auto elapsed = ended - r.logged_frame;
    if (usable != was_usable || elapsed >= 600 ||
        ((st.state != r.logged_state || st.why != r.logged_why) && (usable || elapsed >= 60))) {
        r.logged_state = st.state; r.logged_why = st.why; r.logged_frame = ended;
        char holds[160] = "";
        int at = 0;
        for (size_t i = 1; i < size_t(WorldHold::kCount) && at < int(sizeof holds) - 40; ++i)
            if (tally.held[i]) at += std::snprintf(holds + at, sizeof holds - at, " %s=%u", WorldHoldName(WorldHold(i)), unsigned(tally.held[i]));
        const char* input_why = tally.input_refusal;
        na::eventlog::Emit("native11_world_route",
            "state=%s level=%u why=\"%s\" frames{small=%llu comparison=%llu held=%llu} last_frame{small_draws=%u would_be_small=%u held_draws=%u breaks=%u brought_up_to_date=%u reads_full_size=%u corner_copies=%u}"
            " held_by{%s } rehearsal=%u/%u live=%d inputs=%s looks=%u corner_fills=%llu shaders{known=%llu unknown=%llu} target_changes=%u"
            " visibility_checks{opened=%u counted_small=%u small_and_full=%u spoiled_by_our_transfer=%u held_world_full_size=%u answers_scaled=%llu}%s%s",
            st.state == State::Small ? "small" : st.state == State::Checking ? "small(referee-looking)" : st.state == State::Preparing ? "preparing" : "held",
            asked, WorldHoldText(st.why), (unsigned long long)st.small_frames, (unsigned long long)st.reference_frames, (unsigned long long)st.held_frames,
            tally.went_small, tally.would, st.held_draws, tally.breaks, tally.restores, tally.inputs, tally.corners, holds, r.rehearsal.Clean(), r.rehearsal.Needed(), int(r.live),
            st.inputs, st.looks, (unsigned long long)st.corner_fills,
            (unsigned long long)g_ps_known.load(std::memory_order_relaxed), (unsigned long long)g_ps_unknown.load(std::memory_order_relaxed),
            tally.binds, tally.checks, tally.checks_small, tally.checks_mixed, tally.checks_spoiled, tally.checks_native,
            (unsigned long long)g_visibility_scaled.load(std::memory_order_relaxed),
            input_why ? " input_refused=" : "", input_why ? input_why : "");
    }
}

// Repeat a directly observed, single-target finishing draw with the trial's
// colour inputs. The actual game draw still runs with the original views.
template<class Forward>
void CompareWorldComposition(ID3D11DeviceContext* c, Ctx* x, Forward& forward, bool prior_final, bool prior_post)
{
    if (!x || !x->world || x->deferred || x->world_private_frame != g_frame ||
        x->world_private_invalid == g_frame || !x->rt0 || x->rt_count != 1 ||
        x->depth || x->raster_queries) return;
    auto& job = *x->world;
    const bool final = x->rt0 == g_backbuffer;
    if (!job.visible_active || !job.visible_target || !x->world_attachment_count ||
        (!final && !job.private_post_target)) return;
    const bool prior = final ? prior_final : prior_post;
    if ((final ? job.private_final_started : job.private_post_started) == g_frame && !prior) return;
    Inside own;
    if (WorldHasUavs(c, *x)) return;
    ComPtr<ID3D11Predicate> predicate;
    BOOL predicate_value = FALSE;
    c->GetPredication(&predicate, &predicate_value);
    if (predicate) return;
    ID3D11Buffer* streams[D3D11_SO_BUFFER_SLOT_COUNT]{};
    c->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, streams);
    bool writes_stream = false;
    for (auto* stream : streams) if (stream) { writes_stream = true; stream->Release(); }
    if (writes_stream) return;
    ComPtr<ID3D11RenderTargetView> real_target;
    c->OMGetRenderTargets(1, &real_target, nullptr);
    if (!real_target) return;
    ComPtr<ID3D11Resource> screen;
    real_target->GetResource(&screen);
    D3D11_RENDER_TARGET_VIEW_DESC output{}, scratch{};
    real_target->GetDesc(&output);
    auto* target = final ? job.visible_target.Get() : job.private_post_target.Get();
    auto* scratch_picture = final ? job.visible_copy.Get() : job.private_post.Get();
    target->GetDesc(&scratch);
    if (!screen || output.Format != scratch.Format || output.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
        output.Texture2D.MipSlice) return;
    ComPtr<ID3D11Texture2D> screen_texture;
    D3D11_TEXTURE2D_DESC source_desc{}, scratch_desc{};
    if (FAILED(screen.As(&screen_texture))) return;
    screen_texture->GetDesc(&source_desc);
    scratch_picture->GetDesc(&scratch_desc);
    if (source_desc.Width != scratch_desc.Width || source_desc.Height != scratch_desc.Height ||
        source_desc.Format != scratch_desc.Format || source_desc.MipLevels != 1 || source_desc.ArraySize != 1 ||
        source_desc.SampleDesc.Count != 1) return;
    constexpr UINT n = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* raw[n]{};
    c->PSGetShaderResources(0, n, raw);
    ComPtr<ID3D11ShaderResourceView> native[n];
    ID3D11ShaderResourceView* trial[n]{};
    bool auxiliary_read = false, post_read = false;
    bool compatible = true;
    for (UINT i = 0; i < n; ++i) {
        native[i].Attach(raw[i]);
        const Id id = ResourceOfView(raw[i]);
        if (id == job.color) trial[i] = job.trial_color.TrialView();
        else if (final && id && id == job.private_post_source && job.private_post_frame == g_frame) {
            trial[i] = job.private_post_view.Get();
            post_read = true;
        } else for (UINT j = 0; j < x->world_attachment_count; ++j) {
            const auto* member = x->world_attachment_writes[j];
            if (member->resource == id) { trial[i] = member->raster.TrialView(); auxiliary_read = true; break; }
        }
        if (!trial[i]) {
            compatible &= id != job.color && id != job.depth;
            continue;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC original{}, replacement{};
        raw[i]->GetDesc(&original);
        trial[i]->GetDesc(&replacement);
        compatible &= original.Format == replacement.Format && original.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
            original.Texture2D.MostDetailedMip == 0 && (original.Texture2D.MipLevels == 1 || original.Texture2D.MipLevels == UINT(-1));
    }
    if (!compatible) return;
    ComPtr<ID3D11RasterizerState> raster;
    c->RSGetState(&raster);
    bool covers_frame = true, local_overlay = false;
    if (raster) {
        D3D11_RASTERIZER_DESC state{};
        raster->GetDesc(&state);
        if (state.ScissorEnable) {
            D3D11_RECT clip{};
            UINT count = 1;
            c->RSGetScissorRects(&count, &clip);
            if (count != 1) return;
            covers_frame = clip.left <= 0 && clip.top <= 0 &&
                clip.right >= LONG(source_desc.Width) && clip.bottom >= LONG(source_desc.Height);
            const auto clipped_area = int64_t(clip.right - clip.left) * int64_t(clip.bottom - clip.top);
            // A clipped overlay after the final world draw can be copied
            // along with it. A large unknown pass may replace the whole scene.
            local_overlay = clipped_area > 0 && uint64_t(clipped_area) <= uint64_t(source_desc.Width) * source_desc.Height / 16;
        }
    }
    const bool reads_trial = auxiliary_read || post_read;
    if (!prior && (!covers_frame || !reads_trial)) return;
    if (prior && !reads_trial && (!final || !local_overlay)) return;
    if (auxiliary_read) {
        if (job.trial_color.TrialView()) job.trial_color.PromoteTrial(c);
        for (UINT j = 0; j < x->world_attachment_count; ++j) x->world_attachment_writes[j]->raster.PromoteTrial(c);
    }
    c->OMSetRenderTargets(0, nullptr, nullptr);
    if (!prior) c->CopyResource(scratch_picture, screen.Get());
    c->OMSetRenderTargets(1, &target, nullptr);
    for (UINT i = 0; i < n; ++i) if (trial[i]) c->PSSetShaderResources(i, 1, &trial[i]);
    forward();
    c->OMSetRenderTargets(1, real_target.GetAddressOf(), nullptr);
    for (UINT i = 0; i < n; ++i) if (trial[i]) c->PSSetShaderResources(i, 1, &raw[i]);
    if (final) job.private_final_started = job.private_composed = g_frame;
    else {
        job.private_post_source = x->rt0;
        job.private_post_started = job.private_post_frame = g_frame;
    }
}

template<class Forward>
void ForwardGameDraw(ID3D11DeviceContext* c, Ctx* state, Forward issue_draw, bool repeatable = true)
{
    // Single-sample draws take the original fast path. During preparation
    // keep drawing with the bound program, without waiting on the worker.
    auto forward_game = [&] {
        if (!state || !state->multisampled || !state->pixel_shader_known ||
            !state->pixel_shader || state->pixel_linked || t_inside) { issue_draw(); return; }
        // Retain the game's shader across both binds even if the context
        // holds its last reference. Deferred contexts have no state getter.
        ComPtr<ID3D11PixelShader> game;
        if (state->deferred) game = state->pixel_shader;
        else c->PSGetShader(&game, nullptr, nullptr);
        if (!game || game.Get() != state->pixel_shader) { issue_draw(); return; }
        const auto source = MsaaSource::Get(game.Get());
        auto* native = source ? source->ForDraw(game.Get()) : nullptr;
        if (!native || native == game.Get()) { issue_draw(); return; }
        auto bind = O(c, state).ps_shader;
        bind(c, native, nullptr, 0);
        issue_draw();
        bind(c, game.Get(), nullptr, 0);
    };
    if (state && state->post.resource && (state->rt0 == state->post.resource || state->rt_count > 1))
        state->post = {};
    TscScope timed_forward(g_tsc_part_forward);
    // The game's temporal pass: DLAA may be handed the scene here, and stand in for this draw or go over it.
    const bool taa_pass = state && !state->deferred && state->pixel_shader_known && TaaMaybe(g_taa_pass_ps, state->pixel_shader);
    std::optional<TaaPassNow> taa_now;
    const bool taa_skip = taa_pass && TaaBeforePass(c, state, state->pixel_shader, false, taa_now.emplace());
    const auto mark = [&] { TscScope timed(g_tsc_part_reader); return CheckScreenReader(c, state); }();
    auto forward = [&] { if (!taa_skip) forward_game(); };
    // The draw event or this reader can complete the scene before the
    // same draw is forwarded. Restore it on that draw, not one draw later.
    if (state && !state->deferred && state->vpj_applied && !g_vpj_sample.load(std::memory_order_acquire))
        VpjBeforeDraw(c, state);
    if (state && !state->deferred && state->coarse_rate && !g_coarse_open.load(std::memory_order_relaxed))
        CoarseBeforeDraw(c, state); // the scene was handed over by this very draw's event: it is not shaded in blocks
    if (g_split.split.Active() && state && !state->deferred && !t_inside) SplitMark(c, SplitPartOf(state));
    OneSampleDrawn(state);
    const int census = CensusBefore(c, state);
    const WorldDraw drawn = DrawWorld(c, state, forward, repeatable);
    CensusAfter(c, census);

    if (state && !state->deferred && !state->open_checks.empty()) NoteCheckedDraw(state, drawn == WorldDraw::Small);
    if (drawn != WorldDraw::Small) {
        ReleaseWorldBinding(c, state); // this draw is the game's own: so are its targets and viewports
        bool prior_final = false, prior_post = false;
        if (state && state->world && drawn != WorldDraw::Private) {
            const auto& world = *state->world;
            prior_final = state->rt0 == g_backbuffer && world.private_composed == g_frame;
            prior_post = state->rt0 == world.private_post_source && world.private_post_frame == g_frame;
            // A draw at full size (another picture's, one the world could not take small, a rehearsal
            // frame's): the full-size pictures are brought up to date before it, and what it writes into
            // them is carried into the small ones before the next small draw (DrawWorld's Seed).
            // A draw that was only counted stands for a small one: nothing would be brought up to date for
            // it, and after it the small pictures would be ahead again.
            const bool counted = drawn == WorldDraw::Would;
            const bool depth_ahead = counted && (state->would_depth_dirty || state->would_depth_write);
            if (counted) state->would_dirty = state->would_depth_dirty = false;
            FinishWorld(c, state);
            // A native pixel shader can write the world through a UAV with another RTV (or none).
            if (!counted && state->world_uavs.value_or(true) && state->rt0 != state->world->color && WritesWorldUav(c, state, false))
                TouchWorld(c, state, state->world->color, true, false);
            TouchWorld(c, state, state->rt0, true);
            TouchWorld(c, state, state->depth, true);
            state->world->ForgetAttachmentClears();
            if (counted) { state->would_dirty = true; state->would_depth_dirty = depth_ahead; }
        }
        if (repeatable && drawn == WorldDraw::NotWorld) CompareWorldComposition(c, state, forward, prior_final, prior_post);
        if (hud_free::CapturingSceneDraws() && state && !state->deferred && !t_inside && !g_frame_delivered &&
            state->rt0 && state->rt0 == g_last_scene_input.load(std::memory_order_relaxed)) {
            auto issue = [&] { ForwardDepthRead(c, state, false, forward); };
            hud_free::CaptureSceneDraw(c, g_frame, state->rt0, IncarnationOf,
                [](void* f) { (*static_cast<decltype(issue)*>(f))(); }, &issue);
        } else ForwardDepthRead(c, state, false, forward);
    }
    if (state && !state->deferred && state->depth_layer_target) {
        // VARIANT: jitter/stationary-source-readers: a depth-like layer drawn this frame while the sample is live by a
        // draw that kept the game's grid; drawn by a draw on the sample's grid, it is no longer one.
        if (g_vpj_sample.load(std::memory_order_relaxed)) {
            if (!state->vpj_applied) StationaryAdd(state, state->rt0);
            else StationaryRemove(state, state->rt0);
        }
        auto& layer = state->raster_depth_layer;
        const auto sample = g_vpj_sample.load(std::memory_order_relaxed);
        const auto depth = g_sel_depth.load(std::memory_order_relaxed);
        if (sample && state->vpj_applied && state->vpj_border > 0.f &&
            state->vpj_sample == sample && state->depth_test && state->depth == depth &&
            state->target_width == g_sel_depth_w.load(std::memory_order_relaxed) &&
            state->target_height == g_sel_depth_h.load(std::memory_order_relaxed)) {
            layer.resource = state->rt0;
            layer.depth = depth;
            layer.sample = sample;
            layer.min_depth = state->vps[0].MinDepth;
            layer.max_depth = state->vps[0].MaxDepth;
            layer.frame = g_exact_frame.load(std::memory_order_relaxed);
            layer.pixel_reads.reset(); // cannot be both the RTV and an SRV
        } else if (layer.resource == state->rt0) layer = {};
    }
    if (mark.source) {
        Inside own;
        ScreenCheck::Restore(c, mark);
    }
    if (taa_now) TaaAfterPass(c, *taa_now);
}

// The HUD-free picture (hud_free.hpp): before an immediate-context draw is forwarded. Its second
// draw (T2) goes straight to the original entry point.
void IssueHudFreeDraw(ID3D11DeviceContext* c, const draw_replay::DrawArgs& a, void* user)
{
    Ctx* x = static_cast<Ctx*>(user);
    const UINT inst = a.instances ? a.instances : 1;
    if (a.indexed) O(c, x).draw_indexed_instanced(c, a.count, inst, a.start, a.base_vertex, a.start_instance);
    else O(c, x).draw_instanced(c, a.count, inst, a.start, a.start_instance);
}
// A deferred recording's colour writes (hud_free::OnExecuteList). Cheap: a short list per recording.
constexpr size_t kMaxListWrites = 256;
void NoteListWrite(Ctx* x, Id r)
{
    if (!x || !x->deferred || !r || x->list_writes_unknown) return;
    for (Id w : x->list_writes) if (w == r) return;
    if (x->list_writes.size() >= kMaxListWrites) { x->list_writes_unknown = true; x->list_writes.clear(); return; }
    x->list_writes.push_back(r);
}
void NoteListDrawWrites(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || !x->deferred) return;
    if (x->rt_count <= 1) { NoteListWrite(x, x->rt0); return; }
    ID3D11RenderTargetView* v[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, v, nullptr);
    for (auto* r : v) if (r) { NoteListWrite(x, ResourceOfView(r)); r->Release(); }
}

void HudFreeBeforeDraw(ID3D11DeviceContext* c, Ctx* x, const draw_replay::DrawArgs& a)
{
    TscScope timed(g_tsc_part_hud);
    if (x && x->deferred && !t_inside) NoteListDrawWrites(c, x);
    if (!hud_free::Wanted() || !x || x->deferred || t_inside) return;
    hud_free::DrawFacts f;
    f.game_frame = g_frame;
    f.rt0 = uint64_t(x->rt0);
    f.shown = uint64_t(g_backbuffer);
    f.rt_w = x->target_width;
    f.rt_h = x->target_height;
    f.rt_count = x->rt_count;
    f.depth = x->depth && x->depth_test;
    hud_free::BeforeDraw(c, f, a, &IssueHudFreeDraw, x);
}

// Draw replay (draw_replay.hpp): after the game's draw has run, a qualifying scene draw on the
// immediate context is drawn again with stream output into this frame's position buffer.
void ReplayAfterDraw(ID3D11DeviceContext* c, Ctx* x, const draw_replay::DrawArgs& a)
{
    if (!x || !draw_replay::Active()) return;
    TscScope timed(g_tsc_part_replay);
    draw_replay::DrawFacts f;
    f.frame = g_frame;
    f.deferred = x->deferred;
    const Id scene_depth = g_sel_depth.load(std::memory_order_relaxed);
    f.scene_depth = scene_depth && x->depth == scene_depth && x->depth_test;
    f.depth_read_only = x->depth_read_only;
    f.query_active = x->raster_queries != 0;
    const auto& vp = x->vps[0];
    const float viewport[]{vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth};
    f.viewport = viewport;
    f.viewports = x->vp_n;
    if (g_replay_note.load(std::memory_order_relaxed) && f.scene_depth && !f.deferred) {
        f.note = &x->pipeline;
        f.pixel_shader = x->pixel_shader;
        f.pixel_shader_known = x->pixel_shader_known;
        f.no_output_uavs = !WorldHasUavs(c, *x);
        f.writes_depth = x->depth_state_seen && x->depth_writes && !x->depth_read_only;
    }
    draw_replay::AfterDraw(c, f, a);
}
void STDMETHODCALLTYPE DrawIndexed_d(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
{
    if (const auto* o = Resting(c)) { if (!t_inside) na::latency::GameGraphics(c); o->draw_indexed(c, count, start, base); return; }
    DrawTimer timer;
    Ctx* x = DrawEvent(c, count, false);
    HudFreeBeforeDraw(c, x, {true, false, count, 1, start, 0, base});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw_indexed(c, count, start, base); });
    ReplayAfterDraw(c, x, {true, false, count, 1, start, 0, base});
}
void STDMETHODCALLTYPE Draw_d(ID3D11DeviceContext* c, UINT count, UINT start)
{
    if (const auto* o = Resting(c)) { if (!t_inside) na::latency::GameGraphics(c); o->draw(c, count, start); return; }
    DrawTimer timer;
    Ctx* x = DrawEvent(c, count, false);
    HudFreeBeforeDraw(c, x, {false, false, count, 1, start, 0, 0});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw(c, count, start); });
    ReplayAfterDraw(c, x, {false, false, count, 1, start, 0, 0});
}
void STDMETHODCALLTYPE DrawIndexedInstanced_d(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, INT base, UINT start_inst)
{
    if (const auto* o = Resting(c)) { if (!t_inside) na::latency::GameGraphics(c); o->draw_indexed_instanced(c, count, inst, start, base, start_inst); return; }
    DrawTimer timer;
    Ctx* x = DrawEvent(c, uint64_t(count) * (inst ? inst : 1), false);
    HudFreeBeforeDraw(c, x, {true, false, count, inst, start, start_inst, base});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw_indexed_instanced(c, count, inst, start, base, start_inst); });
    if (inst) ReplayAfterDraw(c, x, {true, false, count, inst, start, start_inst, base});
}
void STDMETHODCALLTYPE DrawInstanced_d(ID3D11DeviceContext* c, UINT count, UINT inst, UINT start, UINT start_inst)
{
    if (const auto* o = Resting(c)) { if (!t_inside) na::latency::GameGraphics(c); o->draw_instanced(c, count, inst, start, start_inst); return; }
    DrawTimer timer;
    Ctx* x = DrawEvent(c, uint64_t(count) * (inst ? inst : 1), false);
    HudFreeBeforeDraw(c, x, {false, false, count, inst, start, start_inst, 0});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw_instanced(c, count, inst, start, start_inst); });
    if (inst) ReplayAfterDraw(c, x, {false, false, count, inst, start, start_inst, 0});
}
void STDMETHODCALLTYPE DrawIndexedInstancedIndirect_d(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT off)
{
    DrawTimer timer;
    Ctx* x = DrawEvent(c, 0, true);
    HudFreeBeforeDraw(c, x, {true, true});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw_indexed_indirect(c, b, off); }, false);
    ReplayAfterDraw(c, x, {true, true});
}
void STDMETHODCALLTYPE DrawInstancedIndirect_d(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT off)
{
    DrawTimer timer;
    Ctx* x = DrawEvent(c, 0, true);
    HudFreeBeforeDraw(c, x, {false, true});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw_indirect(c, b, off); }, false);
    ReplayAfterDraw(c, x, {false, true});
}
void STDMETHODCALLTYPE DrawAuto_d(ID3D11DeviceContext* c)
{
    DrawTimer timer;
    Ctx* x = DrawEvent(c, 0, true);
    HudFreeBeforeDraw(c, x, {false, true});
    ForwardGameDraw(c, x, [&] { DriverScope drv(timer); O(c, x).draw_auto(c); }, false);
    ReplayAfterDraw(c, x, {false, true});
}
// A native compute pass sees the last small draws and can replace their colour through a UAV.
void BeforeWorldDispatch(ID3D11DeviceContext* c, Ctx* x)
{
    FinishWorld(c, x);
    if (!x) return;
    ++x->world_run;
    if (WritesWorldUav(c, x, true)) TouchWorld(c, x, x->world->color, true, false);
    else ++x->world_own_run;
    if (x->world) x->world->ForgetAttachmentClears();
}
void STDMETHODCALLTYPE Dispatch_d(ID3D11DeviceContext* c, UINT x_groups, UINT y_groups, UINT z_groups)
{
    if (!t_inside) na::latency::GameGraphics(c);
    TaaAroundDispatch(c, [&](bool taa_skip) {
        Ctx* x = (g_world_level.load(std::memory_order_relaxed) || g_depth_reads_enabled.load(std::memory_order_relaxed)) ? Get(c) : nullptr;
        TaaDispatch(c);
        BeforeWorldDispatch(c, x);
        SplitCompute(c);
        ForwardDepthRead(c, x, true, [&] { if (!taa_skip) O(c, x).dispatch(c, x_groups, y_groups, z_groups); });
    });
}
void STDMETHODCALLTYPE DispatchIndirect_d(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
{
    if (!t_inside) na::latency::GameGraphics(c);
    TaaAroundDispatch(c, [&](bool taa_skip) {
        Ctx* x = (g_world_level.load(std::memory_order_relaxed) || g_depth_reads_enabled.load(std::memory_order_relaxed)) ? Get(c) : nullptr;
        TaaDispatch(c);
        BeforeWorldDispatch(c, x);
        SplitCompute(c);
        ForwardDepthRead(c, x, true, [&] { if (!taa_skip) O(c, x).dispatch_indirect(c, args, offset); });
    });
}
HRESULT STDMETHODCALLTYPE Map_d(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* m)
{
    if (const auto* o = Resting(c)) return o->map(c, r, sub, type, flags, m);
    CallTimer timer(CallKind::Uploads, t_inside);
    Ctx* x = Get(c);
    TouchWorld(c, x, IdOf(r), type != D3D11_MAP_READ, false); // buffers are mapped between all draws
    timer.Pass();
    const HRESULT hr = O(c, x).map(c, r, sub, type, flags, m);
    if (x && CameraTracking() && SUCCEEDED(hr) && m && (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE || type == D3D11_MAP_WRITE ||
                                    type == D3D11_MAP_READ_WRITE)) {
        TscScope timed(g_tsc_camera);
        const Id id = IdOf(r);
        UINT size = 0;
        if (IsCandidate(id) && IsConstantBuffer(r, &size)) {
            x->mapped.put(id, m->pData, size);
            if (size > kMaxCbBytes && (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE)) {
                if (x->large.size() >= 64 && !x->large.count(id)) x->large.clear();
                auto& large = x->large[id];
                large.size = size;
                if (type == D3D11_MAP_WRITE_DISCARD) ++large.epoch; // old contents are gone
                else large.no_overwrite = true;                    // the game itself proves this mapping works here
            } else if (!x->large.empty()) {
                x->large.erase(id);
            }
        } else if (!x->mapped.empty()) x->mapped.erase(id);
    }
    if (x && g_taa_blocks.On() && SUCCEEDED(hr) && m) TaaMap(x, r, type, m->pData);
    return hr;
}
void STDMETHODCALLTYPE Unmap_d(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub)
{
    if (const auto* o = Resting(c)) { o->unmap(c, r, sub); return; }
    CallTimer timer(CallKind::Uploads, t_inside);
    Ctx* x = Get(c);
    if (x) {
        const Id id = IdOf(r);
        if (!CameraTracking()) {
            if (!x->mapped.empty()) x->mapped.erase(id);
            if (!x->taa_mapped.empty()) TaaUnmap(x, id);
            timer.Pass();
            O(c, x).unmap(c, r, sub);
            return;
        }
        TscScope timed(g_tsc_camera);
        UINT size = 0;
        bool cb = false;
        const auto* found = x->mapped.find(id);
        if (found && g_lean_records.load(std::memory_order_relaxed)) {
            // Kept at Map, where only a constant buffer is listed: the same answer the driver would give now.
            cb = true;
            size = found->size;
            g_lean_desc_skipped.fetch_add(1, std::memory_order_relaxed);
        } else {
            Inside in;
            cb = IsConstantBuffer(r, &size);
        }
        if (found) {
            void* const data = found->data;
            // The game's own write-combined mapping is read once, only for the few candidate buffers.
            if (cb && data) {
                if (size <= kMaxCbBytes) {
                    JitterUpload(data, size, id); // before the GPU can see the bytes
                    CbUpdate(c, r, data, size);
                } else {
                    // Observe a bounded window while the map is live. Large
                    // buffers are never rewritten by matrix jitter.
                    const CaptureWindows windows = CameraWindows(id);
                    CbUpdate(c, r, data, size, &windows);
                }
            }
            x->mapped.erase(id);
        } else if (cb) {
            CbUpdate(c, r, nullptr, 0); // not a candidate: still a version change for the model
        }
        if (!x->taa_mapped.empty()) TaaUnmap(x, id);
    }
    timer.Pass();
    O(c, x).unmap(c, r, sub);
}
void UpdateCommon(ID3D11DeviceContext* c, Ctx* x, ID3D11Resource* r, const D3D11_BOX* box, const void*& src, std::vector<uint8_t>& tmp)
{
    if (!x || !r || !src || !CameraTracking()) return;
    TscScope timed(g_tsc_camera);
    UINT size = 0;
    bool cb = false;
    {
        Inside in;
        cb = IsConstantBuffer(r, &size);
    }
    if (!cb) return;
    if (box || !IsCandidate(IdOf(r))) { CbUpdate(c, r, nullptr, 0); return; } // constant buffers are updated whole
    if (g_vpj_route.load(std::memory_order_relaxed)) {
        CbUpdate(c, r, src, size);
        return;
    }
    tmp.assign(static_cast<const uint8_t*>(src), static_cast<const uint8_t*>(src) + size);
    if (JitterUpload(tmp.data(), tmp.size(), IdOf(r))) src = tmp.data(); // the game's upload, jittered
    CbUpdate(c, r, tmp.data(), tmp.size());
}
void InvalidateDepthWrite(Ctx* context, ID3D11Resource* resource);
void TrackPlacementColorWrite(ID3D11DeviceContext* c, Ctx* x, Id resource);

void STDMETHODCALLTYPE UpdateSubresource_d(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src, UINT rp,
                                           UINT dp)
{
    if (const auto* o = Resting(c)) { o->update(c, r, sub, box, src, rp, dp); return; }
    CallTimer timer(CallKind::Uploads, t_inside);
    Ctx* x = Get(c);
    std::vector<uint8_t> tmp;
    TouchWorld(c, x, IdOf(r), true, false);
    UpdateCommon(c, x, r, box, src, tmp);
    TaaUpdate(x, r, box, src);
    TrackPlacementColorWrite(c, x, IdOf(r));
    if (x && x->deferred) NoteListWrite(x, IdOf(r));
    timer.Pass();
    O(c, x).update(c, r, sub, box, src, rp, dp);
    InvalidateDepthWrite(x, r);
}
void STDMETHODCALLTYPE UpdateSubresource1_d(ID3D11DeviceContext1* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src,
                                            UINT rp, UINT dp, UINT flags)
{
    CallTimer timer(CallKind::Uploads, t_inside);
    Ctx* x = Get(c);
    std::vector<uint8_t> tmp;
    TouchWorld(c, x, IdOf(r), true, false);
    UpdateCommon(c, x, r, box, src, tmp);
    TaaUpdate(x, r, box, src);
    TrackPlacementColorWrite(c, x, IdOf(r));
    timer.Pass();
    O(c, x).update1(c, r, sub, box, src, rp, dp, flags);
    InvalidateDepthWrite(x, r);
}
ViewUse RtvUse(ID3D11RenderTargetView* v)
{
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    v->GetDesc(&d);
    ViewUse u;
    u.format = d.Format;
    u.texture2d = d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D;
    if (u.texture2d) u.mip = d.Texture2D.MipSlice;
    else if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) { u.mip = d.Texture2DArray.MipSlice; u.slice = d.Texture2DArray.FirstArraySlice; }
    else if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) u.slice = d.Texture2DMSArray.FirstArraySlice;
    return u;
}
ViewUse DsvUse(ID3D11DepthStencilView* v, bool* read_only = nullptr)
{
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    v->GetDesc(&d);
    if (read_only) *read_only = (d.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0;
    ViewUse u;
    u.format = d.Format;
    if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) u.mip = d.Texture2D.MipSlice;
    else if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) { u.mip = d.Texture2DArray.MipSlice; u.slice = d.Texture2DArray.FirstArraySlice; }
    else if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY) u.slice = d.Texture2DMSArray.FirstArraySlice;
    return u;
}
void TrackTargets(Ctx* x, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
    ID3D11Resource* rt = nullptr;
    ID3D11Resource* ds = nullptr;
    ViewUse rt_use, ds_use;
    x->depth_read_only = false;
    {
        Inside in;
        if (n && rtvs && rtvs[0]) { rtvs[0]->GetResource(&rt); rt_use = RtvUse(rtvs[0]); }
        if (dsv) { dsv->GetResource(&ds); ds_use = DsvUse(dsv, &x->depth_read_only); }
    }
    x->rt0 = IdOf(rt);
    x->depth = IdOf(ds);
    x->rt_view = rt_use;
    x->ds_view = ds_use;
    x->multisampled = false;
    x->depth_layer_target = x->material_layer_target = false;
    x->target_width = x->target_height = 0;
    UINT bound = 0;
    for (UINT i = 0; rtvs && i < n; ++i)
        if (rtvs[i]) ++bound;
    x->rt_count = static_cast<uint8_t>(bound);
    if (bound && !rt && !ds) {
        // A draw may leave slot zero empty. All bound targets share a sample count.
        for (UINT i = 1; i < n; ++i) if (rtvs[i]) {
            D3D11_RENDER_TARGET_VIEW_DESC view{};
            rtvs[i]->GetDesc(&view);
            x->multisampled = view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS ||
                              view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
            break;
        }
    }
    auto& layer = x->raster_depth_layer;
    if (layer.resource) {
        if (layer.frame != g_exact_frame.load(std::memory_order_relaxed) || layer.resource == x->rt0) layer = {};
        else if (bound > 1) {
            Inside in;
            for (UINT i = 1; i < n; ++i)
                if (ResourceOfView(rtvs[i]) == layer.resource) { layer = {}; break; }
        }
    }
    if (rt || ds) {
        std::lock_guard<ModelMutex> l(g_mu);
        Inside in;
        if (rt) {
            ResourceInfo info = InfoOf(rt, false);
            x->multisampled = info.samples > 1;
            // As the game writes it: the view's format, or the texture's when the view names none.
            const uint32_t written = rt_use.format ? rt_use.format : info.format;
            info.float_colour = written == DXGI_FORMAT_R16G16B16A16_FLOAT || written == DXGI_FORMAT_R11G11B10_FLOAT ||
                                written == DXGI_FORMAT_R32G32B32A32_FLOAT || written == DXGI_FORMAT_R32G32B32_FLOAT;
            x->target_width = info.width;
            x->target_height = info.height;
            const bool plain = rt_use.texture2d && !rt_use.mip && info.samples == 1;
            x->depth_layer_target = plain && written == DXGI_FORMAT_R32_FLOAT;
            x->material_layer_target = plain && info.float_colour;
            g_model.SetInfo(IdOf(rt), info);
        }
        if (ds) {
            const ResourceInfo depth_info = InfoOf(ds, true);
            x->multisampled |= depth_info.samples > 1;
            g_model.SetInfo(IdOf(ds), depth_info);
            if (IdOf(ds) == g_model.Current().depth) {
                if (g_depth_ref.Get() != ds) g_depth_ref = ds;
                g_depth_view = ds_use;
            }
        }
        if (rt && IdOf(rt) == g_model.Current().color) {
            if (g_color_ref.Get() != rt) g_color_ref = rt;
            g_color_view = rt_use;
        }
    }
    if (rt) rt->Release();
    if (ds) ds->Release();
}
void STDMETHODCALLTYPE OMSetRenderTargets_d(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
    if (const auto* o = Resting(c)) { o->om_rt(c, n, rtvs, dsv); return; }
    CallTimer timer(CallKind::Targets, t_inside);
    Ctx* x = Get(c);
    FinishWorld(c, x);
    if (x) { x->world_uavs.reset(); TrackTargets(x, n, rtvs, dsv); }
    timer.Pass();
    O(c, x).om_rt(c, n, rtvs, dsv);
    CentredTargets(c, x, n, rtvs, dsv);
}
void STDMETHODCALLTYPE OMSetRenderTargetsAndUAVs_d(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
                                                   UINT us, UINT un, ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
{
    CallTimer timer(CallKind::Targets, t_inside);
    Ctx* x = Get(c);
    FinishWorld(c, x);
    if (x) x->world_uavs.reset();
    if (x && n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) TrackTargets(x, n, rtvs, dsv);
    timer.Pass();
    O(c, x).om_rt_uav(c, n, rtvs, dsv, us, un, uavs, counts);
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) CentredTargets(c, x, n, rtvs, dsv);
}
// replay/pipeline-note: state that games hardly touch. These only say that the kept answer is to be asked again. The note says
// "nothing bound", so binding nothing leaves it standing: some engines do that before every draw.
void STDMETHODCALLTYPE GSSetShader_d(ID3D11DeviceContext* c, ID3D11GeometryShader* s, ID3D11ClassInstance* const* i, UINT n)
{
    CallTimer timer(CallKind::Shaders, t_inside);
    Ctx* x = Get(c);
    if (x && s) x->pipeline.clear = false;
    timer.Pass();
    O(c, x).gs_shader(c, s, i, n);
}
void STDMETHODCALLTYPE HSSetShader_d(ID3D11DeviceContext* c, ID3D11HullShader* s, ID3D11ClassInstance* const* i, UINT n)
{
    CallTimer timer(CallKind::Shaders, t_inside);
    Ctx* x = Get(c);
    if (x && s) x->pipeline.clear = false;
    timer.Pass();
    O(c, x).hs_shader(c, s, i, n);
}
void STDMETHODCALLTYPE DSSetShader_d(ID3D11DeviceContext* c, ID3D11DomainShader* s, ID3D11ClassInstance* const* i, UINT n)
{
    CallTimer timer(CallKind::Shaders, t_inside);
    Ctx* x = Get(c);
    if (x && s) x->pipeline.clear = false;
    timer.Pass();
    O(c, x).ds_shader(c, s, i, n);
}
void STDMETHODCALLTYPE SOSetTargets_d(ID3D11DeviceContext* c, UINT n, ID3D11Buffer* const* b, const UINT* offsets)
{
    Ctx* x = Get(c);
    if (x && n) x->pipeline.clear = false;
    O(c, x).so_targets(c, n, b, offsets);
}
void STDMETHODCALLTYPE SetPredication_d(ID3D11DeviceContext* c, ID3D11Predicate* predicate, BOOL value)
{
    Ctx* x = Get(c);
    if (x && predicate) x->pipeline.clear = false;
    O(c, x).predication(c, predicate, value);
}
void STDMETHODCALLTYPE RSSetState_d(ID3D11DeviceContext* c, ID3D11RasterizerState* s)
{
    if (const auto* o = Resting(c)) { o->rs_state(c, s); return; }
    CallTimer timer(CallKind::States, t_inside);
    Ctx* x = Get(c);
    if (x) x->pipeline.raster_known = false;
    if (x && x->centred) {
        x->centred_game = s;
        CentredState(c, x);
        return;
    }
    timer.Pass();
    O(c, x).rs_state(c, s);
}
void STDMETHODCALLTYPE RSGetState_d(ID3D11DeviceContext* c, ID3D11RasterizerState** s)
{
    Ctx* x = Get(c);
    if (x && x->centred && s) {
        *s = x->centred_game.Get();
        if (*s) (*s)->AddRef();
        return;
    }
    O(c, x).rs_get_state(c, s);
}
void STDMETHODCALLTYPE OMSetBlendState_d(ID3D11DeviceContext* c, ID3D11BlendState* s, const FLOAT factor[4], UINT mask)
{
    if (const auto* o = Resting(c)) { o->om_blend(c, s, factor, mask); return; }
    CallTimer timer(CallKind::States, t_inside);
    Ctx* x = Get(c);
    if (x) x->pipeline.depth_known = false;
    if (x && x->one_samples) {
        x->one_game_mask = mask;
        mask = centred::OneSample::Mask(mask, x->one_samples);
    }
    timer.Pass();
    O(c, x).om_blend(c, s, factor, mask);
}
void STDMETHODCALLTYPE OMGetBlendState_d(ID3D11DeviceContext* c, ID3D11BlendState** s, FLOAT factor[4], UINT* mask)
{
    Ctx* x = Get(c);
    O(c, x).om_get_blend(c, s, factor, mask);
    if (x && x->one_samples && mask) *mask = x->one_game_mask;
}
void NoteDepthState(Ctx* x, ID3D11DepthStencilState* s)
{
    x->depth_state_seen = true;
    x->stencil_writes = false;
    if (!s) { x->depth_test = true; x->depth_writes = true; x->depth_func = kCompareLess; } // default state: depth test on, LESS, writing
    else {
        D3D11_DEPTH_STENCIL_DESC d{};
        Inside in;
        s->GetDesc(&d);
        const auto changes_stencil = [](const D3D11_DEPTH_STENCILOP_DESC& face) {
            return face.StencilFailOp != D3D11_STENCIL_OP_KEEP || face.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP ||
                face.StencilPassOp != D3D11_STENCIL_OP_KEEP;
        };
        x->stencil_writes = d.StencilEnable && d.StencilWriteMask && (changes_stencil(d.FrontFace) || changes_stencil(d.BackFace));
        x->depth_test = d.DepthEnable != FALSE;
        x->depth_writes = d.DepthEnable && d.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
        // Depth direction evidence: the comparison counts only on draws that also write the depth.
        x->depth_func = d.DepthEnable && d.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? static_cast<uint8_t>(d.DepthFunc) : uint8_t{0};
    }
}
void STDMETHODCALLTYPE OMSetDepthStencilState_d(ID3D11DeviceContext* c, ID3D11DepthStencilState* s, UINT ref)
{
    if (const auto* o = Resting(c)) { o->om_dss(c, s, ref); return; }
    CallTimer timer(CallKind::States, t_inside);
    Ctx* x = Get(c);
    if (x) { NoteDepthState(x, s); x->pipeline.depth_known = false; }
    timer.Pass();
    O(c, x).om_dss(c, s, ref);
}
void NoteViewports(Ctx* x, UINT n, const D3D11_VIEWPORT* v)
{
    x->vp_x = n && v ? v[0].TopLeftX : 0.f;
    x->vp_y = n && v ? v[0].TopLeftY : 0.f;
    x->vp_w = n && v ? v[0].Width : 0.f;
    x->vp_h = n && v ? v[0].Height : 0.f;
    // The game's own viewports replace ours; the next scene draw moves them again.
    x->vp_n = v ? (std::min)(n, UINT(D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)) : 0u;
    for (UINT i = 0; i < x->vp_n; ++i) x->vps[i] = v[i];
    x->vpj_applied = false;
    x->world_bound.vp_stale = true;
}
void STDMETHODCALLTYPE RSSetViewports_d(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v)
{
    if (const auto* o = Resting(c)) { o->rs_vp(c, n, v); return; }
    CallTimer timer(CallKind::States, t_inside);
    Ctx* x = Get(c);
    if (x) NoteViewports(x, n, v);
    timer.Pass();
    O(c, x).rs_vp(c, n, v);
}
// native11/rest-while-off: a game sets only what changes, so what it bound while nothing was watched is asked of the driver
// once. (A deferred context has no such answers: its next recording starts from the default state anyway. Bound textures
// are not told to the frame model: they would count as reads made now.)
void ReadBack(ID3D11DeviceContext* c, Ctx* x)
{
    ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ComPtr<ID3D11DepthStencilView> depth;
    ComPtr<ID3D11DepthStencilState> state;
    ID3D11Buffer* vs[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    ID3D11Buffer* ps[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    UINT first[2][D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{}, count[2][D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    D3D11_VIEWPORT views[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT n = UINT(std::size(views)), ref = 0;
    constexpr UINT slots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
    bool ranges = false;
    {
        Inside own;
        c->OMGetRenderTargets(UINT(std::size(targets)), targets, &depth);
        c->RSGetViewports(&n, views);
        c->OMGetDepthStencilState(&state, &ref);
        ComPtr<ID3D11DeviceContext1> c1;
        if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c1))) && c1) {
            c1->VSGetConstantBuffers1(0, slots, vs, first[0], count[0]);
            c1->PSGetConstantBuffers1(0, slots, ps, first[1], count[1]);
            ranges = true;
        } else {
            c->VSGetConstantBuffers(0, slots, vs);
            c->PSGetConstantBuffers(0, slots, ps);
        }
    }
    TrackTargets(x, UINT(std::size(targets)), targets, depth.Get());
    NoteViewports(x, n, views);
    {
        Inside own;
        NoteDepthState(x, state.Get());
    }
    NoteCbs(x, 0, 0, slots, vs, ranges ? first[0] : nullptr, ranges ? count[0] : nullptr);
    NoteCbs(x, kPsCbBase, 0, slots, ps, ranges ? first[1] : nullptr, ranges ? count[1] : nullptr);
    for (auto* t : targets) if (t) t->Release();
    for (auto* b : vs) if (b) b->Release();
    for (auto* b : ps) if (b) b->Release();
}
// world/targets-stay-bound: whoever asks for the bound targets or viewports is given the game's own.
void STDMETHODCALLTYPE OMGetRenderTargets_d(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView** rtvs, ID3D11DepthStencilView** dsv)
{
    Ctx* x = Get(c);
    ReleaseWorldBinding(c, x);
    O(c, x).om_get_rt(c, n, rtvs, dsv);
}
void STDMETHODCALLTYPE OMGetRenderTargetsAndUAVs_d(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView** rtvs, ID3D11DepthStencilView** dsv,
                                                   UINT us, UINT un, ID3D11UnorderedAccessView** uavs)
{
    Ctx* x = Get(c);
    if ((n && rtvs) || dsv) ReleaseWorldBinding(c, x); // a question about the unordered views alone is answered as it is
    O(c, x).om_get_rt_uav(c, n, rtvs, dsv, us, un, uavs);
}
void STDMETHODCALLTYPE RSGetViewports_d(ID3D11DeviceContext* c, UINT* n, D3D11_VIEWPORT* v)
{
    Ctx* x = Get(c);
    ReleaseWorldBinding(c, x);
    O(c, x).rs_get_vp(c, n, v);
}
void InvalidateDepthWrite(Ctx* context, ID3D11Resource* resource)
{
    const Id depth = DepthReadsSource(context);
    if (!depth || IdOf(resource) != depth) return;
    auto& reads = context->depth_reads;
    reads.Start(g_exact_frame.load(std::memory_order_relaxed), depth);
    reads.mixed = true;
}

ID3D11Resource* DepthCopySource(ID3D11DeviceContext* c, Ctx* x, ID3D11Resource* dst, ID3D11Resource* src)
{
    const Id depth = DepthReadsSource(x);
    if (!depth || IdOf(src) != depth || dst == src) return src;
    auto& reads = x->depth_reads;
    reads.Start(g_exact_frame.load(std::memory_order_relaxed), depth);
    Inside own;
    constexpr uint64_t copy_reader = ~uint64_t{0};
    if (!reads.Refresh(c, src, copy_reader, x->raster_queries != 0)) return src;
    auto* twin = reads.twin->SourceForCopy(dst);
    return twin && PermitDepthUse(depth) ? twin : src;
}

bool StationaryHas(const Ctx* x, Id r)
{
    if (!x || !r || x->stationary.frame != g_exact_frame.load(std::memory_order_relaxed)) return false;
    for (const Id s : x->stationary.resource) if (s == r) return true;
    return false;
}
void StationaryAdd(Ctx* x, Id r)
{
    if (!x || !r) return;
    const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
    if (x->stationary.frame != frame) { x->stationary = {}; x->stationary.frame = frame; }
    for (Id& s : x->stationary.resource) if (s == r) return;
    for (Id& s : x->stationary.resource) if (!s) { s = r; return; }
    x->stationary.resource[0] = r; // four layers a frame at most: the newest replaces the oldest
}
void StationaryRemove(Ctx* x, Id r)
{
    if (!x || !r) return;
    for (Id& s : x->stationary.resource) if (s == r) s = 0;
}

void TrackPlacementColorWrite(ID3D11DeviceContext* c, Ctx* x, Id resource)
{
    if (!x || !resource) return;
    if (x->post.resource == resource) x->post = {};
    if (x->raster_depth_layer.resource == resource) x->raster_depth_layer = {};
    const Id peer = g_lit_peer.load(std::memory_order_relaxed);
    if ((!peer && !g_adaptive_scene.load(std::memory_order_relaxed)) ||
        (resource != peer && resource != g_sel_color.load(std::memory_order_relaxed))) return;
    Event e;
    e.kind = Kind::ColorWrite;
    e.resource = resource;
    Emit(x, c, e);
}

void STDMETHODCALLTYPE ClearRenderTargetView_d(ID3D11DeviceContext* c, ID3D11RenderTargetView* view, const FLOAT color[4])
{
    if (!t_inside) na::latency::GameGraphics(c);
    Ctx* x = Get(c);
    if (x && x->world) {
        const auto id = ResourceOfView(view);
        TouchWorld(c, x, id, true);
        if (id == x->world->color) {
            x->world_color_clear = g_frame;
            std::copy_n(color, 4, x->clear_rgba);
            x->pristine_color = true;
        } else {
            for (const auto& attachment : x->world->attachments) {
                if (attachment->native.Get() != view) continue;
                std::copy_n(color, 4, attachment->clear);
                attachment->pristine = true;
                x->world->has_attachment_clears = true;
                break;
            }
        }
    }
    if (x && (x->post.resource || x->raster_depth_layer.resource || g_adaptive_scene.load(std::memory_order_relaxed) ||
              g_lit_peer.load(std::memory_order_relaxed)))
        TrackPlacementColorWrite(c, x, ResourceOfView(view));
    if (x && x->deferred) NoteListWrite(x, ResourceOfView(view));
    O(c, x).clear_rtv(c, view, color);
}

void STDMETHODCALLTYPE ClearUavUint_d(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* view, const UINT values[4])
{
    Ctx* x = Get(c);
    if (x && x->world) TouchWorld(c, x, ResourceOfView(view), true);
    O(c, x).clear_uav_uint(c, view, values);
}
void STDMETHODCALLTYPE ClearUavFloat_d(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* view, const FLOAT values[4])
{
    Ctx* x = Get(c);
    if (x && x->world) TouchWorld(c, x, ResourceOfView(view), true);
    O(c, x).clear_uav_float(c, view, values);
}
void STDMETHODCALLTYPE CopySubresourceRegion_d(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x0, UINT y0, UINT z0, ID3D11Resource* src,
                                               UINT ss, const D3D11_BOX* box)
{
    Ctx* x = Get(c);
    TouchWorld(c, x, IdOf(src), false);
    TouchWorld(c, x, IdOf(dst), true);
    ReadResource(c, src);
    if (x && !x->deferred && !t_inside) hud_free::BeforeCopy(uint64_t(IdOf(dst)), 0, 0);
    if (x && x->deferred) NoteListWrite(x, IdOf(dst));
    auto* source = !ds && !ss && !x0 && !y0 && !z0 && !box ? DepthCopySource(c, x, dst, src) : src;
    TaaCopy(x, dst, src);
    O(c, x).copy_region(c, dst, ds, x0, y0, z0, source, ss, box);
    InvalidateDepthWrite(x, dst);
    TrackPlacementColorWrite(c, x, IdOf(dst));
}
void STDMETHODCALLTYPE CopyResource_d(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
{
    Ctx* x = Get(c);
    TouchWorld(c, x, IdOf(src), false);
    TouchWorld(c, x, IdOf(dst), true);
    ReadResource(c, src);
    if (x && !x->deferred && !t_inside) hud_free::BeforeCopy(uint64_t(IdOf(dst)), 0, 0);
    if (x && x->deferred) NoteListWrite(x, IdOf(dst));
    TaaCopy(x, dst, src);
    O(c, x).copy_resource(c, dst, DepthCopySource(c, x, dst, src));
    InvalidateDepthWrite(x, dst);
    TrackPlacementColorWrite(c, x, IdOf(dst));
    // VARIANT: jitter/stationary-source-readers: an exact whole copy of a stationary layer is one too.
    if (x && !x->deferred) { if (StationaryHas(x, IdOf(src))) StationaryAdd(x, IdOf(dst)); else StationaryRemove(x, IdOf(dst)); }
}
void STDMETHODCALLTYPE ResolveSubresource_d(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, ID3D11Resource* src, UINT ss, DXGI_FORMAT f)
{
    Ctx* x = Get(c);
    TouchWorld(c, x, IdOf(src), false);
    TouchWorld(c, x, IdOf(dst), true);
    ReadResource(c, src);
    if (x && x->deferred) NoteListWrite(x, IdOf(dst));
    O(c, x).resolve(c, dst, ds, src, ss, f);
    InvalidateDepthWrite(x, dst);
    TrackPlacementColorWrite(c, x, IdOf(dst));
}
void STDMETHODCALLTYPE ClearDepthStencilView_d(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT flags, FLOAT d, UINT8 s)
{
    if (!t_inside) na::latency::GameGraphics(c);
    Ctx* x = Get(c);
    if (x && x->world) {
        const auto id = ResourceOfView(v);
        TouchWorld(c, x, id, true);
        if (id == x->world->depth && (flags & D3D11_CLEAR_DEPTH)) {
            x->world_depth_clear = g_frame;
            x->clear_flags = flags; x->clear_z = d; x->clear_s = s;
            x->pristine_depth = true;
        }
    }
    if (x && v && (flags & D3D11_CLEAR_DEPTH)) {
        Id id = 0;
        {
            Inside in;
            id = ResourceOfView(v);
        }
        Event e;
        e.kind = Kind::ClearDepth;
        e.resource = id;
        e.clear_depth = d;
        Emit(x, c, e);
        if (id && id == DepthReadsSource(x)) {
            auto& reads = x->depth_reads;
            reads.Start(g_exact_frame.load(std::memory_order_relaxed), id);
            reads.cleared = true;
            reads.seen = reads.mixed = false;
            reads.dirty = true;
        }
    }
    O(c, x).clear_dsv(c, v, flags, d, s);
}
// D3D11.1 can access or discard a view without an OM binding change.
void STDMETHODCALLTYPE CopyRegion1_d(ID3D11DeviceContext1* c, ID3D11Resource* dst, UINT ds, UINT x0, UINT y, UINT z,
                                     ID3D11Resource* src, UINT ss, const D3D11_BOX* box, UINT flags)
{
    Ctx* x = Get(c);
    TouchWorld(c, x, IdOf(src), false); TouchWorld(c, x, IdOf(dst), true);
    if (x && x->centred && IdOf(src) == x->depth) CentredUnpack(c, x);
    OneSampleRead(c, x, src);
    O(c,x).copy1(c,dst,ds,x0,y,z,src,ss,box,flags);
}
void STDMETHODCALLTYPE DiscardResource_d(ID3D11DeviceContext1* c, ID3D11Resource* r)
{
    Ctx* x = Get(c); TouchWorld(c,x,IdOf(r),true); O(c,x).discard_resource(c,r);
}
void STDMETHODCALLTYPE DiscardView_d(ID3D11DeviceContext1* c, ID3D11View* view)
{
    Ctx* x = Get(c); if (x && x->world) TouchWorld(c,x,ResourceOfView(view),true);
    O(c,x).discard_view(c,view);
}
void STDMETHODCALLTYPE DiscardView1_d(ID3D11DeviceContext1* c, ID3D11View* view,const D3D11_RECT* rects, UINT n)
{
    Ctx* x = Get(c); if (x && x->world) TouchWorld(c,x,ResourceOfView(view),true);
    O(c,x).discard_view1(c,view,rects,n);
}
void STDMETHODCALLTYPE ClearView_d(ID3D11DeviceContext1* c, ID3D11View* view,const FLOAT* color,const D3D11_RECT* rects, UINT n)
{
    Ctx* x = Get(c); if (x && x->world) TouchWorld(c,x,ResourceOfView(view),true);
    O(c,x).clear_view(c,view,color,rects,n);
}
void STDMETHODCALLTYPE SwapState_d(ID3D11DeviceContext1* c, ID3DDeviceContextState* state, ID3DDeviceContextState** previous)
{
    Ctx* x = Get(c); FinishWorld(c,x);
    if (x) { x->pipeline = {}; x->depth_state_seen = x->pixel_shader_known = false; x->writer_shader = 0; x->world_uavs.reset(); } // the other state's bindings are not known
    CentredRelease(c, x);
    OneSampleRelease(c, x);
    if (x && x->world) {
        x->world_uavs.reset();
        x->world_color_clear = x->world_depth_clear = x->world_frame = ~uint64_t{0};
        x->world->ForgetAttachmentClears();
        // Unknown bindings invalidate draw eligibility. The job's color, depth and
        // copy lists still belong to the same objects across a context state swap.
        x->reset_state();
        x->pristine_color = x->pristine_depth = false;
    }
    O(c,x).swap_state(c,state,previous);
}
void STDMETHODCALLTYPE ClearState_d(ID3D11DeviceContext* c)
{
    Ctx* x = Get(c);
    FinishWorld(c, x);
    CentredUnpack(c, x);
    if (x) { x->world_uavs = false; x->reset_state(); }
    O(c, x).clear_state(c);
}
HRESULT STDMETHODCALLTYPE FinishCommandList_d(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** out)
{
    Ctx* x = Get(c);
    CentredUnpack(c, x); // whoever runs after this list may read its depth
    HRESULT hr;
    {
        // Runtime state restoration can call the hooked setters with physical
        // bindings. Keep the game's tracked state for restore=TRUE.
        Inside in;
        hr = O(c, x).finish(c, restore, out);
    }
    if (x) {
        if (SUCCEEDED(hr) && out && *out) {
            std::lock_guard<ModelMutex> l(g_mu);
            ListRecord& rec = g_lists[*out];
            rec.comparison_epoch = x->comparison_epoch;
            x->comparison_epoch = g_comparison_epoch.load(std::memory_order_acquire);
            rec.events = std::move(x->events);
            rec.cb_bytes = std::move(x->cb_bytes);
            rec.draw_bytes = std::move(x->draw_bytes);
            rec.order = ++g_list_order;
            rec.incarnation = IncarnationOf(*out);
            rec.complete = !x->events_truncated;
            rec.writes = std::move(x->list_writes);
            rec.writes_unknown = x->list_writes_unknown;
            if (g_lists.size() > kMaxLists) {
                auto oldest = g_lists.begin();
                for (auto it = g_lists.begin(); it != g_lists.end(); ++it)
                    if (it->second.order < oldest->second.order) oldest = it;
                g_lists.erase(oldest);
            }
        }
        x->events.clear();
        x->one_even.clear();
        x->events_truncated = false;
        x->coarse_rate = 0; // the driver starts the next recording at one shading per pixel (vrs11_test (ii))
        x->list_writes.clear();
        x->list_writes_unknown = false;
        x->cb_bytes.clear();
        x->draw_bytes.clear();
        // A new recording must map with discard before it may map without overwrite again.
        x->large.clear();
        x->taa_mapped.clear();
        x->taa_rings.clear();
        for (auto& k : x->taa_ranges) k = {};
        x->taa_run.End();
        for (auto& k : x->exact) k = {};
        x->exact_set.reset();
        x->exact_recorded = nullptr;
        x->exact_recorded_any = false;
        if (!restore) x->reset_state();
    }
    return hr;
}
void STDMETHODCALLTYPE ExecuteCommandList_d(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
{
    if (!t_inside) na::latency::GameGraphics(c);
    Ctx* x = Get(c);
    if (x && !x->deferred) AdoptDrawRun();
    FinishWorld(c, x);
    if (x) x->pipeline = {};
    CentredUnpack(c, x); // the list may read the depth drawn here
    if (x) x->one_even.clear(); // ... and may draw
    if (x && list) {
        x->post = {}; x->world_frame = ~uint64_t{0}; ++x->world_run; ++x->world_own_run;
        x->pristine_color = x->pristine_depth = false;
        if (x->world) x->world->ForgetAttachmentClears();
    }
    if (x && list && x->world && !x->deferred && !t_inside && x->world_list_frame != g_frame) {
        // WHY log: a world drawn through recordings made on other threads cannot be redirected here.
        std::lock_guard<ModelMutex> l(g_mu);
        auto it = g_lists.find(list);
        if (it != g_lists.end() && it->second.incarnation == IncarnationOf(list)) {
            const auto& w = it->second.writes;
            if (it->second.writes_unknown || std::find(w.begin(), w.end(), x->world->color) != w.end()) x->world_list_frame = g_frame;
        }
    }
    if (x && !x->deferred && x->coarse_rate && !t_inside) {
        // The immediate context's coarse shading would also apply to the list's draws (vrs11_test (ii)):
        // a list shades in blocks only what its own recording asked for.
        g_coarse_before_lists.fetch_add(1, std::memory_order_relaxed);
        CoarseApply(c, x, 0);
    }
    if (x && list && !t_inside && (x->deferred || hud_free::Wanted())) {
        // What the list's recording wrote: carried into an enclosing recording, or told to the HUD-free picture.
        std::vector<Id> writes;
        bool unknown = true;
        {
            std::lock_guard<ModelMutex> l(g_mu);
            auto it = g_lists.find(list);
            if (it != g_lists.end() && it->second.incarnation == IncarnationOf(list)) { writes = it->second.writes; unknown = it->second.writes_unknown; }
        }
        if (x->deferred) {
            if (unknown) { x->list_writes_unknown = true; x->list_writes.clear(); }
            else for (Id w : writes) NoteListWrite(x, w);
        } else {
            hud_free::OnExecuteList(writes.data(), writes.size(), !unknown);
        }
    }
    if (const Id depth = list ? DepthReadsSource(x) : 0) {
        auto& reads = x->depth_reads;
        reads.Start(g_exact_frame.load(std::memory_order_relaxed), depth);
        reads.deferred = true;
    }
    if (x && !x->deferred && list) {
        std::unique_lock<ModelMutex> l(g_mu);
        auto it = g_lists.find(list);
        if (it != g_lists.end() && it->second.incarnation != IncarnationOf(list)) it = g_lists.end();
        const auto epoch = g_comparison_epoch.load(std::memory_order_acquire);
        if (epoch && (it == g_lists.end() || it->second.comparison_epoch != epoch || !it->second.complete))
            g_comparison_stale_work = true;
        if (g_screen_enabled.load(std::memory_order_relaxed) && (it == g_lists.end() || !it->second.complete))
            g_lit.LostObservation();
        if (it != g_lists.end() && !TaaHoldsHandover() && g_model.ShouldFireBeforeList(g_model.Summarize(it->second.events))) {
            g_model.MarkFired();
            PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
            Fire(c, l, Boundary::BeforeList);
            StopViewportJitterAfterScene();
            it = g_lists.find(list); // g_mu was let go during the callback
        }
        if (it != g_lists.end()) {
            size_t next_bytes = 0;
            const auto& events = it->second.events;
            const auto& bytes = it->second.cb_bytes;
            const auto& exact = it->second.draw_bytes;
            size_t next_exact = 0;
            const std::vector<ExactRange>* current_exact = nullptr;
            for (size_t i = 0; i < events.size(); ++i) {
                TrackPlacementWrite(events[i]);
                const uint32_t v = g_model.Feed(events[i]);
                if (next_exact < exact.size() && exact[next_exact].first == i) current_exact = exact[next_exact++].second.get();
                RememberSceneUploads(events[i], current_exact);
                NoteViewportDraw(events[i]);
                NoteDepthDirection(events[i]);
                if (events[i].kind == Kind::CbUpdate && next_bytes < bytes.size() && bytes[next_bytes].first == i) {
                    const auto& upload = bytes[next_bytes++].second;
                    SaveCameraUpload(events[i].resource, v, upload);
                }
            }
        }
    }
    // Drivers without native command lists replay the list through the immediate context's own
    // (hooked) functions: those calls are already in the model from the recording.
    if (g_split.split.Active() && x && !x->deferred && list && !t_inside)
        SplitMark(c, g_split.handed ? gpu_split::Part::AfterDraws : gpu_split::Part::Lists);
    {
        Inside in;
        O(c, x).execute(c, list, restore);
    }
    if (x) x->one_even.clear(); // a scene handed over before the list was whole; the list may have drawn on it since
    if (x && !restore) {
        x->world_uavs = false;
        x->reset_state();
    }
    else if (x && list) x->raster_depth_layer = {}; // unproved intervening writes in another recording
}

// ---------------------------------------------------------------- frame boundary
// The screen the game draws for: its own back buffer's size. A chain NeuralAlias serves (the DX11 proxy) can give the game a
// smaller back buffer than the real chain (the smaller window); our own GetDesc sees the real one.
std::atomic<bool (*)(IDXGISwapChain*, unsigned*, unsigned*)> g_game_screen{nullptr};
bool ServedScreen(IDXGISwapChain* swap, unsigned* w, unsigned* h)
{
    const auto fn = g_game_screen.load(std::memory_order_acquire);
    return fn && fn(swap, w, h) && *w && *h;
}
std::pair<uint32_t, uint32_t> GameScreen(IDXGISwapChain* swap)
{
    unsigned w = 0, h = 0;
    if (ServedScreen(swap, &w, &h)) return {w, h};
    DXGI_SWAP_CHAIN_DESC sd{};
    swap->GetDesc(&sd);
    return {sd.BufferDesc.Width, sd.BufferDesc.Height};
}
void ObserveBackbuffer(IDXGISwapChain* swap)
{
    Inside in;
    ComPtr<ID3D11Resource> buffer;
    g_backbuffer = SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&buffer))) ? IdOf(buffer.Get()) : 0;
}

// The lighting/composition pass may read the auxiliary outputs after DLSS's
// normal insertion point. Judge the game's complete output in that case.
void ObserveVisibleWorld(IDXGISwapChain* swap, ID3D11DeviceContext* c, const std::shared_ptr<Ctx::WorldJob>& job)
{
    if (!job || job->attachments.empty()) return;
    Inside own;
    if (!job->visible_active) {
        if (job->visible_prepared.load(std::memory_order_acquire)) {
            if (!job->visible_ready) return;
            job->visible_active = true;
            g_route.check.Reset();
            g_route.rehearsal.Resume(g_route.rehearsal.Needed());
            g_route.frame_tag = 0;
        } else if (!job->visible_requested) {
            ComPtr<ID3D11Texture2D> screen;
            if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&screen)))) return;
            D3D11_TEXTURE2D_DESC desc{};
            screen->GetDesc(&desc);
            if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) {
                job->visible_prepared.store(true, std::memory_order_release);
                na::eventlog::Emit("native11_world_attachment_check", "visible=0 why=unsupported screen layout");
                return;
            }
            ComPtr<ID3D11Device> device;
            screen->GetDevice(&device);
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            desc.MiscFlags = desc.CPUAccessFlags = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            job->visible_requested = background::Submit([job, device, desc] {
                OwnWorkScope worker;
                const bool ready = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &job->visible_copy)) &&
                    SUCCEEDED(device->CreateRenderTargetView(job->visible_copy.Get(), nullptr, &job->visible_target)) &&
                    job->visible_probe.Prepare(device.Get(), job->visible_copy.Get(), desc.Format);
                job->visible_ready = ready;
                job->visible_prepared.store(true, std::memory_order_release);
                na::eventlog::Emit("native11_world_attachment_check", "visible=%d format=%u size=%ux%u",
                                   int(ready), unsigned(desc.Format), desc.Width, desc.Height);
            });
        }
        return;
    }
    const auto owner = g_ctx.find(c);
    if (g_route.check.PrivateCandidate() && job->private_composed == g_frame && owner != g_ctx.end() &&
        owner->second->world_private_invalid != g_frame) {
        const uint64_t tag = ++g_world_probe_seq;
        if (job->visible_probe.Note(c, tag))
            g_route.check.Drawn(referee::WorldCheck::Frame::Private, tag, g_route.frame_inputs);
    }
    if ((g_route.frame_small || g_route.frame_reference) && g_route.check.WantsSample() &&
        referee_ledger::MayLook(g_route.check.HasQualified())) {
        ComPtr<ID3D11Texture2D> screen;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&screen)))) {
            D3D11_TEXTURE2D_DESC current{}, expected{};
            screen->GetDesc(&current);
            job->visible_copy->GetDesc(&expected);
            if (current.Width == expected.Width && current.Height == expected.Height && current.Format == expected.Format &&
                current.SampleDesc.Count == 1 && current.ArraySize == 1 && current.MipLevels == 1) {
                c->CopyResource(job->visible_copy.Get(), screen.Get());
                const uint64_t tag = ++g_world_probe_seq;
                if (job->visible_probe.Note(c, tag)) g_route.frame_tag = tag;
            }
        }
    }
    ReadWorldProbe(c, job->visible_probe);
}

// Caller holds g_mu. Every context starts afresh at its next call.
void WakeLocked(const char* why)
{
    if (!g_resting.load(std::memory_order_relaxed)) return;
    g_wake_gen.store(g_device_gen.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    g_device_gen.fetch_add(1, std::memory_order_acq_rel);
    g_resting.store(false, std::memory_order_release);
    na::eventlog::Emit("native11_rest", "state=watching frame=%llu why=\"%s\"", static_cast<unsigned long long>(g_frame), why);
}
// What of ours could still be in the game's calls: resting must not leave it there. Caller holds g_mu.
const char* RestBlocker()
{
    if (g_comparison_epoch.load(std::memory_order_acquire)) return "a before/after comparison is running";
    if (SamplerPolicyKey()) return "texture sampling is still changed";
    if (MaterialTexturesReplaced()) return "material textures are replaced";
    if (g_world_level.load(std::memory_order_relaxed)) return "the world is drawn small";
    if (g_coarse.load(std::memory_order_relaxed) || g_coarse_open.load(std::memory_order_relaxed)) return "the scene is shaded in blocks";
    if (game_msaa::InForce()) return "the game's own anti-aliasing is held off";
    if (g_visibility_tagged.load(std::memory_order_relaxed)) return "visibility answers are being corrected";
    if (hud_free::CapturingSceneDraws()) return "a capture is running";
    if (g_one_any.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> one(g_one_m);
        if (!g_one.empty()) return "a multisampled picture still has one drawn sample";
    }
    for (const auto& entry : g_ctx) { // the immediate context: this thread's
        const auto& x = *entry.second;
        if (!x.game || x.deferred || x.gen != g_device_gen.load(std::memory_order_relaxed)) continue;
        if (x.vpj_applied || x.coarse_rate || x.centred || x.one_samples || x.world || x.world_bound.on || !x.open_checks.empty())
            return "our own state is still bound";
    }
    return nullptr;
}
// At the end of every present. Caller holds g_mu.
void RestAtPresent()
{
    constexpr uint32_t kAfter = 120; // presents switched off in a row: everything put back has been through whole frames
    static uint32_t off = 0;
    static const char* said = nullptr;
    const bool may = g_rest_enabled.load(std::memory_order_relaxed) && g_rest_allowed.load(std::memory_order_relaxed) &&
                     g_eval_paused.load(std::memory_order_relaxed);
    if (!may) { off = 0; said = nullptr; WakeLocked("resting is no longer allowed"); return; }
    if (off < kAfter) { ++off; return; }
    const char* const blocker = RestBlocker();
    if (blocker) {
        WakeLocked(blocker);
        if (blocker != said) na::eventlog::Emit("native11_rest", "state=watching frame=%llu why=\"switched off, but %s\"", static_cast<unsigned long long>(g_frame), blocker);
        said = blocker;
        return;
    }
    said = nullptr;
    if (g_resting.load(std::memory_order_relaxed)) return;
    g_resting.store(true, std::memory_order_release);
    na::eventlog::Emit("native11_rest", "state=resting frame=%llu why=\"switched off by the player: the game's calls go straight on\"", static_cast<unsigned long long>(g_frame));
}

// How DLAA works with the game's TAA on the next frame (g_mu held): the same questions as on DX12 (RouteLedger::Decide).
// Our own sample follows from the frame after.
// `delivered`: DLAA did so on the frame that just ended (for the pop-ups).
void TaaEngage(uint64_t frame, bool delivered)
{
    using na::taa::Way;
    na::taa::EngageAsk a;
    a.dlaa_on = !g_taa_off;
    a.shift_live = g_taa_shift.Live();
    a.shift_quiet = g_taa_shift.Quiet();
    a.shift_stands = g_taa_shift.Stands();
    a.dlaa_ready = g_taa_dlaa_frame && frame < g_taa_dlaa_frame + 120;
    const Way was = Way(g_taa_way.load(std::memory_order_relaxed));
    g_taa_plan = g_taa_floor.Ask(g_taa_ledger.Decide(a, g_taa_route, frame), g_taa_route, delivered && was >= Way::Cover, referee_ledger::GameTaa{0});
    const Way way = g_taa_plan.way;
    const auto& r = g_taa_route;
    if (g_taa_ledger.Settle(g_taa_plan, was, r))
        na::eventlog::Emit("taa_route", "api=dx11 frame=%llu way=%s why=\"%s\" shader=%llu %s outputs=%u{%llu,%llu,%llu,%llu}%s slots=%x parts=%u in=%ux%u/%u out=%ux%u/%u role=%u camera_holds_shift=%d",
                           static_cast<unsigned long long>(frame), way == Way::None ? "none" : na::taa::WayName(way), g_taa_plan.why ? g_taa_plan.why : "",
                           static_cast<unsigned long long>(r.shader), r.compute ? "cs" : "draw", r.output_count,
                           static_cast<unsigned long long>(r.outputs[0]), static_cast<unsigned long long>(r.outputs[1]),
                           static_cast<unsigned long long>(r.outputs[2]), static_cast<unsigned long long>(r.outputs[3]), r.any_output ? "+" : "",
                           r.slots, r.parts, r.in_w, r.in_h, r.in_format, r.w, r.h, r.format, unsigned(r.role), int(g_taa_cam_check.holds()));
    g_taa_way.store(uint8_t(way), std::memory_order_relaxed);
    // The pass is met at its own operation while there is something to do there.
    const uint64_t pass = r.shader && a.dlaa_on && (way != Way::None || r.check) ? r.shader : 0;
    g_taa_pass_ps.store(r.compute ? 0 : pass, std::memory_order_relaxed);
    g_taa_pass_cs.store(r.compute ? pass : 0, std::memory_order_relaxed);
    const uint32_t cycle = std::min(g_taa_forecast.cycle() ? g_taa_forecast.cycle() : g_taa_shift.GetReport().cycle, 0xffffu);
    g_taa_share.store(uint32_t(way) | uint32_t(r.game_shifts) << 8 | uint32_t(r.shader && r.shader == g_taa_finished_by) << 9 | cycle << 16, std::memory_order_relaxed);
    switch (g_taa_notice.Frame(way != Way::None, delivered, r.asked_before ? 0 : r.shader, a.dlaa_ready && !r.check)) {
    case na::taa::RouteNotice::Event::Adjusting:
        na::notice::Post(na::taa::kNoticeAdjusting, na::notice::kMaxMs);
        na::eventlog::Emit("taa_notice", "api=dx11 frame=%llu posted=adjusting shader=%llu", static_cast<unsigned long long>(frame),
                           static_cast<unsigned long long>(r.shader));
        break;
    case na::taa::RouteNotice::Event::Successful:
        na::notice::Post(na::taa::kNoticeSuccessful, 3000);
        na::eventlog::Emit("taa_notice", "api=dx11 frame=%llu posted=successful way=%s delivered_in_a_row=%u", static_cast<unsigned long long>(frame),
                           na::taa::WayName(way), na::taa::kNoticeDelivered);
        break;
    case na::taa::RouteNotice::Event::Ended:
        na::notice::End();
        na::eventlog::Emit("taa_notice", "api=dx11 frame=%llu ended why=\"%s\"", static_cast<unsigned long long>(frame),
                           g_taa_plan.why && g_taa_plan.why[0] ? g_taa_plan.why : "DLAA let go of the game's temporal pass");
        break;
    default:
        break;
    }
    std::lock_guard<std::mutex> sl(g_taa_status_m);
    g_taa_status = g_taa_ledger.Status(frame, r, g_taa_plan);
}

// The provider goes away and another device may follow (g_mu held): everything seen of this game's TAA is seen anew, and
// the Referee gets back what it allowed. The same as DX12's taa12_reset.
void TaaReset()
{
    std::lock_guard<std::mutex> l(g_taa_m);
    g_taa_tracing.store(false, std::memory_order_relaxed);
    g_taa_rec.Clear();
    g_taa_passes = {};
    g_taa_shift = {};
    g_taa_forecast = {};
    g_taa_fill = {};
    g_taa_own = {};
    g_taa_schedule = na::taa::Schedule{4};
    g_taa_route = {};
    g_taa_plan = {};
    g_taa_book = {};
    g_taa_check = {};
    for (auto& s : g_taa_shots) s = {};
    g_taa_cam_check = {};
    g_taa_ledger = {};
    g_taa_notice.Reset();
    g_taa_floor.Release(na::referee_ledger::GameTaa{0});
    g_taa_book_changed = g_taa_pass_known = g_taa_off = false;
    g_taa_frame_written = g_taa_frame_covered = g_taa_frame_under = g_taa_scene_ready = false;
    g_taa_pass_read = g_taa_pass_fired = false;
    g_taa_parts_seen = 0;
    g_taa_frame = g_taa_camera_frame = g_taa_dlaa_frame = g_taa_shift_state = g_taa_last_qpc = g_taa_finished_by = 0;
    g_taa_way.store(0, std::memory_order_relaxed);
    g_taa_share.store(0, std::memory_order_relaxed);
    g_taa_pass_ps.store(0, std::memory_order_relaxed);
    g_taa_pass_cs.store(0, std::memory_order_relaxed);
    g_taa_replaced.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> bl(g_taa_blocks_m);
        g_taa_blocks.Reset();
    }
    std::lock_guard<std::mutex> sl(g_taa_status_m);
    g_taa_status = {};
}

// End of a frame with DLAA switched off (in the menu, or for the Loupe's picture without it; g_mu held): the game runs as
// it is, and nothing is searched, traced or left out. What was learned stays for when DLAA is on again.
void TaaRest(uint64_t done)
{
    g_taa_frame = done;
    TaaReadShots();
    if (g_taa_tracing.exchange(false, std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> l(g_taa_m);
        g_taa_rec.Clear();
    }
    g_taa_schedule.Rest(done);
    g_taa_frame_written = g_taa_frame_covered = g_taa_frame_under = g_taa_scene_ready = false;
    g_taa_pass_read = g_taa_pass_fired = false;
    g_taa_parts_seen = 0;
    g_taa_replaced.store(false, std::memory_order_relaxed);
    g_taa_last_qpc = 0;
    if (g_taa_off) return;
    g_taa_off = true;
    {
        std::lock_guard<std::mutex> bl(g_taa_blocks_m);
        g_taa_blocks.Rest();
    }
    TaaEngage(done, false);
}

// End of a frame for the game's TAA (g_mu held): the camera bytes of this frame's scene draws (unless the hand-over
// already read them), the traced operations if this frame was traced, the pictures that came back, the frame interval,
// the verdict at the end of a window, whether the next frame is traced and how DLAA works on it.
void TaaPresent()
{
    using na::taa::Way;
    const uint64_t done = g_taa_frame + 1;
    if (g_eval_paused.load(std::memory_order_relaxed)) { TaaRest(done); return; }
    g_taa_off = false;
    const bool scene_drawn = g_model.GetStats().last_scene_draws != 0;
    if (scene_drawn) TaaCamera(done);
    g_taa_frame = done;
    const Selection& sel = g_model.Current();
    const uint32_t w = sel.color_info.width, h = sel.color_info.height;
    TaaReadShots();
    if (scene_drawn) g_taa_shift.EndFrame(done, g_taa_pass_known, g_taa_route.shader && !g_taa_route.check);
    bool recheck = false;   // the pass stopped arriving: look at the frame again now
    bool delivered = false; // DLAA worked with the game's TAA on this frame
    {
        na::taa::RouteFrame f;
        f.way = Way(g_taa_way.load(std::memory_order_relaxed));
        f.held = g_taa_scene_ready;
        f.written = g_taa_frame_written;
        const bool left_out = g_taa_replaced.exchange(false, std::memory_order_relaxed);
        delivered = f.delivered = f.way == Way::Under ? g_taa_frame_under : f.written && (left_out || g_taa_frame_covered);
        f.miss_why = f.way == Way::Under || g_taa_pass_fired ? g_reason
                   : g_taa_pass_read ? "the game's temporal pass came with DLAA already handed the scene, or in fewer parts than before"
                   : g_taa_parts_seen ? "the game's temporal pass did not read the scene picture on this frame"
                                      : "the game's temporal pass was not drawn on this frame";
        LARGE_INTEGER now{}, hz{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&hz);
        if (g_taa_last_qpc && hz.QuadPart > 0)
            g_taa_ledger.Interval(double(uint64_t(now.QuadPart) - g_taa_last_qpc) * 1000.0 / double(hz.QuadPart), delivered, f.way != Way::None);
        g_taa_last_qpc = uint64_t(now.QuadPart);
        g_taa_ledger.EndFrame(done, f);
        g_taa_frame_written = g_taa_frame_covered = g_taa_frame_under = g_taa_scene_ready = false;
        g_taa_pass_read = g_taa_pass_fired = false;
        g_taa_parts_seen = 0;
        recheck = g_taa_ledger.AskRecheck();
    }
    std::lock_guard<std::mutex> l(g_taa_m);
    if (g_taa_tracing.load(std::memory_order_relaxed)) {
        na::taa::FrameFacts f;
        f.frame = done;
        f.scene_color = uint64_t(sel.color);
        f.scene_depth = uint64_t(sel.depth);
        f.presented = uint64_t(g_backbuffer);
        f.scene_w = w;
        f.scene_h = h;
        g_taa_passes.Frame(f, g_taa_rec);
        g_taa_rec.Clear();
    }
    g_taa_schedule.Seen(done, scene_drawn, g_taa_shift.Live());
    bool window_ended = g_taa_schedule.WindowEnded(done);
    if (window_ended && !g_taa_passes.EndWindow()) {
        g_taa_schedule.Cut(done);
        window_ended = false;
    }
    const bool shifting = g_taa_shift.FromCameras() || g_taa_shift.numbers.Proven();
    const uint64_t shift_state = shifting ? 2 : g_taa_shift.numbers.Still() ? 1 : 0;
    if (window_ended || g_taa_book_changed || shift_state != g_taa_shift_state) {
        g_taa_book_changed = false;
        g_taa_shift_state = shift_state;
        const auto shift = g_taa_shift.GetReport();
        const na::taa::RouteOne before = g_taa_route;
        if (window_ended) g_taa_book.Refresh(done, g_taa_book.For(before.picture_key).kind == na::taa::PictureAnswer::Kind::Same);
        g_taa_route = na::taa::RouteOneOf(g_taa_passes, shift, g_taa_book);
        g_taa_pass_known = g_taa_route.shader || g_taa_passes.Best(false);
        const auto v = na::taa::Judge(g_taa_passes, shift, g_taa_route);
        if (window_ended) {
            g_taa_schedule.Verdict(v.key);
            na::taa::WatchAfterWindow(g_taa_schedule, before, g_taa_route, done);
            g_taa_ledger.NewWindow(); // a fresh window: a way that missed its pass may try again
        }
        if (v.key != g_taa_said_key || (window_ended && g_taa_said < 2)) {
            g_taa_said_key = v.key;
            ++g_taa_said;
            char line[1600];
            if (na::taa::Describe(line, sizeof line, "dx11", done, v, g_taa_passes, shift, g_taa_book) > 0)
                na::eventlog::Emit("taa_observe", "%s camera_reads=%llu camera_cost_us{avg=%llu max=%llu} numbers{windows=%u found=%d fit=%.3f unit=%s unrest=%.3f}", line,
                                   static_cast<unsigned long long>(g_taa_camera_reads),
                                   static_cast<unsigned long long>(g_taa_camera_reads ? g_taa_camera_us / g_taa_camera_reads : 0),
                                   static_cast<unsigned long long>(g_taa_camera_us_max), g_taa_shift.numbers.windows(), int(g_taa_shift.numbers.Proven()),
                                   g_taa_shift.numbers.fit(), g_taa_shift.numbers.unit(), g_taa_shift.numbers.unrest());
        }
    }
    if (window_ended) {
        if (g_taa_ledger.AnyInWindow()) {
            // Since the last window: what ran, why it did not, and the real frame interval with DLAA beside the one with
            // the game's own TAA alone.
            char rl[1100];
            if (na::taa::RouteWindowText(rl, sizeof rl, g_taa_ledger.counts(), g_taa_ledger.Limit(), int(g_taa_cam_check.holds())) > 0)
                na::eventlog::Emit("taa_route", "api=dx11 frame=%llu %s", static_cast<unsigned long long>(done), rl);
        }
        g_taa_ledger.ClearWindow();
    }
    if (recheck) {
        // The game changed something the way relied on (its TAA setting, its pictures, TAA turned off): a window now,
        // not at the next scheduled one; it proves the pass drawn now, or none.
        g_taa_schedule.Soon(done);
        na::eventlog::Emit("taa_route", "api=dx11 frame=%llu recheck missed=%u why=\"%s\"", static_cast<unsigned long long>(done),
                           na::taa::RouteLedger::kStepMisses, g_taa_ledger.LastMiss());
    }
    g_taa_tracing.store(g_taa_schedule.Trace(done + 1), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> bl(g_taa_blocks_m);
        g_taa_blocks.Next(g_taa_shift, done + 1); // which constant buffers the next frame's hooks look at
    }
    TaaEngage(done, delivered);
}

bool OnPresent(IDXGISwapChain* swap, PresentReceipt* receipt = nullptr, uint64_t generation = 0)
{
    if (t_inside) return false;
    ID3D11Device* game = g_device_raw.load(std::memory_order_acquire);
    if (!game) return false;
    AdoptDrawRun();
    { std::lock_guard<ModelMutex> file_run(g_mu); } // the frame's last draws, before the next frame's sample is set
    if (const auto start = g_present_start.load(std::memory_order_acquire)) start(); // before g_mu: it may set the sample
    unsigned served_w = 0, served_h = 0; // a served chain's game-side size, read before g_mu (on12's chain lock is never taken under it)
    const bool served = ServedScreen(swap, &served_w, &served_h);
    std::lock_guard<ModelMutex> l(g_mu);
    if (generation && generation < g_swap_generation) return false;
    if (swap != g_swap || (generation && generation != g_swap_generation)) {
        // A swap chain of the game's device (fullscreen toggles can recreate it) is adopted; one of
        // another device (a launcher window, a video, our own) is ignored.
        Inside in;
        ComPtr<ID3D11Device> d;
        if (FAILED(swap->GetDevice(IID_PPV_ARGS(&d))) || d.Get() != game) return false;
        g_swap = swap;
        g_swap_generation = generation;
        g_screen.ResetPlacement();
        g_post_screen.ResetPlacement();
        g_placement.ClearPresentation();
        g_lit.Clear();
        g_recovery.Clear();
        g_lit_peer.store(0, std::memory_order_relaxed);
        const auto screen = served ? std::pair<uint32_t, uint32_t>{served_w, served_h} : GameScreen(swap);
        g_model.SetSwapChainSize(screen.first, screen.second);
        ObserveBackbuffer(swap);
    } else if (served) {
        // A served chain's game-side size can change without a resize call of the game's reaching us first
        // (the smaller window's buffers follow the presenter's): the scene search compares against this.
        g_model.SetSwapChainSize(served_w, served_h);
    }
    static bool told_first_frame = false; // under g_mu
    if (!told_first_frame) {
        told_first_frame = true;
        FILETIME created{}, ignored{}, now{};
        if (GetProcessTimes(GetCurrentProcess(), &created, &ignored, &ignored, &ignored)) {
            GetSystemTimeAsFileTime(&now);
            const ULARGE_INTEGER from{{created.dwLowDateTime, created.dwHighDateTime}}, to{{now.dwLowDateTime, now.dwHighDateTime}};
            na::eventlog::Emit("identity", "api=d3d11 first_frame_after_ms=%llu", static_cast<unsigned long long>((to.QuadPart - from.QuadPart) / 10000ull));
        }
    }
    SplitPresent(game);
    for (auto& entry : g_ctx) {
        auto& context = *entry.second;
        if (!context.game || context.gen != g_device_gen.load() || context.deferred) continue;
        FinishWorld(entry.first, &context);
        if (context.world && context.world->last_receipt == g_frame)
            ObserveVisibleWorld(swap, entry.first, context.world);
        if (context.world_private_frame == g_frame) context.world_attachment_count = 0;
        if (g_one_any.load(std::memory_order_acquire)) { // a multisampled window picture is resolved by the present itself
            ComPtr<ID3D11Texture2D> shown;
            if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&shown)))) OneSampleRead(entry.first, &context, shown.Get());
        }
    }
    if (hud_free::Wanted() && !g_resting.load(std::memory_order_relaxed)) { // the HUD-free picture: the frame ends here (learning, per-frame counts)
        Inside in;
        DXGI_SWAP_CHAIN_DESC hd{};
        swap->GetDesc(&hd);
        ComPtr<ID3D11DeviceContext> immediate;
        game->GetImmediateContext(&immediate);
        // The size of the picture the GAME draws its last passes into: on a served chain that is the game-side size
        // (the smaller window: 2/3 or 1/2 of the screen), not the real chain's. Compared against the real size, no
        // picture the game drew its interface into was ever "the size of the shown picture", so the interface was never
        // found at Quality and Performance: it went through DLSS and Neural Rendering, and Frame Generation had no
        // picture without it to make pictures from.
        const uint32_t shown_w = served ? served_w : hd.BufferDesc.Width, shown_h = served ? served_h : hd.BufferDesc.Height;
        hud_free::OnPresent(immediate.Get(), uint64_t(g_backbuffer), shown_w, shown_h, g_frame);
    }
    const auto previous = g_model.Current();
    const bool scale_search = g_discover_scale.load(std::memory_order_relaxed);
    if (scale_search != g_was_discovering_scale) {
        g_was_discovering_scale = scale_search;
        if (g_model.IsDisplayExtent(previous.color_info) || g_model.IsReducedPicture(previous.color_info)) {
            g_screen.ResetPlacement();
            g_post_screen.ResetPlacement();
        }
    }
    const bool reserved_before = g_screen.ReservesPixelRead();
    if (g_screen_enabled.load(std::memory_order_relaxed)) {
        Inside own;
        ComPtr<ID3D11DeviceContext> context;
        ComPtr<ID3D11Texture2D> screen;
        if (g_screen.AwaitingSamples() || g_lit.screen.AwaitingSamples() || g_post_screen.AwaitingSamples()) {
            game->GetImmediateContext(&context);
            swap->GetBuffer(0, IID_PPV_ARGS(&screen));
        }
        if (const char* outcome = g_screen.Present(context.Get(), screen.Get(), g_frame, g_model.SceneDrawsThisFrame(), g_model.FiredThisFrame(), receipt != nullptr, previous.screen_region)) {
            const auto why = g_screen.WhyNow();
            na::eventlog::Emit("native11_screen", "candidate=%s paired=%llu confirmed=%llu refuted=%llu "
                               "samples{marked=%u no_picture=%llu no_slot=%llu unreadable=%llu not_shown=%llu not_back_yet=%llu map_failed=%llu waiting_for_present=%u pending=%u screen_format=%u}",
                               outcome, (unsigned long long)g_screen.Paired(),
                               (unsigned long long)g_screen.Confirmed(), (unsigned long long)g_screen.Refuted(),
                               why.issued, (unsigned long long)why.no_picture, (unsigned long long)why.no_slot, (unsigned long long)why.unreadable,
                               (unsigned long long)why.declined, (unsigned long long)why.still_drawing, (unsigned long long)why.map_failed,
                               why.waiting_result, why.pending, why.format);
        }
        if (g_lit.Learned()) {
            if (const char* outcome = g_lit.screen.Present(context.Get(), screen.Get(), g_frame, g_model.SceneDrawsThisFrame(), g_model.FiredThisFrame(), receipt != nullptr))
                na::eventlog::Emit("native11_lit_role", "frame=%llu reader=%s", (unsigned long long)g_frame, outcome);
        }
        if (g_post_screen.Active())
            g_post_screen.Present(context.Get(), screen.Get(), g_frame, g_model.SceneDrawsThisFrame(), false, receipt != nullptr);
    } else {
        if (g_screen.Active()) g_screen.ResetPlacement();
        if (g_post_screen.Active()) g_post_screen.ResetPlacement();
    }
    g_world_unqualified_ordinal = g_route.unqualified_small ? g_frame : UINT64_MAX;
    if (receipt) *receipt = {g_frame, g_frame_delivered || g_model.SceneDrawsThisFrame() != 0, g_frame_delivered,
                             g_eval_paused.load(std::memory_order_relaxed), g_jitter_active || g_vpj_frame_draws != 0 || (g_comparison_epoch.load() && g_stats.jitter_written),
                             g_comparison_stale_work};
    g_comparison_stale_work = false;
    ++g_frame;
    g_exact_frame.fetch_add(1, std::memory_order_relaxed);
    ++g_stats.frames;
    if (CameraTracking()) LearnLargeCbWindows();
    // A swap chain's buffer is never held across a present: a game may let go of its swap chain at
    // any time, and a reference of ours would keep the old one alive. Fire takes it again.
    if (g_backbuffer && g_color_ref && IdOf(g_color_ref.Get()) == g_backbuffer) g_color_ref.Reset();
    // VARIANT: point/before-hud-on-screen
    // VARIANT: point/before-untested-hud
    // (frame_model.hpp) the model
    // is told which target is the screen; a picture drawn straight onto it has no read to wait for.
    g_model.SetScreenTarget(g_backbuffer);
    const bool check_lit = g_screen_enabled.load(std::memory_order_relaxed);
    const bool was_steering = g_lit.steer;
    if (previous.screen_region && g_screen.Verified(previous.color, previous.depth))
        g_region_started = g_frame;
    if (previous.screen_region && g_frame - g_region_started > 96) {
        // VARIANT: scene/pushed-without-screen-proof
        // No pixel-for-pixel match on the screen in 96 frames (a stretched picture never gives one).
        // DLAA is not held back for that: it goes ahead on this picture at its own size.
        na::eventlog::Emit("native11_picture_region", "result=pushed_without_screen_proof extent=%ux%u",
            previous.color_info.width, previous.color_info.height);
        g_model.PushScreenRegion();
    }
    g_model.TakeMultisampled(game_msaa::InForce());
    // VARIANT: scene/deliverable-picture-first: a refusal the consumer reported since the last frame.
    if (const Id refused = g_refused_color.exchange(0, std::memory_order_acq_rel)) {
        const Id with_depth = g_refused_depth.load(std::memory_order_acquire);
        const uint64_t before = g_model.GetStats().undeliverable_pictures;
        g_model.DeferUndeliverable(with_depth, refused);
        if (g_model.GetStats().undeliverable_pictures != before)
            na::eventlog::Emit("native11_picture_refused", "frame=%llu format=%u extent=%ux%u why=\"the consumer has no path for this picture as stored; "
                "another picture drawn with the same depth is chosen while there is one\" remembered=%llu",
                static_cast<unsigned long long>(g_frame), previous.color == refused ? previous.color_info.format : 0u,
                previous.color == refused ? previous.color_info.width : 0u, previous.color == refused ? previous.color_info.height : 0u,
                static_cast<unsigned long long>(g_model.GetStats().undeliverable_pictures));
    }
    g_model.EndFrame(check_lit && !previous.screen_region,
        check_lit && was_steering ? g_lit.Peer(g_model.Current().color) : 0, check_lit);
    const auto& picked = g_model.Current();
    if (picked.color != previous.color || picked.depth != previous.depth) g_post_screen.ResetPlacement();
    // WHY log: frames keep coming with a scene-like picture that cannot be used. Said once per reason
    // and extent, and again every 600 frames while it lasts, in the words the results file shows.
    if (const auto& refused = g_model.RefusedScene(); !picked.valid() && refused.why != FrameModel::NoScene::None) {
        static FrameModel::Refused said;
        static uint64_t said_at = 0;
        char why[224];
        switch (refused.why) {
        case FrameModel::NoScene::Multisampled:
            std::snprintf(why, sizeof why, "%s", game_msaa::Why());
            game_msaa::SceneIs(refused.width, refused.height, refused.samples); // from the next frame its samples are centred, and it is taken
            break;
        default:
            std::snprintf(why, sizeof why,
                "The game's picture (%ux%u) was not found on the screen (%ux%u) in 96 frames: trying again shortly.",
                refused.width, refused.height, refused.screen_width, refused.screen_height);
            break;
        }
        SetReason(why);
        if (said.why != refused.why || said.width != refused.width || said.height != refused.height ||
            said.samples != refused.samples || g_frame - said_at >= 600) {
            said = refused;
            said_at = g_frame;
            na::eventlog::Emit("native11_no_scene", "frame=%llu picture=%ux%u samples=%u screen=%ux%u scene_vertices=%llu why=\"%s\"",
                static_cast<unsigned long long>(g_frame), refused.width, refused.height, refused.samples,
                refused.screen_width, refused.screen_height, static_cast<unsigned long long>(refused.vertices), why);
        }
    }
    {   // The chosen picture itself has several samples per pixel (the game's own anti-aliasing is on). Such a game can
        // draw straight onto the screen with no later read, and then no frame is ever handed over: say why here.
        static bool several = false;
        const bool now = picked.valid() && (picked.color_info.samples > 1 || picked.depth_info.samples > 1);
        // Handed-over frames are judged where they arrive; this speaks for the frames that never are.
        const bool centred = now && game_msaa::InForce();
        if (picked.valid()) {
            const bool by_depth = picked.depth_info.samples > picked.color_info.samples;
            const auto& several_info = by_depth ? picked.depth_info : picked.color_info;
            game_msaa::SceneIs(several_info.width, several_info.height, several_info.samples);
        }
        if (picked.valid() && !g_frame_delivered) native_present::small_window::GameAntiAliasing(now && !centred);
        if (now && !centred) SetReason(game_msaa::Why());
        static bool off_said = false;
        if (now != several || centred != off_said) {
            several = now;
            off_said = centred;
            if (!now || centred) SetReason("");
            na::eventlog::Emit("native11_game_aa", "frame=%llu on=%d color_samples=%u depth_samples=%u%s", static_cast<unsigned long long>(g_frame),
                now && !centred ? 1 : 0, picked.color_info.samples, picked.depth_info.samples,
                !centred ? "" : PlacesSamples() ? " the game's MSAA is turned off: every sample is drawn at the pixel centre"
                                               : " the game's MSAA is turned off: one sample is drawn and copied into the others");
        }
    }
    if (picked.screen_region && (!previous.screen_region || previous.color != picked.color || previous.depth != picked.depth)) {
        g_region_started = g_frame;
        na::eventlog::Emit("native11_picture_region", "result=probing extent=%ux%u",
            picked.color_info.width, picked.color_info.height);
    }
    const auto order = g_model.CompletedLitOrder();
    g_lit.Finish(check_lit && (picked.color == order.late || picked.color == order.early) && picked.depth == order.depth
                 ? order : FrameModel::LitOrder{});
    if (g_trial_reader && check_lit) {
        const auto before = g_placement.Comparison().Current();
        const auto scope = g_lit.steer ? LightingScope() : referee::PlacementTrial::Scope{};
        static referee::TrialSample sample;
        referee::AdvancePlacement(g_placement, scope, bool(scope), bool(scope), g_frame_delivered_lit,
            g_recovery, g_frame - 1, GetTickCount64(), g_trial_reader,
            [&](const referee::TrialSample& seen, bool, bool) {
                return scope.OwnsPicture(seen.context);
            }, sample, scope && ParitySeen(swap, scope));
        const auto& trial = g_placement.Comparison();
        if (before != trial.Current())
            na::eventlog::Emit("native11_route_trial",
                "next_frame=%llu phase=%s region=%u stops=%.3f/%.3f/%.3f regional=%u verified_reduction=%.4f why=%s",
                (unsigned long long)g_frame, trial.Name(), trial.Region(),
                trial.Baseline(), trial.Candidate(), trial.Confirmation(), unsigned(trial.Regional()),
                trial.VerifiedReduction(), trial.Reason());
        if (before != trial.Current()) referee::EmitTrialEvidence("native11_route", g_frame, trial);
        g_lit.steer = g_lit.steer && g_placement.UsesCandidate();
    } else {
        g_placement.ClearPresentation();
        g_recovery.Clear();
    }
    if (was_steering != g_lit.steer)
        na::eventlog::Emit("native11_lit_role", "next_frame=%llu steering=%d", (unsigned long long)g_frame, int(g_lit.steer));
    g_lit_peer.store(g_lit.Learned() ? g_lit.Peer(picked.color) : 0, std::memory_order_relaxed);
    if (g_screen_enabled.load(std::memory_order_relaxed)) g_screen.SetScene(picked.color, picked.depth);
    g_adaptive_scene.store(g_screen.Adaptive(), std::memory_order_relaxed);
    if (reserved_before != g_screen.ReservesPixelRead()) {
        na::eventlog::Emit("native11_placement", "next_frame=%llu reader=%s",
                           static_cast<unsigned long long>(g_frame),
                           g_screen.ReservesPixelRead() ? "screen_proven" : "ordinary");
    }
    const auto& ms = g_model.GetStats();
    {
        // WHY log: one line whenever the place DLSS runs at changes kind, with what the frame showed.
        static int last_kind = -1;
        static bool last_on_screen = false;
        static uint32_t logged = 0;
        const int kind = g_model.LearnedPointKind();
        const bool selected = g_model.Current().valid();
        if (selected && (kind != last_kind || ms.on_screen != last_on_screen) && logged < 500) {
            last_kind = kind;
            last_on_screen = ms.on_screen;
            ++logged;
            const char* name = kind == 1 ? "before-read" : kind == 2 ? "before-hud-on-screen" : kind == 3 ? "before-untested-hud" : "none";
            const char* why =
                kind == 1 ? "the picture is read after its last scene draw" :
                kind == 2 ? "the picture is the screen target and is not read; the first draw into it without the scene depth ends the scene" :
                kind == 3 ? "the picture is the screen target, is not read, and every draw into it keeps the scene depth; the first draw after the last depth-tested one that does not test depth ends the scene" :
                !ms.on_screen ? "the picture is not read after its last scene draw and is not the screen target" :
                !ms.last_tested_draws ? "the picture is the screen target but no draw into it tested depth" :
                "the picture is the screen target but nothing was drawn into it after its last depth-tested draw (no HUD this frame)";
            na::eventlog::Emit("native11_point",
                               "frame=%llu point=%s on_screen=%d draws=%u scene_draws=%u depth_tested=%u reads=%u read_after_scene=%u "
                               "hud_draw_after_scene=%u untested_draw_after_tested=%u why=\"%s\"",
                               static_cast<unsigned long long>(g_frame), name, ms.on_screen ? 1 : 0, ms.last_draws,
                               ms.last_scene_draws, ms.last_tested_draws, ms.last_reads, ms.last_read_after_scene,
                               ms.last_draw_after_scene, ms.last_untested_after_tested, why);
        }
    }
    g_stats.unplaceable = ms.unplaceable;
    g_stats.contradictions = ms.contradictions;
    // Forget() clears the selection on resize. Choosing its replacement after
    // that does not increment selection_changes, just like initial acquisition.
    const bool scene_changed = g_stats.selection_changes != ms.selection_changes || (!previous.valid() && picked.valid());
    g_stats.selection_changes = ms.selection_changes;
    size_t k = 0;
    const Selection& s = g_model.Current();
    if (s.camera_cb) g_cand[k++].store(s.camera_cb);
    for (const auto& c : g_model.CameraCandidates(kMaxCandidates))
        if (k < kMaxCandidates + 1 && c.first != s.camera_cb) g_cand[k++].store(c.first);
    while (k < kMaxCandidates + 1) g_cand[k++].store(0);
    TaaPresent();
    g_scene_uploads.clear();
    ForgetUploadPlaces();
    SayDrawRecords();
    g_split_draw = {};
    {   // native11/camera-narrow-relative: the buffers this frame's votes read, kept on a narrow next frame
        g_vote_buffers = {};
        g_vote_overflow = false;
        size_t n = 0;
        const auto keep = [&](Id id) {
            if (!id || std::find(g_vote_buffers.begin(), g_vote_buffers.begin() + n, id) != g_vote_buffers.begin() + n) return;
            if (n < kVoteKeep) g_vote_buffers[n++] = id; else g_vote_overflow = true;
        };
        for (const auto& [key, vote] : g_split_votes) { keep(vote.world_buffer); keep(vote.projection.buffer); }
    }
    g_split_votes.clear();
    g_split_candidate.store(g_split_world, std::memory_order_relaxed);
    g_split_world = 0;
    // VARIANT: camera/endless-search-stops: the host turns the setting to Off at the next picture (EffectiveCamera).
    if (g_frame_delivered && CameraSetting() == CameraUse::Optional && !g_eval_paused.load(std::memory_order_relaxed)) {
        static referee::CameraSearchTrial trial; // under g_mu
        const bool searching = !g_camera_suspended.load(std::memory_order_relaxed) && g_collect_camera.load(std::memory_order_relaxed);
        using V = referee::CameraSearchTrial::Verdict;
        const V verdict = trial.Note(g_stats.selection_changes, searching, {g_tsc_camera.load(std::memory_order_relaxed), g_timed_frames.load(std::memory_order_relaxed), TscPerMs()});
        if (verdict != V::Nothing)
            na::eventlog::Emit(verdict == V::Stopped ? "camera_search_stopped" : "camera_search_kept",
                               "api=dx11 frame=%llu camera_ms=%.2f limit_ms=%.1f pictures=%u cheap=%u motion{camera=%llu measured=%llu} buffers_move=%d why=\"%s\"",
                               static_cast<unsigned long long>(g_frame), trial.Last().cost_ms, referee::CameraSearchTrial::kCostMs, trial.Last().pictures, trial.Last().cheap,
                               static_cast<unsigned long long>(trial.Last().camera), static_cast<unsigned long long>(trial.Last().measured), g_collect_all ? 1 : 0,
                               verdict == V::Stopped ? "the camera search still kept every upload on most pictures and cost more than the limit; it is not looked for again in this session and the motion is measured on the pictures"
                                                     : "the camera search still keeps every upload on most pictures, but costs less than the limit; it stays on");
    }
    // If measured motion already delivered the frame, failed Optional searches may sleep.
    // Keep Required mode searching and retry automatically after scene changes or at low cadence.
    if (scene_changed) {
        // This frame's handoff (including a possible eighth miss) belonged to the old scene.
        RestartSceneCameraSearch();
    } else if (CameraSetting() == CameraUse::Optional && !g_eval_paused.load(std::memory_order_relaxed)) {
        if (g_camera_suspended.load(std::memory_order_relaxed)) {
            if (ms.last_scene_draws && g_camera_retry_frames) --g_camera_retry_frames;
            if (!g_camera_retry_frames || (g_frame_fired && !g_frame_delivered)) {
                g_camera_failures = kCameraSearchBurst - 1; // one retry frame unless the camera returns
                g_camera_suspended.store(false, std::memory_order_relaxed);
                g_collect_camera.store(true, std::memory_order_relaxed);
                g_model.SetCameraTracking(true);
            }
        } else if (g_frame_found) g_camera_failures = 0;
        else if (g_frame_fired && g_frame_delivered && ++g_camera_failures >= kCameraSearchBurst) {
            g_camera_retry_frames = kCameraRetryFrames;
            g_camera_suspended.store(true, std::memory_order_relaxed);
            g_held.valid = false;
            g_cb_latest.clear();
            g_camera_scratch = {};
            ForgetUploadPlaces();
            g_large_cb_windows.clear();
            g_model.SetCameraTracking(false);
            na::eventlog::Emit("native11_camera_budget", "frame=%llu retry_scene_frames=%u",
                               static_cast<unsigned long long>(g_frame), g_camera_retry_frames);
        }
    }
    // Learning the relative layout needs every scene range's upload for one frame.
    if (!scene_changed && CameraTracking() && g_frame_fired && !g_collect_all) {
        const bool collecting = g_collect_camera.load(std::memory_order_relaxed); // how this frame's uploads were kept
        if (!collecting && g_frame_no_bytes && g_prev_found_collecting) {
            if (++g_rotation_misses >= 2) {
                g_collect_all = true;
                na::eventlog::Emit("native11_camera_bytes",
                                   "frame=%llu keep=all why=\"twice the camera was found on a frame that kept every upload and the next frame, keeping "
                                   "only last frame's highest-ranked buffers, had no bytes for any range its scene bound: the game binds a different "
                                   "buffer object each frame\" kept_buffers=%zu",
                                   static_cast<unsigned long long>(g_frame), g_cb_latest.size());
            }
        } else if (!collecting && g_frame_found) {
            g_rotation_misses = 0; // the short list held the camera: buffers keep their identity
        }
        g_prev_found_collecting = collecting && g_frame_found;
    }
    // native11/camera-narrow: frames in a row on which the camera came straight from its learned place.
    {
        bool pairs_in_place = true;
        for (const auto& p : g_scene_pairs)
            pairs_in_place = pairs_in_place && (!p.pick.found || (p.key.slot == static_cast<uint64_t>(s.camera_slot) &&
                                                                  p.key.start == g_camera_first && p.key.count == g_camera_num));
        const bool relative = g_camera.camera_relative || camera::IsCameraRelative(g_camera.vp);
        const bool relative_ok = g_camera_narrow_relative.load(std::memory_order_relaxed) && !g_vote_overflow;
        const bool direct = g_frame_found && g_cam_at_learned && g_camera.found && !g_camera.withhold &&
                            (!relative || relative_ok) && pairs_in_place;
        g_narrow_stable = direct ? g_narrow_stable + 1 : 0;
    }
    // native11/camera-derive-standdown: the next frame's votes, from how this frame's camera was found.
    // The model can switch targets without handing the old scene to the renderer.
    if (!CameraTracking() || scene_changed) {
        ResetCameraSearchBudget();
    } else if (g_frame_fired) {
        g_derive_fail_frames = g_split_won ? 0 : g_derive_fail_frames + 1;
        const bool positioned = g_frame_found && g_camera.found && !g_split_won &&
                                !(g_camera.derived_inverse && camera::IsCameraRelative(g_camera.vp));
        const bool stand = g_derive_standdown.load(std::memory_order_relaxed) && positioned &&
                           g_derive_fail_frames >= kDeriveStandDownAfter && !g_rel_learner.armed();
        const bool retry = stand && g_frame % kDeriveRetryEvery == 0;
        g_derive_down_frames += g_derive_down ? 1 : 0;
        g_derive_retries += retry ? 1 : 0;
        g_derive_down = stand && !retry;
        g_derive_retry_next = retry;
        if (++g_derive_window >= 600) {
            static uint32_t said = 0;
            if (said < 2 || said % 30 == 0)
                na::eventlog::Emit("native11_camera_derive", "standdown_on=%d frames=600 stood_down=%llu retries=%llu frames_without_camera=%u why=\"%s\"",
                                   g_derive_standdown.load(std::memory_order_relaxed) ? 1 : 0,
                                   static_cast<unsigned long long>(g_derive_down_frames), static_cast<unsigned long long>(g_derive_retries),
                                   g_derive_fail_frames,
                                   g_derive_standdown.load(std::memory_order_relaxed)
                                       ? "the per-draw derivation of the camera's position from each object's world block stands down after 120 scene frames that gave no camera while another route gives a positioned one; it votes again one frame in 120, after a scene change, and at once when that camera is lost"
                                       : "switched off ([diagnostics] dx11_camera_derive_standdown=0): every scene draw votes");
            ++said;
            g_derive_window = g_derive_down_frames = g_derive_retries = 0;
        }
    }
    g_split_won = false;
    // A held pose can cover a missed read, but the next camera may have moved to a new buffer.
    const bool search_again = scene_changed || (g_frame_fired && !g_frame_found);
    g_frame_fired = g_frame_found = g_frame_no_bytes = g_frame_delivered = false;
    g_frame_delivered_lit = false;
    g_depth_dir.EndFrame(); // the next frame's evidence starts empty; what is proven stays
    SetSceneHanded(false);
    TexturesOnPresent();
    g_collect_camera.store(CameraTracking() && (search_again || !g_camera.found || g_rel_learner.armed() || g_collect_all || g_camera_failures),
                           std::memory_order_relaxed);
    // Retire upload shadows not in the next scene's acquisition set. Draw-time
    // snapshots keep their own ownership until this frame is closed.
    if (g_cb_latest.size() > 512) {
        for (auto it = g_cb_latest.begin(); it != g_cb_latest.end();) {
            bool keep = it->first == s.camera_cb || it->first == g_split_candidate.load(std::memory_order_relaxed);
            for (const auto& candidate : g_cand) keep |= candidate.load() == it->first;
            if (!keep) it = g_cb_latest.erase(it); else ++it;
        }
        ForgetUploadPlaces();
    }
    // VARIANT: native11/camera-narrow ([diagnostics] dx11_camera_narrow, on)
    // Once the camera has come straight from its learned place for kNarrowAfter frames in a row, the next frame keeps
    // the uploads of that buffer only. That is all the search reads on such a frame: the learned place is looked at
    // first, and the other ranges only on its wider look (every 60th frame, or when the camera was lost or withheld),
    // and those frames keep every candidate as before. Any frame that does not find the camera there ends the
    // narrowing for the next frame. The split camera's buffer stays a candidate on its own (IsCandidate).
    {
        const bool discover_next = !g_camera.found || g_camera.withhold || g_frame % 60 == 0;
        const bool narrow = g_camera_narrow.load(std::memory_order_relaxed) && CameraTracking() && s.camera_cb &&
                            !g_collect_camera.load(std::memory_order_relaxed) && !discover_next &&
                            g_narrow_stable >= kNarrowAfter && !g_rel_learner.armed() && !g_collect_all &&
                            !(g_cam_twin_look && g_frame >= g_twin_wait_until) && // the next search looks across ranges
                            !g_derive_retry_next; // the stood-down votes try again: their buffers are needed
        if (narrow) {
            // A relative camera's next frame still needs what its layout votes read (none for a positioned camera).
            for (size_t i = 1; i < kMaxCandidates + 1; ++i) {
                const Id id = g_cand[i].load();
                if (!id || std::find(g_vote_buffers.begin(), g_vote_buffers.end(), id) == g_vote_buffers.end()) g_cand[i].store(0);
            }
            ++g_narrow_frames;
            if (g_camera.camera_relative || camera::IsCameraRelative(g_camera.vp)) ++g_narrow_relative_frames;
        } else if (CameraTracking()) {
            ++g_wide_frames;
        }
        if (g_narrow_frames + g_wide_frames >= 600) {
            static uint32_t said = 0;
            if (said < 2 || said % 30 == 0)
                na::eventlog::Emit("native11_camera_narrow", "on=%d frames=600 narrow=%llu wide=%llu stable_frames=%u "
                                   "by_form{positioned=%llu relative=%llu} relative_on=%d vote_buffers_kept=%zu vote_overflow=%d why=\"%s\"",
                                   g_camera_narrow.load(std::memory_order_relaxed) ? 1 : 0,
                                   static_cast<unsigned long long>(g_narrow_frames), static_cast<unsigned long long>(g_wide_frames),
                                   g_narrow_stable,
                                   static_cast<unsigned long long>(g_narrow_frames - g_narrow_relative_frames),
                                   static_cast<unsigned long long>(g_narrow_relative_frames),
                                   g_camera_narrow_relative.load(std::memory_order_relaxed) ? 1 : 0,
                                   static_cast<size_t>(std::count_if(g_vote_buffers.begin(), g_vote_buffers.end(), [](Id id) { return id != 0; })),
                                   g_vote_overflow ? 1 : 0,
                                   g_camera_narrow.load(std::memory_order_relaxed)
                                       ? "a narrow frame keeps only the learned camera buffer's uploads; wide frames (the search's wider look every 60th frame, a lost, withheld or newly placed camera) keep every candidate"
                                       : "switched off ([diagnostics] dx11_camera_narrow=0): every frame keeps every candidate");
            ++said;
            g_narrow_frames = g_wide_frames = g_narrow_relative_frames = 0;
        }
    }
    g_sel_color.store(s.color, std::memory_order_relaxed);
    g_sel_layer.store(g_model.Layer(), std::memory_order_relaxed);
    g_sel_depth2.store(g_model.SecondDepth(), std::memory_order_relaxed);
    {
        const auto& watch = g_model.Watch();
        for (size_t i = 0; i < kWatch; ++i) g_watch[i].store(i < watch.size() ? watch[i] : 0, std::memory_order_relaxed);
        // WHY log: which target is the picture and by which rule, whenever that changes.
        const auto& note = g_model.LastChoice();
        static uint64_t last_signature = ~uint64_t{0};
        static uint32_t logged = 0;
        const uint64_t signature = (s.color * 1099511628211ull) ^ (note.most_drawn << 1) ^ (note.picture * 31) ^
                                   static_cast<uint64_t>(note.rule) ^ (reinterpret_cast<uintptr_t>(note.why) << 3);
        const bool report_selection = signature != last_signature && logged < 300 && !note.candidates.empty();
        const bool report_unselected = !s.valid() && !g_model.LastFlow().empty() && (g_frame % 120 == 1);
        if (report_selection || report_unselected) {
            char list[2400] = "";
            int at = 0;
            for (const auto& n : note.candidates) {
                if (at >= static_cast<int>(sizeof list) - 200) break;
                at += std::snprintf(list + at, sizeof list - static_cast<size_t>(at), " [%s%s fmt=%u draws=%llu multi=%llu first=%llu last=%llu first_read=%llu read_after=%llu last_read=%llu float=%d same_size=%d]",
                                    n.id == s.color ? "SELECTED " : "", n.id == note.picture ? "picture" : n.id == note.most_drawn ? "most-drawn" : "other",
                                    n.format, static_cast<unsigned long long>(n.draws), static_cast<unsigned long long>(n.multi_target_draws),
                                    static_cast<unsigned long long>(n.first_draw), static_cast<unsigned long long>(n.last_draw),
                                    static_cast<unsigned long long>(n.first_read), static_cast<unsigned long long>(n.read_after),
                                    static_cast<unsigned long long>(n.last_read), n.float_colour ? 1 : 0, n.same_size ? 1 : 0);
            }
            if (report_selection) {
                last_signature = signature;
                ++logged;
                na::eventlog::Emit("native11_scene", "frame=%llu rule=%s layered=%d why=\"%s\" candidates:%s",
                    static_cast<unsigned long long>(g_frame),
                    note.rule != FrameModel::PictureRule::AfterLayers ? "most-drawn" : note.second_depth ? "after-layers-second-depth" : "after-layers",
                    g_model.Layered() ? 1 : 0, note.why, list);
            }
            // WHY log: the order of that frame, so a renderer we have not met shows where its picture
            // is finished. Runs of draws into one target (d) and the reads we watch (r), in order;
            // #id tells two targets of the same format apart; z#id is the depth buffer bound.
            static uint32_t flows = 0, unselected_flows = 0;
            if ((report_selection && flows < 16) || (report_unselected && unselected_flows < 12)) {
                if (report_unselected) ++unselected_flows;
                else ++flows;
                // A long frame goes out as several lines (part=1, 2, ...): one event line holds about 4,000 characters.
                char flow[3600] = "";
                int fa = 0;
                unsigned part = 1;
                const auto emit = [&] {
                    na::eventlog::Emit("native11_flow", "frame=%llu steps=%u dropped=%u part=%u:%s", static_cast<unsigned long long>(g_frame),
                                       static_cast<unsigned>(g_model.LastFlow().size()), g_model.LastFlowDropped(), part++, flow);
                    fa = 0;
                    flow[0] = 0;
                };
                for (const auto& f : g_model.LastFlow()) {
                    if (fa >= static_cast<int>(sizeof flow) - 184) emit();
                    ResourceInfo ri{};
                    g_model.InfoOf(f.target, ri);
                    const unsigned tag = static_cast<unsigned>((f.target >> 4) & 0xfff);
                    const char* role = f.target == s.color ? "PICTURE" : f.target == g_backbuffer ? "screen" : f.target == note.most_drawn ? "most-drawn" : "";
                    if (f.read)
                        fa += std::snprintf(flow + fa, sizeof flow - fa, " [r #%03x fmt=%u %s]", tag, ri.format, role);
                    else
                    {
                        char z[64] = "no-depth";
                        if (f.depth) {
                            ResourceInfo depth_info{};
                            g_model.InfoOf(f.depth, depth_info);
                            std::snprintf(z, sizeof z, "z#%03x%s(%ux%u,s=%u)", static_cast<unsigned>((f.depth >> 4) & 0xfff),
                                f.depth == s.depth ? "=scene" : f.depth == note.second_depth ? "=second" : "",
                                depth_info.width, depth_info.height, depth_info.samples);
                        }
                        // v= all the run's vertices: a few per draw is a full-screen pass, many is geometry.
                        fa += std::snprintf(flow + fa, sizeof flow - fa, " [d #%03x fmt=%u %ux%u %s n=%u multi=%u tested=%u v=%llu %s]", tag, ri.format,
                                            ri.width, ri.height, z, f.draws, f.multi, f.tested, static_cast<unsigned long long>(f.vertices), role);
                    }
                }
                if (fa || part == 1) emit();
            }
        }
    }
    g_scene_vp_x = g_scene_vp_y = g_scene_vp_w = g_scene_vp_h = 0;
    // Next frame's jitter: the backend's sample, written into the main camera's uploads.
    g_jitter_written = false;
    // A request covers exactly the frame that starts here: without a new one (a missed or failed
    // evaluation), the next frame's camera is the game's own, unjittered.
    const bool region_ready = !s.screen_region || g_screen.Verified(s.color, s.depth);
    g_jitter_active = region_ready && g_jitter_requested && g_camera.found && CameraTracking() &&
                      !g_taa_shift.WantQuiet(g_taa_frame + 1); // the game's own shift is being measured without ours
    g_jitter = neural_alias::JitterSample{g_next_jitter[0], g_next_jitter[1]};
    // Viewport route: the same one-frame request, applied on the scene draws of the frame starting here.
    const uint32_t jittered_draws = g_vpj_frame_draws;
    g_vpj_frame_draws = 0;
    g_vpj_unshifted.fetch_add(g_vpj_frame_unshifted, std::memory_order_relaxed);
    g_vpj_frame_unshifted = 0;
    g_vpj_frame_shifted_vertices = g_vpj_frame_still_vertices = 0;
    g_vpj_frame_still_meshes = g_vpj_frame_still_untested = g_vpj_frame_shader_depth = g_vpj_frame_still_moved = 0;
    g_vpj_frame_overlay_moved = 0;
    for (uint8_t sc = 0; sc < kStillClasses; ++sc) {
        const int cls = CoverageClassOf(sc);
        if (cls >= 0 && g_vpj_frame_still_by[sc]) g_cov_left_total[cls].fetch_add(g_vpj_frame_still_by[sc], std::memory_order_relaxed);
    }
    for (auto& n : g_vpj_frame_still_by) n = 0;
    if (const uint32_t side = g_side_frame_left.exchange(0, std::memory_order_relaxed)) {
        g_cov_left_total[unsigned(na::referee::LeftClass::DepthReaderRealDepth)].fetch_add(side, std::memory_order_relaxed);
        g_cov_left_total[unsigned(na::referee::LeftClass::DepthReaderOnSample)].fetch_add(side, std::memory_order_relaxed);
    }
    {   // once a minute, one frame's draws left off the jitter are named in the log (native11_left_draw)
        const uint64_t tick = GetTickCount64();
        const bool name = tick - g_left_name_at.load(std::memory_order_relaxed) >= 60000;
        if (name) g_left_name_at.store(tick, std::memory_order_relaxed);
        g_left_name_frame.store(name, std::memory_order_relaxed);
        g_left_named = 0;
        static uint64_t frames = 0;
        if (!g_cal_tsc0.load(std::memory_order_relaxed)) {
            LARGE_INTEGER q{};
            QueryPerformanceCounter(&q);
            g_cal_qpc0.store(uint64_t(q.QuadPart));
            g_cal_tsc0.store(__rdtsc());
        }
        const bool timed = (++frames & 7) == 0;
        g_time_frame.store(timed, std::memory_order_relaxed);
        g_call_frame.store(timed, std::memory_order_relaxed);
        if (timed) g_timed_frames.fetch_add(1, std::memory_order_relaxed);
    }
    g_vpj_executed.Clear();
    g_vpj_last_frame_draws.store(jittered_draws, std::memory_order_relaxed);
    {   // said on the first frame that has one, then every 3000 frames: how many such passes a frame holds
        static uint64_t told = 0, told_frame = 0;
        const uint64_t n = g_vpj_screen_pass_still.load(std::memory_order_relaxed);
        if (n != told && (!told || g_frame >= told_frame + 3000)) {
            na::eventlog::Emit("native11_jitter", "depth-tested screen passes left on the game's grid: %llu since the last line (%llu in all) by frame %llu; "
                               "they read the scene's pictures pixel for pixel and are shaded per pixel",
                               static_cast<unsigned long long>(n - told), static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_frame));
            told = n; told_frame = g_frame;
        }
    }
    {   // VARIANT: referee/depth-reading-screen-pass: said on the first frame that has one, then every 3000 frames
        static uint64_t told = 0, told_frame = 0;
        const uint64_t n = g_side_readers.load(std::memory_order_relaxed);
        if (n != told && (!told || g_frame >= told_frame + 3000)) {
            na::eventlog::Emit("native11_depth_reader",
                "frame=%llu readers=%llu copy_backs=%llu given_real_depth=%llu moved_onto_sample=%llu (all since start) why=\"full-screen passes "
                "that read the scene depth onto a side picture with no depth tested, and the passes that copy it back: the Referee's "
                "classes depth_reader_real_depth and depth_reader_on_sample try them when edges ignore the jitter\"",
                static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(g_side_copy_backs.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_side_real_depth.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_side_on_sample.load(std::memory_order_relaxed)));
            told = n; told_frame = g_frame;
        }
    }
    if (jittered_draws) g_vpj_frames.fetch_add(1, std::memory_order_relaxed);
    WorldRouteFrame(g_frame - 1);
    for (auto& entry : g_ctx) {
        auto& x = *entry.second;
        if (!x.world) continue;
        x.world->proof_current.store(g_screen.KnowsProof(x.world->proof), std::memory_order_relaxed);
        if (!g_world_level.load() || x.world->color != s.color || x.world->depth != s.depth) x.world.reset();
    }
    g_sel_depth.store(s.depth, std::memory_order_relaxed);
    const Id permitted_depth = g_depth_permitted.load(std::memory_order_relaxed);
    if (s.depth && permitted_depth && s.depth != permitted_depth)
        RetireDepthPermit("the scene selected a different depth picture; its uncorrected view is used until it qualifies", s.depth);
    g_sel_depth_w.store(s.depth_info.width, std::memory_order_relaxed);
    g_sel_depth_h.store(s.depth_info.height, std::memory_order_relaxed);
    uint64_t sample = 0;
    if (region_ready && g_vpj_route.load(std::memory_order_relaxed) && g_jitter_requested && s.valid() &&
        !g_taa_shift.numbers.Measuring(g_taa_frame + 1) && // the game's own shift is being measured without ours
        (g_next_jitter[0] != 0.f || g_next_jitter[1] != 0.f)) {
        std::memcpy(&sample, g_next_jitter, sizeof(sample));
        g_vpj_border.store(g_next_border, std::memory_order_relaxed);
    }
    g_vpj_sample.store(sample, std::memory_order_release);
    PainterFrame(sample != 0);
    CensusFrame(sample != 0);
    SplitFrame(game, s.valid());
    g_jitter_requested = false;
    const bool coarse = g_coarse.load(std::memory_order_relaxed) != 0;
    g_coarse_open.store(coarse, std::memory_order_relaxed); // the next frame's scene may be shaded in blocks
    if (coarse) g_coarse_frames.fetch_add(1, std::memory_order_relaxed);
    RestAtPresent();
    return true;
}

HRESULT STDMETHODCALLTYPE Present_d(IDXGISwapChain* s, UINT sync, UINT flags)
{
    const bool outer = !t_in_present;
    PresentReceipt receipt{};
    const bool observed = outer && !(flags & DXGI_PRESENT_TEST) && OnPresent(s, &receipt);
    t_in_present = true;
    const na::present::ScreenSyncScope ours(s, sync, flags); // our own V-Sync (fg/our-own-screen-sync)
    HRESULT hr;
    if (outer) { PresentTimer timer; hr = g_present(s, ours.sync, ours.flags); }
    else hr = g_present(s, ours.sync, ours.flags);
    if (observed) ObservePresentResult(s, receipt.ordinal, hr == S_OK && !(flags & DXGI_PRESENT_DO_NOT_SEQUENCE));
    if (outer) t_in_present = false;
    return hr;
}
HRESULT STDMETHODCALLTYPE Present1_d(IDXGISwapChain1* s, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p)
{
    const bool outer = !t_in_present;
    PresentReceipt receipt{};
    const bool observed = outer && !(flags & DXGI_PRESENT_TEST) && OnPresent(s, &receipt);
    t_in_present = true;
    const na::present::ScreenSyncScope ours(s, sync, flags); // our own V-Sync (fg/our-own-screen-sync)
    HRESULT hr;
    if (outer) { PresentTimer timer; hr = g_present1(s, ours.sync, ours.flags, p); }
    else hr = g_present1(s, ours.sync, ours.flags, p);
    if (observed) ObservePresentResult(s, receipt.ordinal, hr == S_OK && !(flags & DXGI_PRESENT_DO_NOT_SEQUENCE) &&
        (!p || (!p->DirtyRectsCount && !p->pScrollRect)));
    if (outer) t_in_present = false;
    return hr;
}
HRESULT STDMETHODCALLTYPE ResizeBuffers_d(IDXGISwapChain* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags)
{
    BeforeResize(s);
    const HRESULT hr = g_resize(s, n, w, h, f, flags);
    AfterResize(s, hr);
    return hr;
}

void ReleaseResizeInputs(IDXGISwapChain* s)
{
    std::lock_guard<ModelMutex> l(g_mu);
    if (s == g_swap) {
        g_screen.ResetPlacement();
        g_post_screen.ResetPlacement();
        g_placement.ClearPresentation();
        g_lit.Clear();
        g_recovery.Clear();
        g_lit_peer.store(0, std::memory_order_relaxed);
        g_adaptive_scene.store(false, std::memory_order_relaxed);
        for (auto& entry : g_ctx) {
            FinishWorld(entry.first, entry.second.get());
            entry.second->world.reset();
            entry.second->world_frame = ~uint64_t{0};
        }
        // Release everything that could hold a back buffer, or ResizeBuffers fails.
        g_color_ref.Reset();
        g_depth_ref.Reset();
        g_backbuffer = 0;
        g_model.Forget(g_model.Current().color); // the scene targets are usually recreated with the new size
        RestartSceneCameraSearch(); // collect the replacement's first uploads, even during optional backoff
        g_split_draw = {};
        g_split_votes.clear();
        g_sel_color.store(0);
        g_sel_layer.store(0);
        for (auto& w : g_watch) w.store(0);
        g_sel_depth.store(0);
        g_sel_depth2.store(0);
        g_vpj_sample.store(0);
    }
}
void UpdateResizeExtent(IDXGISwapChain* s, long result)
{
    const auto screen = GameScreen(s); // before g_mu, as in OnPresent
    std::lock_guard<ModelMutex> l(g_mu);
    if (s == g_swap) {
        ObserveBackbuffer(s);
        if (FAILED(result)) return;
        g_model.SetSwapChainSize(screen.first, screen.second);
    }
}

// ---------------------------------------------------------------- install
LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

bool HookCtx(ID3D11DeviceContext* ctx, int set, bool deferred)
{
    Originals& o = g_o[set];
    struct H { uint32_t slot; void* detour; void** out; };
    std::vector<H> hooks = {
        {kVSSetConstantBuffers, reinterpret_cast<void*>(&VSSetConstantBuffers_d), reinterpret_cast<void**>(&o.vs_cb)},
        {kPSSetConstantBuffers, reinterpret_cast<void*>(&PSSetConstantBuffers_d), reinterpret_cast<void**>(&o.ps_cb)},
        {kPSSetShader, reinterpret_cast<void*>(&PSSetShader_d), reinterpret_cast<void**>(&o.ps_shader)},
        {kPSSetShaderResources, reinterpret_cast<void*>(&PSSetShaderResources_d), reinterpret_cast<void**>(&o.ps_srv)},
        {kCSSetShaderResources, reinterpret_cast<void*>(&CSSetShaderResources_d), reinterpret_cast<void**>(&o.cs_srv)},
        {kVSSetShaderResources, reinterpret_cast<void*>(&VSSetShaderResources_d), reinterpret_cast<void**>(&o.vs_srv)},
        {kDrawIndexed, reinterpret_cast<void*>(&DrawIndexed_d), reinterpret_cast<void**>(&o.draw_indexed)},
        {kDraw, reinterpret_cast<void*>(&Draw_d), reinterpret_cast<void**>(&o.draw)},
        {kDrawIndexedInstanced, reinterpret_cast<void*>(&DrawIndexedInstanced_d), reinterpret_cast<void**>(&o.draw_indexed_instanced)},
        {kDrawInstanced, reinterpret_cast<void*>(&DrawInstanced_d), reinterpret_cast<void**>(&o.draw_instanced)},
        {kDrawIndexedInstancedIndirect, reinterpret_cast<void*>(&DrawIndexedInstancedIndirect_d), reinterpret_cast<void**>(&o.draw_indexed_indirect)},
        {kDrawInstancedIndirect, reinterpret_cast<void*>(&DrawInstancedIndirect_d), reinterpret_cast<void**>(&o.draw_indirect)},
        {kDrawAuto, reinterpret_cast<void*>(&DrawAuto_d), reinterpret_cast<void**>(&o.draw_auto)},
        {kDispatch, reinterpret_cast<void*>(&Dispatch_d), reinterpret_cast<void**>(&o.dispatch)},
        {kDispatchIndirect, reinterpret_cast<void*>(&DispatchIndirect_d), reinterpret_cast<void**>(&o.dispatch_indirect)},
        {kBegin, reinterpret_cast<void*>(&Begin_d), reinterpret_cast<void**>(&o.begin)},
        {kEnd, reinterpret_cast<void*>(&End_d), reinterpret_cast<void**>(&o.end)},
        {kGetData, reinterpret_cast<void*>(&GetData_d), reinterpret_cast<void**>(&o.get_data)},
        {kMap, reinterpret_cast<void*>(&Map_d), reinterpret_cast<void**>(&o.map)},
        {kUnmap, reinterpret_cast<void*>(&Unmap_d), reinterpret_cast<void**>(&o.unmap)},
        {kOMSetRenderTargets, reinterpret_cast<void*>(&OMSetRenderTargets_d), reinterpret_cast<void**>(&o.om_rt)},
        {kOMSetRenderTargetsAndUAVs, reinterpret_cast<void*>(&OMSetRenderTargetsAndUAVs_d), reinterpret_cast<void**>(&o.om_rt_uav)},
        {kOMSetDepthStencilState, reinterpret_cast<void*>(&OMSetDepthStencilState_d), reinterpret_cast<void**>(&o.om_dss)},
        {kRSSetViewports, reinterpret_cast<void*>(&RSSetViewports_d), reinterpret_cast<void**>(&o.rs_vp)},
        {kOMGetRenderTargets, reinterpret_cast<void*>(&OMGetRenderTargets_d), reinterpret_cast<void**>(&o.om_get_rt)},
        {kOMGetRenderTargetsAndUAVs, reinterpret_cast<void*>(&OMGetRenderTargetsAndUAVs_d), reinterpret_cast<void**>(&o.om_get_rt_uav)},
        {kOMSetBlendState, reinterpret_cast<void*>(&OMSetBlendState_d), reinterpret_cast<void**>(&o.om_blend)},
        {kOMGetBlendState, reinterpret_cast<void*>(&OMGetBlendState_d), reinterpret_cast<void**>(&o.om_get_blend)},
        {kRSSetState, reinterpret_cast<void*>(&RSSetState_d), reinterpret_cast<void**>(&o.rs_state)},
        {kRSGetState, reinterpret_cast<void*>(&RSGetState_d), reinterpret_cast<void**>(&o.rs_get_state)},
        {kRSGetViewports, reinterpret_cast<void*>(&RSGetViewports_d), reinterpret_cast<void**>(&o.rs_get_vp)},
        {kCopySubresourceRegion, reinterpret_cast<void*>(&CopySubresourceRegion_d), reinterpret_cast<void**>(&o.copy_region)},
        {kCopyResource, reinterpret_cast<void*>(&CopyResource_d), reinterpret_cast<void**>(&o.copy_resource)},
        {kUpdateSubresource, reinterpret_cast<void*>(&UpdateSubresource_d), reinterpret_cast<void**>(&o.update)},
        {kClearUavUint, reinterpret_cast<void*>(&ClearUavUint_d), reinterpret_cast<void**>(&o.clear_uav_uint)},
        {kClearUavFloat, reinterpret_cast<void*>(&ClearUavFloat_d), reinterpret_cast<void**>(&o.clear_uav_float)},
        {kClearRenderTargetView, reinterpret_cast<void*>(&ClearRenderTargetView_d), reinterpret_cast<void**>(&o.clear_rtv)},
        {kClearDepthStencilView, reinterpret_cast<void*>(&ClearDepthStencilView_d), reinterpret_cast<void**>(&o.clear_dsv)},
        {kResolveSubresource, reinterpret_cast<void*>(&ResolveSubresource_d), reinterpret_cast<void**>(&o.resolve)},
        {kClearState, reinterpret_cast<void*>(&ClearState_d), reinterpret_cast<void**>(&o.clear_state)},
        {kGSSetShader, reinterpret_cast<void*>(&GSSetShader_d), reinterpret_cast<void**>(&o.gs_shader)},
        {kHSSetShader, reinterpret_cast<void*>(&HSSetShader_d), reinterpret_cast<void**>(&o.hs_shader)},
        {kDSSetShader, reinterpret_cast<void*>(&DSSetShader_d), reinterpret_cast<void**>(&o.ds_shader)},
        {kSOSetTargets, reinterpret_cast<void*>(&SOSetTargets_d), reinterpret_cast<void**>(&o.so_targets)},
        {kSetPredication, reinterpret_cast<void*>(&SetPredication_d), reinterpret_cast<void**>(&o.predication)},
    };
    if (deferred) hooks.push_back({kFinishCommandList, reinterpret_cast<void*>(&FinishCommandList_d), reinterpret_cast<void**>(&o.finish)});
    else hooks.push_back({kExecuteCommandList, reinterpret_cast<void*>(&ExecuteCommandList_d), reinterpret_cast<void**>(&o.execute)});
    ComPtr<ID3D11DeviceContext1> c1;
    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) {
        hooks.push_back({kCopyRegion1, reinterpret_cast<void*>(&CopyRegion1_d), reinterpret_cast<void**>(&o.copy1)});
        hooks.push_back({kDiscardResource, reinterpret_cast<void*>(&DiscardResource_d), reinterpret_cast<void**>(&o.discard_resource)});
        hooks.push_back({kDiscardView, reinterpret_cast<void*>(&DiscardView_d), reinterpret_cast<void**>(&o.discard_view)});
        hooks.push_back({kDiscardView1, reinterpret_cast<void*>(&DiscardView1_d), reinterpret_cast<void**>(&o.discard_view1)});
        hooks.push_back({kClearView, reinterpret_cast<void*>(&ClearView_d), reinterpret_cast<void**>(&o.clear_view)});
        hooks.push_back({kSwapContextState, reinterpret_cast<void*>(&SwapState_d), reinterpret_cast<void**>(&o.swap_state)});
        hooks.push_back({kUpdateSubresource1, reinterpret_cast<void*>(&UpdateSubresource1_d), reinterpret_cast<void**>(&o.update1)});
        hooks.push_back({kVSSetConstantBuffers1, reinterpret_cast<void*>(&VSSetConstantBuffers1_d), reinterpret_cast<void**>(&o.vs_cb1)});
        hooks.push_back({kPSSetConstantBuffers1, reinterpret_cast<void*>(&PSSetConstantBuffers1_d), reinterpret_cast<void**>(&o.ps_cb1)});
    }
    for (const H& h : hooks)
        if (!na::hooking::PrepareVTableSlot(ctx, h.slot, h.detour, h.out)) return false;
    return true;
}

bool InstallHooks(bool host_owns_present)
{
    if (!na::hooking::Initialize()) return SetReason("The hooking core failed to initialise."), false;
    // A private device and swap chain, only to reach d3d11.dll's and dxgi.dll's functions.
    WNDCLASSW wc{};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"NeuralAliasNative11Probe";
    RegisterClassW(&wc);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return SetReason("Could not create the probe window."), false;
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = wnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> imm;
    ComPtr<IDXGISwapChain> swap;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &imm);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &imm);
    if (FAILED(hr)) {
        DestroyWindow(wnd);
        return SetReason("Could not create the probe DX11 device."), false;
    }
    ComPtr<ID3D11DeviceContext> def;
    dev->CreateDeferredContext(0, &def);
    ComPtr<IDXGISwapChain1> swap1;
    swap.As(&swap1);
    bool ok = na::hooking::BeginInstallWait("native11");
    ok = ok && na::hooking::PrepareVTableSlot(dev.Get(), kCreatePixelShader, reinterpret_cast<void*>(&CreatePixelShader_d), reinterpret_cast<void**>(&g_create_ps));
    ok = ok && HookCtx(imm.Get(), 0, false);
    ok = ok && (!def || HookCtx(def.Get(), 1, true));
    if (!host_owns_present) {
        ok = ok && na::hooking::PrepareVTableSlot(swap.Get(), kPresent, reinterpret_cast<void*>(&Present_d), reinterpret_cast<void**>(&g_present));
        ok = ok && na::hooking::PrepareVTableSlot(swap.Get(), kResizeBuffers, reinterpret_cast<void*>(&ResizeBuffers_d), reinterpret_cast<void**>(&g_resize));
        ok = ok && (!swap1 || na::hooking::PrepareVTableSlot(swap1.Get(), kPresent1, reinterpret_cast<void*>(&Present1_d), reinterpret_cast<void**>(&g_present1)));
    }
    if (ok) ok = na::hooking::CommitInstall();
    else na::hooking::AbandonInstall();
    if (!def) g_o[1] = g_o[0];
    swap.Reset();
    def.Reset();
    imm.Reset();
    dev.Reset();
    DestroyWindow(wnd);
    if (!ok) SetReason("Installing the DX11 hooks failed.");
    return ok;
}

} // namespace

bool PrepareWorldRaster(void* context, const SceneFrame& f, uint32_t level, uint32_t w, uint32_t h)
{
    if (f.world_level) return false; // already small
    const auto hold = [](WorldHold why) { g_world_frame_hold.store(uint8_t(why), std::memory_order_relaxed); return false; };
    if (!level || !w || !h) return hold(WorldHold::NoRenderSize);
    if (!f.screen_proof || !f.scaled_reader.target) return hold(WorldHold::Reader);
    std::lock_guard<ModelMutex> lock(g_mu);
    auto it = g_ctx.find(static_cast<ID3D11DeviceContext*>(context));
    if (it == g_ctx.end() || !g_swap || level != g_world_level.load()) return hold(WorldHold::Preparing);
    if (f.screen_proof != g_screen.Proof()) return hold(WorldHold::Reader);
    if (f.color.resource == g_backbuffer) return hold(WorldHold::OnScreen);
    if (!g_model.IsDisplayExtent(g_model.Current().color_info)) return hold(WorldHold::OtherSize);
    if (f.color.active_x || f.color.active_y || f.depth.active_x || f.depth.active_y ||
        f.color.width != f.color.active_w || f.color.height != f.color.active_h ||
        f.depth.width != f.color.width || f.depth.height != f.color.height || f.color.mip || f.depth.mip ||
        f.color.array_slice || f.depth.array_slice || w >= f.color.width || h >= f.color.height) return hold(WorldHold::PictureKind);
    auto& x = *it->second;
    auto job = x.world;
    if (job && job->level == level && job->proof == f.screen_proof &&
        job->color == f.color.resource && job->depth == f.depth.resource && job->width == w && job->height == h) {
        return !job->refused.load(std::memory_order_acquire);
    }
    ComPtr<ID3D11Resource> color = static_cast<ID3D11Resource*>(f.color.d3d11_resource);
    ComPtr<ID3D11Resource> depth = static_cast<ID3D11Resource*>(f.depth.d3d11_resource);
    job = std::make_shared<Ctx::WorldJob>();
    D3D11_TEXTURE2D_DESC color_desc{};
    static_cast<ID3D11Texture2D*>(color.Get())->GetDesc(&color_desc);
    // VARIANT: world/raster-uav-colour
    if (color_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
        ComPtr<ID3D11Device> device;
        color->GetDevice(&device);
        job->uav_slots = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
    }
    job->color = f.color.resource; job->depth = f.depth.resource;
    job->color_format = DXGI_FORMAT(f.color.view_format); job->depth_format = DXGI_FORMAT(f.depth.view_format);
    job->last_receipt = f.frame;
    job->proof = f.screen_proof; job->level = level; job->width = w; job->height = h;
    if (!background::Submit([job, color, depth] {
        OwnWorkScope own;
        ComPtr<ID3D11Device> device; color->GetDevice(&device);
        D3D11_RENDER_TARGET_VIEW_DESC cv{}; cv.Format = job->color_format; cv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{}; dv.Format = job->depth_format; dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11DepthStencilView> dsv;
        const HRESULT colour_view = device->CreateRenderTargetView(color.Get(), &cv, &rtv);
        const HRESULT depth_view = SUCCEEDED(colour_view) ? device->CreateDepthStencilView(depth.Get(), &dv, &dsv) : E_FAIL;
        const bool pictures = SUCCEEDED(colour_view) && SUCCEEDED(depth_view) && job->raster.Prepare(rtv.Get(), dsv.Get(), job->width, job->height);
        // Without the Referee's eye nothing drawn small could be judged: no eye, no small world.
        const bool ok = pictures && job->probe.Prepare(device.Get(), job->raster.Color(), job->color_format);
        ComPtr<ID3D11Texture2D> native_color;
        if (ok && SUCCEEDED(color.As(&native_color))) {
            job->trial_color.Prepare(rtv.Get(), job->raster.native_width, job->raster.native_height,
                                     job->width, job->height, job->raster.Color());
            D3D11_TEXTURE2D_DESC post{};
            native_color->GetDesc(&post);
            post.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            post.MiscFlags = post.CPUAccessFlags = 0;
            post.Usage = D3D11_USAGE_DEFAULT;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = cv.Format;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateTexture2D(&post, nullptr, &job->private_post)) ||
                FAILED(device->CreateRenderTargetView(job->private_post.Get(), &cv, &job->private_post_target)) ||
                FAILED(device->CreateShaderResourceView(job->private_post.Get(), &sv, &job->private_post_view))) {
                job->private_post_target.Reset();
                job->private_post_view.Reset();
                job->private_post.Reset();
            }
        }
        job->ready.store(ok, std::memory_order_release);
        job->refused.store(!ok, std::memory_order_release);
        const char* why = ok ? "" : FAILED(colour_view) ? "a view of the game's colour picture could not be made" :
            FAILED(depth_view) ? "a view of the game's depth picture could not be made" :
            !pictures ? job->raster.Refusal() : "the Referee's reading copy could not be made";
        na::eventlog::Emit("native11_world_raster", "level=%u prepared=%d pictures=%d render=%ux%u why=\"%s\" asked{colour_view_format=%u depth_view_format=%u colour_view_hr=0x%08x depth_view_hr=0x%08x} %s variant=%s",
                           job->level, int(ok), int(pictures), job->width, job->height, why, unsigned(job->color_format), unsigned(job->depth_format),
                           unsigned(colour_view), unsigned(depth_view), job->raster.Description(), job->uav_slots ? "world/raster-uav-colour" : "plain");
    })) return hold(WorldHold::Preparing);
    FinishWorld(it->first, &x);
    x.world_inputs.scanned = false;
    x.world_inputs_seen.clear();
    x.world_inputs_new = false;
    x.world = std::move(job);
    x.pristine_color = x.pristine_depth = false;
    x.world_frame = x.world_small_frame = x.world_color_clear = x.world_depth_clear = ~uint64_t{0};
    return true;
}

void NoteWorldHold(WorldHold why) { g_world_frame_hold.store(uint8_t(why), std::memory_order_relaxed); }

const char* WorldHoldText(WorldHold why)
{
    switch (why) {
    case WorldHold::None: return "";
    case WorldHold::Preparing: return "the smaller pictures are being prepared and the game's draws are being counted";
    case WorldHold::HelperProgram: return "DLSS runs in the separate 64-bit helper program for this 32-bit game, which cannot take a smaller picture yet";
    case WorldHold::NoRenderSize: return "DLSS gave no render size for this level";
    case WorldHold::Reader: return "the draw that puts the game's 3D picture on screen has not been proven yet";
    case WorldHold::OnScreen: return "the game draws its 3D picture straight onto the screen, with no later step to hand the full-size picture to";
    case WorldHold::OtherSize: return "the game's 3D picture is not the size of the screen (the game is already scaling it itself)";
    case WorldHold::PictureKind: return "the game's 3D picture is of a kind that has no small twin (several samples per pixel, part of a larger picture, or an unusual depth format)";
    case WorldHold::NoWorldDraws: return "no draw into the game's 3D picture was seen on its main drawing context";
    case WorldHold::RecordedLists: return "the game records its 3D drawing on other threads and plays it back, which cannot be redirected yet";
    case WorldHold::SeveralTargets: return "the game's 3D draws use a render target or depth attachment without a compatible small picture";
    case WorldHold::Viewports: return "the game's 3D draws use several viewports at once";
    case WorldHold::Uavs: return "the game's 3D draws write through unordered-access views";
    case WorldHold::Predicated: return "the game's 3D draws are predicated on earlier visibility results";
    case WorldHold::FullSizeInput: return "a 3D draw reads a full-size picture that cannot be made small";
    case WorldHold::Interleaved: return "too many draws that must stay full size (visibility queries, other pictures) sit between the game's 3D draws";
    case WorldHold::PictureCheck: return "the Referee saw a wrong picture with every way of drawing this game's 3D picture small";
    case WorldHold::Uncompared: return "waiting for comparable pictures before drawing the 3D world small";
    case WorldHold::Evaluator: return "DLSS refused the smaller picture three times";
    case WorldHold::Shelved: return "drawing the 3D world small is switched off; the levels are shown by the shaders method";
    default: return "?";
    }
}
bool TaaRouteStatus(char* out, size_t n, bool* offered)
{
    na::taa::RouteStatus s;
    {
        std::lock_guard<std::mutex> l(g_taa_status_m);
        s = g_taa_status;
    }
    if (offered) *offered = s.offered;
    // Under the game's TAA, DLAA's picture is sharpened as always; in its place or over it, it is the game's history.
    return na::taa::RouteStatusText(out, n, s) && s.way >= na::taa::Way::Cover;
}
TaaSample TaaOwnSample(uint64_t frame, double qx, double qy, uint32_t block_x, uint32_t block_y, float centre_x, float centre_y,
                       bool small_window, bool small_world)
{
    const uint32_t v = g_taa_share.load(std::memory_order_relaxed);
    na::taa::SampleAsk ask;
    ask.way = na::taa::Way(v & 0xff);
    ask.game_shifts = (v >> 8 & 1) != 0;
    ask.finished = (v >> 9 & 1) != 0;
    ask.cycle = v >> 16;
    ask.block[0] = block_x;
    ask.block[1] = block_y;
    ask.small_window = small_window;
    ask.small_world = small_world;
    const double q[2] = {qx, qy};
    na::taa::OwnSample own;
    char text[256];
    text[0] = 0;
    if (ask.way == na::taa::Way::None) own = na::taa::OwnSampleOf(ask, q, nullptr);
    else {
        std::lock_guard<ModelMutex> l(g_mu);
        // `frame` counts presents as g_frame does; the frame being drawn is g_frame there and g_taa_frame + 1 here.
        const uint64_t at = frame >= g_frame ? g_taa_frame + 1 + (frame - g_frame) : 0;
        double next[2];
        own = na::taa::OwnSampleOf(ask, q, g_taa_forecast.Next(at, next) ? next : nullptr);
        g_taa_own = {at, static_cast<float>(own.px[0]) + centre_x, static_cast<float>(own.px[1]) + centre_y, {own.game[0], own.game[1]}, own.fills};
        if (!g_taa_fill.Say(text, sizeof text, ask, own.fills, g_taa_forecast, at)) text[0] = 0;
    }
    if (text[0]) na::eventlog::Emit("taa_sample", "api=dx11 frame=%llu %s", static_cast<unsigned long long>(frame), text);
    return {static_cast<float>(own.px[0]) + centre_x, static_cast<float>(own.px[1]) + centre_y, static_cast<float>(na::taa::FillBorder(ask))};
}

WorldRouteStatus WorldRoute()
{
    std::lock_guard<ModelMutex> lock(g_mu);
    return g_route.status;
}

void SetVisibilityChecksSmall(bool on)
{
    g_world_checks_small.store(on, std::memory_order_relaxed);
}

void SetScreenCheck(bool on, uint32_t discover_scale)
{
    g_world_level.store(on && discover_scale <= 3 ? discover_scale : 0);
    g_discover_scale.store(on && discover_scale, std::memory_order_relaxed);
    g_screen_enabled.store(on, std::memory_order_relaxed);
}

void RejectScreenProof(uint64_t proof)
{
    if (!proof || !g_screen_enabled.load(std::memory_order_relaxed)) return;
    std::lock_guard<ModelMutex> lock(g_mu);
    for (auto& entry : g_ctx)
        if (entry.second->world && entry.second->world->proof == proof)
            entry.second->world->proof_current.store(false, std::memory_order_relaxed);
    if (g_lit.Revoke(proof, g_frame) || g_screen.RejectProof(proof, g_frame))
        na::eventlog::Emit("native11_screen", "candidate=replaced_after_delivery proof=%llu",
                           static_cast<unsigned long long>(proof));
}
void PresentClockBegin()
{
    if (!g_proxy_present_clock.load(std::memory_order_relaxed) || t_present_clock) return;
    const uint64_t t0 = __rdtsc();
    CountPresentStart(t0);
    g_proxy_clock_frames.fetch_add(1, std::memory_order_relaxed);
    t_present_clock = t0;
}
void PresentClockEnd()
{
    if (!t_present_clock) return;
    g_cpu_present_tsc.fetch_add(__rdtsc() - t_present_clock, std::memory_order_relaxed);
    t_present_clock = 0;
}
void SetProxyPresentClock(bool enabled) { g_proxy_present_clock.store(enabled, std::memory_order_relaxed); }
bool ObservePresent(void* swapchain, PresentReceipt* receipt, uint64_t generation)
{
    return OnPresent(static_cast<IDXGISwapChain*>(swapchain), receipt, generation);
}
void ObservePresentResult(void* swapchain, uint64_t ordinal, bool accepted)
{
    if (!g_screen_enabled.load(std::memory_order_relaxed)) return;
    std::lock_guard<ModelMutex> lock(g_mu);
    if (swapchain != g_swap) return;
    if (ordinal == g_world_unqualified_ordinal) {
        g_world_unqualified_ordinal = UINT64_MAX;
        if (accepted) na::referee_ledger::Exposed(na::referee::Control::WorldRoute, 0);
    }
    g_screen.PresentResult(ordinal, accepted);
    g_post_screen.PresentResult(ordinal, accepted);
    g_lit.screen.PresentResult(ordinal, accepted);
}
void BeforeResize(void* swapchain)
{
    if (const auto start = g_resize_start.load(std::memory_order_acquire)) start(); // before g_mu and any release
    ReleaseResizeInputs(static_cast<IDXGISwapChain*>(swapchain));
}
void AfterResize(void* swapchain, long result) { UpdateResizeExtent(static_cast<IDXGISwapChain*>(swapchain), result); }
OwnWorkScope::OwnWorkScope() : was_(t_inside) { t_inside = true; }
OwnWorkScope::~OwnWorkScope() { t_inside = was_; }

void SetParitySignal(ParitySignal seen) { g_parity_signal.store(seen, std::memory_order_relaxed); }
bool Install(void* device, SceneCallback cb, void* user, bool host_owns_present, TrialReader trial_reader)
{
    std::lock_guard<std::mutex> g(g_install_mu);
    {
        std::lock_guard<ModelMutex> l(g_mu);
        g_cb = cb;
        g_cb_user = user;
        g_trial_reader = trial_reader;
    }
    if (device) {
        g_stood_back.store(false, std::memory_order_release);
        ID3D11Device* was = g_device_raw.exchange(static_cast<ID3D11Device*>(device), std::memory_order_acq_rel);
        if (was != device) {
            const uint32_t gen = g_device_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            // WHY log: a game that makes more than one device is named, with what changes for us.
            na::eventlog::Emit("native11_device", "generation=%u first=%d why=\"%s\"", gen, was ? 0 : 1,
                               was ? "the game made another device: it is now the one watched, and every context is asked again whose it is"
                                   : "the game's first device");
        }
    }
    if (g_installed.load()) return true;
    if (!InstallHooks(host_owns_present)) return false;
    g_installed.store(true);
    return true;
}

void StandBack(const char* why)
{
    std::lock_guard<ModelMutex> l(g_mu);
    SetReason(why);
    g_stood_back.store(true, std::memory_order_release);
    na::eventlog::Emit("native11_device", "watched=0 why=\"%s\"", why);
}
bool StoodBack() { return g_stood_back.load(std::memory_order_acquire); }
bool IsGameWork(void* context) { return Get(static_cast<ID3D11DeviceContext*>(context)) != nullptr; }
SamplerShadow* SamplerShadowOf(ID3D11DeviceContext* context)
{
    Ctx* x = Get(context);
    return x ? &x->sampler_shadow : nullptr;
}
PsShadow* TextureShadowOf(ID3D11DeviceContext* c)
{
    Ctx* x = Get(c);
    return x ? &x->ps_shadow : nullptr;
}
bool IsOwnWork() { return t_inside; }
void Uninstall()
{
    // Hooks stay (unhooking under a running game is unsafe); the provider goes idle: no game device,
    // no consumer, nothing held.
    std::lock_guard<std::mutex> g(g_install_mu);
    g_device_raw.store(nullptr, std::memory_order_release);
    std::lock_guard<ModelMutex> l(g_mu);
    g_cb = nullptr;
    g_cb_user = nullptr;
    g_trial_reader = nullptr;
    g_screen = {};
    g_post_screen = {};
    g_placement.ClearPresentation();
    g_lit.Clear();
    g_recovery.Clear();
    g_lit_peer.store(0, std::memory_order_relaxed);
    g_adaptive_scene.store(false, std::memory_order_relaxed);
    g_world_level.store(0);
    g_route = {};
    g_route_levels.Forget();
    g_world_live.store(false);
    g_world_reference.store(false);
    g_world_private.store(false);
    g_world_frame_hold.store(0);
    g_screen_enabled.store(false, std::memory_order_relaxed);
    g_discover_scale.store(false, std::memory_order_relaxed);
    g_was_discovering_scale = false;
    g_swap = nullptr;
    g_backbuffer = 0;
    g_collect_all = false;
    g_camera_suspended.store(false, std::memory_order_relaxed);
    g_eval_paused.store(false, std::memory_order_relaxed);
    g_camera_failures = g_camera_retry_frames = 0;
    g_frame_delivered = false;
    g_frame_delivered_lit = false;
    g_cb_latest.clear();
    g_camera_scratch = {};
    g_scene_uploads.clear();
    ForgetUploadPlaces();
    g_large_cb_windows.clear();
    g_model.SetCameraTracking(CameraTracking());
    g_collect_camera.store(CameraTracking(), std::memory_order_relaxed);
    ResetCameraSearchBudget();
    g_rotation_misses = 0;
    g_frame_fired = g_frame_found = g_frame_no_bytes = g_prev_found_collecting = false;
    SetSceneHanded(false);
    g_color_ref.Reset();
    g_depth_ref.Reset();
    TaaReset();
    g_lists.clear();
    g_ctx.clear();
    g_sel_color.store(0);
    g_sel_layer.store(0);
    for (auto& w : g_watch) w.store(0);
    g_sel_depth.store(0);
    g_sel_depth2.store(0);
    RetireDepthPermit("the native DirectX 11 provider was removed", 0, true);
    g_vpj_sample.store(0);
    g_depth_dir.Reset();
}

void SetJitterRoute(JitterRoute route)
{
    const bool viewport = route == JitterRoute::Viewport;
    const bool was_viewport = g_vpj_route.exchange(viewport, std::memory_order_relaxed);
    if (!viewport) {
        g_vpj_sample.store(0, std::memory_order_release); // bound copies restore at the next draw
        if (was_viewport) RetireDepthPermit("viewport jitter ended; the game's own depth is in force", 0, true);
    }
}

void SetGpuFrameSplit(bool enabled) { g_split.on.store(enabled, std::memory_order_relaxed); }
void SetLeanRecords(bool enabled) { g_lean_records.store(enabled, std::memory_order_relaxed); }
void SetLeanDrawEvents(bool enabled) { g_lean_events.store(enabled, std::memory_order_relaxed); }
void SetRestWhileOff(bool enabled) { g_rest_enabled.store(enabled, std::memory_order_relaxed); }
void AllowRest(bool allowed) { g_rest_allowed.store(allowed, std::memory_order_relaxed); }
void SetDrawRuns(bool enabled) { g_draw_runs.store(enabled, std::memory_order_relaxed); }
void SetReplayNote(bool enabled) { g_replay_note.store(enabled, std::memory_order_relaxed); }
void SetCameraNarrow(bool enabled) { g_camera_narrow.store(enabled, std::memory_order_relaxed); }
void SetCameraNarrowRelative(bool enabled) { g_camera_narrow_relative.store(enabled, std::memory_order_relaxed); }
void SetCameraDeriveStandDown(bool enabled) { g_derive_standdown.store(enabled, std::memory_order_relaxed); }

void SetQuickDrawRecords(bool enabled)
{
    std::lock_guard<ModelMutex> lock(g_mu);
    g_quick_records.store(enabled, std::memory_order_relaxed);
    g_model.SetRememberRecords(enabled);
    ForgetUploadPlaces();
}

void SetDepthReads(bool enabled)
{
    if (g_depth_reads_enabled.exchange(enabled) == enabled) return;
    if (!enabled) RetireDepthPermit("depth correction was disabled", 0, true);
    na::eventlog::Emit("depth_reads", "variant=depth-reads/twin api=dx11 state=%s why=\"%s\"",
                       enabled ? "filling" : "off", enabled ? "waiting for qualified raster depth" : "disabled");
}

static void ResetCameraAcquisition()
{
    g_scene_pairs = {};
    g_scene_selector = {};
    ResetCameraSearchBudget();
    g_camera_failures = g_camera_retry_frames = 0;
    g_camera_suspended.store(false, std::memory_order_relaxed);
    g_held.valid = false;
    g_cb_latest.clear();
    g_camera_scratch = {};
    g_scene_uploads.clear();
    ForgetUploadPlaces();
    g_large_cb_windows.clear();
    const bool tracking = CameraTracking();
    g_collect_camera.store(tracking, std::memory_order_relaxed);
    g_model.SetCameraTracking(tracking);
}

void SetComparisonRecording(bool enabled)
{
    std::lock_guard<ModelMutex> lock(g_mu);
    g_comparison_stale_work = false;
    g_comparison_epoch.store(enabled ? ++g_next_comparison_epoch : 0, std::memory_order_release);
}

void SetPresentStart(void (*fn)()) { g_present_start.store(fn, std::memory_order_release); }
void SetResizeStart(void (*fn)()) { g_resize_start.store(fn, std::memory_order_release); }
void SetGameScreenSource(bool (*fn)(IDXGISwapChain*, unsigned*, unsigned*)) { g_game_screen.store(fn, std::memory_order_release); }
void NoteLateRefusal(uint64_t frame)
{
    std::lock_guard<ModelMutex> l(g_mu);
    ++g_stats.missed;
    if (g_frame == frame) { g_frame_delivered = false; g_frame_delivered_lit = false; }
}

void SetEvaluationPaused(bool paused)
{
    if (g_eval_paused.exchange(paused, std::memory_order_relaxed) == paused) return;
    std::lock_guard<ModelMutex> l(g_mu);
    if (!paused) WakeLocked("switched on");
    ResetCameraAcquisition();
    if (paused) {
        g_vpj_sample.store(0, std::memory_order_release);
        g_jitter_active = g_jitter_requested = false;
    }
}

void SetCameraUse(CameraUse use, bool rank_scene)
{
    g_rank_scene.store(rank_scene, std::memory_order_relaxed);
    const auto next = static_cast<uint8_t>(use);
    if (g_camera_use.exchange(next, std::memory_order_relaxed) == next) return;
    std::lock_guard<ModelMutex> l(g_mu);
    ResetCameraAcquisition();
    na::eventlog::Emit("native11_camera_use", "frame=%llu use=%s", static_cast<unsigned long long>(g_frame),
                       use == CameraUse::Off ? "off" : use == CameraUse::Optional ? "optional" : "required");
}

void SetStillMeshJitter(bool asked) { g_vpj_still_asked.store(asked, std::memory_order_relaxed); }
std::atomic<int> g_vpj_overlays_forced{-1}; // tests: -1 the Referee decides, 0 the earlier rule, 1 overlays
void ForceSceneOverlayJitterForTests(int forced) { g_vpj_overlays_forced.store(forced, std::memory_order_relaxed); }
void SetSceneOverlayJitter(bool on, const char* why)
{
    if (const int forced = g_vpj_overlays_forced.load(std::memory_order_relaxed); forced >= 0) { on = forced != 0; why = "a test chose it"; }
    if (g_vpj_overlays.exchange(on, std::memory_order_relaxed) != on)
        na::eventlog::Emit("jitter_variant", "api=dx11 variant=%s why=\"%s\"", on ? "jitter/scene-overlays" : "jitter/depth-tested-only", why ? why : "");
}
bool SceneOverlayJitter() { return g_vpj_overlays.load(std::memory_order_relaxed); }
uint32_t UnjitteredSceneMeshes() { return g_vpj_frame_still_meshes; }
void AskWhoPainted(uint64_t count) { PainterAsk(count); }
void LeftByClass(uint64_t (&out)[na::referee::kLeftClasses])
{
    for (auto& n : out) n = 0;
    for (uint8_t s = 0; s < kStillClasses; ++s) {
        const int c = CoverageClassOf(s);
        if (c >= 0) out[c] += g_vpj_frame_still_by[s];
    }
    // A depth-reading screen pass left as the game drew it waits for both of its trials.
    const uint32_t side = g_side_frame_left.load(std::memory_order_relaxed);
    out[unsigned(na::referee::LeftClass::DepthReaderRealDepth)] += side;
    out[unsigned(na::referee::LeftClass::DepthReaderOnSample)] += side;
}
void SetCoverage(uint32_t mask, int trial, uint64_t decisions, int last_class, bool last_kept)
{
    g_cov_mask.store(mask, std::memory_order_release);
    g_cov_trial.store(trial, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_cov_m);
    if (decisions == g_cov_decisions) return;
    g_cov_decisions = decisions;
    // The trial's draw signatures: put back with their class, they stay on the game's grid from now on
    // (a later trial of the same class moves only the others); kept, the class mask moves them.
    if (!last_kept && last_class >= 0) g_cov_still_sigs.insert(g_cov_trial_sigs.begin(), g_cov_trial_sigs.end());
    na::eventlog::Emit("native11_coverage", "decision=%llu class=%s %s signatures=%zu still_signatures=%zu moved_draws=%llu left_by_signature=%llu",
                       static_cast<unsigned long long>(decisions), na::referee::LeftClassName(unsigned(last_class)),
                       last_kept ? "kept" : "put_back", g_cov_trial_sigs.size(), g_cov_still_sigs.size(),
                       static_cast<unsigned long long>(g_cov_moved.load()), static_cast<unsigned long long>(g_cov_kept_still.load()));
    g_cov_trial_sigs.clear();
}
CoverageStats GetCoverageStats()
{
    CoverageStats s;
    s.mask = g_cov_mask.load();
    s.trial = g_cov_trial.load();
    s.moved_draws = g_cov_moved.load();
    s.left_by_signature = g_cov_kept_still.load();
    for (unsigned c = 0; c < na::referee::kLeftClasses; ++c) s.left_total[c] = g_cov_left_total[c].load();
    std::lock_guard<std::mutex> lock(g_cov_m);
    s.still_signatures = g_cov_still_sigs.size();
    return s;
}
uint32_t OverlayMeshesMoved() { return g_vpj_frame_overlay_moved; }

void SetSceneCoarseShading(uint32_t rate) { g_coarse.store(rate, std::memory_order_relaxed); }
bool CoarseShadingAvailable(const char** why)
{
    return coarse::Available(g_device_raw.load(std::memory_order_acquire), why);
}
CoarseShadingStats GetCoarseShadingStats()
{
    CoarseShadingStats s;
    s.rate = g_coarse.load(std::memory_order_relaxed);
    s.draws = g_coarse_draws.load(std::memory_order_relaxed);
    s.sets = g_coarse_sets.load(std::memory_order_relaxed);
    s.restores = g_coarse_restores.load(std::memory_order_relaxed);
    s.failures = g_coarse_failures.load(std::memory_order_relaxed);
    s.before_lists = g_coarse_before_lists.load(std::memory_order_relaxed);
    s.frames = g_coarse_frames.load(std::memory_order_relaxed);
    s.on_surface = g_ps_on_surface.load(std::memory_order_relaxed);
    s.on_surface_same = g_ps_on_surface_same.load(std::memory_order_relaxed);
    s.on_surface_refused = g_ps_on_surface_refused.load(std::memory_order_relaxed);
    return s;
}

void SetScreenPassStill(bool on) { g_vpj_screen_pass_rule.store(on, std::memory_order_relaxed); }
uint64_t ScreenPassesLeftStill() { return g_vpj_screen_pass_still.load(std::memory_order_relaxed); }

void PictureRefusedAsStored(Id color, Id depth)
{
    if (!color || !depth) return;
    g_refused_depth.store(depth, std::memory_order_release);
    g_refused_color.store(color, std::memory_order_release);
}
void SetNextJitter(float x_px, float y_px, float border_px)
{
    std::lock_guard<ModelMutex> l(g_mu);
    g_next_jitter[0] = x_px;
    g_next_jitter[1] = y_px;
    g_next_border = border_px > 0.f ? border_px : .5f;
    g_jitter_requested = true;
}

ProviderStats Stats()
{
    std::lock_guard<ModelMutex> l(g_mu);
    ProviderStats stats = g_stats;
    stats.screen_confirmed = g_screen.Confirmed();
    stats.screen_refuted = g_screen.Refuted();
    stats.screen_pairs = g_screen.Paired();
    stats.screen_delivered = g_screen.Delivered();
    stats.scaled_compositor_confirmed = g_post_screen.Confirmed();
    stats.scaled_compositor_refuted = g_post_screen.Refuted();
    stats.scaled_compositor_draws = g_post_screen.Delivered();
    return stats;
}

int FormatStatus(char* out, unsigned long n)
{
    const ProviderStats s = Stats();
    float told[2]{};
    const uint64_t told_bits = g_vpj_told.load(std::memory_order_relaxed);
    std::memcpy(told, &told_bits, sizeof told);
    camera::RelativeLayout layout;
    bool layout_learned = false;
    bool scene_layered = false, scene_float = false;
    uint64_t scene_layered_frames = 0;
    uint32_t scene_format = 0;
    uint32_t color_samples = 0, depth_samples = 0;
    int is_backbuffer = -1;
    bool keep_all = false;
    FrameModel::Stats placement;
    DepthCompare depth_proven = DepthCompare::None;
    DepthEvidence depth_seen;
    uint64_t depth_flips = 0;
    {
        std::lock_guard<ModelMutex> l(g_mu);
        depth_proven = g_depth_dir.Proven();
        depth_seen = g_depth_dir.Last();
        depth_flips = g_depth_dir.Flips();
        layout = g_rel_layout;
        layout_learned = g_rel_learned;
        scene_layered = g_model.Layered();
        placement = g_model.GetStats();
        keep_all = g_collect_all;
        scene_layered_frames = placement.layered_frames;
        const Selection& selection = g_model.Current();
        scene_format = selection.color_info.format;
        scene_float = selection.color_info.float_colour;
        if (selection.valid()) {
            color_samples = selection.color_info.samples;
            depth_samples = selection.depth_info.samples;
            if (g_backbuffer) is_backbuffer = selection.color == g_backbuffer ? 1 : 0;
        }
    }
    const double tsc_ms = TscPerMs();
    const auto cpu_ms = [&](const std::atomic<uint64_t>& t) { const uint64_t f = g_timed_frames.load(); return tsc_ms > 0 && f ? double(t.load()) / tsc_ms / double(f) : 0.0; };
    const int head = std::snprintf(out, n,
                         "native11 frames=%llu fired=%llu missed=%llu unplaceable=%llu contradictions=%llu selection_changes=%llu "
                         "camera_found=%llu camera_missing=%llu camera_held=%llu jitter_written=%llu "
                         "pose{native=%llu legacy=%llu generic=%llu no_packet=%llu extent=%llu vp_repeat=%llu origin=%llu vp_shape=%llu split=%llu "
                         "started=%llu continued=%llu no_inverse=%llu} "
                         "split_rejected{no_votes=%llu no_projection=%llu few_draws=%llu no_majority=%llu small_share=%llu} "
                         "start_rejected{no_candidate=%llu waiting=%llu inverse_game=%llu position_game=%llu} "
                         "relative_layout{%s world=%d/%u@%u,%u projection=%d/%u@%u learned=%llu no_witness=%llu ambiguous=%llu} "
                         "viewport_jitter{route=%d on=%d frames=%llu scene_draws=%llu last_frame_draws=%u sets=%llu restores=%llu unknown_viewports=%llu mixed=%llu} "
                         "exact_ranges{reads=%llu failed=%llu draws=%llu} "
                         "camera_path{steps=%llu reversals=%llu jumps=%llu} "
                         "jitter_told{px=%.4f,%.4f unshifted_colour_draws=%llu} cpu_ms_per_frame{camera=%.3f draw_ours=%.3f draw_driver=%.3f timed_frames=%llu} "
                         "scene{picture=%s layered_frames=%llu colour_fmt=%u colour_float=%d} "
                         "scene_boundary{selected=%llu draws=%u scene_draws=%u reads=%u after_scene_read=%u after_scene_draw=%u "
                         "learned_read=%u learned_hud=%u backbuffer=%d color_samples=%u depth_samples=%u "
                         "depth_tested=%u after_tested_untested=%u learned_untested_hud=%u fired_hud=%llu fired_untested_hud=%llu} camera_bytes{keep_all=%d twin_across_ranges=%llu}%s%s%s",
                         static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.fired),
                         static_cast<unsigned long long>(s.missed), static_cast<unsigned long long>(s.unplaceable),
                         static_cast<unsigned long long>(s.contradictions), static_cast<unsigned long long>(s.selection_changes),
                         static_cast<unsigned long long>(s.camera_found), static_cast<unsigned long long>(s.camera_missing),
                         static_cast<unsigned long long>(s.camera_held),
                         static_cast<unsigned long long>(s.jitter_written),
                         static_cast<unsigned long long>(s.pose_native), static_cast<unsigned long long>(s.pose_legacy),
                         static_cast<unsigned long long>(s.pose_generic), static_cast<unsigned long long>(s.pose_no_packet),
                         static_cast<unsigned long long>(s.pose_extent), static_cast<unsigned long long>(s.pose_repeat),
                         static_cast<unsigned long long>(s.pose_origin), static_cast<unsigned long long>(s.pose_shape),
                         static_cast<unsigned long long>(s.pose_split),
                         static_cast<unsigned long long>(s.pose_started), static_cast<unsigned long long>(s.pose_continued),
                         static_cast<unsigned long long>(s.pose_no_inverse),
                         static_cast<unsigned long long>(s.split_no_votes), static_cast<unsigned long long>(s.split_no_projection),
                         static_cast<unsigned long long>(s.split_few_draws), static_cast<unsigned long long>(s.split_no_majority),
                         static_cast<unsigned long long>(s.split_small_share),
                         static_cast<unsigned long long>(s.start_no_candidate), static_cast<unsigned long long>(s.start_waiting),
                         static_cast<unsigned long long>(s.start_inverse_game), static_cast<unsigned long long>(s.start_position_game),
                         layout_learned ? "learned" : "seed", static_cast<int>(layout.world_binding), layout.world_size,
                         layout.witness[0].offset, layout.witness[1].offset, static_cast<int>(layout.projection_binding),
                         layout.projection_size, layout.projection_offset,
                         static_cast<unsigned long long>(s.relative_learned), static_cast<unsigned long long>(s.relative_learn_failed),
                         static_cast<unsigned long long>(s.relative_ambiguous),
                         g_vpj_route.load() ? 1 : 0, g_vpj_sample.load() ? 1 : 0,
                         static_cast<unsigned long long>(g_vpj_frames.load()), static_cast<unsigned long long>(g_vpj_draws.load()),
                         g_vpj_last_frame_draws.load(), static_cast<unsigned long long>(g_vpj_sets.load()),
                         static_cast<unsigned long long>(g_vpj_restores.load()),
                         static_cast<unsigned long long>(g_vpj_unknown.load()), static_cast<unsigned long long>(g_vpj_mixed_frames.load()),
                         static_cast<unsigned long long>(g_exact_reads.load()), static_cast<unsigned long long>(g_exact_failed.load()),
                         static_cast<unsigned long long>(g_exact_draws.load()),
                         static_cast<unsigned long long>(s.camera_steps), static_cast<unsigned long long>(s.camera_reversals),
                         static_cast<unsigned long long>(s.camera_jumps), told[0], told[1],
                         static_cast<unsigned long long>(g_vpj_unshifted.load()),
                         cpu_ms(g_tsc_camera), cpu_ms(g_tsc_draw_ours), cpu_ms(g_tsc_draw_driver),
                         static_cast<unsigned long long>(g_timed_frames.load()),
                         scene_layered ? "after-layers" : "most-drawn", static_cast<unsigned long long>(scene_layered_frames),
                         scene_format, scene_float ? 1 : 0,
                         static_cast<unsigned long long>(placement.selected_frames),
                         placement.last_draws, placement.last_scene_draws, placement.last_reads,
                         placement.last_read_after_scene, placement.last_draw_after_scene,
                         placement.learned_read, placement.learned_overlay, is_backbuffer,
                         color_samples, depth_samples, placement.last_tested_draws, placement.last_untested_after_tested,
                         placement.learned_flat, static_cast<unsigned long long>(placement.fired_overlay),
                         static_cast<unsigned long long>(placement.fired_flat), keep_all ? 1 : 0,
                         static_cast<unsigned long long>(s.twin_across_ranges),
                         s.last_miss && s.last_miss[0] ? " last_miss=\"" : "",
                         s.last_miss && s.last_miss[0] ? s.last_miss : "", s.last_miss && s.last_miss[0] ? "\"" : "");
    if (head < 0 || static_cast<size_t>(head) >= n) return head;
    // Whose contexts the calls came from: a game drawing on a device we do not watch shows here as
    // other_device_calls rising while draws stay at zero.
    const int tail = std::snprintf(out + head, n - head,
                                   " game_device{generation=%u contexts_rechecked=%llu became_game=%llu other_device_calls=%llu} second_depth=%d jitter_stopped_after_scene=%llu",
                                   g_device_gen.load(std::memory_order_relaxed),
                                   static_cast<unsigned long long>(g_ctx_rechecked.load(std::memory_order_relaxed)),
                                   static_cast<unsigned long long>(g_ctx_became_game.load(std::memory_order_relaxed)),
                                   static_cast<unsigned long long>(g_foreign_calls.load(std::memory_order_relaxed)),
                                   g_sel_depth2.load(std::memory_order_relaxed) ? 1 : 0,
                                   static_cast<unsigned long long>(g_vpj_stopped_after_scene.load(std::memory_order_relaxed)));
    if (tail < 0 || static_cast<size_t>(head + tail) >= n) return tail < 0 ? head : head + tail;
    // The camera's part in handing frames over, and the depth direction learned without one.
    const auto use = CameraSetting();
    const char* camera_work = g_resting.load(std::memory_order_relaxed) ? "resting" : g_eval_paused.load(std::memory_order_relaxed) ? "paused" :
        g_camera_suspended.load(std::memory_order_relaxed) ? "backoff" : use == CameraUse::Off ? "off" : "active";
    const int more = std::snprintf(out + head + tail, n - head - tail,
                                   " draw_parts_ms_per_frame{event=%.3f jitter=%.3f coarse=%.3f forward_with_driver=%.3f screen_reader=%.3f hud=%.3f replay=%.3f handover_inside_draw_hooks=%.3f}"
                                   " camera_use{mode=%s work=%s handed_without_looking=%llu handed_none_found=%llu} "
                                   "depth_direction{%s writes_less=%u writes_greater=%u equal=%u clears=%u clear=%.6g unproven_frames=%llu flips=%llu camera_disagrees=%llu}",
                                   cpu_ms(g_tsc_part_event), cpu_ms(g_tsc_part_jitter), cpu_ms(g_tsc_part_coarse), cpu_ms(g_tsc_part_forward),
                                   cpu_ms(g_tsc_part_reader), cpu_ms(g_tsc_part_hud), cpu_ms(g_tsc_part_replay), cpu_ms(g_tsc_part_handover),
                                   use == CameraUse::Off ? "off" : use == CameraUse::Optional ? "optional" : "required", camera_work,
                                   static_cast<unsigned long long>(s.camera_off), static_cast<unsigned long long>(s.camera_absent),
                                   depth_proven == DepthCompare::NearIsLess ? "near_is_less" : depth_proven == DepthCompare::NearIsGreater ? "near_is_greater" : "unproven",
                                   depth_seen.less, depth_seen.greater, depth_seen.equal, depth_seen.clears, depth_seen.clear,
                                   static_cast<unsigned long long>(s.depth_unproven), static_cast<unsigned long long>(depth_flips),
                                   static_cast<unsigned long long>(s.depth_camera_disagrees));
    return more < 0 ? head + tail : head + tail + more;
}

} // namespace na::native11
