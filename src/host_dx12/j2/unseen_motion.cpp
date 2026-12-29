#include "host_dx12/j2/unseen_motion.hpp"
#include "core/shader_cache.hpp"
#include "core/unseen_motion.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/gpu/recordings.hpp"
#include "host_dx12/j2/unseen_motion_shader.hpp"
#include <atomic>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <wrl/client.h>

namespace na::j2::unseen {
using Microsoft::WRL::ComPtr;
namespace core = na::motion::unseen;

namespace {
constexpr const char* kEntries[] = {"sums", "level", "weigh", "restore"};
enum Program : uint32_t { kSumsPass, kLevelPass, kWeighPass, kRestorePass, kPrograms };
constexpr uint32_t kReads = 4, kWrites = 4, kViews = kReads + kWrites; // t0 to t3, u0 to u3
constexpr uint32_t kLevelAt = 256, kLevelBytes = 32, kStateAt = 512, kTileBytes = 16;
constexpr uint32_t kUnused = 600;                       // pictures without a tile that moves: the short history is given back

// The programs' bytes, made once beside the game.
struct Code { ComPtr<ID3DBlob> blob[kPrograms]; std::atomic<int> state{0}; }; // 0 not asked, 1 being made, 2 there, 3 failed
Code g_code;
bool CodeReady()
{
    int none = 0;
    if (g_code.state.compare_exchange_strong(none, 1)) {
        try {
            std::thread([] {
                bool ok = true;
                for (uint32_t i = 0; ok && i < kPrograms; ++i) {
                    ComPtr<ID3DBlob> error;
                    ok = SUCCEEDED(::na::shader_cache::Compile(kUnseenShader, sizeof kUnseenShader - 1, "unseen_motion", nullptr, nullptr, kEntries[i],
                                                               "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_code.blob[i], &error));
                    if (!ok) eventlog::Emit("unseen_motion", "off why=program_%s text=\"%.200s\"", kEntries[i],
                                            error ? static_cast<const char*>(error->GetBufferPointer()) : "");
                }
                g_code.state.store(ok ? 2 : 3, std::memory_order_release);
            }).detach();
        } catch (...) { g_code.state.store(3); }
    }
    return g_code.state.load(std::memory_order_acquire) == 2;
}

// Everything one size needs. Each recording that uses it keeps it alive.
struct Set {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso[kPrograms];
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> words, readback;
    const uint32_t* read = nullptr;
    uint32_t stride = 0, slots = 0, width = 0, height = 0, tiles_x = 0, tiles_y = 0;
    DXGI_FORMAT output_view = DXGI_FORMAT_UNKNOWN; // seen to be one it can read and write
};
struct Own { ComPtr<ID3D12Resource> picture[2], tone[2]; }; // the short history and the brightness it was made from: this picture's, the last one's
struct Kept { std::shared_ptr<Set> set; std::shared_ptr<Own> own; }; // one recording's

std::mutex g_mutex;
std::shared_ptr<Set> g_set;
std::shared_ptr<Own> g_own;         // only while something moves unseen or is on trial
uint32_t g_own_turn = 0, g_state_turn = 0;
float g_jitter_x = 0, g_jitter_y = 0; // of the picture before
core::Samples g_samples;
uint64_t g_retry = 0, g_restored = 0, g_moved = 0, g_last = 0, g_said_at = 0; // frames
bool g_failed = false, g_said = false;
ID3D12Device *g_failed_device = nullptr, *g_refused_device = nullptr;
DXGI_FORMAT g_refused = DXGI_FORMAT_UNKNOWN;

ComPtr<ID3D12Resource> Make(ID3D12Device* device, D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, const wchar_t* name)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> r;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    r->SetName(name);
    return r;
}
D3D12_RESOURCE_DESC Buffer(uint64_t bytes, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

std::shared_ptr<Set> MakeSet(const Inputs& in)
{
    auto s = std::make_shared<Set>();
    s->device = in.device;
    s->slots = in.slots;
    s->output_view = color::ViewFormat(in.output->GetDesc().Format);
    s->width = in.width; s->height = in.height;
    s->tiles_x = (in.width + core::kTile - 1) / core::kTile;
    s->tiles_y = (in.height + core::kTile - 1) / core::kTile;
    const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kReads, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kWrites, 0, 0, kReads}};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 16};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, error;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &error)) ||
        FAILED(in.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s->root)))) return nullptr;
    for (uint32_t i = 0; i < kPrograms; ++i) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = s->root.Get();
        d.CS = {g_code.blob[i]->GetBufferPointer(), g_code.blob[i]->GetBufferSize()};
        if (FAILED(in.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&s->pso[i])))) return nullptr;
    }
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, in.slots * kViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(in.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s->heap)))) return nullptr;
    s->stride = in.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const uint64_t tiles = uint64_t(s->tiles_x) * s->tiles_y;
    s->words = Make(in.device, D3D12_HEAP_TYPE_DEFAULT, Buffer(kStateAt + tiles * (2 * kTileBytes + 8 * core::Samples::kKept), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                    D3D12_RESOURCE_STATE_COMMON, L"NeuralAlias tiles of earlier pictures");
    s->readback = Make(in.device, D3D12_HEAP_TYPE_READBACK, Buffer(uint64_t(kLevelBytes) * in.slots, D3D12_RESOURCE_FLAG_NONE),
                       D3D12_RESOURCE_STATE_COPY_DEST, L"NeuralAlias tiles that move unseen");
    void* mapped = nullptr;
    if (!s->words || !s->readback || FAILED(s->readback->Map(0, nullptr, &mapped))) return nullptr;
    s->read = static_cast<const uint32_t*>(mapped);
    return s;
}
std::shared_ptr<Own> MakeOwn(const Inputs& in, DXGI_FORMAT color_view)
{
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = in.width; d.Height = in.height;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // Linear light is kept folded into 0..1 in even steps; a finished picture in whole steps is there already.
    const bool even = in.linear || color_view == DXGI_FORMAT_R8G8B8A8_UNORM || color_view == DXGI_FORMAT_B8G8R8A8_UNORM || color_view == DXGI_FORMAT_R10G10B10A2_UNORM;
    auto o = std::make_shared<Own>();
    for (uint32_t i = 0; i < 2; ++i) {
        d.Format = even ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
        o->picture[i] = Make(in.device, D3D12_HEAP_TYPE_DEFAULT, d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NeuralAlias short history");
        d.Format = DXGI_FORMAT_R16_UNORM;
        o->tone[i] = Make(in.device, D3D12_HEAP_TYPE_DEFAULT, d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NeuralAlias brightness of the last picture");
        if (!o->picture[i] || !o->tone[i]) return nullptr;
    }
    return o;
}
bool Loadable(ID3D12Device* device, DXGI_FORMAT f)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT s{f, {}, {}};
    const auto both = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s)) && (s.Support2 & both) == both;
}
D3D12_RESOURCE_BARRIER Written(ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    return b;
}
D3D12_RESOURCE_BARRIER Moved(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}
}

bool Record(const Inputs& in)
{
    if (!in.device || !in.list || !in.color || !in.motion || !in.output || !in.width || !in.height || in.slot >= in.slots) return false;
    if (!CodeReady()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (memory_watch::Short()) { g_set.reset(); g_own.reset(); return false; } // recordings under way keep theirs
    const auto cd = in.color->GetDesc(), od = in.output->GetDesc(), md = in.motion->GetDesc();
    if (cd.Width < in.width || cd.Height < in.height || od.Width < in.width || od.Height < in.height || md.Width < in.width || md.Height < in.height) return false;
    const DXGI_FORMAT color_view = color::ViewFormat(cd.Format), output_view = color::ViewFormat(od.Format);
    if (g_failed && g_failed_device != in.device) g_failed = false;
    if (g_refused_device != in.device) g_refused = DXGI_FORMAT_UNKNOWN;
    if (g_failed || g_refused == output_view) return false;
    if (g_set && (g_set->device.Get() != in.device || g_set->width != in.width || g_set->height != in.height || g_set->slots != in.slots ||
                  g_set->output_view != output_view)) { g_set.reset(); g_own.reset(); }
    if (!g_set) {
        if (memory_watch::Crowded()) return false; // an optional part: not where the card is nearly full
        if (!Loadable(in.device, output_view)) {
            g_refused = output_view; g_refused_device = in.device;
            eventlog::Emit("unseen_motion", "api=%s off why=format_%d", in.api, static_cast<int>(output_view));
            return false;
        }
        g_set = MakeSet(in);
        if (!g_set) {
            g_failed = true; g_failed_device = in.device;
            eventlog::Emit("unseen_motion", "api=%s off why=could_not_be_made", in.api);
            return false;
        }
        g_samples.Restart();
        g_restored = g_moved = g_last = g_retry = 0;
    }
    const bool fresh = in.reset || !g_last || in.frame <= g_last;
    if (fresh) { g_samples.Restart(); g_restored = 0; }
    if (g_last && in.frame <= g_last) g_moved = g_retry = g_said_at = 0; // the count began anew
    Set& s = *g_set;

    // What the recording that had this slot before found: old by the slots' round, which is soon enough.
    const uint32_t* const read = s.read + size_t(in.slot) * (kLevelBytes / 4);
    const uint32_t taken = read[4], needed = read[3];
    if (needed) g_moved = in.frame;
    if (g_moved && !g_own && in.frame >= g_retry && !memory_watch::Crowded()) {
        g_own = MakeOwn(in, color_view);
        if (!g_own) g_retry = in.frame + kUnused;
        g_restored = 0;
    }
    if (g_own && in.frame - g_moved > kUnused) { g_own.reset(); g_moved = 0; }
    const bool restore = g_own != nullptr;
    const auto lease = recordings::RetainRecording(in.list, std::make_shared<Kept>(Kept{g_set, g_own}));
    if (!lease) return false;
    const core::Samples::Choice at = g_samples.Next(in.frame, in.jitter_x, in.jitter_y);

    auto cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(in.slot) * kViews * s.stride;
    auto gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(in.slot) * kViews * s.stride;
    const auto next = [&] { const auto here = cpu; cpu.ptr += s.stride; return here; };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = color_view;
    in.device->CreateShaderResourceView(in.color, &srv, next());
    srv.Format = md.Format;
    in.device->CreateShaderResourceView(in.motion, &srv, next());
    const uint32_t mine = g_own_turn & 1u;
    ID3D12Resource* const own_now = g_own ? g_own->picture[mine].Get() : nullptr, *const tone_now = g_own ? g_own->tone[mine].Get() : nullptr;
    ID3D12Resource* const own_last = g_own ? g_own->picture[mine ^ 1u].Get() : nullptr, *const tone_last = g_own ? g_own->tone[mine ^ 1u].Get() : nullptr;
    const DXGI_FORMAT own_format = own_now ? own_now->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT; // none: reads 0, writes nothing
    srv.Format = own_format;
    in.device->CreateShaderResourceView(own_last, &srv, next());
    srv.Format = DXGI_FORMAT_R16_UNORM;
    in.device->CreateShaderResourceView(tone_last, &srv, next());
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.Buffer.NumElements = static_cast<UINT>(s.words->GetDesc().Width / 4);
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    in.device->CreateUnorderedAccessView(s.words.Get(), nullptr, &uav, next());
    uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = output_view;
    in.device->CreateUnorderedAccessView(in.output, nullptr, &uav, next());
    uav.Format = own_format;
    in.device->CreateUnorderedAccessView(own_now, nullptr, &uav, next());
    uav.Format = DXGI_FORMAT_R16_UNORM;
    in.device->CreateUnorderedAccessView(tone_now, nullptr, &uav, next());

    const uint32_t tiles = s.tiles_x * s.tiles_y, state_bytes = tiles * kTileBytes, kept_at = kStateAt + 2 * state_bytes;
    struct { uint32_t w, h, tx, ty; float sx, sy, jx, jy, bx, by; uint32_t state, last, now, then, flags, numbers; } const k{
        in.width, in.height, s.tiles_x, s.tiles_y, in.motion_scale_x, in.motion_scale_y, in.jitter_x, in.jitter_y, g_jitter_x, g_jitter_y,
        kStateAt + (g_state_turn & 1u) * state_bytes, kStateAt + (~g_state_turn & 1u) * state_bytes, kept_at + at.now * tiles * 8, kept_at + (at.then < 0 ? 0u : static_cast<uint32_t>(at.then)) * tiles * 8,
        (at.then >= 0 ? 1u : 0u) | (in.linear ? 2u : 0u) | (g_restored && g_restored + 1 == in.frame ? 4u : 0u) | (fresh || in.frame != g_last + 1 ? 8u : 0u),
        static_cast<uint32_t>(in.frame % 15u + 1) | static_cast<uint32_t>(at.then_frame % 15u + 1) << 4}; // never 0: what an untouched buffer holds
    static_assert(sizeof k == 64);
    ID3D12DescriptorHeap* const heaps[] = {s.heap.Get()};
    in.list->SetDescriptorHeaps(1, heaps);
    in.list->SetComputeRootSignature(s.root.Get());
    in.list->SetComputeRootDescriptorTable(0, gpu);
    in.list->SetComputeRoot32BitConstants(1, 16, &k, 0);
    const D3D12_RESOURCE_BARRIER words = Written(s.words.Get());
    const auto run = [&](Program p, uint32_t x, uint32_t y) {
        in.list->SetPipelineState(s.pso[p].Get());
        in.list->Dispatch(x, y, 1);
    };
    const D3D12_RESOURCE_BARRIER first[] = {words, Written(in.output)}; // an earlier recording on the same queue wrote the words
    in.list->ResourceBarrier(2, first);
    run(kSumsPass, s.tiles_x, s.tiles_y);
    in.list->ResourceBarrier(1, &words);
    run(kLevelPass, 1, 1);
    in.list->ResourceBarrier(1, &words);
    run(kWeighPass, (s.tiles_x + 7) / 8, (s.tiles_y + 7) / 8);
    if (restore) {
        constexpr auto kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_BARRIER before[] = {words, Written(in.output), Moved(own_last, kWrite, kRead), Moved(tone_last, kWrite, kRead),
                                                 Written(own_now), Written(tone_now)};
        in.list->ResourceBarrier(6, before);
        run(kRestorePass, (in.width + 7) / 8, (in.height + 7) / 8);
        const D3D12_RESOURCE_BARRIER after[] = {Written(in.output), Moved(own_last, kRead, kWrite), Moved(tone_last, kRead, kWrite)};
        in.list->ResourceBarrier(3, after);
        g_restored = in.frame;
        ++g_own_turn;
    }
    auto b = Moved(s.words.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    in.list->ResourceBarrier(1, &b);
    in.list->CopyBufferRegion(s.readback.Get(), UINT64(in.slot) * kLevelBytes, s.words.Get(), kLevelAt, kLevelBytes);
    b = Moved(s.words.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    in.list->ResourceBarrier(1, &b);
    g_last = in.frame;
    ++g_state_turn;
    g_jitter_x = in.jitter_x; g_jitter_y = in.jitter_y;

    if ((taken != 0) != g_said ? in.frame - g_said_at >= 120 : in.frame - g_said_at >= 3600) {
        float limit, middle;
        std::memcpy(&limit, read, 4);
        std::memcpy(&middle, read + 1, 4);
        g_said = taken != 0;
        g_said_at = in.frame;
        eventlog::Emit("unseen_motion", "api=%s frame=%llu tiles_taken=%u on_trial=%u of=%u with_detail=%u middle=%.5f limit=%.5f earlier=%d restored=%d %ux%u", in.api,
                       static_cast<unsigned long long>(in.frame), taken, needed, tiles, read[2], middle, limit, at.then, restore ? 1 : 0, in.width, in.height);
    }
    return true;
}
}
