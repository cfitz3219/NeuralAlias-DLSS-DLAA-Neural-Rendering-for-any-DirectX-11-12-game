// Watching DirectX 12 games: drawing moving objects once more to learn how each of their points moved.
#include "core/picture_handover.hpp"
#include "host_dx12/observe/producers_parts.hpp"

namespace na::observe {

namespace producers12 {
std::atomic<uint64_t> g_rp_frame{0};
std::atomic<uint64_t> g_rp_delivered{0}; // DrawReplayDelivered
} // namespace producers12

namespace {
uint64_t rp_mix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h; }

// ---- Draw replay (2026-11-06, SE5 sweatshirt smear; the TOX2-recomp idea in DX12): right after a
// scene draw (live scene depth, depth test and write, triangle list, vertex shader only), the same
// draw runs again with a stream-output twin of its pipeline (no pixel shader, nothing rasterised)
// that writes every expanded vertex's clip position (SV_Position) into this frame's slot. J2 matches
// each draw to its twin of the frame before and rasterises the difference: exact per-object motion
// (skinned characters too), the data a game with DLSS built in hands NVIDIA. Generic: no game data.
// Slot layout: kRpCounters filled-size counters (16 bytes each), then float4 positions.
constexpr uint32_t kRpSlots = 3, kRpCounters = 8192, kRpBlock = 256; // counters zeroed per list, a block at a time

// The team: a writer list that is closed but not reset can execute
// again and rewrite a reused slot's positions (any range, not only its own
// stamp). A slot is reused only once every writer list is reset (Retired) AND
// done on the GPU. SE5 keeps lists for several frames, so slots are added on
// demand up to kRpMaxSlots (48 MB each) instead of waiting (3 fixed slots
// waiting on retirement gave not_ready 39.6M on 4c5b2d9).
constexpr uint32_t kRpMaxSlots = 8;

constexpr uint64_t kRpCounterBytes = uint64_t(kRpCounters) * 16, kRpBytes = 48ull << 20;

// 2026-11-07 (98d13f1 run: segments 6724, pending 6723, fed 0): J2 records its
// list before SE5 submits the geometry lists, so "already submitted" is never
// true at record time. What matters is GPU order. Each writer segment stamps a
// unique token into g_rp_stamps at the end of its list (WriteBufferImmediate,
// MARKER_OUT: after all its stream-output writes). J2 may then use a segment
// that is not submitted yet: the replay shader checks the stamp per draw and
// draws nothing for a segment whose list has not run before it on the GPU.
constexpr uint32_t kRpMaxSegs = 64;

struct SoTwin {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs, replay_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    uint8_t state = 0; // 0 queued, 1 built, 2 failed, 3 the shader may write (SoEntry::may_write): never run twice
};

struct SoEntry {
    std::shared_ptr<const VariantRecipe> recipe;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs; // the game's root signature of the pipeline
    uint64_t vs_hash = 0;
    bool may_write = false; // its root signature shows the vertex shader something to write to: the shader itself is read before a twin is made
    std::vector<SoTwin> twins; // by the root signature bound with it (the game's or a sampler twin)
};

std::mutex g_so_m;
std::condition_variable g_so_cv;
std::unordered_map<const void*, std::shared_ptr<SoEntry>>& g_so = *new std::unordered_map<const void*, std::shared_ptr<SoEntry>>();
std::deque<std::pair<std::shared_ptr<SoEntry>, ID3D12RootSignature*>>& g_so_queue = *new std::deque<std::pair<std::shared_ptr<SoEntry>, ID3D12RootSignature*>>();
bool g_so_worker = false;
Microsoft::WRL::ComPtr<ID3D12Device>& g_rp_device = *new Microsoft::WRL::ComPtr<ID3D12Device>();
Microsoft::WRL::ComPtr<ID3D12Resource>& g_rp_zeros = *new Microsoft::WRL::ComPtr<ID3D12Resource>();
Microsoft::WRL::ComPtr<ID3D12Resource>& g_rp_stamps = *new Microsoft::WRL::ComPtr<ID3D12Resource>(); // uint per (slot, segment), COMMON between uses
std::atomic<uint32_t> g_rp_token{0};
std::atomic<bool> g_rp_bufs_ok{false};
std::atomic<ReplayRetain> g_rp_retain{nullptr};
std::mutex g_replay_slots_m;

struct RpSlot {
    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    // 2026-11-07 (f905099 run: take_other_list=12792): SE5 draws its geometry on
    // other command lists than the one J2 records on. A frame's slot therefore
    // holds one segment per writing list recording, each with its own counter
    // blocks (zeroed inside that list) and its own lease.
    struct Seg {
        std::shared_ptr<ReplayUse> writer;
        uint64_t list_id = 0, recording = 0;
        uint32_t block_end = 0, next_counter = 0;
        bool stream_out = false; // the buffer is in STREAM_OUT in this list (leaves to COMMON at Close)
        uint32_t stamp_index = 0, token = 0; // token written to g_rp_stamps[stamp_index] at this list's Close
        bool stampable = false, stamped = false;
        std::vector<ReplayRecord> draws;
    };
    std::shared_ptr<ReplayUse> reader;
    uint64_t frame = 0, verts = 0;
    uint32_t counters = 0;
    bool sealed = false;
    na::replay_match::Kept kept;
    float border = 0.f;
    float held[2] = {0.f, 0.f}; // the game's own sample shift inside the positions (ReplayFrame::cur_held)
    std::vector<Seg> segs;
    bool Free() const {
        if (reader && !reader->Completed()) return false;
        for (const auto& x : segs) if (x.writer && !x.writer->Completed()) return false;
        return true;
    }
    bool Unretired() const {
        for (const auto& x : segs) if (x.writer && !x.writer->Retired()) return true;
        return false;
    }
};

RpSlot& rp_slot(uint32_t i) { static RpSlot* s = new RpSlot[kRpMaxSlots]; return s[i]; }
uint32_t g_rp_slots = 0; // slots with a buffer (under g_replay_slots_m)

RpSlot* rp_find(uint64_t frame)
{
    for (uint32_t i = 0; i < g_rp_slots; ++i) if (rp_slot(i).frame == frame && rp_slot(i).buf) return &rp_slot(i);
    return nullptr;
}

std::atomic<uint64_t> g_rp_stat[40]; // see DrawReplayStats
void rp_count(uint32_t k, uint64_t n = 1) { g_rp_stat[k].fetch_add(n, std::memory_order_relaxed); }

// The vertex budget (core/replay_budget.hpp): which draws of a frame are replayed. The frame state
// is under g_replay_slots_m; g_rp_full_frame lets every later draw of a full frame leave at the door.
std::atomic<uint64_t> g_rp_budget{0}, g_rp_full_frame{0};

std::atomic<uint32_t> g_rp_threshold_seen{na::replay_budget::kFull};
constexpr uint32_t kRpRotateFrames = 240;

// VARIANT: replay/movers-first (core/replay_movers.hpp). Known movers are replayed first, up to the
// whole budget; every other draw is tried in turn on budget / kRpProbeShare vertices a frame, the
// same draws for kRpProbeFrames frames (a draw needs three moving frames in a row of pairs to be
// learned), then the next slice. The table and the frame state are under g_replay_slots_m.
constexpr uint32_t kRpProbeShare = 4, kRpProbeFrames = 24;

std::atomic<bool> g_rp_movers_on{false};
na::replay_movers::Table g_rp_table;
na::replay_copies::Table g_rp_copies; // under g_replay_slots_m
na::replay_copies::Settled g_rp_settled; // written under it
na::replay_match::Whole g_rp_whole; // under it
std::atomic<uint64_t> g_rp_movers{0}, g_rp_suspects{0}, g_rp_promoted{0}, g_rp_let_go{0}, g_rp_reports{0};
uint64_t g_rp_learn_clock = 0; // reports are dated by their order (under g_replay_slots_m)
na::replay_budget::FrameBudget g_rpb; // core/replay_budget.hpp Choose (the native DX11 producer keeps its own)

// 83b0749/8cc8cb6 runs: noted=240 built=0 twin_queued=0 no_recipe=0, so every draw
// stopped at a gate before the recipe lookup without a count. Each gate is counted.
enum : uint32_t { kGateNotDirect, kGateNoRetain, kGateNoDepth, kGateNoList, kGateOtherDepth, kGateRenderPass, kGateState, kGateBundle, kGatePredicate, kGateStreamOut,
                  kGateRecording, kGateNoPipeline, kGateNoDepthWrite, kGateMsaa, kGateViewport, kGateRootMismatch,
                  kGateRootUnknown, kGateDirectHeap, kGateVsUav, kGateNoVertexBuffer, kGateDepthMatched,
                  kGateViewportNone, kGateViewportOffset, kGateViewportDepthRange, kGateViewportSize, // the four in ViewportUse's order
                  kGateStrip, kGatePatches, kGateCount };

std::atomic<uint64_t> g_rp_gate[kGateCount];
void rp_gate(uint32_t k) { g_rp_gate[k].fetch_add(1, std::memory_order_relaxed); }
std::atomic<uint64_t> g_rp_left_vertices{0}; // of the draws left out without the lock: they were offered, and go to g_rpb with the next draw put to it

// ---- What a draw written down (RecordedRun) needs to know of object motion, without a lock
// What the budget chooses a draw by: the pipeline and how much of what is drawn (its buffers are asked beside this).
uint64_t replay_pick(const void* pso, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4)
{
    uint64_t h = rp_mix(0, reinterpret_cast<uintptr_t>(pso));
    h = rp_mix(h, count | uint64_t(instances) << 32);
    h = rp_mix(h, a2 | uint64_t(static_cast<uint32_t>(a3)) << 32);
    return rp_mix(h, a4 | uint64_t(indexed) << 32);
}

uint64_t replay_buffers(const ReadBuffers& r)
{
    uint64_t vb = 0;
    for (uint32_t left = r.vertex_mask, i = 0; left; ++i, left >>= 1) if (left & 1) vb = rp_mix(vb, r.vertex[i]);
    return r.index_known ? rp_mix(vb, r.index) : vb;
}

HRESULT make_replay_root(ID3D12Device* dev, UINT node, ID3D12RootSignature* game,
                         ID3D12RootSignature** result)
{
    UINT size = 0;
    if (FAILED(game->GetPrivateData(kReplayRootBlob, &size, nullptr)) || !size) return E_INVALIDARG;
    std::vector<uint8_t> blob(size);
    HRESULT hr = game->GetPrivateData(kReplayRootBlob, &size, blob.data());
    if (FAILED(hr)) return hr;
    Microsoft::WRL::ComPtr<ID3D12VersionedRootSignatureDeserializer> decoder;
    hr = D3D12CreateVersionedRootSignatureDeserializer(blob.data(), size, IID_PPV_ARGS(&decoder));
    if (FAILED(hr)) return hr;
    auto desc = *decoder->GetUnconvertedRootSignatureDesc();
    const auto allow = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    switch (desc.Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: desc.Desc_1_0.Flags |= allow; break;
    case D3D_ROOT_SIGNATURE_VERSION_1_1: desc.Desc_1_1.Flags |= allow; break;
    case D3D_ROOT_SIGNATURE_VERSION_1_2: desc.Desc_1_2.Flags |= allow; break;
    default: return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> bytes;
    hr = D3D12SerializeVersionedRootSignature(&desc, &bytes, nullptr);
    if (FAILED(hr)) return hr;
    return o_CreateRootSignature(dev, node, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(result));
}

void so_worker()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    for (;;) {
        std::pair<std::shared_ptr<SoEntry>, ID3D12RootSignature*> job;
        bool may_write = false;
        {
            std::unique_lock<std::mutex> lk(g_so_m);
            g_so_cv.wait(lk, [] { return !g_so_queue.empty(); });
            job = std::move(g_so_queue.front());
            g_so_queue.pop_front();
            may_write = job.first->may_write;
        }
        const HostWorkScope host;
        if (may_write && !ExecutableReadOnly(job.first->recipe->g.VS)) {
            std::lock_guard<std::mutex> lk(g_so_m);
            for (auto& tw : job.first->twins) if (tw.rs.Get() == job.second) tw.state = 3;
            continue;
        }
        const VariantRecipe& r = *job.first->recipe;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = r.g;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        HRESULT hr = make_replay_root(r.dev.Get(), d.NodeMask, job.second, &root);
        d.pRootSignature = root.Get();
        d.PS = {};
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.StencilEnable = FALSE;
        d.DSVFormat = DXGI_FORMAT_UNKNOWN;
        d.NumRenderTargets = 0;
        for (auto& format : d.RTVFormats) format = DXGI_FORMAT_UNKNOWN;
        d.BlendState = {};
        d.SampleDesc = {1, 0};
        d.SampleMask = UINT_MAX;
        d.RasterizerState.ForcedSampleCount = 0;
        static const D3D12_SO_DECLARATION_ENTRY decl{0, "SV_Position", 0, 0, 4, 0};
        static const UINT stride = 16;
        d.StreamOutput = {&decl, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
        d.CachedPSO = {};
        ID3D12PipelineState* t = nullptr;
        if (SUCCEEDED(hr)) hr = o_CreateGraphicsPipelineState(r.dev.Get(), &d, IID_PPV_ARGS(&t));
        const bool ok = SUCCEEDED(hr);
        rp_count(ok ? kRpBuilt : kRpBuildFailed);
        if (!ok) na::eventlog::Emit("draw_replay_pipeline_failed", "hr=0x%08x vs=0x%llx",
            static_cast<unsigned>(hr), static_cast<unsigned long long>(job.first->vs_hash));
        std::lock_guard<std::mutex> lk(g_so_m);
        for (auto& tw : job.first->twins) {
            if (tw.rs.Get() != job.second) continue;
            tw.state = ok ? 1 : 2;
            if (ok) {
                tw.replay_root = std::move(root);
                tw.pso.Attach(t);
            }
            break;
        }
    }
}

std::mutex g_rp_door_m;
na::door::Door g_rp_door; // under g_rp_door_m: making the buffers failed, tried again (core/door.hpp)

void rp_note_vram(const char* why)
{
    uint64_t bytes = na::vram::SizeOf(g_rp_zeros.Get()) + na::vram::SizeOf(g_rp_stamps.Get());
    for (uint32_t i = 0; i < kRpMaxSlots; ++i) bytes += na::vram::SizeOf(rp_slot(i).buf.Get());
    na::vram::Set("draw_replay_dx12", bytes, why);
}

bool rp_ensure_buffers()
{
    if (g_rp_bufs_ok.load(std::memory_order_acquire)) return true;
    std::unique_lock<std::mutex> once(g_rp_door_m, std::try_to_lock); // another list is making them
    if (!once.owns_lock()) return false;
    if (g_rp_bufs_ok.load(std::memory_order_acquire)) return true;
    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    { std::lock_guard<std::mutex> lk(g_so_m); dev = g_rp_device; if (!g_so_worker) { g_so_worker = true; std::thread(so_worker).detach(); } }
    if (!dev || !g_rp_door.Try(GetTickCount64())) return false;
    const HostWorkScope host;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kRpBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (uint32_t i = 0; i < kRpSlots; ++i)
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&rp_slot(i).buf)))) return false;
    { std::lock_guard<std::mutex> lk(g_replay_slots_m); g_rp_slots = kRpSlots; }
    rp_count(kRpSlotsMade, kRpSlots);
    rd.Width = kRpCounterBytes;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_rp_zeros)))) return false;
    rd.Width = uint64_t(kRpMaxSlots) * kRpMaxSegs * 4;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_rp_stamps)))) return false;
    g_rp_door.Open();
    g_rp_bufs_ok.store(true, std::memory_order_release);
    rp_note_vram("draw replay is on: the frames' replayed positions");
    return true;
}

// After a game draw (outermost, not host work): replay it into this frame's slot when it qualifies.
// What the full look found about a pipeline and root signature, for the draws that use them again on this thread.
struct ReplayPrograms {
    const void* pso = nullptr;
    const void* root = nullptr;
    uint64_t gen = 0;
    bool replayable = false;                  // nothing about them stands against it
    std::atomic<uint64_t>* refusal = nullptr; // they never can be; counted here
};

ReplayPrograms* replay_programs(const void* pso, const void* root) // under the shared g_m
{
    thread_local std::array<ReplayPrograms, 64> known;
    auto& p = known[(reinterpret_cast<uintptr_t>(pso) >> 5 ^ reinterpret_cast<uintptr_t>(root) >> 7) % known.size()];
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire); // an address may be another object's after a release
    if (p.pso != pso || p.root != root || p.gen != gen) p = {pso, root, gen};
    return &p;
}
} // namespace

namespace producers12 {
PassOver replay_passes_over(const RecordedRun& run, uint64_t frame, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4)
{
    const RunNote& note = run.note;
    if (note.replay == ReplayRun::Refused || note.replay == ReplayRun::FrameFull) return PassOver::Yes;
    if (note.replay != ReplayRun::Budget && !note.replay_kinds) return PassOver::No;
    const uint64_t verts = uint64_t(count / 3) * 3 * instances, vb = replay_buffers(run.reads);
    // No buffer at all: its shader fetches the vertices itself. One we do not know is for the full look.
    if (!verts || (!vb && (indexed || run.reads.vertex_mask))) return PassOver::No;
    const uint64_t pick = replay_pick(note.replay_pso, indexed, count, instances, a2, a3, a4);
    if (note.replay == ReplayRun::Budget && !g_rp_table.MayMove(vb) && note.replay_rule.LeavesOut(pick, vb, verts)) return PassOver::Yes;
    return note.replay_kinds && g_rp_settled.Has(na::replay_copies::Settled::Name(rp_mix(pick, note.replay_vs), vb, note.replay_width,
                                                                                  note.replay_height, frame)) ? PassOver::Copy : PassOver::No;
}

// `copies`: how many of the run's draws were left out as one of several; `vertices`: of the others.
void replay_note_run(const RunNote& note, uint32_t draws, uint32_t copies, uint64_t vertices)
{
    if (copies) rp_count(kRpCopies, copies);
    draws -= copies;
    if (!draws) return;
    switch (note.replay) {
    case ReplayRun::Refused: if (note.replay_refusal) note.replay_refusal->fetch_add(draws, std::memory_order_relaxed); break;
    case ReplayRun::FrameFull: rp_count(kRpFrameFull, draws); break;
    case ReplayRun::Budget:
        rp_count(kRpNotSampled, draws);
        g_rp_left_vertices.fetch_add(vertices, std::memory_order_relaxed);
        break;
    default: break;
    }
}

// Called from the pipeline-creation hooks for every graphics pipeline (description and stream): keeps a
// creation copy of the ones a scene draw could replay (no hull/domain/geometry stage, no stream output of
// its own), by the same depth rule as the per-draw gate (core/replay_depth.hpp), from the same facts.
void replay_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, const na_ev_pipeline_created& facts)
{
    if (t_host_work || !pso || !d.pRootSignature || !d.VS.pShaderBytecode || d.HS.pShaderBytecode || d.DS.pShaderBytecode ||
        d.GS.pShaderBytecode || d.StreamOutput.NumEntries ||
        na::replay::DepthUseOf(facts.depth_enable == 1, facts.depth_write == 1, facts.blend_enable_mask != 0, facts.depth_func) == na::replay::DepthUse::No ||
        d.PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) return;
    auto e = std::make_shared<SoEntry>();
    e->recipe = recipe_of(dev, d);
    e->rs = d.pRootSignature;
    e->vs_hash = fnv1a(static_cast<const uint8_t*>(d.VS.pShaderBytecode), d.VS.BytecodeLength);
    rp_count(kRpNoted);
    std::lock_guard<std::mutex> lk(g_so_m);
    g_so[canon(pso)] = std::move(e); // a new pipeline at a reused address replaces the old copy
    if (!g_rp_device) g_rp_device = dev;
}

// Close of any list that wrote replay positions: leave the slot buffer in COMMON
// so the next list (in this or a later ExecuteCommandLists) starts from a known state.
void replay_on_close(GL* l)
{
    if (!g_rp_bufs_ok.load(std::memory_order_acquire)) return;
    const uint64_t recording = ListRecording(l);
    if (!recording) return;
    const uint64_t list_id = IdOf(l);
    std::lock_guard<std::mutex> lock(g_replay_slots_m);
    for (uint32_t i = 0; i < g_rp_slots; ++i) {
        auto& slot = rp_slot(i);
        for (auto& x : slot.segs) {
            if (x.list_id != list_id || x.recording != recording) continue;
            const HostWorkScope own;
            if (x.stream_out) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {slot.buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON};
                l->ResourceBarrier(1, &barrier);
                x.stream_out = false;
            }
            if (x.stampable && !x.stamped) {
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> l2;
                if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l2)))) continue;
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {g_rp_stamps.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
                l->ResourceBarrier(1, &barrier);
                const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER stamp{g_rp_stamps->GetGPUVirtualAddress() + uint64_t(x.stamp_index) * 4, x.token};
                const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
                l2->WriteBufferImmediate(1, &stamp, &mode);
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
                l->ResourceBarrier(1, &barrier);
                x.stamped = true;
                rp_count(kRpStamps);
            }
        }
    }
}

void replay_after_draw(GL* l, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4)
{
    const uint64_t frame = g_rp_frame.load(std::memory_order_acquire);
    if (!frame) return;
    // Refused for what is set on the list: so are the draws after it, until that changes (ReplayRun).
    const auto refuse = [](std::atomic<uint64_t>& why) {
        why.fetch_add(1, std::memory_order_relaxed);
        t_run_note.replay = ReplayRun::Refused;
        t_run_note.replay_refusal = &why;
    };
    // This frame has replayed its budget: nothing more to decide for the rest of its draws.
    if (g_rp_full_frame.load(std::memory_order_relaxed) == frame) { rp_count(kRpFrameFull); t_run_note.replay = ReplayRun::FrameFull; return; }
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) { refuse(g_rp_gate[kGateNotDirect]); return; }
    const auto retain = g_rp_retain.load(std::memory_order_acquire);
    if (!retain) { rp_gate(kGateNoRetain); return; }
    uint64_t sel_depth = 0, sel_color = 0;
    GetLiveSelection(&sel_depth, &sel_color);
    if (!sel_depth) { rp_gate(kGateNoDepth); return; }
    ID3D12PipelineState* game_pso = nullptr;
    ID3D12RootSignature* bound_rs = nullptr;
    std::shared_ptr<SoEntry> entry;
    std::vector<ListState::RootArg> arguments;
    uint64_t recording = 0;
    na_object_id list_id = 0;
    ReplayRecord rec{};
    const uint64_t verts = uint64_t(count / 3) * 3 * instances;
    if (!verts) return;
    ReplayPrograms* programs = nullptr;
    uint64_t pick = 0, vs_hash = 0; // pick: what the budget chooses the draw by
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto* ls = list_state_locked(l, &list_id);
        if (!ls) { rp_gate(kGateNoList); return; }
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (ls->cur_ds != sel_depth) { refuse(g_rp_gate[kGateOtherDepth]); return; }
        if (ls->in_render_pass) { refuse(g_rp_gate[kGateRenderPass]); return; }
        if (!ls->pso) { rp_gate(kGateState); return; }
        programs = replay_programs(ls->pso, ls->root_sig[0]);
        if (programs->refusal) { refuse(*programs->refusal); return; }
        if (!ls->restorable) { refuse(g_rp_gate[kGateBundle]); return; }
        if (ls->predicate) { refuse(g_rp_gate[kGatePredicate]); return; }
        if (ls->game_stream_output) { refuse(g_rp_gate[kGateStreamOut]); return; }
        if (!ls->recording_observed.load() || !ls->generation_known.load() || !ls->coverage_complete.load()) { refuse(g_rp_gate[kGateRecording]); return; }
        recording = ls->generation.load() + 1;
        const auto pipeline = g_objs.find(canon(ls->pso));
        if (pipeline == g_objs.end() || pipeline->second.created.size() < sizeof(na_ev_pipeline_created)) { rp_gate(kGateNoPipeline); return; }
        const auto* pc = reinterpret_cast<const na_ev_pipeline_created*>(pipeline->second.created.data());
        // Opaque geometry whose depth is already in the scene depth also qualifies: engines with a
        // depth pre-pass draw their G-buffer pass with depth writes off and an EQUAL / LESS_EQUAL
        // (GREATER_EQUAL when reversed) test. Blended or other-test draws stay out.
        // The same rule as the recipe kept at creation (core/replay_depth.hpp), from the same facts.
        const auto depth_use = na::replay::DepthUseOf(pc->depth_enable == 1, pc->depth_write == 1, pc->blend_enable_mask != 0, pc->depth_func);
        if (depth_use == na::replay::DepthUse::No) { refuse(g_rp_gate[kGateNoDepthWrite]); return; }
        if (depth_use == na::replay::DepthUse::Matched) rp_gate(kGateDepthMatched);
        if (pc->stage_hash[NA_STAGE_GS] || pc->stage_hash[NA_STAGE_HS] || pc->stage_hash[NA_STAGE_DS] || pc->stage_hash[NA_STAGE_MS]) { refuse(g_rp_stat[kRpStages]); return; }
        if (!ls->raster_topology_known || ls->raster_topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
            const bool strip = ls->raster_topology_known && ls->raster_topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
            const bool patches = ls->raster_topology_known && ls->raster_topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
            refuse(strip ? g_rp_gate[kGateStrip] : patches ? g_rp_gate[kGatePatches] : g_rp_stat[kRpTopology]);
            return;
        }
        if (pc->sample_count != 1) { refuse(g_rp_gate[kGateMsaa]); return; }
        if (!ls->raster_viewports_known || !ls->raster_scissors_known || !ls->raster_scissor_count) { refuse(g_rp_gate[kGateViewport]); return; }
        const auto& viewport = ls->raster_viewports[0];
        const auto use = na::replay::ViewportUseOf(ls->raster_viewport_count, viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
                                                   viewport.Height, viewport.MinDepth, viewport.MaxDepth);
        if (use != na::replay::ViewportUse::Whole) { refuse(g_rp_gate[kGateViewportNone + uint32_t(use) - 1]); return; }
        rec.width = static_cast<uint32_t>(viewport.Width);
        rec.height = static_cast<uint32_t>(viewport.Height);
        rec.near_z = viewport.MinDepth; rec.far_z = viewport.MaxDepth;
        const auto& scissor = ls->raster_scissors[0];
        rec.scissor[0] = scissor.left; rec.scissor[1] = scissor.top;
        rec.scissor[2] = scissor.right; rec.scissor[3] = scissor.bottom;
        vs_hash = pc->stage_hash[NA_STAGE_VS];
        pick = replay_pick(ls->pso, indexed, count, instances, a2, a3, a4);
        ReadBuffers& reads = ls->run.reads; // written by the thread that records the list, this one
        reads.vertex_mask = 0;
        reads.index_known = false;
        if (ls->raster_tracking) {
            for (UINT i = 0; i < 32; ++i) if (ls->vertex_mask & (1u << i)) reads.vertex[i] = ls->vertex_buffers[i].BufferLocation;
            reads.vertex_mask = ls->vertex_mask;
            reads.index = ls->index_buffer.BufferLocation;
            reads.index_known = ls->index_known;
            t_run_note.replay_pso = ls->pso;
        }
        const uint64_t vb = replay_buffers(reads);
        if (!vb && (indexed || ls->vertex_mask)) { rp_gate(kGateNoVertexBuffer); return; }
        rec.sig = rp_mix(pick, vs_hash); rec.vb = vb;
        rec.shape = rp_mix(replay_pick(nullptr, indexed, count, instances, a2, a3, a4), vs_hash) | 1;
        if (na::replay_unmatched::Kept(frame))
            rec.pieces = {rp_mix(reinterpret_cast<uintptr_t>(ls->pso), vs_hash) | 1, vb, 0, count, instances, a2, a4, a3};
    }
    const uint64_t budget = g_rp_budget.load(std::memory_order_relaxed);
    const bool movers = g_rp_movers_on.load(std::memory_order_relaxed);
    // Known from here on: what the budget would say of the draws after this one.
    const auto note_rule = [&] {
        if (programs->replayable && t_run_note.replay_pso && na::replay_budget::RuleOf(g_rpb, frame, budget, movers, t_run_note.replay_rule)) t_run_note.replay = ReplayRun::Budget;
    };
    // One of several that cannot be told apart is left out, with what was kept of the first. Under g_replay_slots_m, once a draw.
    bool looked = false;
    const auto one_of_several = [&] {
        if (std::exchange(looked, true)) return false;
        if (programs->replayable && t_run_note.replay_pso) {
            t_run_note.replay_kinds = true;
            t_run_note.replay_vs = vs_hash;
            t_run_note.replay_width = rec.width;
            t_run_note.replay_height = rec.height;
        }
        const auto say = g_rp_copies.Look(rec.sig, rec.vb, rec.width, rec.height, frame, na::replay_match::Crowd(rec.shape, rec.vb));
        if (say == na::replay_copies::Say::Alone) return false;
        if (RpSlot* const slot = say == na::replay_copies::Say::Again ? rp_find(frame) : nullptr; slot && !slot->sealed)
            for (auto& x : slot->segs) if (na::replay_copies::Drop(x.draws, rec)) break;
        if (say != na::replay_copies::Say::Known) // a second one came: the others of this picture need no look
            g_rp_settled.Add(na::replay_copies::Settled::Name(rec.sig, rec.vb, rec.width, rec.height, frame));
        rp_count(kRpCopies);
        return true;
    };
    std::atomic<uint64_t>* may_write = nullptr; // what the root signature shows the vertex shader that could be written to; counted here if the shader does
    // A draw the budget leaves out needs none of what follows. Only once these programs are known to be replayable: what can
    // never be replayed was not offered.
    if (budget && movers && programs->replayable) {
        std::lock_guard<std::mutex> replay_lock(g_replay_slots_m);
        note_rule();
        if (!g_rp_table.MayMove(rec.vb) && na::replay_budget::LeftOut(g_rpb, frame, budget, movers, pick, rec.vb, verts)) {
            rp_count(kRpNotSampled);
            return;
        }
        if (frame == g_rp_frame.load(std::memory_order_acquire) && one_of_several()) return;
    }
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto* ls = list_state_locked(l, &list_id);
        if (!ls || !ls->pso) { rp_gate(kGateNoList); return; }
        std::lock_guard<std::mutex> bl(ls->bind_m);
        const auto never = [&](std::atomic<uint64_t>& why) { programs->refusal = &why; refuse(why); };
        {
            std::lock_guard<std::mutex> lk(g_so_m);
            const auto it = g_so.find(canon(ls->pso));
            if (it == g_so.end()) { never(g_rp_stat[kRpNoRecipe]); return; }
            entry = it->second;
        }
        if (entry->vs_hash != vs_hash) { never(g_rp_stat[kRpHashMismatch]); return; } // a pipeline we never saw created
        const void* root_key = canon(entry->rs.Get());
        if (canon(ls->root_sig[0]) != root_key) { never(g_rp_gate[kGateRootMismatch]); return; }
        const auto root = g_objs.find(root_key);
        if (root == g_objs.end() || root->second.created.size() < sizeof(na_ev_root_signature_created)) { never(g_rp_gate[kGateRootUnknown]); return; }
        const auto* metadata = reinterpret_cast<const na_ev_root_signature_created*>(root->second.created.data());
        // Executing a shader twice must not duplicate writes through a vertex-visible
        // UAV or through a directly indexed descriptor heap. Games share one root signature between
        // many shaders, so showing one is not using it: the shader itself is asked (so_worker).
        if (metadata->hdr.flags & (NA_EVF_TRUNCATED | NA_EVF_METHOD_UNOBSERVED)) { never(g_rp_gate[kGateRootUnknown]); return; }
        if (metadata->flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) may_write = &g_rp_gate[kGateDirectHeap];
        for (const auto& param : root->second.root_params) {
            if (param.visibility != D3D12_SHADER_VISIBILITY_ALL && param.visibility != D3D12_SHADER_VISIBILITY_VERTEX) continue;
            if (param.param_type == NA_ROOT_UAV) may_write = &g_rp_gate[kGateVsUav];
            if (param.param_type != NA_ROOT_TABLE) continue;
            const auto& ranges = root->second.root_ranges;
            if (param.first_range > ranges.size() || param.count > ranges.size() - param.first_range) { never(g_rp_gate[kGateRootUnknown]); return; }
            for (uint32_t i = 0; i < param.count; ++i)
                if (ranges[param.first_range + i].range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) may_write = &g_rp_gate[kGateVsUav];
        }
        if (!may_write) programs->replayable = true;
        bound_rs = entry->rs.Get();
        game_pso = ls->pso;
        if (g_mip_switched.load(std::memory_order_relaxed) && ls->mip_level >= 0) {
            bool untwinned = false;
            bound_rs = mip_swap_locked(ls->mip_level, ls->af_latched, bound_rs, false, &untwinned);
            game_pso = mip_swap_locked(ls->mip_level, ls->af_latched, game_pso, true, &untwinned);
            if (untwinned) { rp_count(kRpUntwinned); return; }
        }
    }
    if (!rp_ensure_buffers() || g_rp_device.Get() != entry->recipe->dev.Get()) return;
    ID3D12PipelineState* so = nullptr;
    ID3D12RootSignature* replay_root = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_so_m);
        SoTwin* tw = nullptr;
        for (auto& t : entry->twins) if (t.rs.Get() == bound_rs) { tw = &t; break; }
        if (!tw) {
            entry->twins.push_back(SoTwin{bound_rs, nullptr, nullptr, 0});
            entry->may_write = may_write != nullptr;
            g_so_queue.emplace_back(entry, bound_rs);
            g_so_cv.notify_one();
            rp_count(kRpNoTwin);
            return;
        }
        if (tw->state == 0) { rp_count(kRpBuilding); return; }
        if (tw->state == 2) { rp_count(kRpFailedTwin); return; }
        if (tw->state == 3) { programs->refusal = may_write ? may_write : &g_rp_gate[kGateVsUav]; refuse(*programs->refusal); return; }
        programs->replayable = true;
        so = tw->pso.Get();
        replay_root = tw->replay_root.Get();
    }
    if (replay_root != bound_rs) {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        auto* ls = list_state_locked(l, &id);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        arguments = ls->args[0];
    }
    const auto bind = [&](ID3D12RootSignature* root) {
        l->SetGraphicsRootSignature(root);
        for (UINT i = 0; i < arguments.size(); ++i) {
            const auto& arg = arguments[i];
            switch (arg.type) {
            case 1: l->SetGraphicsRootDescriptorTable(i, {arg.value}); break;
            case 2: l->SetGraphicsRootConstantBufferView(i, arg.value); break;
            case 3: l->SetGraphicsRootShaderResourceView(i, arg.value); break;
            case 4: l->SetGraphicsRootUnorderedAccessView(i, arg.value); break;
            case 5:
                if (!arg.consts.empty())
                    l->SetGraphicsRoot32BitConstants(i, static_cast<UINT>(arg.consts.size()), arg.consts.data(), 0);
                break;
            default: break;
            }
        }
    };
    std::lock_guard<std::mutex> replay_lock(g_replay_slots_m);
    if (frame != g_rp_frame.load(std::memory_order_acquire) || one_of_several()) return;
    if (budget) {
        namespace rb = na::replay_budget;
        bool closed = false;
        g_rpb.offered += g_rp_left_vertices.exchange(0, std::memory_order_relaxed);
        const rb::Choice choice = rb::Choose(g_rpb, frame, budget, movers, movers && g_rp_table.IsMover(rec.sig, rec.vb), pick, rec.vb, verts,
                                             {kRpRotateFrames, kRpProbeShare, kRpProbeFrames}, &closed);
        g_rp_threshold_seen.store(g_rpb.threshold, std::memory_order_relaxed);
        note_rule();
        switch (choice) {
        case rb::Choice::MoverLeftOut: rp_count(kRpMoverLeftOut); return;
        case rb::Choice::MoverAdmit: rp_count(kRpMoverDraws); rp_count(kRpMoverVerts, verts); break;
        case rb::Choice::DrawTooLarge: rp_count(kRpDrawTooLarge); return;
        case rb::Choice::NotSampled: rp_count(kRpNotSampled); return;
        case rb::Choice::FrameFull:
            // Without movers nothing later in the frame can be admitted: leave at the door from here on.
            if (closed) g_rp_full_frame.store(frame, std::memory_order_relaxed);
            rp_count(kRpFrameFull);
            return;
        case rb::Choice::Admit:
            if (movers) rp_count(kRpProbeVerts, verts);
            break;
        }
    }
    const HostWorkScope own;
    RpSlot* found = rp_find(frame);
    uint32_t slot_index = found ? static_cast<uint32_t>(found - &rp_slot(0)) : 0;
    if (!found) {
        // A free slot that is not the previous frame's (J2 reads it as history), nor that of the last frame DLSS got.
        const uint64_t delivered = g_rp_delivered.load(std::memory_order_acquire);
        bool waited = false;
        for (uint32_t i = 0; i < g_rp_slots && !found; ++i) {
            RpSlot& c = rp_slot(i);
            if (c.frame + 1 == frame || (delivered && c.frame == delivered) || !c.Free()) continue;
            if (c.Unretired()) { waited = true; continue; }
            found = &c; slot_index = i;
        }
        if (!found && g_rp_slots < kRpMaxSlots) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kRpBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            RpSlot& c = rp_slot(g_rp_slots);
            if (SUCCEEDED(g_rp_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.buf)))) {
                found = &c; slot_index = g_rp_slots++;
                rp_count(kRpSlotsMade);
                rp_note_vram("draw replay needed one more frame's positions");
            }
        }
        if (!found) {
            if (waited) rp_count(kRpReuseUnretired);
            rp_count(kRpNotReady);
            return;
        }
        RpSlot& slot = *found;
        slot.reader.reset();
        slot.segs.clear();
        slot.frame = frame;
        slot.sealed = false;
        slot.verts = 0;
        slot.counters = 0;
    }
    RpSlot& slot = *found;
    if (slot.sealed) { rp_count(kRpOtherList); return; }
    RpSlot::Seg* seg = nullptr;
    for (auto& x : slot.segs) if (x.list_id == list_id && x.recording == recording) { seg = &x; break; }
    if (!seg) {
        if (slot.segs.size() >= kRpMaxSegs) { rp_count(kRpOverflow); return; }
        auto use = retain(l);
        if (!use) return;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> l2;
        const bool stampable = SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l2)));
        const uint32_t index = slot_index * kRpMaxSegs + static_cast<uint32_t>(slot.segs.size());
        uint32_t token = 0;
        while (!token) token = g_rp_token.fetch_add(1, std::memory_order_relaxed) + 1;
        slot.segs.push_back({});
        seg = &slot.segs.back();
        seg->writer = std::move(use);
        seg->list_id = list_id;
        seg->recording = recording;
        seg->stamp_index = index;
        seg->token = token;
        seg->stampable = stampable;
        rp_count(kRpSegments);
    }
    if (seg->next_counter == seg->block_end) { // a fresh block of filled-size counters, zeroed in THIS list
        if (slot.counters + kRpBlock > kRpCounters) { rp_count(kRpOverflow); return; }
        const uint32_t block = slot.counters;
        slot.counters += kRpBlock;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {slot.buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_DEST};
        if (seg->stream_out) l->ResourceBarrier(1, &barrier); // else COMMON, promoted by the copy
        l->CopyBufferRegion(slot.buf.Get(), uint64_t(block) * 16, g_rp_zeros.Get(), 0, uint64_t(kRpBlock) * 16);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        l->ResourceBarrier(1, &barrier);
        seg->stream_out = true;
        seg->next_counter = block;
        seg->block_end = block + kRpBlock;
    }
    const uint64_t first = slot.verts;
    const uint32_t ci = seg->next_counter;
    if (verts > (kRpBytes - kRpCounterBytes) / 16 - first) {
        rp_count(kRpOverflow);
        return;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS base = slot.buf->GetGPUVirtualAddress();
    D3D12_STREAM_OUTPUT_BUFFER_VIEW view{base + kRpCounterBytes + first * 16, verts * 16, base + uint64_t(ci) * 16};
    if (replay_root != bound_rs) bind(replay_root);
    l->SetPipelineState(so);
    l->SOSetTargets(0, 1, &view);
    if (indexed) l->DrawIndexedInstanced(count, instances, a2, a3, a4);
    else l->DrawInstanced(count, instances, a2, a4);
    const D3D12_STREAM_OUTPUT_BUFFER_VIEW unbound{};
    l->SOSetTargets(0, 1, &unbound);
    if (replay_root != bound_rs) bind(bound_rs);
    l->SetPipelineState(game_pso);
    rec.first = static_cast<uint32_t>(first);
    rec.verts = static_cast<uint32_t>(verts);
    rp_count(kRpReplayed);
    rp_count(kRpVerts, verts);
    slot.verts += verts;
    ++seg->next_counter;
    seg->draws.push_back(rec);
}
} // namespace producers12

void SetDepthWriteEvidence(bool on) { g_de_on.store(on, std::memory_order_relaxed); }

DepthWriteEvidence ListDepthWriteEvidence(ID3D12CommandList* list, uint64_t depth)
{
    DepthWriteEvidence e;
    if (!list || !depth) return e;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* ls = list_state_locked(list, &id);
    if (!ls) return e;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    const DepthWrites& d = ls->de;
    if (d.depth != depth) return e; // nothing recorded about this depth
    e.depth = d.depth;
    e.less = d.less; e.greater = d.greater; e.equal = d.equal; e.other = d.other;
    e.clears = d.clears; e.clear_mixed = d.clear_mixed;
    std::memcpy(&e.clear, &d.clear_bits, sizeof d.clear_bits);
    return e;
}

void SetDrawReplayBudget(uint64_t expanded_vertices)
{
    g_rp_budget.store(expanded_vertices, std::memory_order_relaxed);
}

void SetDrawReplayMovers(bool on)
{
    if (g_rp_movers_on.exchange(on, std::memory_order_relaxed) == on || on) return;
    std::lock_guard<std::mutex> lock(g_replay_slots_m); // turned off: what was learned goes with it
    g_rp_table.Clear();
    g_rp_movers.store(0, std::memory_order_relaxed);
    g_rp_suspects.store(0, std::memory_order_relaxed);
}

void ReplayLearn(const ReplayObservation* seen, size_t count)
{
    if (!seen || !count || !g_rp_movers_on.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_replay_slots_m);
    ++g_rp_learn_clock;
    for (size_t i = 0; i < count; ++i) g_rp_table.Report(seen[i].sig, seen[i].vb, seen[i].visible, seen[i].apart, g_rp_learn_clock);
    g_rp_reports.fetch_add(count, std::memory_order_relaxed);
    g_rp_movers.store(g_rp_table.Movers(), std::memory_order_relaxed);
    g_rp_suspects.store(g_rp_table.Suspects(), std::memory_order_relaxed);
    g_rp_promoted.store(g_rp_table.Promoted(), std::memory_order_relaxed);
    g_rp_let_go.store(g_rp_table.LetGo(), std::memory_order_relaxed);
}

void SetDrawReplay(uint64_t frame, ReplayRetain retain)
{
    // Starting again: what the last time left uncounted is not this one's.
    if (retain && !g_rp_frame.load(std::memory_order_relaxed)) g_rp_left_vertices.store(0, std::memory_order_relaxed);
    g_rp_retain.store(retain, std::memory_order_release);
    g_rp_frame.store(retain ? frame : 0, std::memory_order_release);
    if (!retain) g_rp_delivered.store(0, std::memory_order_release);
}

void DrawReplayDelivered(uint64_t frame) { g_rp_delivered.store(frame, std::memory_order_release); }

bool ReplayTakeFrame(GL* list, ID3D12CommandQueue* queue, ReplayFrame* f, float border, bool ours, const float* held, uint64_t picture)
{
    *f = ReplayFrame{};
    if (!list || !queue || !g_rp_bufs_ok.load(std::memory_order_acquire)) return false;
    const uint64_t recording = ours ? 0 : ListRecording(list); // nothing in the frame was recorded in our own list
    const uint64_t list_id = ours ? 0 : IdOf(list);
    const auto retain = g_rp_retain.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(g_replay_slots_m);
    const uint64_t kept_now = g_rp_frame.load(std::memory_order_acquire), frame = na::handover::DrawsOf(picture, kept_now);
    if (frame < 2 || !(recording || ours) || !retain) return false;
    RpSlot* cur_slot = rp_find(frame);
    if (!cur_slot || cur_slot->segs.empty()) { rp_count(kRpTakeUnclaimed); return false; }
    auto& cur = *cur_slot;
    if (cur.sealed) { rp_count(kRpTakeSealed); return false; }
    // Positions this list may read now: its own (recorded earlier in this same
    // list) and those of other lists already submitted to this queue (same-queue
    // order). A list still unsubmitted could execute after us: left out.
    // A list not yet submitted is used too when its segment is stamped at its
    // Close: the replay shader then checks the stamp on the GPU (see kRpMaxSegs).
    // Every other list's draws are checked too (a stale re-execution of an
    // older writer rewrites its own token, which then no longer matches).
    bool own = false, other = false;
    for (auto& x : cur.segs) {
        const bool mine = x.list_id == list_id && x.recording == recording;
        const bool ready = mine || (x.writer && x.writer->Ready(queue));
        if (!ready && !(x.writer && x.stampable)) { rp_count(kRpPendingSegs); continue; }
        if (!ready) rp_count(kRpPendingStamped);
        own |= mine; other |= !mine;
        const size_t at = f->cur_draws.size();
        f->cur_draws.insert(f->cur_draws.end(), x.draws.begin(), x.draws.end());
        if (!mine && (!ready || x.stamped)) for (size_t i = at; i < f->cur_draws.size(); ++i) {
            f->cur_draws[i].check = x.stamp_index + 1;
            f->cur_draws[i].token = x.token;
        }
    }
    if (f->cur_draws.empty()) { rp_count(kRpTakeOtherList); return false; }
    auto reader = retain(list);
    if (!reader) return false;
    cur.sealed = true;
    uint64_t left_out = 0;
    for (const uint32_t k : {kRpNotSampled, kRpFrameFull, kRpDrawTooLarge, kRpOverflow, kRpPendingSegs, kRpNoTwin, kRpBuilding})
        left_out += g_rp_stat[k].load(std::memory_order_relaxed);
    cur.kept = {g_rp_whole.Next(left_out), g_rp_copies.TakeCrowds(frame)};
    f->kept = cur.kept;
    cur.border = border;
    for (int k = 0; k < 2; ++k) f->cur_held[k] = cur.held[k] = held ? held[k] : 0.f;
    cur.reader = reader;
    rp_count(kRpTaken);
    f->cur = cur.buf.Get();
    f->cur_in_list = own;
    f->stamps = g_rp_stamps.Get();
    f->data_offset = kRpCounterBytes;
    // The frame before is the one DLSS got last: a game may show pictures in between that it drew no scene for.
    const uint64_t delivered = g_rp_delivered.load(std::memory_order_acquire);
    RpSlot* prev_slot = delivered && delivered < frame ? rp_find(delivered) : nullptr;
    if (prev_slot && prev_slot->sealed && !prev_slot->segs.empty()) {
        auto& prev = *prev_slot;
        bool ready = true;
        for (const auto& x : prev.segs) ready &= x.writer && x.writer->Ready(queue);
        if (ready) {
            prev.reader = reader;
            f->prev = prev.buf.Get();
            f->prev_border = prev.border;
            f->prev_kept = std::move(prev.kept);
            prev.kept = {};
            std::copy_n(prev.held, 2, f->prev_held);
            for (auto& x : prev.segs) {
                const size_t at = f->prev_draws.size();
                f->prev_draws.insert(f->prev_draws.end(), x.draws.begin(), x.draws.end());
                x.draws.clear();
                if (x.stamped) for (size_t i = at; i < f->prev_draws.size(); ++i) {
                    f->prev_draws[i].check = x.stamp_index + 1;
                    f->prev_draws[i].token = x.token;
                }
            }
        }
    }
    (void)other;
    return true;
}

bool ReleaseDrawReplayBuffers()
{
    if (!g_rp_bufs_ok.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(g_replay_slots_m);
    for (uint32_t i = 0; i < g_rp_slots; ++i) {
        const RpSlot& s = rp_slot(i);
        if (!s.Free() || s.Unretired()) return false; // a frame in flight still writes or reads it: later
    }
    g_rp_bufs_ok.store(false, std::memory_order_release);
    for (uint32_t i = 0; i < kRpMaxSlots; ++i) {
        RpSlot& s = rp_slot(i);
        s.buf.Reset(); s.reader.reset(); s.segs.clear(); s.frame = 0; s.verts = 0; s.counters = 0; s.sealed = false;
    }
    g_rp_slots = 0;
    g_rp_zeros.Reset();
    g_rp_stamps.Reset();
    rp_note_vram("draw replay has been off for a few seconds: its buffers are released");
    return true;
}

void GetDrawReplayStats(DrawReplayStats* out)
{
    const auto v = [](uint32_t k) { return g_rp_stat[k].load(std::memory_order_relaxed); };
    out->replayed = v(kRpReplayed); out->vertices = v(kRpVerts); out->twin_queued = v(kRpNoTwin); out->twin_building = v(kRpBuilding);
    out->twin_failed = v(kRpFailedTwin); out->overflow = v(kRpOverflow); out->topology = v(kRpTopology); out->stages = v(kRpStages);
    out->untwinned = v(kRpUntwinned); out->no_recipe = v(kRpNoRecipe); out->not_ready = v(kRpNotReady); out->built = v(kRpBuilt);
    out->build_failed = v(kRpBuildFailed); out->noted = v(kRpNoted); out->hash_mismatch = v(kRpHashMismatch);
    out->other_list = v(kRpOtherList); out->take_unclaimed = v(kRpTakeUnclaimed); out->take_other_list = v(kRpTakeOtherList);
    out->take_sealed = v(kRpTakeSealed); out->taken = v(kRpTaken);
    out->segments = v(kRpSegments); out->pending_segments = v(kRpPendingSegs);
    out->pending_stamped = v(kRpPendingStamped); out->stamps = v(kRpStamps); out->reuse_unretired = v(kRpReuseUnretired); out->slots = v(kRpSlotsMade);
    out->copies = v(kRpCopies); out->not_sampled = v(kRpNotSampled); out->draw_too_large = v(kRpDrawTooLarge); out->frame_full = v(kRpFrameFull);
    out->budget = g_rp_budget.load(std::memory_order_relaxed); out->budget_threshold = g_rp_threshold_seen.load(std::memory_order_relaxed);
    out->movers_on = g_rp_movers_on.load(std::memory_order_relaxed);
    out->movers = g_rp_movers.load(std::memory_order_relaxed); out->suspects = g_rp_suspects.load(std::memory_order_relaxed);
    out->promoted = g_rp_promoted.load(std::memory_order_relaxed); out->let_go = g_rp_let_go.load(std::memory_order_relaxed);
    out->mover_draws = v(kRpMoverDraws); out->mover_verts = v(kRpMoverVerts); out->movers_left_out = v(kRpMoverLeftOut);
    out->probe_verts = v(kRpProbeVerts); out->reports = g_rp_reports.load(std::memory_order_relaxed);
    static const char* const names[kGateCount] = {"not_direct", "no_retain", "no_depth", "no_list", "other_depth", "render_pass", "no_pso", "bundle", "predicated", "stream_out",
        "recording", "no_pipeline", "no_depth_write", "msaa", "viewport", "root_mismatch", "root_unknown", "direct_heap", "vs_uav", "no_vb", "admitted_depth_tested",
        "viewport_none", "viewport_offset", "viewport_depth_range", "viewport_size", "topology_strip", "topology_patches"};
    int used = 0;
    out->gates[0] = 0;
    for (uint32_t k = 0; k < kGateCount; ++k) {
        const uint64_t n = g_rp_gate[k].load(std::memory_order_relaxed);
        if (!n || used >= int(sizeof out->gates) - 1) continue;
        const int w = std::snprintf(out->gates + used, sizeof out->gates - used, "%s%s=%llu", used ? " " : "", names[k], (unsigned long long)n);
        if (w > 0) used = (std::min)(int(sizeof out->gates) - 1, used + w);
    }
}

bool DecodeSceneViewportJitter(uint64_t packed, uint32_t* frame, float* x, float* y)
{
    if (!packed) return false;
    if (frame) *frame = static_cast<uint32_t>(packed >> 32);
    if (x) *x = vpj_axis(packed, 16);
    if (y) *y = vpj_axis(packed, 0);
    return true;
}

bool SceneRasterFor(ID3D12CommandList* list, uint64_t depth, SceneRaster& out)
{
    out = {};
    if (!depth) return false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        auto* ls = list ? list_state_locked(list, &id) : nullptr;
        if (ls) {
            std::lock_guard<std::mutex> bl(ls->bind_m);
            if (ls->vpj_scene && ls->vpj_depth == depth) {
                out = {ls->vpj_scene, ls->vpj_scene_border, true};
                return true;
            }
        }
    }
    // Another recording drew the scene. Its pin counts only for this depth and for the sample the
    // frame being recorded now carries (a pin left from an earlier frame says nothing about this one).
    const uint64_t current = g_vpj.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> pin(g_vpj_pinned_m);
    const auto& viewport = g_vpj_pinned.viewport;
    if (!current || viewport.packed != current || g_vpj_pinned.depth != depth) return false;
    out = {viewport.packed, viewport.border, false};
    return true;
}

} // namespace na::observe
