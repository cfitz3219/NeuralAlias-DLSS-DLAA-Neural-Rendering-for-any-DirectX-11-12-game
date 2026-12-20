#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/background/efficiency.hpp"
#include "host_dx12/capture/capture_session.hpp"

#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::capture {
namespace {

struct Plane {
    const char* name;
    ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_DESC desc{};
    UINT64 bytes = 0;
};

struct Frame {
    uint32_t index = 0;
    EvalInputs in{};
    char note[256] = {};
    std::vector<Plane> planes; // color, depth, motion, dlss_output, backbuffer
    UINT64 fence_value = 0;
};

struct State {
    std::mutex m;
    std::atomic<bool> pending{false};
    std::atomic<ULONGLONG> start_at{0}; // A44: tick count at which the capture starts
    uint32_t requested = 0, evaluated = 0, written = 0, errors = 0;
    uint32_t finishing = 0; // queued or currently being written
    bool presents_only = false;
    char note[256] = {};
    wchar_t dir[MAX_PATH] = {};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_next = 1;
    std::unique_ptr<Frame> current; // evaluate done, awaiting Present
    std::vector<std::unique_ptr<Frame>> queued; // signalled, awaiting write
    std::thread writer;
    std::atomic<bool> stop{false};
    HANDLE wake = nullptr;
};
// Never destroyed: at process exit the CRT would run ~State with `writer` still joinable
// (std::terminate -> abort, 0xC0000409 at exit after any capture: SE5 2026-11-02, symbolicated
// by the PC session) and release D3D objects after the device is gone. The OS reclaims it.
State& g = *new State;

bool ensure_device(ID3D12Device* dev)
{
    if (g.device) return true;
    g.device = dev;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc))))
        return false;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc.Get(), nullptr,
                                      IID_PPV_ARGS(&g.list))))
        return false;
    g.list->Close();
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return false;
    return true;
}

// Records: barrier `from`â†’COPY_SOURCE, copy subresource 0 into a fresh
// readback buffer, barrier back. Returns false if the plane can't be copied.
bool record_plane(ID3D12GraphicsCommandList* list, ID3D12Resource* res,
                  D3D12_RESOURCE_STATES from, const char* name, Plane& out)
{
    if (!res) return false;
    out.name = name;
    out.desc = res->GetDesc();
    if (out.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    UINT64 total = 0;
    g.device->GetCopyableFootprints(&out.desc, 0, 1, 0, &out.footprint, nullptr, nullptr, &total);
    out.bytes = total;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&out.readback))))
        return false;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = 0;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (from != D3D12_RESOURCE_STATE_COPY_SOURCE) list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = res;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = out.readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = out.footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (from != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = from;
        list->ResourceBarrier(1, &b);
    }
    return true;
}

// A viewable copy of an 8-bit or 10-bit colour plane: 24-bit BMP, bottom-up. Other formats
// (float, depth, motion) have only their .raw.
bool write_bmp(const wchar_t* path, const void* data, const Plane& p)
{
    const DXGI_FORMAT f = p.desc.Format;
    const bool rgba8 = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    const bool bgra8 = f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    const bool rgb10 = f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R10G10B10A2_TYPELESS;
    if (!rgba8 && !bgra8 && !rgb10) return true;
    const uint32_t w = static_cast<uint32_t>(p.desc.Width), h = p.desc.Height, pitch = p.footprint.Footprint.RowPitch;
    if (!w || !h || uint64_t(pitch) * (h - 1) + uint64_t(w) * 4 > p.bytes) return false;
    const uint32_t out_pitch = (w * 3 + 3) & ~3u;
    std::vector<uint8_t> row(out_pitch);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") != 0 || !fp) return false;
    const uint32_t size = 54 + out_pitch * h;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int at, uint32_t v) { memcpy(hdr + at, &v, 4); };
    auto put16 = [&](int at, uint16_t v) { memcpy(hdr + at, &v, 2); };
    put32(2, size); put32(10, 54); put32(14, 40); put32(18, w); put32(22, h); put16(26, 1); put16(28, 24); put32(34, out_pitch * h);
    bool saved = fwrite(hdr, 1, sizeof hdr, fp) == sizeof hdr;
    const uint8_t* src = static_cast<const uint8_t*>(data);
    for (uint32_t y = h; saved && y-- > 0;) {
        const uint8_t* s = src + size_t(y) * pitch;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t r, gch, b;
            if (rgb10) {
                uint32_t v; memcpy(&v, s + x * 4, 4);
                r = uint8_t((v & 0x3FF) >> 2); gch = uint8_t(((v >> 10) & 0x3FF) >> 2); b = uint8_t(((v >> 20) & 0x3FF) >> 2);
            } else if (rgba8) { r = s[x * 4]; gch = s[x * 4 + 1]; b = s[x * 4 + 2]; }
            else { b = s[x * 4]; gch = s[x * 4 + 1]; r = s[x * 4 + 2]; }
            row[x * 3] = b; row[x * 3 + 1] = gch; row[x * 3 + 2] = r;
        }
        saved = fwrite(row.data(), 1, out_pitch, fp) == out_pitch;
    }
    return fclose(fp) == 0 && saved;
}

bool write_frame(const Frame& f)
{
    constexpr uint64_t kFileOverhead = 4096;
    uint64_t bytes = kFileOverhead; // frame metadata
    for (const Plane& p : f.planes) {
        if (!p.readback) continue;
        bytes += p.bytes + kFileOverhead;
        if (strcmp(p.name, "backbuffer") == 0) {
            const uint64_t pitch = (p.desc.Width * 3 + 3) & ~uint64_t{3};
            bytes += 54 + pitch * p.desc.Height + kFileOverhead;
        }
    }
    const CaptureWriteGuard guard(g.dir, bytes);
    if (!guard) return false;

    bool saved = true;
    wchar_t path[MAX_PATH];
    for (const Plane& p : f.planes) {
        if (!p.readback) continue;
        swprintf_s(path, L"%s\\frame%u-%S.raw", g.dir, f.index, p.name);
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(p.bytes)};
        if (FAILED(p.readback->Map(0, &range, &mapped))) {
            saved = false;
            continue;
        }
        FILE* fp = nullptr;
        if (_wfopen_s(&fp, path, L"wb") == 0 && fp) {
            const size_t size = static_cast<size_t>(p.bytes);
            const bool complete = fwrite(mapped, 1, size, fp) == size;
            saved &= fclose(fp) == 0 && complete;
        } else saved = false;
        if (strcmp(p.name, "backbuffer") == 0) { // the picture as seen: viewable copy
            swprintf_s(path, L"%s\\frame%u-%S.bmp", g.dir, f.index, p.name);
            saved &= write_bmp(path, mapped, p);
        }
        D3D12_RANGE none{0, 0};
        p.readback->Unmap(0, &none);
    }
    swprintf_s(path, L"%s\\frame%u-meta.json", g.dir, f.index);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") == 0 && fp) {
        fprintf(fp, "{\n  \"exe\": \"%ls\",\n  \"pid\": %u,\n  \"frame\": %u,\n  \"render\": [%u, %u],\n  \"output\": [%u, %u],\n"
                    "  \"jitter\": [%.6f, %.6f],\n  \"mv_scale\": [%.4f, %.4f],\n  \"reset\": %u,\n"
                    "  \"note\": \"%s\",\n"
                    "  \"planes\": [\n",
                ThisProcess().exe, ThisProcess().pid, f.index, f.in.render_w, f.in.render_h, f.in.out_w, f.in.out_h, f.in.jitter_x,
                f.in.jitter_y, f.in.mv_scale_x, f.in.mv_scale_y, f.in.reset, f.note);
        bool first = true;
        for (const Plane& p : f.planes) {
            if (!p.readback) continue;
            fprintf(fp, "%s    {\"name\": \"%s\", \"width\": %llu, \"height\": %u, \"dxgi_format\": %u, "
                        "\"row_pitch\": %u, \"bytes\": %llu}",
                    first ? "" : ",\n", p.name, static_cast<unsigned long long>(p.desc.Width),
                    p.desc.Height, static_cast<unsigned>(p.desc.Format), p.footprint.Footprint.RowPitch,
                    static_cast<unsigned long long>(p.bytes));
            first = false;
        }
        fprintf(fp, "\n  ]\n}\n");
        saved &= ferror(fp) == 0;
        saved &= fclose(fp) == 0;
    } else saved = false;
    return saved;
}

void writer_main()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    while (!g.stop.load()) {
        WaitForSingleObject(g.wake, 200);
        std::vector<std::unique_ptr<Frame>> batch;
        {
            std::lock_guard<std::mutex> lock(g.m);
            batch.swap(g.queued);
        }
        for (auto& f : batch) {
            if (g.fence->GetCompletedValue() < f->fence_value) {
                HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                g.fence->SetEventOnCompletion(f->fence_value, ev);
                WaitForSingleObject(ev, 5000);
                CloseHandle(ev);
            }
            const bool saved = write_frame(*f);
            std::lock_guard<std::mutex> lock(g.m);
            if (saved) ++g.written;
            else ++g.errors;
            --g.finishing;
        }
    }
}

bool busy_locked()
{
    return g.pending.load(std::memory_order_relaxed) || g.finishing || g.current;
}

bool request(uint32_t frames, const wchar_t* out_dir, uint32_t delay_ms, bool presents_only)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!out_dir || !out_dir[0] || wcslen(out_dir) >= MAX_PATH || !frames || busy_locked()) return false;
    if (!CreateDirectoryW(out_dir, nullptr)) {
        const DWORD attributes = GetFileAttributesW(out_dir);
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    }
    if (!g.wake) g.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g.wake) return false;
    g.presents_only = presents_only;
    g.start_at = GetTickCount64() + delay_ms;
    wcsncpy_s(g.dir, out_dir, _TRUNCATE);
    TagDir(g.dir, "frames");
    g.requested = frames;
    g.evaluated = 0;
    g.written = 0;
    g.errors = 0;
    if (!g.writer.joinable()) {
        g.stop.store(false);
        g.writer = std::thread(&writer_main);
    }
    g.pending.store(true, std::memory_order_release);
    return true;
}

} // namespace

bool Request(uint32_t frames, const wchar_t* out_dir, uint32_t delay_ms)
{
    return request(frames, out_dir, delay_ms, false);
}

bool RequestPresents(uint32_t frames, const wchar_t* out_dir, uint32_t delay_ms)
{
    return request(frames, out_dir, delay_ms, true);
}

uint64_t EstimatedBytes(uint32_t frames, bool presents_only)
{
    // Allow for raw UHD pictures and optional 24-bit previews. The writer
    // checks each mapped plane's actual footprint before it touches the disk.
    constexpr uint64_t kMiB = 1ull << 20;
    return (1 + uint64_t{frames} * (presents_only ? 80 : 320)) * kMiB;
}

void NotePresent(const char* text)
{
    std::lock_guard<std::mutex> lock(g.m);
    snprintf(g.note, sizeof g.note, "%s", text ? text : "");
}

bool Pending()
{
    if (!g.pending.load(std::memory_order_acquire)) return false;
    return GetTickCount64() >= g.start_at.load(std::memory_order_relaxed);
}

uint32_t DelayRemainingMs()
{
    if (!g.pending.load(std::memory_order_acquire)) return 0;
    ULONGLONG now = GetTickCount64(), at = g.start_at.load(std::memory_order_relaxed);
    return now >= at ? 0u : static_cast<uint32_t>(at - now);
}

bool OnEvaluate(ID3D12GraphicsCommandList* list, const EvalInputs& in)
{
    if (!Pending() || !list) return false;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.evaluated >= g.requested) return false;
    // One capture frame per Present. A game that evaluates several NGX features per
    // frame (Phantom Blade Zero: Ray Reconstruction, then Frame Generation) used to
    // replace g.current here, releasing the readback buffers that copies already
    // recorded into the game's command list still target: a GPU write into freed
    // memory (frame 0 never reached disk; the game died). Keep the first one.
    if (g.current) return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || !ensure_device(dev.Get())) {
        ++g.errors;
        return false;
    }
    auto f = std::make_unique<Frame>();
    f->index = g.evaluated;
    f->in = in;
    f->planes.resize(5);
    bool ok = true;
    ok &= record_plane(list, in.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "color", f->planes[0]);
    ok &= record_plane(list, in.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "depth", f->planes[1]);
    ok &= record_plane(list, in.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "motion", f->planes[2]);
    ok &= record_plane(list, in.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "dlssout", f->planes[3]);
    if (!ok) ++g.errors;
    g.current = std::move(f);
    ++g.evaluated;
    return ok;
}

void OnPresent(ID3D12CommandQueue* queue, ID3D12Resource* backbuffer, bool wait_for_slot)
{
    if (!Pending() || !queue) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (!wait_for_slot && g.fence_next > 1 && g.fence->GetCompletedValue() < g.fence_next - 1) return;
    if (!g.current && g.presents_only && g.evaluated < g.requested) {
        ComPtr<ID3D12Device> dev;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !ensure_device(dev.Get())) { ++g.errors; return; }
        auto f = std::make_unique<Frame>();
        f->index = g.evaluated;
        f->planes.resize(5);
        snprintf(f->note, sizeof f->note, "%s", g.note);
        g.current = std::move(f);
        ++g.evaluated;
    }
    if (!g.current || !g.device) return;
    // One allocator: it may only be reset once the GPU has finished the previous
    // capture copy recorded with it. Resetting it while that copy still runs is
    // illegal and removed the device (Phantom Blade Zero with Frame Generation:
    // frame 1 saved, the game died on frame 2). Wait briefly; if the copy is
    // still running, skip this frame and try again on the next Present.
    if (g.fence_next > 1 && g.fence->GetCompletedValue() < g.fence_next - 1) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool done = false;
        if (ev) {
            if (SUCCEEDED(g.fence->SetEventOnCompletion(g.fence_next - 1, ev))) done = WaitForSingleObject(ev, 100) == WAIT_OBJECT_0;
            CloseHandle(ev);
        }
        if (!done && g.fence->GetCompletedValue() < g.fence_next - 1) return; // g.current stays for the next Present
    }
    std::unique_ptr<Frame> f = std::move(g.current);
    g.alloc->Reset();
    g.list->Reset(g.alloc.Get(), nullptr);
    if (backbuffer)
        record_plane(g.list.Get(), backbuffer, D3D12_RESOURCE_STATE_PRESENT, "backbuffer", f->planes[4]);
    g.list->Close();
    ID3D12CommandList* lists[] = {g.list.Get()};
    queue->ExecuteCommandLists(1, lists);
    f->fence_value = g.fence_next++;
    queue->Signal(g.fence.Get(), f->fence_value);
    g.queued.push_back(std::move(f));
    ++g.finishing;
    SetEvent(g.wake);
    if (g.evaluated >= g.requested) g.pending.store(false, std::memory_order_release);
}

Stats GetStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    return Stats{g.requested, g.evaluated, g.written, g.errors, busy_locked()};
}

void Shutdown()
{
    g.pending.store(false);
    if (g.writer.joinable()) {
        // Let the writer drain what is queued, then stop.
        for (int i = 0; i < 50; ++i) {
            {
                std::lock_guard<std::mutex> lock(g.m);
                if (g.queued.empty()) break;
            }
            SetEvent(g.wake);
            Sleep(50);
        }
        Sleep(250);
        g.stop.store(true);
        SetEvent(g.wake);
        g.writer.join();
    }
    std::lock_guard<std::mutex> lock(g.m);
    g.current.reset();
    g.queued.clear();
    g.finishing = 0;
    g.list.Reset();
    g.alloc.Reset();
    g.fence.Reset();
    g.device.Reset();
    if (g.wake) CloseHandle(g.wake);
    g.wake = nullptr;
}

} // namespace na::capture
