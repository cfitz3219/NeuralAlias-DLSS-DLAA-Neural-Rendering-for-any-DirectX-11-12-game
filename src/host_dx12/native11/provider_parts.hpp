// What the provider*.cpp files share: what is known about each DirectX 11 context, target and buffer of the game.
// Nobody else includes this; everybody else uses input_provider.hpp.
#pragma once
#include "host_dx12/native11/bind_repeats.hpp"
#include "core/works_ahead.hpp"
#include "host_dx12/native11/call_timer.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native11/late_overlays.hpp"
#include "host_dx12/native11/full_hud.hpp"
#include "host_dx12/native11/gliding.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/native11/samplers.hpp"
#include "host_dx12/native11/textures.hpp"

#include "core/temporal_jitter.hpp"
#include "core/small_draw_cover.hpp"
#include "core/laid_over_census.hpp"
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
#include "core/depth_unjitter.hpp"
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
#include "providers/camera/last_frame_copy.hpp"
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

namespace provider11 {
using Microsoft::WRL::ComPtr;
constexpr size_t kMaxCbBytes = 64 * 1024; // unchanged whole-buffer path
constexpr uint32_t kLargeCbWindowBytes = 16 * 1024;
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
extern std::atomic<uint32_t> g_exact_frame;
extern std::atomic<uint64_t> g_exact_reads, g_exact_failed, g_exact_draws;
constexpr size_t kMaxCandidates = 8;       // constant buffers searched for the camera (VS and PS)
enum class DepthStage : size_t { Pixel, Vertex, Compute };
constexpr UINT kDepthSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
extern std::atomic<bool> g_depth_reads_enabled;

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

extern std::atomic<uint64_t> g_comparison_epoch, g_next_comparison_epoch;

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
    BindRepeats repeats; // log only, in the timed pictures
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
    // VARIANT: jitter/small-scene-overlays: whether the pixel shader's bound views hold a picture of the frame, remembered
    // until a view is bound (`binds` counts those calls). `slots`: no view is bound at or above it.
    struct FramePictures {
        uint64_t binds = 1, looked = 0;
        uint32_t w = 0, h = 0, slots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
        bool read = false;
    } frame_pictures;
    // VARIANT: jitter/small-overlays-by-cover: the pipeline this draw's shaded pixels are to be counted for (0: not counted).
    uint64_t cover_key = 0;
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
    na::taa::DrawLooks taa_looks;          // which of the scene draws are looked at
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
        frame_pictures = {};
        cover_key = 0;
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

extern SceneCallback g_cb;
extern void* g_cb_user;
extern TrialReader g_trial_reader;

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
    bool scene = false;                 // these draws go into the scene's picture (or a layer of it)
};
extern DrawRun g_run;

extern std::atomic<bool> g_draw_runs;
extern std::atomic<uint64_t> g_runs_draws, g_runs_filed, g_runs_full, g_runs_changed, g_runs_disturbed, g_runs_locked, g_runs_camera;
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

extern ModelMutex g_mu;

// The immediate context is used on this thread now. A game may move it between frames (it must serialise the move itself).
inline void AdoptDrawRun()
{
    if (g_run.open.load(std::memory_order_relaxed) && g_run.owner.load(std::memory_order_relaxed) != GetCurrentThreadId())
        g_run.owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

extern FrameModel g_model;
extern ScreenCheck g_screen;
extern ScreenCheck g_post_screen;
extern LitScene g_lit;
extern referee::PlacementTrial g_placement;
extern referee::StageRecovery g_recovery;

inline referee::PlacementTrial::Scope LightingScope()
{
    return {g_lit.incarnations[0], g_lit.depth_incarnation, g_lit.generation, 0, 0, g_lit.incarnations[1]};
}

extern std::atomic<bool> g_screen_enabled;
extern std::atomic<bool> g_discover_scale;
extern std::atomic<uint32_t> g_world_level;
extern std::atomic<bool> g_world_live;
extern std::atomic<bool> g_world_reference;
extern std::atomic<bool> g_world_private;
extern std::atomic<uint8_t> g_world_inputs;
extern std::atomic<bool> g_visibility_tagged;
extern std::atomic<uint64_t> g_visibility_scaled;
extern std::atomic<uint8_t> g_world_frame_hold;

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
};
extern WorldRouteState g_route;

extern uint64_t g_world_probe_seq;
extern referee::WorldLevels g_route_levels;
extern std::unordered_map<ID3D11DeviceContext*, std::unique_ptr<Ctx>> g_ctx;
extern std::atomic<ID3D11Device*> g_device_raw;
extern IDXGISwapChain* g_swap;
extern Id g_backbuffer;
extern std::atomic<Id> g_sel_color;
extern std::unordered_map<Id, CaptureWindows> g_large_cb_windows;
using BindingKey = std::tuple<Id, int, uint32_t, uint32_t>;
extern std::map<BindingKey, CameraUpload> g_scene_uploads;

struct SplitVote {
    FrameModel::CameraBinding projection{};
    CameraUpload projection_upload;
    Id world_buffer = 0;
    uint32_t draws = 0;
};

extern std::map<SplitKey, SplitVote> g_split_votes;

struct SplitDraw {
    CameraBytes world, projection;
    BindingKey world_binding, projection_binding;
    SplitVote* vote = nullptr;
};

extern SplitDraw g_split_draw;
extern Id g_split_world;
extern bool g_collect_all;
extern uint64_t g_twin_wait_until;
extern bool g_frame_fired, g_frame_found, g_frame_no_bytes, g_camera_proving;
extern std::unordered_map<Id, CameraUploads> g_cb_latest;
extern CameraCopies g_camera_scratch;
extern CameraCopies::Counts g_copy_counts;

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

extern UploadPlace g_upload_place[kCbBindSlots];
extern uint64_t g_uploads_added;
extern std::atomic<bool> g_quick_records;
extern std::atomic<bool> g_lean_records;
extern std::atomic<uint64_t> g_lean_tables_skipped, g_lean_desc_skipped;
extern std::unordered_map<Id, uint64_t> g_cb_incarnation;
extern std::atomic<bool> g_lean_events;
extern std::atomic<uint64_t> g_fires;
extern std::atomic<uint64_t> g_lean_vp_folded, g_lean_policy_skipped;
using SceneViewport = na::viewport::Rect;
void NoteSceneViewport(const SceneViewport& vp, uint64_t draws); // under g_mu: what the scene fills, from its draws' viewports
extern bool g_cam_at_learned;
extern bool g_cam_twin_look;
extern bool g_derive_down;
extern bool g_split_won;
extern ComPtr<ID3D11Resource> g_color_ref, g_depth_ref;
extern ViewUse g_color_view, g_depth_view;
extern float g_scene_vp_x, g_scene_vp_y, g_scene_vp_w, g_scene_vp_h;
extern uint32_t g_camera_first, g_camera_num;
extern uint64_t g_scene_stream;
extern std::atomic<uint8_t> g_camera_use;
extern std::atomic<bool> g_eval_paused, g_camera_suspended;
extern bool g_frame_delivered;
extern std::atomic<Id> g_last_scene_input;
extern bool g_frame_delivered_lit;

inline CameraUse CameraSetting()
{
    return static_cast<CameraUse>(g_camera_use.load(std::memory_order_relaxed));
}

inline bool CameraTracking()
{
    return !g_eval_paused.load(std::memory_order_relaxed) && !g_camera_suspended.load(std::memory_order_relaxed) &&
           CameraSetting() != CameraUse::Off;
}

extern DepthDirection g_depth_dir;
extern CameraPick g_camera;
extern std::atomic<bool> g_rank_scene;
extern camera::scene::Selector g_scene_selector;

// Extra offsets are learned by logical binding, then verified from this
// frame's own bytes. Never keep a pointer into an old upload.
struct PairSlot { camera::scene::Key key{}; CameraPick pick{}; };

extern std::array<PairSlot,4> g_scene_pairs;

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

extern HeldCamera g_held;
extern uint64_t g_frame;
extern camera::RelativeLayout g_rel_layout;
extern camera::RelativeLearner g_rel_learner;
extern bool g_rel_learned;
extern std::atomic<float> g_vpj_border;
extern neural_alias::JitterSample g_jitter;
extern bool g_jitter_active;
extern bool g_jitter_written;
extern std::atomic<bool> g_vpj_route;
extern std::atomic<uint64_t> g_vpj_sample;
extern std::atomic<uint32_t> g_coarse;
extern std::atomic<bool> g_coarse_open;
extern std::atomic<uint64_t> g_coarse_draws, g_coarse_sets, g_coarse_restores, g_coarse_failures, g_coarse_before_lists, g_coarse_frames;
extern std::atomic<Id> g_sel_depth;
extern std::atomic<uint64_t> g_vpj_stopped_after_scene;
extern std::atomic<Id> g_sel_depth2;
extern std::atomic<uint32_t> g_sel_depth_w, g_sel_depth_h;
extern uint32_t g_vpj_frame_draws;
extern uint32_t g_vpj_frame_unshifted;
extern uint64_t g_vpj_frame_shifted_vertices, g_vpj_frame_still_vertices;
extern uint32_t g_vpj_frame_still_meshes, g_vpj_frame_still_untested, g_vpj_frame_shader_depth;
extern std::atomic<bool> g_vpj_still_asked;
extern uint32_t g_vpj_frame_still_moved;
extern std::atomic<bool> g_vpj_overlays;
extern uint32_t g_vpj_frame_overlay_moved;

// Untested scene meshes that kept the game's grid, by why (counted per frame for the log).
enum StillClass : uint8_t { kStillNone = 0, kStillDeferred, kStillOtherTarget, kStillOwnViewport, kStillRuleOff, kStillOther,
                            kStillStationarySource, kStillFullScreen, kStillClasses };

int CoverageClassOf(uint8_t still);

inline const char* StillClassName(uint8_t still)
{
    const int c = CoverageClassOf(still);
    return c >= 0 ? na::referee::LeftClassName(unsigned(c)) : "none";
}

extern std::atomic<uint32_t> g_cov_mask;
extern std::atomic<int> g_cov_trial;
extern std::mutex g_cov_m;
extern std::unordered_set<uint64_t> g_cov_trial_sigs, g_cov_still_sigs;
extern std::atomic<uint64_t> g_cov_moved, g_cov_kept_still;
extern std::atomic<bool> g_left_name_frame;
extern neural_alias::LaidOverCensus g_laid_over; // the named frame's (game's context thread only)
extern std::atomic<bool> g_time_frame;
extern std::atomic<uint64_t> g_tsc_camera, g_tsc_draw_ours, g_tsc_draw_driver, g_timed_frames;
extern std::atomic<uint64_t> g_tsc_part_handover;

// In a timed frame: is this thread inside a draw hook, and is that draw one of those timed for the others?
enum class DrawHook : uint8_t { None, NotTimed, Timed };

inline thread_local DrawHook t_draw_hook = DrawHook::None;
constexpr uint32_t kTimedDrawsApart = 16;

// What a time taken here stands for.
inline uint64_t Weighed(uint64_t ticks) { return t_draw_hook == DrawHook::Timed ? ticks * kTimedDrawsApart : ticks; }

extern std::atomic<uint64_t> g_cpu_present_tsc, g_cpu_frame_tsc, g_cpu_frames, g_cpu_last_present;
extern std::atomic<uint64_t> g_proxy_clock_frames;

struct TscScope {
    uint64_t t0;
    std::atomic<uint64_t>& acc;
    explicit TscScope(std::atomic<uint64_t>& a) :
        t0(g_time_frame.load(std::memory_order_relaxed) && t_draw_hook != DrawHook::NotTimed ? __rdtsc() : 0), acc(a) {}
    ~TscScope() { if (t0) acc.fetch_add(Weighed(__rdtsc() - t0), std::memory_order_relaxed); }
};

double TscPerMs();
extern uint32_t g_left_named;
extern uint32_t g_vpj_frame_still_by[kStillClasses];
extern std::atomic<uint32_t> g_side_frame_left;
extern std::atomic<uint64_t> g_side_readers, g_side_copy_backs, g_side_real_depth, g_side_on_sample;
// VARIANT: depth-reads/copy-keeps-grid: passes that read the scene depth into the second depth, given the game's own depth.
extern std::atomic<uint64_t> g_depth_copies_real;
constexpr uint64_t kFullScreenPassVertices = 6; // two triangles: more than this is a mesh
extern std::atomic<uint64_t> g_vpj_told;
extern na::viewport::SceneVotes<false> g_vpj_executed;
extern std::atomic<uint64_t> g_vpj_mixed_frames;
extern std::atomic<bool> g_vpj_screen_pass_rule;
extern std::atomic<uint64_t> g_vpj_screen_pass_still, g_vpj_small_overlays;
// VARIANT: jitter/small-overlays-by-cover (core/small_draw_cover.hpp). Draws of two triangles or fewer that read a picture
// of the frame, in all: moved because their pipeline's draws were measured small, left still because nothing is measured
// yet, because a draw of the pipeline covered the screen, because a scissor or a stencil test may hide part of them
// (cut), or because they read a layer drawn on the game's grid; and
// those any small draw's place refused (another viewport than the scene's, a recorded list, the overlay rule off).
extern std::atomic<uint64_t> g_vpj_small_by_cover, g_vpj_small_unmeasured, g_vpj_small_whole, g_vpj_small_stationary, g_vpj_small_other_place, g_vpj_small_cut;
extern std::atomic<uint64_t> g_cover_measured, g_cover_busy;
extern std::atomic<uint64_t> g_vpj_frames, g_vpj_draws, g_vpj_sets, g_vpj_restores, g_vpj_unknown;
extern ProviderStats g_stats;
extern char g_reason[192];
inline thread_local bool t_inside = false; // our own and the consumer's calls are not observed
extern std::atomic<uint32_t> g_device_gen;
extern std::atomic<bool> g_resting, g_rest_enabled, g_rest_allowed;
extern std::atomic<uint32_t> g_wake_gen;

struct Inside {
    bool was;
    Inside() : was(t_inside) { t_inside = true; }
    ~Inside() { t_inside = was; }
};

void ReleaseWorldBinding(ID3D11DeviceContext* c, Ctx* x);

// A picture transfer of our own is raster work: inside a visibility check the game has open it is counted
// with the game's draws. The check is marked, its answer can only be too high (seen, never wrongly hidden),
// and the log counts it.
inline void SpoilOpenChecks(Ctx* x)
{
    if (x) for (auto& check : x->open_checks) check.spoiled = true;
}

void FinishWorld(ID3D11DeviceContext* c, Ctx* x);

inline void SetReason(const char* r)
{
    std::snprintf(g_reason, sizeof g_reason, "%s", r);
    g_stats.last_miss = g_reason;
}

inline Id IdOf(ID3D11Resource* r) { return reinterpret_cast<Id>(r); }
uint64_t IncarnationOf(ID3D11DeviceChild* o);
void* KeptWorldDepth(); // under g_mu: this picture's na::world_depth::Pass11, or null (provider.cpp)
Id ResourceOfView(ID3D11View* v);
ResourceInfo InfoOf(ID3D11Resource* r, bool depth);
bool IsCandidate(Id id);
Ctx* Get(ID3D11DeviceContext* c);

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

extern Originals g_o[2];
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

// ---------------------------------------------------------------- the boundary
// Order rejected candidates by how far they passed the WWII layout checks.
// Count only the strongest result at a missed boundary, not every bound buffer.
enum class PoseCheck { NoPacket, Extent, Repeat, Origin, Shape, Native, Legacy, Generic, NoInverse, Started, Continued };

inline std::vector<uint8_t> BoundCameraBytes(const uint8_t* bytes, size_t size, uint32_t first, uint32_t count)
{
    const size_t offset = size_t(first) * 16;
    if (!bytes || offset >= size) return {};
    const size_t length = count ? std::min(size_t(count) * 16, size - offset) : size - offset;
    return {bytes + offset, bytes + offset + length};
}

void LearnLargeCbWindows();

inline CaptureWindows CameraWindows(Id id)
{
    std::lock_guard<ModelMutex> l(g_mu);
    const auto it = g_large_cb_windows.find(id);
    if (it != g_large_cb_windows.end()) return it->second;
    if (g_large_cb_windows.size() < 64) g_large_cb_windows.try_emplace(id);
    return {};
}

bool HeldCameraUnreadable(Id buffer, int slot);

bool CameraNow(CameraPick* out, const CameraUpload** upload_out, uint64_t* version_out,
               PoseCheck& result, std::optional<CameraFacts::RelativePose>& split_pose);

void CountPoseCheck(PoseCheck result);
void DiagnoseCameraMiss();
void ReadWorldProbe(ID3D11DeviceContext* c, WorldProbe& probe);

// ---- Where one whole frame's graphics time goes (native11/gpu_frame_split.hpp; log only) ----------------
struct FrameSplit {
    gpu_split::Split split;
    std::atomic<bool> on{true};
    bool handed = false;               // this frame's scene has been handed over
    uint64_t next_tick = 0, frame = 0; // Present only, under g_mu
    uint32_t level = 0, seen_level = ~0u, runs = 0, width = 0, height = 0;
    ID3D11Device* device = nullptr;    // identity only: queries belong to it
};
extern FrameSplit g_split;

gpu_split::Part SplitPartOf(const Ctx* x);

inline void SplitMark(ID3D11DeviceContext* c, gpu_split::Part part)
{
    Inside in;
    g_split.split.Mark(c, part);
}

inline void SplitCompute(ID3D11DeviceContext* c)
{
    if (!g_split.split.Active() || t_inside) return;
    if (const Ctx* x = Get(c); x && !x->deferred) SplitMark(c, g_split.handed ? gpu_split::Part::AfterCompute : gpu_split::Part::Compute);
}

void SplitPresent(ID3D11Device* device);
void SplitFrame(ID3D11Device* device, bool scene_known);
extern na::taa::GameShift g_taa_shift;
extern uint64_t g_taa_frame;
extern na::taa::BlockWatch g_taa_blocks;
extern std::atomic<uint8_t> g_taa_way;
extern std::atomic<uint32_t> g_taa_share;
extern na::taa::ShiftForecast g_taa_forecast;
extern na::taa::FillReport g_taa_fill;

struct TaaOwnPlan {                    // the sample chosen last with it, for the frame `frame` (as g_taa_frame counts)
    uint64_t frame = 0;
    float x = 0.f, y = 0.f;
    double game[2] = {0, 0};
    bool fills = false;
};
extern TaaOwnPlan g_taa_own;

extern na::taa::RouteLedger g_taa_ledger;
extern uint64_t g_taa_dlaa_frame;
extern bool g_taa_frame_written;
extern bool g_taa_frame_covered;
extern bool g_taa_frame_under;
extern bool g_taa_scene_ready;

// The game's temporal pass as bound when DLAA is put in or over its place: Fire takes everything from here.
struct TaaPlace {
    ComPtr<ID3D11Resource> out[na::taa::PictureCheck::kMaxSlots]; // DLAA's picture goes into the first, then is copied to the others
    uint32_t outs = 0, out_format = 0;
    uint32_t x = 0, y = 0, w = 0, h = 0; // the part of the output the pass writes
    ComPtr<ID3D11Resource> input;        // the picture it blends
    uint32_t in_format = 0;
    bool input_is_scene = true, cover = false;
};

inline thread_local TaaPlace* t_taa_place = nullptr; // this Fire is at the game's temporal pass
inline thread_local bool t_taa_delivered = false;    // and DLAA's picture went into its output
extern std::atomic<uint64_t> g_taa_pass_ps, g_taa_pass_cs;

inline bool TaaMaybe(const std::atomic<uint64_t>& pass, const void* shader)
{
    const uint64_t id = pass.load(std::memory_order_relaxed);
    return id && ((id ^ reinterpret_cast<uint64_t>(shader)) & ((uint64_t(1) << 40) - 1)) == 0;
}

// While DLAA goes in or over the pass's place, the scene is handed over only there: every other hand-over waits. A
// frame whose pass never comes gets no DLAA, and after a few of those DLAA goes back to the ordinary hand-over.
inline bool TaaHoldsHandover() { return g_taa_way.load(std::memory_order_relaxed) >= uint8_t(na::taa::Way::Cover); }

// The pictures and buffers the bound operation writes, in the order the trace records them and the shared rules number
// them (`slots`): a draw's targets and then its pixel shader's unordered views, a dispatch's unordered views.
struct TaaBound {
    na::taa::Surface surface;       // id 0: a buffer
    ComPtr<ID3D11Resource> resource;
    bool plain = false;             // the whole of a single-sample picture's first level
};

void TaaDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices);
void TaaDispatch(ID3D11DeviceContext* c);
void TaaCopy(Ctx* x, ID3D11Resource* dst, ID3D11Resource* src);
bool IsConstantBuffer(ID3D11Resource* r, UINT* size);
void TaaMap(Ctx* x, ID3D11Resource* r, D3D11_MAP type, void* data);
void TaaUnmap(Ctx* x, Id id);
void TaaUpdate(Ctx* x, ID3D11Resource* r, const D3D11_BOX* box, const void* src);
void TaaBlocksAtDraw(ID3D11DeviceContext* c, Ctx* x);
void TaaSceneBoxes(ID3D11DeviceContext* c, ID3D11Resource* color, const TextureFacts& facts, const RasterFacts& raster);
const char* TaaAtFire(SceneFrame& f, const CameraPick* cam);

void Fire(ID3D11DeviceContext* immediate, std::unique_lock<ModelMutex>& lk, Boundary boundary, bool verified_reader = false,
          ID3D11Resource* lit_color = nullptr, ViewUse lit_view = {}, uint64_t lit_proof = 0, ScaledReaderFacts scaled = {});

inline CameraUpload CaptureUpload(const void* data, size_t size, uint32_t first_constant, bool windowed)
{
    const auto* begin = static_cast<const uint8_t*>(data);
    return {0, std::make_shared<const std::vector<uint8_t>>(begin, begin + size), first_constant, windowed};
}

inline void SaveCameraUpload(Id resource, uint32_t version, CameraUploads uploads)
{
    uploads.primary.version = version;
    for (auto& upload : uploads.additional) upload.version = version;
    const auto [it, first_kept] = g_cb_latest.insert_or_assign(resource, std::move(uploads));
    g_uploads_added += first_kept;
}

void SayDrawRecords();
void RememberSceneUploads(const Event& e, const std::vector<ExactRange>* exact = nullptr);
void NoteViewportDraw(const Event& e, uint64_t live_sample, uint32_t n, uint64_t vertices);
inline void NoteViewportDraw(const Event& e) { NoteViewportDraw(e, g_vpj_sample.load(std::memory_order_relaxed), 1, e.vertices); }
void NoteDepthDirection(const Event& e, uint32_t n = 1);

// ---------------------------------------------------------------- events
void StopViewportJitterAfterScene();

void PainterFinish(ID3D11DeviceContext* c);
void TrackPlacementWrite(const Event& e, const Ctx* live = nullptr);

void Emit(Ctx* x, ID3D11DeviceContext* c, const Event& e, CameraUploads uploads = {}, const ExactSet& exact = {},
          bool pixel_read = false, const SceneViewport* scene_vp = nullptr, const DrawRunFacts* run = nullptr);

// Viewport jitter, before a game draw is forwarded: a depth-tested draw into the scene depth gets
// the game's viewports moved by this frame's sample; any other draw gets the game's own back.
// The picture has been handed over: what the game draws after that (marks and HUD that still test
// the scene depth) is not part of what DLSS resolves, so it must not move with the sample.
// Bound offset copies go back to the game's own viewports at the next draw.
inline void StopViewportJitterAfterScene()
{
    g_coarse_open.store(false, std::memory_order_relaxed); // the scene is handed over: nothing after it is shaded in blocks
    if (g_vpj_sample.load(std::memory_order_relaxed)) {
        g_vpj_sample.store(0, std::memory_order_release);
        g_vpj_stopped_after_scene.fetch_add(1, std::memory_order_relaxed);
    }
}

void VpjBeforeDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices = 0);
// Around one game draw on the game's own context: counts the pixels it shades when VpjBeforeDraw asked (Ctx::cover_key).
// CoverBefore returns -1, or the place of the count to close after the draw.
int CoverBefore(ID3D11DeviceContext* c, Ctx* x);
void CoverAfter(ID3D11DeviceContext* c, int at);
// For the log: pipelines proven small, proven full-screen, and small ones a later draw of which covered the screen.
void CoverPipelines(uint32_t* small_ones, uint32_t* whole, uint32_t* mixed);
ExactSet ExactForDraw(ID3D11DeviceContext* c, Ctx* x);
void CoarseApply(ID3D11DeviceContext* c, Ctx* x, uint32_t rate);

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
};
extern PainterProbe g_painter;

inline void PainterAsk(uint64_t count)
{
    if (count == g_painter.seen) return;
    g_painter.seen = count;
    if (count) g_painter.asked.store(true, std::memory_order_relaxed);
}

void PainterFrame(bool sample_live);
void PainterBeforeDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices);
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
};
extern PassCensus g_census;

void CensusFrame(bool sample_live);
void CensusTick(ID3D11DeviceContext* c, Ctx* x);
int CensusBefore(ID3D11DeviceContext* c, Ctx* x);

inline void CensusAfter(ID3D11DeviceContext* c, int at)
{
    if (at < 0) return;
    Inside in;
    c->End(g_census.stamp[size_t(at) * 2 + 1].Get());
}

ViewUse SrvUse(ID3D11ShaderResourceView* v);

// VARIANT: referee/one-sample (native11/centred_samples.hpp). Pictures that were drawn on their first sample alone,
// by any context: a list can be recorded before the one that draws the picture it reads, so the first read of each
// recording makes the samples equal whether or not it is known to be needed.
// `stencil`: a draw wrote its stencil while held to one sample; it stays so for the picture's life (lists are recorded
// out of order, so "since the last copy" cannot be known).
struct OneDrawn { uint64_t incarnation = 0; DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN; bool depth = false, stencil = false; };

extern std::mutex g_one_m;
extern std::unordered_map<Id, OneDrawn> g_one;
extern std::atomic<bool> g_one_any;

// Passes of our own just ran on this thread: the game's open counts of visible samples counted them.
inline void OneSampleCounted(Ctx* x)
{
    const uint64_t ours = centred::TakeCounted();
    if (x && ours) for (auto& check : x->open_checks) check.ours += ours;
}

void CbUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, const void* bytes, size_t size, const CaptureWindows* windows = nullptr);
bool JitterUpload(void* bytes, size_t size, Id cb);
void NoteCbs(Ctx* x, int base, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first, const UINT* num);

inline Id DepthReadsSource(Ctx* state)
{
    return state && !state->deferred && g_depth_reads_enabled.load(std::memory_order_relaxed) &&
        g_vpj_route.load(std::memory_order_relaxed) ? g_sel_depth.load(std::memory_order_relaxed) : 0;
}

void SeedWorldBeforeChecks(ID3D11DeviceContext* c, Ctx* x);
bool PermitDepthUse(Id depth);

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
    // VARIANT: depth-reads/copy-keeps-grid (core/depth_unjitter.hpp): a pass that writes the second depth the scene goes
    // on with (scene/after-layers-second-depth) is the copy its nudged draws are tested against: it keeps the nudge.
    na::depth::unjitter::DepthReadDraw copy;
    if (!dispatch && has_binding) {
        const Id second = g_sel_depth2.load(std::memory_order_relaxed);
        copy.writes_depth = state->depth && state->depth != depth && state->depth_test && state->depth_writes && !state->depth_read_only;
        copy.written_depth_takes_sample = second && state->depth == second && g_vpj_sample.load(std::memory_order_relaxed) != 0;
    }
    const bool game_depth = na::depth::unjitter::GameDepthForReader(copy);
    if (game_depth) g_depth_copies_real.fetch_add(1, std::memory_order_relaxed);
    if (has_binding && !game_depth && (dispatch || !(state->vpj_shader_depth || state->vpj_still_mesh || state->side_real_depth)) &&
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

bool TaaFireAtPass(ID3D11DeviceContext* c, std::unique_lock<ModelMutex>& lock, TaaPlace* place);
bool TaaBeforePass(ID3D11DeviceContext* c, Ctx* x, const void* shader, bool compute, TaaPassNow& now);
void TaaSendPictures(ID3D11DeviceContext* c, TaaPassNow& now);

// After the pass has run.
inline void TaaAfterPass(ID3D11DeviceContext* c, TaaPassNow& now)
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

ScreenCheck::Mark CheckScreenReader(ID3D11DeviceContext* c, Ctx* x);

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

inline const char* WorldHoldName(WorldHold why)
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

extern CreatePixelShaderFn g_create_ps;
extern std::atomic<uint64_t> g_ps_known, g_ps_unknown;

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

extern std::atomic<uint64_t> g_ps_on_surface, g_ps_on_surface_same, g_ps_on_surface_refused;
HRESULT STDMETHODCALLTYPE CreatePixelShader_d(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, ID3D11PixelShader** out);
void ScanWorldInputs(ID3D11DeviceContext* c, Ctx* x, const Ctx::WorldJob& job);

Ctx::WorldJob::Attachment* FindWorldAttachment(Ctx::WorldJob& job, ID3D11RenderTargetView* view,
                                                Id resource, UINT slot, bool main_color);

bool WorldHasUavs(ID3D11DeviceContext* c, Ctx& x);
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

void WorldRouteFrame(uint64_t ended);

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

void ObserveVisibleWorld(IDXGISwapChain* swap, ID3D11DeviceContext* c, const std::shared_ptr<Ctx::WorldJob>& job);

// Caller holds g_mu. Every context starts afresh at its next call.
inline void WakeLocked(const char* why)
{
    if (!g_resting.load(std::memory_order_relaxed)) return;
    g_wake_gen.store(g_device_gen.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    g_device_gen.fetch_add(1, std::memory_order_acq_rel);
    g_resting.store(false, std::memory_order_release);
    na::eventlog::Emit("native11_rest", "state=watching frame=%llu why=\"%s\"", static_cast<unsigned long long>(g_frame), why);
}

void RestAtPresent();
void TaaReset();
void TaaPresent();
} // namespace provider11
using namespace provider11;

} // namespace na::native11
