// Watching DirectX 12 games: reading small samples of the game's pictures and buffers back from the graphics card.
#include "host_dx12/observe/producers_parts.hpp"

namespace na::observe {

namespace producers12 {
std::atomic<ExecFn> g_exec_forward{nullptr}; // the game host's original ExecuteCommandLists

// C9B-REVIEW-2 #1: the sample store is immortal (never destroyed), so the
// detached worker can never touch a destroyed mutex/vector during CRT
// teardown; entries still holding D3D objects at exit are deliberately leaked.
std::mutex& g_samples_m = *new std::mutex;

std::vector<std::unique_ptr<Sample>>& g_samples = *new std::vector<std::unique_ptr<Sample>>;
std::atomic<uint32_t> g_armed{0}; // armed requests: submissions on observed queues serialize while > 0
std::atomic<uint32_t> g_workers_started{0};  // stats
std::atomic<bool> g_worker_paused{false};    // test seam: no maintenance ticks
std::atomic<bool> g_fail_worker_start{false}; // test seam: thread creation fails
std::atomic<bool> g_fail_sample_signal{false}; // test seam: the host fence signal is refused after the copy was submitted
void (*g_acquire_probe)() = nullptr;         // test seam: after the game's submission returned, before servicing
std::once_flag g_install_once;
bool g_install_ok = false;
std::vector<void*> g_targets; // install thread only
char g_shared_report[256] = {};
std::vector<Patched> g_patched; // install thread only: rollback on a failed installation
} // namespace producers12

namespace {
uint64_t g_known_epoch = 0;     // under g_known_m: incremented by every store reset

void known_reset_locked(ResKnown& k, KnownReset why)
{
    k.reset_why = why;
    k.queue = 0;
    k.has_all = false;
    k.all = kStatePending;
    k.subs.clear();
}

// Entries stay (eligibility and in-flight marks are kept); states become unknown.
void known_clear_locked()
{
    for (auto& kv : g_known) known_reset_locked(kv.second, kResetStoreClear);
    ++g_known_epoch;
    g_c.known_clears.fetch_add(1);
}

// Copy ordering window (P3-R8 follow-up, per queue): from the start of
// the evidence submission until the host copy is submitted, no other operation
// may start on that queue. Unlocked operations (nested re-entry from another
// thread's forwarded submission, or a submitter that began before any sample
// was armed) are detected because every observed operation begins an
// occurrence and takes a ticket. Once the copy is submitted, the queue's FIFO
// order puts every later operation (including application fence signals)
// after it, so later operations cannot invalidate it.
thread_local QueueState* t_service_qs = nullptr;

thread_local uint64_t t_service_ticket = 0;

bool ordering_window_intact()
{
    return t_service_qs && t_service_qs->occurrences.LastTicket() == t_service_ticket;
}

uint64_t now_ms() { return GetTickCount64(); }
constexpr uint32_t kStateUnknown = 0xFFFFFFFFu; // pending split barrier / invalidated evidence
std::condition_variable& g_samples_cv = *new std::condition_variable;
std::atomic<uint64_t> g_next_token{1};
bool g_worker_started = false;               // under g_samples_m: exactly one worker per process
std::atomic<bool> g_samples_quit{false};     // set at teardown: the worker stops before any static it reads is destroyed
std::thread* g_worker = nullptr;             // immortal, never detached: teardown waits on its own handle
constexpr size_t kMaxSamples = 8;     // active leases (released-in-flight included, quarantined excluded)
constexpr size_t kMaxSampleEntries = 64; // hard ceiling including quarantined entries (G3-07)
constexpr uint64_t kMaxSampleBytes = 64ull << 20;

void free_gpu_objects(Sample& s)
{
    if (s.readback) s.readback->Release();
    if (s.list) s.list->Release();
    if (s.alloc) s.alloc->Release();
    if (s.fence) s.fence->Release();
    if (s.source) s.source->Release();
    s.readback = nullptr;
    s.list = nullptr;
    s.alloc = nullptr;
    s.fence = nullptr;
    s.source = nullptr;
}

// Host-owned worker (C9B review): completion, readback, expiry, scope and
// freeing happen here, never inside a game submission callback.
void worker_tick_locked()
{
    const uint64_t now = now_ms();
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    for (auto it = g_samples.begin(); it != g_samples.end();) {
        Sample& s = **it;
        const bool in_scope = session && session == s.session && epoch == s.epoch;
        if (s.fence) {
            const uint64_t done = s.fence->GetCompletedValue();
            if (done == UINT64_MAX) { // device removed: nothing can still run
                free_gpu_objects(s);
                if (s.status == NA_SAMPLE_IN_FLIGHT || s.status == NA_SAMPLE_FAILED) fail(s, NA_SAMPLE_DEVICE_LOST, NA_SAMPLE_OK);
            } else if (s.signaled && done >= s.fence_value) {
                if (s.status == NA_SAMPLE_IN_FLIGHT && !s.released && in_scope) {
                    void* p = nullptr;
                    const D3D12_RANGE rr{0, static_cast<SIZE_T>(s.bytes)};
                    if (SUCCEEDED(s.readback->Map(0, &rr, &p)) && p) {
                        s.data.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + s.bytes);
                        const D3D12_RANGE none{0, 0};
                        s.readback->Unmap(0, &none);
                        s.status = NA_SAMPLE_READY;
                        s.ready_at = now;
                    } else {
                        fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS);
                    }
                }
                free_gpu_objects(s);
            }
            // !signaled: quarantined (SUBMIT_FAILED) until the device is removed.
        }
        scope_check_locked(s, session, epoch);
        const uint32_t expiry = s.req.expiry_ms ? s.req.expiry_ms : 2000;
        if (s.status == NA_SAMPLE_READY && now - s.ready_at > expiry) fail(s, NA_SAMPLE_EXPIRED, NA_SAMPLE_OK);
        const uint32_t arm = s.req.arm_timeout_ms ? s.req.arm_timeout_ms : 5000;
        if (s.status == NA_SAMPLE_ARMED && now - s.armed_at > arm) fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_TIMEOUT);
        if (s.released && !s.gpu_objects()) {
            it = g_samples.erase(it);
            continue;
        }
        ++it;
    }
    recount_armed_locked();
}

// Teardown quiescence (C9B-REVIEW-2 #1, C9B-REVIEW-3 #2). A function-local
// static constructed when the worker starts, i.e. after every namespace-scope
// static the worker reads, so it is destroyed before them. Its destructor
// returns only once the worker THREAD HAS EXITED, which is the proof that no
// tick is in progress or can start:
//  - worker already gone (the OS terminates every other thread before DLL
//    static destruction at process exit, possibly while it held the lock):
//    the handle is signaled, nothing to do, the lock is never touched;
//  - worker alive (EXE exit(), static destruction before ExitProcess): it is
//    not holding the lock forever, so we take it, set quit under it (no lost
//    wakeup against the predicate wait), and wait for the thread to exit.
struct WorkerQuiesce {
    ~WorkerQuiesce()
    {
        if (!g_worker) return;
        // The thread object is immortal and never detached, so its handle is
        // valid for the whole process: there is no failure path without one.
        const HANDLE h = static_cast<HANDLE>(g_worker->native_handle());
        if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0) {
            {
                std::lock_guard<std::mutex> lock(g_samples_m);
                g_samples_quit.store(true, std::memory_order_release);
            }
            g_samples_cv.notify_all();
            WaitForSingleObject(h, INFINITE);
        }
    }
};

// False when the worker could not be started (the request is then refused).
bool ensure_worker_locked()
{
    if (g_worker_started) return true; // exactly once, whatever the thread object's state
    static WorkerQuiesce quiesce;      // constructed before the thread can exist
    (void)quiesce;
    auto body = [] {
        na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
        std::unique_lock<std::mutex> lock(g_samples_m);
        for (;;) {
            if (g_samples_quit.load(std::memory_order_acquire)) return;
            if (g_samples.empty()) g_samples_cv.wait(lock, [] { return !g_samples.empty() || g_samples_quit.load(); });
            else g_samples_cv.wait_for(lock, std::chrono::milliseconds(2));
            if (g_samples_quit.load(std::memory_order_acquire)) return;
            if (!g_worker_paused.load(std::memory_order_acquire)) worker_tick_locked();
        }
    };
    try {
        if (g_fail_worker_start.load()) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        g_worker = new std::thread(body); // immortal: never joined, detached or destroyed
    } catch (...) {
        g_worker = nullptr;
        return false; // not started: a later request retries
    }
    g_worker_started = true;
    g_workers_started.fetch_add(1);
    return true;
}

bool state_ok_for_queue(uint32_t state, D3D12_COMMAND_LIST_TYPE type)
{
    if (state == kStateUnknown || state == D3D12_RESOURCE_STATE_COMMON) return false; // pending split / implicit promotion
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) return true;
    // Compute queues cannot transition graphics-only states.
    const uint32_t graphics_only = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                   D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_RESOLVE_DEST |
                                   D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    return type == D3D12_COMMAND_LIST_TYPE_COMPUTE && !(state & graphics_only);
}

bool block_compressed(DXGI_FORMAT f)
{
    return (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) || (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB);
}

bool depth_format(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D16_UNORM || f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

// C9B-REVIEW-2 #4: a depth-stencil resource is recognised by its flag, not its
// format: R32_TYPELESS / R16_TYPELESS with ALLOW_DEPTH_STENCIL carry the same
// whole-subresource copy restriction as the typed D formats.
bool depth_resource(const D3D12_RESOURCE_DESC& d)
{
    return depth_format(d.Format) || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
}

// The copyable footprint of plane 0 is R32_TYPELESS for BOTH packed families,
// but the bits differ (24-bit UNORM in the low bits vs a 32-bit float), so the
// sample reports an unambiguous format describing the copied bytes.
DXGI_FORMAT depth_plane_format(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Validates the request against the resource (C9B-R6). Fills the region.
uint32_t validate_locked(Sample& s, ID3D12Device* dev, const D3D12_RESOURCE_DESC& d)
{
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1) return NA_SAMPLE_E_UNSUPPORTED;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) return NA_SAMPLE_E_UNSUPPORTED; // implicit decay
    D3D12_FEATURE_DATA_FORMAT_INFO fi{d.Format, 0};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &fi, sizeof(fi)))) return NA_SAMPLE_E_UNSUPPORTED;
    // Packed depth-stencil (D24S8, D32S8X24 and their typeless families): the
    // request names a plane-0 (depth) subresource; the stencil plane is never
    // copied or transitioned. Any other multi-plane format is refused.
    if (fi.PlaneCount != 1 && !(fi.PlaneCount == 2 && depth_resource(d))) return NA_SAMPLE_E_UNSUPPORTED;
    s.planar = fi.PlaneCount == 2;
    const uint32_t mips = d.MipLevels ? d.MipLevels : 1;
    if (s.req.subresource >= mips * static_cast<uint32_t>(d.DepthOrArraySize)) return NA_SAMPLE_E_UNSUPPORTED;
    const uint32_t mip = s.req.subresource % mips;
    const uint32_t sub_w = static_cast<uint32_t>(std::max<uint64_t>(1, d.Width >> mip)), sub_h = std::max<uint32_t>(1, d.Height >> mip);
    const bool whole = s.req.width == 0;
    if (!whole && (s.req.x >= sub_w || s.req.y >= sub_h || !s.req.height)) return NA_SAMPLE_E_UNSUPPORTED;
    s.x = whole ? 0 : s.req.x;
    s.y = whole ? 0 : s.req.y;
    s.w = whole ? sub_w : std::min(s.req.width, sub_w - s.x);
    s.h = whole ? sub_h : std::min(s.req.height, sub_h - s.y);
    const bool partial = s.x || s.y || s.w != sub_w || s.h != sub_h;
    if (depth_resource(d) && partial) return NA_SAMPLE_E_UNSUPPORTED; // depth/stencil: whole subresource only
    if (block_compressed(d.Format)) { // 4x4 blocks: origin aligned, extent aligned unless it ends at the edge
        const auto aligned = [](uint32_t v) { return (v & 3u) == 0; };
        if (!aligned(s.x) || !aligned(s.y) || (!aligned(s.w) && s.x + s.w != sub_w) || (!aligned(s.h) && s.y + s.h != sub_h))
            return NA_SAMPLE_E_UNSUPPORTED;
    }
    return NA_SAMPLE_OK;
}

// Records and submits the host's copy for one armed sample (caller holds the
// queue's submission lock and g_samples_m). `state` is established evidence.
// `res` is the reference acquired BEFORE the game's submission (see
// acquire_sample_sources); ownership passes to the sample.
// C10: execution-time constant data. Upload-heap buffers are permanently
// GENERIC_READ (no transition) and cannot be written by the GPU. The copy is
// queued right after the game's submission and before the application can
// signal its own fence for that work, so the application may not overwrite
// the range until the copy has run: the bytes are those the game's GPU work
// read, unlike the APP_SYNC_UNKNOWN CPU snapshot taken at submission.
void start_buffer_copy_locked(Sample& s, ID3D12Resource* res, ID3D12Device* dev, ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type,
                              na_object_id qid, uint64_t ticket)
{
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    const uint64_t len = s.req.width;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || FAILED(res->GetHeapProperties(&hp, &hf)) || hp.Type != D3D12_HEAP_TYPE_UPLOAD ||
        s.offset > d.Width || len > d.Width - s.offset) {
        dev->Release();
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_UNSUPPORTED);
    }
    t_host_work = true;
    D3D12_HEAP_PROPERTIES rp{};
    rp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = len;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback))) &&
              SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.alloc))) &&
              SUCCEEDED(dev->CreateCommandList(0, type, s.alloc, nullptr, IID_PPV_ARGS(&s.list))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)));
    bool submitted = false;
    if (ok) {
        s.list->CopyBufferRegion(s.readback, 0, res, s.offset, len);
        ok = SUCCEEDED(s.list->Close());
    }
    if (ok) {
        ID3D12CommandList* ls[] = {s.list};
        ExecFn fwd = g_exec_forward.load(std::memory_order_acquire);
        if (!fwd) fwd = o_ExecuteCommandLists;
        if (fwd) fwd(q, 1, ls);
        else q->ExecuteCommandLists(1, ls);
        submitted = true;
        // An operation that began before this point may precede the copy.
        if (!ordering_window_intact()) s.order_ambiguous = true;
        s.signaled = !g_fail_sample_signal.load() && SUCCEEDED(q->Signal(s.fence, s.fence_value));
    }
    t_host_work = false;
    dev->Release();
    if (!submitted) {
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS);
    }
    s.x = static_cast<uint32_t>(s.offset);
    s.y = static_cast<uint32_t>(s.offset >> 32);
    s.w = static_cast<uint32_t>(len);
    s.h = 1;
    s.row_pitch = static_cast<uint32_t>(len);
    s.bytes = len;
    s.format = DXGI_FORMAT_UNKNOWN;
    s.queue = qid;
    s.ticket = ticket;
    s.state_before = D3D12_RESOURCE_STATE_GENERIC_READ;
    if (!s.signaled) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_SUBMIT_FAILED); // quarantined, see worker
    if (s.order_ambiguous) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_ORDER_AMBIGUOUS); // objects stay until the fence
    s.status = NA_SAMPLE_IN_FLIGHT;
}

void start_copy_locked(Sample& s, ID3D12Resource* res, ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type, uint32_t state, na_object_id qid,
                       uint64_t ticket)
{
    s.source = res; // held until the host fence completes
    ID3D12Device* dev = nullptr;
    q->GetDevice(IID_PPV_ARGS(&dev));
    if (!dev) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS), free_gpu_objects(s);
    if (s.buffer) return start_buffer_copy_locked(s, res, dev, q, type, qid, ticket);
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    if (const uint32_t why = validate_locked(s, dev, d)) {
        dev->Release();
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, why);
    }
    const bool whole = !(s.x || s.y || s.w != std::max<uint64_t>(1, d.Width >> (s.req.subresource % (d.MipLevels ? d.MipLevels : 1))) ||
                         s.h != std::max<uint32_t>(1, d.Height >> (s.req.subresource % (d.MipLevels ? d.MipLevels : 1))));
    // Exact footprint: the subresource itself when whole, else a region desc.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    if (whole) {
        dev->GetCopyableFootprints(&d, s.req.subresource, 1, 0, &fp, &rows, &row_bytes, &total);
    } else {
        D3D12_RESOURCE_DESC region = d;
        region.Width = s.w;
        region.Height = s.h;
        region.MipLevels = 1;
        region.DepthOrArraySize = 1;
        region.Flags = D3D12_RESOURCE_FLAG_NONE;
        dev->GetCopyableFootprints(&region, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    }
    fp.Offset = 0;
    bool ok = total && total != UINT64_MAX && total <= kMaxSampleBytes;
    t_host_work = true;
    if (ok) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback))) &&
             SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.alloc))) &&
             SUCCEEDED(dev->CreateCommandList(0, type, s.alloc, nullptr, IID_PPV_ARGS(&s.list))) &&
             SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)));
    }
    bool submitted = false;
    if (ok) {
        const bool transition = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = s.req.subresource;
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(state);
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (transition) s.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = s.readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        src.pResource = res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = s.req.subresource;
        const D3D12_BOX box{s.x, s.y, 0, s.x + s.w, s.y + s.h, 1};
        s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, whole ? nullptr : &box); // null box for whole (depth rule)
        if (transition) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            s.list->ResourceBarrier(1, &b); // the game finds the state it left
        }
        ok = SUCCEEDED(s.list->Close());
    }
    if (ok) {
        ID3D12CommandList* ls[] = {s.list};
        ExecFn fwd = g_exec_forward.load(std::memory_order_acquire);
        if (!fwd) fwd = o_ExecuteCommandLists;
        if (fwd) fwd(q, 1, ls);
        else q->ExecuteCommandLists(1, ls);
        submitted = true;
        // An operation that began before this point may precede the copy.
        if (!ordering_window_intact()) s.order_ambiguous = true;
        s.signaled = !g_fail_sample_signal.load() && SUCCEEDED(q->Signal(s.fence, s.fence_value));
    }
    t_host_work = false;
    dev->Release();
    if (!submitted) { // nothing reached the GPU: safe to free now
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS);
    }
    s.row_pitch = fp.Footprint.RowPitch;
    s.bytes = total;
    s.format = s.planar ? depth_plane_format(d.Format) : d.Format;
    s.queue = qid;
    s.ticket = ticket;
    s.state_before = state;
    if (!s.signaled) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_SUBMIT_FAILED); // quarantined, see worker
    if (s.order_ambiguous) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_ORDER_AMBIGUOUS); // objects stay until the fence
    s.status = NA_SAMPLE_IN_FLIGHT;
}

constexpr size_t kMaxSubmissionNotes = 65536, kMaxSubmissionBinds = 16384, kMaxSubmissionUses = 65536;

// A buffer sample is eligible when the submission bound a range containing it.
bool binding_covers(const std::vector<ListState::Binding>& binds, const Sample& s)
{
    for (const auto& b : binds)
        if (b.resource == s.req.resource && b.offset <= s.offset && s.req.width <= b.size && s.offset - b.offset <= b.size - s.req.width) return true;
    return false;
}

bool last_state(const std::vector<ListState::StateNote>& notes, const Sample& s, uint32_t* state)
{
    bool found = false;
    for (const auto& n : notes)
        if (n.resource == s.req.resource && (n.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || n.subresource == s.req.subresource)) {
            found = true;
            *state = n.state_after;
        }
    return found;
}

bool sample_eligible(const Sample& s, const SubmissionCapture& c, D3D12_COMMAND_LIST_TYPE type, na_object_id qid, uint32_t* state,
                     bool* from_known = nullptr)
{
    if (s.buffer) {
        *state = D3D12_RESOURCE_STATE_GENERIC_READ;
        return binding_covers(c.binds, s);
    }
    *state = kStateUnknown;
    if (!c.notes_ok) return false; // unobserved/incomplete recordings may have transitioned it
    if (last_state(c.notes, s, state)) return state_ok_for_queue(*state, type);
    // G3-06: no transition in this (complete) submission. A carried state is
    // used only for a resource this submission references, so the application
    // is obliged to keep it alive while we take our reference (review PR40 #1).
    if (!std::binary_search(c.uses.begin(), c.uses.end(), s.req.resource)) return false;
    if (!known_state(s.req.resource, s.req.subresource, qid, c.SelfMarks(s.req.resource), state) || !state_ok_for_queue(*state, type)) return false;
    if (from_known) *from_known = true;
    return true;
}
} // namespace

namespace producers12 {
// `sampling`: a sample request is waiting; only a buffer sample reads the constant bindings (48 bytes each, thousands a submission).
void capture_submission(uint32_t count, ID3D12CommandList* const* lists, SubmissionCapture& c, bool sampling)
{
    if (!lists || !count) return;
    c.lists = true;
    bool notes_ok = true, uses_ok = true;
    const auto reject = [&](uint32_t why) {
        if (notes_ok) c.reject = why;
        notes_ok = uses_ok = false;
    };
    std::shared_lock<RegistryLock> rl(g_m);
    for (uint32_t i = 0; i < count; ++i) {
        na_object_id lid = 0;
        ListState* ls = lists[i] ? list_state_locked(lists[i], &lid) : nullptr;
        if (!ls || !ls->recording_observed.load()) {
            reject(1);
            continue;
        }
        if (!ls->coverage_complete.load()) reject(2);
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (!ls->evidence_complete || c.notes.size() + ls->states.size() > kMaxSubmissionNotes) {
            if (notes_ok) c.reject = 3;
            notes_ok = false;
        } else if (notes_ok) {
            c.notes.insert(c.notes.end(), ls->states.begin(), ls->states.end());
        }
        if (sampling) {
            const size_t room = kMaxSubmissionBinds - std::min(kMaxSubmissionBinds, c.binds.size());
            c.binds.insert(c.binds.end(), ls->bindings.begin(), ls->bindings.begin() + std::min(room, ls->bindings.size()));
        }
        if (!ls->uses_complete || c.uses.size() + ls->uses.size() > kMaxSubmissionUses) uses_ok = false;
        else if (uses_ok) c.uses.insert(c.uses.end(), ls->uses.begin(), ls->uses.end());
    }
    if (!notes_ok) c.notes.clear();
    std::sort(c.uses.begin(), c.uses.end());
    c.uses.erase(std::unique(c.uses.begin(), c.uses.end()), c.uses.end());
    c.notes_ok = notes_ok;
    c.uses_ok = uses_ok;
}

// Begin, before forwarding: mark what this submission may change.
void known_mark(SubmissionCapture& c, bool copy_queue)
{
    if (!c.lists) return; // queue sync operations change no state
    std::lock_guard<std::mutex> lock(g_known_m);
    c.in_store = true;
    c.copy_queue = copy_queue;
    if (!c.notes_ok || (copy_queue && !c.uses_ok)) { // may transition/decay anything
        known_clear_locked();
        ++g_unknown_inflight;
        c.unknown_marked = true;
        return;
    }
    c.epoch = g_known_epoch;
    c.tainted = g_unknown_inflight > 0;
    std::vector<na_object_id> ids;
    ids.reserve(c.notes.size() + (copy_queue ? c.uses.size() : 0));
    for (const auto& n : c.notes) ids.push_back(n.resource);
    if (copy_queue) ids.insert(ids.end(), c.uses.begin(), c.uses.end());
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (na_object_id id : ids) {
        auto it = g_known.find(id);
        if (it == g_known.end()) continue; // not eligible
        ResKnown& k = it->second;
        c.marks.push_back({id, ++k.mark_seq, k.in_flight == 0});
        ++k.in_flight;
    }
}

// End, after forwarding: publish the captured transitions where provably ordered.
void known_publish(SubmissionCapture& c, na_object_id qid, bool ambiguous)
{
    if (!c.in_store) return;
    std::lock_guard<std::mutex> lock(g_known_m);
    if (c.unknown_marked) {
        --g_unknown_inflight;
        return;
    }
    const bool valid = !ambiguous && !c.tainted && c.epoch == g_known_epoch && !c.copy_queue;
    std::vector<na_object_id> good;
    for (const auto& m : c.marks) {
        auto it = g_known.find(m.id);
        if (it == g_known.end()) continue; // retired meanwhile
        if (valid && m.alone && it->second.mark_seq == m.seq) good.push_back(m.id);
        else known_reset_locked(it->second, valid ? kResetOverlap : ambiguous ? kResetAmbiguous : c.tainted ? kResetTainted :
                                             c.epoch != g_known_epoch ? kResetEpoch : kResetCopyQueue); // the exact cause, for the log
    }
    std::sort(good.begin(), good.end());
    std::vector<na_object_id> claimed; // ids whose queue ownership was settled in this publication
    for (const auto& n : c.notes) {
        if (!std::binary_search(good.begin(), good.end(), n.resource)) continue;
        ResKnown& k = g_known[n.resource];
        if (std::find(claimed.begin(), claimed.end(), n.resource) == claimed.end()) {
            claimed.push_back(n.resource);
            if (k.queue && k.queue != qid) known_reset_locked(k, kResetOtherQueue); // another queue's timeline: start over
            k.queue = qid;
        }
        if (n.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
            k.has_all = true;
            k.all = n.state_after;
            k.subs.clear();
        } else if (k.subs.size() >= kMaxKnownSubs && !k.subs.count(n.subresource)) {
            known_reset_locked(k, kResetSubs);
            k.queue = qid;
        } else {
            k.subs[n.subresource] = n.state_after;
        }
        if (n.state_after == kStatePending) k.reset_why = kResetPendingNote;
    }
    for (const auto& m : c.marks) {
        auto it = g_known.find(m.id);
        if (it != g_known.end() && it->second.in_flight) --it->second.in_flight;
    }
}

// ExecuteBegin, under the queue's submission lock and BEFORE the original
// ExecuteCommandLists runs. Every candidate resource is referenced by a
// recorded barrier in a list being submitted, and that work cannot have run
// yet, so the application is obliged to keep the resource alive right now:
// taking our own reference here is defined. After the forward returns it no
// longer is: the GPU may finish and another thread may observe its fence and
// release the resource before we could acquire it.
void acquire_sample_sources(ID3D12CommandQueue* q, na_object_id qid, D3D12_COMMAND_LIST_TYPE type, const SubmissionCapture& cap)
{
    drop_prerefs();
    if (!q || g_armed.load(std::memory_order_acquire) == 0) return;
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    if (!cap.lists) return;
    if (cap.reject == 1) ++g_c.sample_missing_recording;
    else if (cap.reject == 2) ++g_c.sample_partial_coverage;
    else if (cap.reject == 3) ++g_c.sample_partial_states;
    std::vector<std::pair<uint64_t, na_object_id>> want;
    {
        na_session_id session = 0;
        na_epoch epoch = 0;
        na::observe_internal::CurrentScope(&session, &epoch);
        std::lock_guard<std::mutex> lock(g_samples_m);
        for (auto& sp : g_samples) {
            Sample& s = *sp;
            if (s.status != NA_SAMPLE_ARMED || s.released || !scope_check_locked(s, session, epoch)) continue;
            uint32_t state = kStateUnknown;
            if (sample_eligible(s, cap, type, qid, &state)) want.push_back({s.token, s.req.resource});
            else ++g_c.sample_no_transition;
        }
        recount_armed_locked();
    }
    if (want.empty()) return;
    std::shared_lock<RegistryLock> lock(g_m);
    for (const auto& w : want) {
        auto it = g_res_keys.find(w.second);
        ID3D12Resource* res = nullptr;
        if (it != g_res_keys.end()) static_cast<IUnknown*>(const_cast<void*>(it->second))->QueryInterface(IID_PPV_ARGS(&res));
        if (res) t_prerefs.push_back({w.first, res});
    }
}

// End of a clean (non-ambiguous) game submission, under the queue's
// submission lock: copies for every armed sample whose state this
// submission's evidence establishes (C9B-R4) and whose source was acquired
// before the submission (C9B-REVIEW-2 #2).
void service_samples(ID3D12CommandQueue* q, QueueState* qs, na_object_id qid, uint64_t ticket, D3D12_COMMAND_LIST_TYPE type, const SubmissionCapture& cap)
{
    if (t_prerefs.empty()) return;
    if (g_acquire_probe) g_acquire_probe();
    t_service_qs = qs;
    t_service_ticket = ticket;
    struct Reset { ~Reset() { t_service_qs = nullptr; } } reset;
    if (!ordering_window_intact()) return; // another operation began on this queue: no copy (stays armed)
    // Eligibility uses the evidence captured before the forward (the lists may
    // already be reset); unused prerefs are dropped by the caller.
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    std::lock_guard<std::mutex> lock(g_samples_m);
    for (auto& sp : g_samples) {
        if (!ordering_window_intact()) break;
        Sample& s = *sp;
        if (s.status != NA_SAMPLE_ARMED || s.released || !scope_check_locked(s, session, epoch)) continue;
        auto pre = std::find_if(t_prerefs.begin(), t_prerefs.end(), [&](const PreRef& p) { return p.token == s.token; });
        if (pre == t_prerefs.end()) continue; // armed after the submission began: no safe reference, stays armed
        uint32_t state = kStateUnknown;
        bool from_known = false;
        if (!sample_eligible(s, cap, type, qid, &state, &from_known)) continue;
        if (from_known) g_c.sample_known_state.fetch_add(1);
        ID3D12Resource* res = pre->res;
        t_prerefs.erase(pre);
        start_copy_locked(s, res, q, type, state, qid, ticket);
    }
    recount_armed_locked();
    g_samples_cv.notify_one();
}

bool write_entry(void** entry, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(entry, value);
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(void*), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(void*));
    return true;
}

bool patch_entry(void** entry, void* detour, void** orig)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = *entry;
    g_patched.push_back({entry, *orig});
    InterlockedExchangePointer(entry, detour);
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(void*), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(void*));
    return true;
}
} // namespace producers12

} // namespace na::observe

// ------------------------------------------------- C9b public C interface
extern "C" int __cdecl na_observe_sample_request(const na_sample_request* r, uint64_t* out_token)
{
    using namespace na::observe;
    if (!r || !out_token || r->size_bytes < sizeof(na_sample_request)) return NA_E_ARG;
    *out_token = 0;
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    if (!session) return NA_E_STATE; // leases are scoped to a running session
    bool buffer = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto key = g_res_keys.find(r->resource);
        if (key == g_res_keys.end()) return NA_E_ARG; // not an observed resource
        // The creation record (no object dereference) says whether it is a buffer.
        auto obj = g_objs.find(key->second);
        if (obj != g_objs.end() && obj->second.created.size() >= sizeof(na_ev_resource_created)) {
            na_ev_resource_created e{};
            std::memcpy(&e, obj->second.created.data(), sizeof(e));
            buffer = e.dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        }
    }
    // C10 buffer range: x | y << 32 = byte offset, width = bytes (1..65536, the
    // largest constant buffer view), height 0 or 1, subresource 0.
    if (buffer && (!r->width || r->width > 65536 || r->height > 1 || r->subresource)) return NA_E_ARG;
    std::lock_guard<std::mutex> lock(g_samples_m);
    // G3-07: a released, quarantined (SUBMIT_FAILED) entry is kept until the
    // device is removed but no longer holds one of the consumer's leases.
    size_t active = 0;
    for (const auto& e : g_samples)
        active += (e->released && e->status == NA_SAMPLE_FAILED && e->reason == NA_SAMPLE_E_SUBMIT_FAILED) ? 0u : 1u;
    if (active >= kMaxSamples || g_samples.size() >= kMaxSampleEntries) return NA_E_STATE; // released-in-flight entries count too
    auto s = std::make_unique<Sample>();
    s->token = g_next_token.fetch_add(1);
    s->req = *r;
    s->req.size_bytes = sizeof(na_sample_request);
    s->armed_at = now_ms();
    s->session = session;
    s->epoch = epoch;
    s->buffer = buffer;
    s->offset = static_cast<uint64_t>(r->x) | (static_cast<uint64_t>(r->y) << 32);
    *out_token = s->token;
    if (!ensure_worker_locked()) { // no maintenance possible: refuse rather than arm an unserviced lease
        *out_token = 0;
        return NA_E_STATE;
    }
    g_samples.push_back(std::move(s));
    recount_armed_locked();
    g_samples_cv.notify_one(); // C9B-REVIEW-3 #1: an idle worker waits for exactly this
    return NA_OK;
}

extern "C" int __cdecl na_observe_sample_poll(uint64_t token, na_sample_info* info)
{
    using namespace na::observe;
    if (!info || info->size_bytes < 16) return NA_E_ARG;
    std::lock_guard<std::mutex> lock(g_samples_m);
    for (auto& sp : g_samples) {
        Sample& s = *sp;
        if (s.token != token || s.released) continue;
        scope_check_locked(s); // C9B-REVIEW-2 #3: report the scope as of now
        recount_armed_locked();
        na_sample_info out{};
        out.size_bytes = static_cast<uint32_t>(std::min<size_t>(info->size_bytes, sizeof(na_sample_info)));
        out.status = s.status;
        out.reason = s.reason;
        out.format = s.format;
        out.resource = s.req.resource;
        out.subresource = s.req.subresource;
        out.x = s.x;
        out.y = s.y;
        out.width = s.w;
        out.height = s.h;
        out.row_pitch = s.row_pitch;
        out.data_bytes = s.status == NA_SAMPLE_READY ? s.data.size() : 0;
        out.queue = s.queue;
        out.queue_ticket = s.ticket;
        out.state_before = s.state_before;
        out.session = s.session;
        out.epoch = s.epoch;
        std::memcpy(info, &out, out.size_bytes);
        return NA_OK;
    }
    return NA_E_ARG;
}
