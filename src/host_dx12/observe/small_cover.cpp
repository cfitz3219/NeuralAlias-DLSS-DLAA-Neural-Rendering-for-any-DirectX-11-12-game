// See small_cover.hpp. The fence protocol is diag/gpu_timing.cpp's.
#include "host_dx12/observe/small_cover.hpp"

#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace na::smallcover {
namespace {

constexpr uint32_t kSlots = 32;
constexpr uint64_t kAbandonPresents = 240; // about 4 s at 60 fps
constexpr auto kType = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
constexpr uint64_t kStride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);

// Open: begun on `list`, its draw not yet followed by anything. Ended: waits for the list's close. Armed: written out by
// a closed list that was not executed yet. Submitted: executed, the fence says when it can be read.
enum class State : uint8_t { Free, Open, Ended, Armed, Submitted, Abandoned };

struct Slot {
    State state = State::Free;
    ID3D12GraphicsCommandList* list = nullptr; // identity only, never dereferenced outside the caller's own call
    uint64_t key = 0, scene = 0, fence_value = 0, next_fence_value = 0, since_present = 0;
    uint32_t frame = 0, blocks = 1;
    ComPtr<ID3D12Fence> fence;
};

std::mutex g_m;
ComPtr<ID3D12Device> g_device;
ComPtr<ID3D12QueryHeap> g_heap;
ComPtr<ID3D12Resource> g_readback;
Slot g_slots[kSlots];
neural_alias::SmallDrawCover g_ledger;
uint32_t g_w = 0, g_h = 0;
uint64_t g_presents = 0;
bool g_failed = false;
// Fast paths: how many places are in each state, read without the lock.
std::atomic<uint32_t> g_open{0}, g_unwritten{0}, g_armed{0}, g_in_flight{0};
std::atomic<uint32_t> g_small{0}, g_whole{0}, g_mixed{0};
std::atomic<uint64_t> g_measured{0}, g_busy{0}, g_abandoned{0}, g_unsupported{0};

bool ensure()
{
    if (g_heap) return true;
    if (g_failed || !g_device) return false;
    D3D12_QUERY_HEAP_DESC qh{};
    qh.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
    qh.Count = kSlots;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kStride * kSlots;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bool ok = SUCCEEDED(g_device->CreateQueryHeap(&qh, IID_PPV_ARGS(&g_heap))) &&
              SUCCEEDED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&g_readback)));
    for (Slot& s : g_slots) ok = ok && SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)));
    if (!ok) {
        g_heap.Reset();
        g_readback.Reset();
        g_failed = true; // nothing is measured: every such draw stays still, as before this variant
    }
    return ok;
}

void leave(Slot& s, State to)
{
    switch (s.state) {
    case State::Open: g_open.fetch_sub(1, std::memory_order_relaxed); g_unwritten.fetch_sub(1, std::memory_order_relaxed); break;
    case State::Ended: g_unwritten.fetch_sub(1, std::memory_order_relaxed); break;
    case State::Armed: g_armed.fetch_sub(1, std::memory_order_relaxed); g_in_flight.fetch_sub(1, std::memory_order_relaxed); break;
    case State::Submitted: g_in_flight.fetch_sub(1, std::memory_order_relaxed); break;
    default: break;
    }
    s.state = to;
    if (to == State::Free || to == State::Abandoned) s.list = nullptr;
    if (to == State::Abandoned) g_abandoned.fetch_add(1, std::memory_order_relaxed);
}

void publish()
{
    g_small.store(g_ledger.SmallPipelines(), std::memory_order_relaxed);
    g_whole.store(g_ledger.WholePipelines(), std::memory_order_relaxed);
    g_mixed.store(g_ledger.MixedPipelines(), std::memory_order_relaxed);
}

void end_locked(ID3D12GraphicsCommandList* list)
{
    for (uint32_t i = 0; i < kSlots; ++i) {
        Slot& s = g_slots[i];
        if (s.state != State::Open || s.list != list) continue;
        list->EndQuery(g_heap.Get(), kType, i);
        g_open.fetch_sub(1, std::memory_order_relaxed);
        s.state = State::Ended;
    }
}
} // namespace

void SetDevice(ID3D12Device* device)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (!g_device && device) g_device = device;
}

neural_alias::Cover Of(uint64_t pipeline, uint32_t scene_w, uint32_t scene_h, uint32_t frame, bool* measure)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (g_w != scene_w || g_h != scene_h) { // another scene: what a pipeline covered in the last one says nothing here
        g_ledger.Reset();
        g_w = scene_w;
        g_h = scene_h;
        for (Slot& s : g_slots) s.key = 0; // counts still out are read into nothing
        publish();
    }
    g_ledger.Seen(pipeline, frame);
    if (measure) *measure = pipeline && scene_w && scene_h && !g_failed && g_ledger.WantsMeasure(pipeline, frame);
    return g_ledger.Of(pipeline);
}

void Begin(ID3D12GraphicsCommandList* list, uint64_t pipeline, uint32_t frame, uint32_t blocks)
{
    if (!list || !pipeline) return;
    std::lock_guard<std::mutex> lock(g_m);
    if (!ensure()) return;
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) { // a bundle cannot hold a query
        g_unsupported.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    end_locked(list); // one open count a list (EndOpen came first; this only guards)
    for (uint32_t i = 0; i < kSlots; ++i) {
        Slot& s = g_slots[i];
        if (s.state != State::Free) continue;
        s.state = State::Open;
        s.list = list;
        s.key = pipeline;
        s.scene = uint64_t(g_w) * g_h;
        s.frame = frame;
        s.blocks = blocks ? blocks : 1;
        s.fence_value = 0;
        s.since_present = g_presents;
        g_open.fetch_add(1, std::memory_order_relaxed);
        g_unwritten.fetch_add(1, std::memory_order_relaxed);
        list->BeginQuery(g_heap.Get(), kType, i);
        return;
    }
    g_busy.fetch_add(1, std::memory_order_relaxed); // every place in flight: skip, never stall
}

bool HasOpen() { return g_open.load(std::memory_order_relaxed) != 0; }
bool HasUnwritten() { return g_unwritten.load(std::memory_order_relaxed) != 0; }

void EndOpen(ID3D12GraphicsCommandList* list)
{
    if (!list || !g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_m);
    if (g_heap) end_locked(list);
}

void Closing(ID3D12GraphicsCommandList* list)
{
    if (!list || !g_unwritten.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_m);
    if (!g_heap) return;
    end_locked(list);
    for (uint32_t i = 0; i < kSlots; ++i) {
        Slot& s = g_slots[i];
        if (s.state != State::Ended || s.list != list) continue;
        list->ResolveQueryData(g_heap.Get(), kType, i, 1, g_readback.Get(), kStride * i);
        g_unwritten.fetch_sub(1, std::memory_order_relaxed);
        g_armed.fetch_add(1, std::memory_order_relaxed);
        g_in_flight.fetch_add(1, std::memory_order_relaxed);
        s.state = State::Armed;
        s.since_present = g_presents;
    }
}

void ListReset(ID3D12GraphicsCommandList* list)
{
    if (!list || !(g_unwritten.load(std::memory_order_relaxed) | g_armed.load(std::memory_order_relaxed))) return;
    std::lock_guard<std::mutex> lock(g_m);
    // Not executed before its list was reset: that recording is discarded, the card never sees the count. The place is free.
    for (Slot& s : g_slots)
        if (s.list == list && (s.state == State::Open || s.state == State::Ended || s.state == State::Armed)) leave(s, State::Free);
}

void OnExecuted(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    if (!queue || !lists || !count || !g_armed.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_m);
    for (Slot& s : g_slots) {
        if (s.state != State::Armed) continue;
        bool selected = false;
        for (uint32_t k = 0; k < count && !selected; ++k) selected = lists[k] == s.list;
        if (!selected) continue;
        // A queue's signal is ordered after all work submitted to it before: fence >= value proves the count is written.
        const uint64_t value = ++s.next_fence_value;
        if (FAILED(queue->Signal(s.fence.Get(), value))) { leave(s, State::Abandoned); continue; }
        g_armed.fetch_sub(1, std::memory_order_relaxed);
        s.state = State::Submitted;
        s.fence_value = value;
        s.since_present = g_presents;
    }
}

void Poll()
{
    if (!(g_in_flight.load(std::memory_order_relaxed) | g_unwritten.load(std::memory_order_relaxed))) return;
    std::lock_guard<std::mutex> lock(g_m);
    ++g_presents;
    if (!g_heap) return;
    bool any = false;
    for (uint32_t i = 0; i < kSlots; ++i) {
        Slot& s = g_slots[i];
        if (s.state == State::Free || s.state == State::Abandoned) continue;
        const bool late = g_presents - s.since_present >= kAbandonPresents;
        if (s.state != State::Submitted) {
            // Written out by a list that was closed and neither executed nor reset for seconds: it may still be executed
            // one day. A count not yet written out waits for its list's close or reset, however long: its list holds a
            // begun query that only the close hook may end.
            if (late && s.state == State::Armed) leave(s, State::Abandoned);
            continue;
        }
        const uint64_t completed = s.fence->GetCompletedValue();
        if (completed == UINT64_MAX) { g_failed = true; return; } // device removed
        if (completed < s.fence_value) {
            if (late) leave(s, State::Abandoned);
            continue;
        }
        D3D12_QUERY_DATA_PIPELINE_STATISTICS d{};
        void* mapped = nullptr;
        const D3D12_RANGE r{SIZE_T(kStride * i), SIZE_T(kStride * (i + 1))};
        const bool ok = SUCCEEDED(g_readback->Map(0, &r, &mapped)) && mapped;
        if (ok) {
            std::memcpy(&d, static_cast<const uint8_t*>(mapped) + kStride * i, sizeof d);
            const D3D12_RANGE none{0, 0};
            g_readback->Unmap(0, &none);
        }
        const uint64_t key = s.key, scene = s.scene, pixels = d.PSInvocations * s.blocks;
        const uint32_t frame = s.frame;
        leave(s, State::Free);
        if (!ok || !key || scene != uint64_t(g_w) * g_h) continue;
        g_ledger.Measured(key, pixels, scene, frame);
        g_measured.fetch_add(1, std::memory_order_relaxed);
        any = true;
    }
    if (any) publish();
}

Stats Get()
{
    Stats s;
    s.small = g_small.load(std::memory_order_relaxed);
    s.whole = g_whole.load(std::memory_order_relaxed);
    s.mixed = g_mixed.load(std::memory_order_relaxed);
    s.measured = g_measured.load(std::memory_order_relaxed);
    s.busy = g_busy.load(std::memory_order_relaxed);
    s.abandoned = g_abandoned.load(std::memory_order_relaxed);
    s.unsupported = g_unsupported.load(std::memory_order_relaxed);
    return s;
}

} // namespace na::smallcover
