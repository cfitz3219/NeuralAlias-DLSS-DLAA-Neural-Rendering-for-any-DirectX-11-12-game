#include "host_dx12/capture/scene_blend.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/observe/producers.hpp"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace na::capture::scene_blend {
namespace {
using Microsoft::WRL::ComPtr;
struct Sample {
    ComPtr<ID3D12Resource> readback, source;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    uint64_t bytes = 0, color = 0, shader = 0, recording = 0;
    uint64_t frame = 0;
    uint32_t height = 0, rows = 0;
    DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
    std::wstring directory;
    nr::native::RecordingLease lease;
};
struct State {
    std::mutex mutex;
    std::wstring directory;
    std::vector<std::pair<uint64_t, uint64_t>> seen;
    std::vector<std::shared_ptr<Sample>> pending;
    uint32_t remaining = 0;
};
State& g = *new State; // recordings may still be executable during process teardown
std::atomic<bool> active{false};

void CopyBands(ID3D12GraphicsCommandList* list, const Sample& sample, uint32_t half)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {sample.source.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = sample.source.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = sample.readback.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = sample.layout;
    for (uint32_t band = 0; band < kBands; ++band) {
        const uint32_t y = BandStart(sample.height, sample.rows, band);
        const D3D12_BOX box{0, y, 0, sample.layout.Footprint.Width, y + sample.rows, 1};
        list->CopyTextureRegion(&to, 0, (half * kBands + band) * sample.rows, 0, &from, &box);
    }
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
}

void* Before(ID3D12GraphicsCommandList* list)
{
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return nullptr;
    observe::DrawInfo info;
    if (!observe::ListDrawState(list, info) || !info.known_target_state || !info.pipeline_known ||
        !info.pixel_shader || info.query_active || !info.rt_count || info.rt_subresource != 0 ||
        info.blend_mask == NA_UNKNOWN_U32 || !(info.blend_mask & 1) || !BytesPerPixel(static_cast<DXGI_FORMAT>(info.rtv_format))) return nullptr;
    uint64_t depth = 0, color = 0;
    bool region = false;
    observe::GetLiveSelection(&depth, &color, &region);
    if (!color || color != info.rt || region) return nullptr;
    uint32_t state = 0;
    if (observe::ListStateSub(list, color, 0, &state) != observe::StateLookup::Known ||
        state != D3D12_RESOURCE_STATE_RENDER_TARGET) return nullptr;
    std::unique_lock<std::mutex> lock(g.mutex, std::try_to_lock);
    if (!lock.owns_lock() || !g.remaining || g.seen.size() >= kMaxPairs || g.pending.size() >= kMaxPairs) return nullptr;
    const auto key = std::make_pair(color, info.pixel_shader);
    if (std::find(g.seen.begin(), g.seen.end(), key) != g.seen.end()) return nullptr;
    auto sample = std::make_shared<Sample>();
    sample->source.Attach(observe::AcquireResource(color));
    if (!sample->source) return nullptr;
    auto desc = sample->source->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        desc.DepthOrArraySize != 1 || desc.Width > 16384 || !BandRows(desc.Height)) return nullptr;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return nullptr;
    sample->directory = g.directory;
    sample->view_format = static_cast<DXGI_FORMAT>(info.rtv_format);
    sample->recording = info.recording;
    sample->color = color;
    sample->shader = info.pixel_shader;
    sample->height = desc.Height;
    sample->rows = BandRows(desc.Height);
    desc.Height = sample->rows * 2 * kBands;
    desc.MipLevels = 1;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &sample->layout, nullptr, nullptr, &sample->bytes);
    if (!sample->bytes || sample->bytes > 16 * 1024 * 1024) return nullptr;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = sample->bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&sample->readback)))) return nullptr;
    sample->lease = nr::native::RetainRecording(list, std::make_shared<ComPtr<ID3D12Resource>>(sample->readback), true);
    if (!sample->lease) return nullptr;
    g.seen.push_back(key);
    g.pending.push_back(sample);
    CopyBands(list, *sample, 0);
    return sample.get();
}

void After(ID3D12GraphicsCommandList* list, void* token)
{
    auto& sample = *static_cast<Sample*>(token);
    CopyBands(list, sample, 1);
    sample.source.Reset();
}

void Write(const Sample& sample)
{
    void* mapped = nullptr;
    const D3D12_RANGE read{0, static_cast<SIZE_T>(sample.bytes)};
    if (FAILED(sample.readback->Map(0, &read, &mapped))) return;
    wchar_t name[120]{};
    swprintf_s(name, L"scene-blend-%llu-%llu-%llu.raw",
        static_cast<unsigned long long>(sample.frame), static_cast<unsigned long long>(sample.color),
        static_cast<unsigned long long>(sample.shader));
    FILE* file = nullptr;
    bool saved = false;
    const auto& fp = sample.layout.Footprint;
    const size_t row_bytes = size_t(fp.Width) * BytesPerPixel(sample.view_format);
    if (_wfopen_s(&file, (sample.directory + L"\\" + name).c_str(), L"wb") == 0 && file) {
        saved = true;
        const auto* start = static_cast<const uint8_t*>(mapped) + sample.layout.Offset;
        for (uint32_t y = 0; y < fp.Height; ++y)
            saved &= std::fwrite(start + size_t(y) * fp.RowPitch, 1, row_bytes, file) == row_bytes;
        if (std::fclose(file) != 0) saved = false;
    }
    const D3D12_RANGE written{0, 0};
    sample.readback->Unmap(0, &written);
    if (!saved) return;
    static std::mutex manifest;
    std::lock_guard<std::mutex> lock(manifest);
    if (_wfopen_s(&file, (sample.directory + L"\\scene-blends.jsonl").c_str(), L"ab") == 0 && file) {
        std::fprintf(file, "{\"api\":\"DX12\",\"frame\":%llu,\"recording\":%llu,\"color\":%llu,\"shader\":%llu,"
            "\"width\":%u,\"height\":%u,\"format\":%u,\"band_rows\":%u}\n",
            static_cast<unsigned long long>(sample.frame), static_cast<unsigned long long>(sample.recording),
            static_cast<unsigned long long>(sample.color), static_cast<unsigned long long>(sample.shader),
            fp.Width, sample.height, unsigned(sample.view_format), sample.rows);
        std::fclose(file);
    }
}
} // namespace

void ArmDx12(const wchar_t* directory, uint32_t frames)
{
    if (!directory || !*directory || !frames) return;
    std::lock_guard<std::mutex> lock(g.mutex);
    g.directory = directory;
    g.seen.clear();
    g.remaining = (std::min)(frames, kMaxFrames);
    active.store(true, std::memory_order_release);
    observe::SetSceneBlendCapture(&Before, &After);
    eventlog::Emit("capture", "DX12 scene blends armed for %u game frames", g.remaining);
}

void PollDx12(bool game_present)
{
    if (!active.load(std::memory_order_acquire)) return;
    nr::native::Maintain();
    std::unique_lock<std::mutex> lock(g.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (game_present && g.remaining && --g.remaining == 0) observe::SetSceneBlendCapture(nullptr, nullptr);
    for (auto it = g.pending.begin(); it != g.pending.end();) {
        const auto sample = *it;
        if (!sample->lease.Retired()) { ++it; continue; }
        sample->frame = sample->lease.SingleSubmissionFrame();
        if (sample->frame && !background::Submit([sample] { Write(*sample); })) { ++it; continue; }
        it = g.pending.erase(it);
    }
    if (!g.remaining && g.pending.empty()) active.store(false, std::memory_order_release);
}
} // namespace na::capture::scene_blend
