// What the provider*.cpp files share: what is known about each DirectX 11 context, target and buffer of the game.
// Nobody else includes this; everybody else uses input_provider.hpp.
#pragma once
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

namespace provider11 {
using Microsoft::WRL::ComPtr;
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
constexpr size_t kMaxCandidates = 8;       // constant buffers searched for the camera (VS and PS)
constexpr UINT kDepthSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;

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
extern FrameModel g_model;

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
extern uint64_t g_twin_wait_until;
extern std::unordered_map<Id, CameraUploads> g_cb_latest;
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
extern std::atomic<bool> g_lean_events;
extern std::atomic<uint64_t> g_lean_vp_folded, g_lean_policy_skipped;
struct SceneViewport { float x, y, w, h; };
extern bool g_cam_at_learned;
extern bool g_cam_twin_look;
extern bool g_derive_down;
extern bool g_split_won;
extern float g_scene_vp_x, g_scene_vp_y, g_scene_vp_w, g_scene_vp_h;
extern uint32_t g_camera_first, g_camera_num;
extern uint64_t g_scene_stream;
extern std::atomic<uint8_t> g_camera_use;
extern std::atomic<bool> g_eval_paused, g_camera_suspended;

inline CameraUse CameraSetting()
{
    return static_cast<CameraUse>(g_camera_use.load(std::memory_order_relaxed));
}

inline bool CameraTracking()
{
    return !g_eval_paused.load(std::memory_order_relaxed) && !g_camera_suspended.load(std::memory_order_relaxed) &&
           CameraSetting() != CameraUse::Off;
}

extern CameraPick g_camera;
extern std::atomic<bool> g_rank_scene;
extern camera::scene::Selector g_scene_selector;

// Extra offsets are learned by logical binding, then verified from this
// frame's own bytes. Never keep a pointer into an old upload.
struct PairSlot { camera::scene::Key key{}; CameraPick pick{}; };

extern std::array<PairSlot,4> g_scene_pairs;
extern uint64_t g_frame;
extern camera::RelativeLayout g_rel_layout;
extern camera::RelativeLearner g_rel_learner;
extern bool g_rel_learned;
extern std::atomic<bool> g_vpj_route;
extern std::atomic<uint64_t> g_vpj_sample;
extern std::atomic<uint32_t> g_coarse;
extern std::atomic<Id> g_sel_depth;
extern std::atomic<Id> g_sel_depth2;
extern std::atomic<uint32_t> g_sel_depth_w, g_sel_depth_h;
extern uint32_t g_vpj_frame_draws;
extern uint32_t g_vpj_frame_unshifted;
extern uint64_t g_vpj_frame_shifted_vertices, g_vpj_frame_still_vertices;
extern uint32_t g_vpj_frame_still_meshes, g_vpj_frame_still_untested, g_vpj_frame_shader_depth;
extern uint32_t g_vpj_frame_still_moved;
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

extern std::atomic<bool> g_left_name_frame;
extern std::atomic<bool> g_time_frame;
extern std::atomic<uint64_t> g_tsc_camera, g_tsc_draw_ours, g_tsc_draw_driver, g_timed_frames;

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
constexpr uint64_t kFullScreenPassVertices = 6; // two triangles: more than this is a mesh
extern na::viewport::SceneVotes<false> g_vpj_executed;
extern ProviderStats g_stats;
inline thread_local bool t_inside = false; // our own and the consumer's calls are not observed

struct Inside {
    bool was;
    Inside() : was(t_inside) { t_inside = true; }
    ~Inside() { t_inside = was; }
};

Ctx* Get(ID3D11DeviceContext* c);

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

void Emit(Ctx* x, ID3D11DeviceContext* c, const Event& e, CameraUploads uploads = {}, const ExactSet& exact = {},
          bool pixel_read = false, const SceneViewport* scene_vp = nullptr, const DrawRunFacts* run = nullptr);
} // namespace provider11
using namespace provider11;

} // namespace na::native11
