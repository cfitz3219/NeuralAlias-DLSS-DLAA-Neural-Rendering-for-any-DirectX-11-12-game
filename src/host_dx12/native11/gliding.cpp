#include "host_dx12/native11/gliding.hpp"

#include <windows.h>
#include <wrl/client.h>
#include <atomic>
#include <unordered_map>

#include "core/placed_draw.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/native11/draw_replay.hpp"

namespace na::native11::gliding {
namespace {
using Microsoft::WRL::ComPtr;
using neural_alias::GlidingPlaces;

struct State {
    GlidingPlaces places;
    neural_alias::GlideTally tally;
    struct Kept { uint8_t bytes[neural_alias::kFlatBytes]; uint32_t size = 0; };
    std::unordered_map<const void*, Kept> kept; // constant blocks updated whole, as last written
    ID3D11Device* owner = nullptr;              // identity only
    bool may_read = false;                      // a constant block in use can be looked at
    bool early = false;                         // some of them are written before the hand-over
    float w = 0, h = 0;                         // of the pictures the pieces go onto
    uint32_t missed = 0;
    uint64_t said_ms = 0, frames = 0;
    bool timed = false;
    int64_t spent = 0;
    double cpu_ms = -1;
};
State& g = *new State;
std::atomic<bool> g_on{false}, g_replayed{false};

struct Spend {
    LARGE_INTEGER t0{};
    Spend() { if (g.timed) QueryPerformanceCounter(&t0); }
    ~Spend() { if (t0.QuadPart) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); g.spent += t1.QuadPart - t0.QuadPart; } }
};
} // namespace

void Configure(bool on) { g_on.store(on, std::memory_order_relaxed); }
bool Watching() { return g_on.load(std::memory_order_relaxed) && g.places.Watching(); }
bool WantsUploads(bool after_handover) { return (after_handover || g.early) && g_on.load(std::memory_order_relaxed); }

void Uploaded(ID3D11Resource* r, const void* bytes)
{
    D3D11_RESOURCE_DIMENSION kind{};
    r->GetType(&kind);
    if (kind != D3D11_RESOURCE_DIMENSION_BUFFER || !bytes) return;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || d.ByteWidth < 64) return;
    if (g.kept.size() > 4096) g.kept.clear();
    auto& k = g.kept[r];
    k.size = (std::min)(d.ByteWidth, neural_alias::kFlatBytes);
    std::memcpy(k.bytes, bytes, k.size);
}

bool Ask(ID3D11DeviceContext* c, const Draw& d, MapFn map, UnmapFn unmap, float& dx, float& dy)
{
    const Spend spend;
    ++g.tally.draws;
    if (d.instances != 1) { ++g.tally.instanced; return false; }
    if (!g.owner) {
        ComPtr<ID3D11Device> dev;
        c->GetDevice(&dev);
        D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
        g.may_read = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) && o.MapNoOverwriteOnDynamicConstantBuffer;
        g.owner = dev.Get();
    }
    neural_alias::PlacedDraw p;
    neural_alias::FlatSearch flat{d.viewport.Width, d.viewport.Height};
    bool unread = false;
    // Only the blocks its program reads: a game leaves those of earlier draws bound beside them.
    ComPtr<ID3D11VertexShader> vs;
    c->VSGetShader(&vs, nullptr, nullptr);
    uint32_t reads = 0xF;
    draw_replay::ConstantsRead(vs.Get(), reads);
    for (uint32_t i = 0; i < std::size(d.constants) && !flat.sure; ++i) {
        const auto& k = d.constants[i];
        if (!k.buffer || !(reads >> i & 1)) continue;
        if (const auto kept = g.kept.find(k.buffer); kept != g.kept.end() && !k.first) {
            flat.Look(kept->second.bytes, kept->second.size);
            continue;
        }
        D3D11_BUFFER_DESC b{};
        k.buffer->GetDesc(&b);
        const uint32_t from = k.first * 16;
        if (b.Usage != D3D11_USAGE_DYNAMIC || !g.may_read || from + 64 > b.ByteWidth) { unread = true; continue; }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(map(c, k.buffer, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)) || !m.pData) { unread = true; continue; }
        uint8_t bytes[neural_alias::kFlatBytes];
        uint32_t n = (std::min)(b.ByteWidth - from, neural_alias::kFlatBytes);
        if (k.count) n = (std::min)(n, k.count * 16);
        // The matrix at the head is the common case: the rest of the block is only read without one.
        std::memcpy(bytes, static_cast<const uint8_t*>(m.pData) + from, 64);
        if (!flat.Look(bytes, 64) && n > 64) {
            std::memcpy(bytes + 64, static_cast<const uint8_t*>(m.pData) + from + 64, n - 64);
            flat.Look(bytes, n);
        }
        unmap(c, k.buffer, 0);
    }
    ComPtr<ID3D11Buffer> vb;
    UINT stride = 0, offset = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
    const neural_alias::VertexSpan span(d.indexed, d.count, d.start, d.base);
    if (vb && stride >= 8 && span.ok) {
        D3D11_BUFFER_DESC b{};
        vb->GetDesc(&b);
        D3D11_MAPPED_SUBRESOURCE m{};
        p.vertices_due = b.Usage == D3D11_USAGE_DYNAMIC && offset + (span.at[2] + 1) * stride <= b.ByteWidth;
        if (p.vertices_due && SUCCEEDED(map(c, vb.Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)) && m.pData) {
            for (int i = 0; i < 3; ++i) std::memcpy(p.vertex[i], static_cast<const uint8_t*>(m.pData) + offset + span.at[i] * stride, 8);
            p.vertices = true;
            unmap(c, vb.Get(), 0);
        }
    }
    if (!flat.any) {
        g.early = g.early || unread;
        ++(unread ? g.tally.unread : g.tally.without_matrix);
        return false;
    }
    p.matrix = flat.best;
    ComPtr<ID3D11ShaderResourceView> picture;
    c->PSGetShaderResources(0, 1, &picture);
    p.name = neural_alias::MixName(neural_alias::MixName(uint64_t(uintptr_t(d.pixel_shader)), uint64_t(uintptr_t(picture.Get()))), d.count);
    p.vx = d.viewport.TopLeftX; p.vy = d.viewport.TopLeftY; p.vw = d.viewport.Width; p.vh = d.viewport.Height;
    uint64_t name;
    float x, y;
    if (!neural_alias::PlaceOf(p, name, x, y)) { ++(p.vertices_due ? g.tally.unread : g.tally.without_matrix); return false; }
    g.tally.with_vertices += p.vertices;
    ++g.tally.places;
    g.w = p.vw; g.h = p.vh;
    const auto s = g.places.Place(name, x, y);
    g.tally.moved += s.on;
    dx = s.x; dy = s.y;
    return s.on;
}

void Replayed() { g_replayed.store(true, std::memory_order_relaxed); }

void EndFrame(bool handed_over)
{
    handed_over = g_replayed.exchange(false, std::memory_order_relaxed) || handed_over;
    ++g.frames;
    if (!g_on.load(std::memory_order_relaxed)) { if (g.w > 0) Release(); return; }
    // A picture DLSS missed has no pieces to follow: the next one goes on from the last.
    if (!handed_over && ++g.missed < 4) return;
    g.missed = 0;
    if (g.w > 0) {
        const Spend spend;
        ++g.tally.pictures;
        g.places.EndFrame(g.w, g.h);
    }
    if (g.timed) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double ms = double(g.spent) * 1000.0 / double(f.QuadPart);
        if (g.spent) g.cpu_ms = g.cpu_ms < 0 ? ms : g.cpu_ms + (ms - g.cpu_ms) / 8;
    }
    g.spent = 0;
    g.timed = g.frames % 15 == 0; // not in step with the looks at every fourth picture while the scene rests
    const uint64_t now = GetTickCount64();
    if (g.tally.draws && now - g.said_ms >= 10000) {
        g.said_ms = now;
        const auto& r = g.places.Last();
        const auto& t = g.tally;
        na::eventlog::Emit("gliding_places", "api=dx11 pictures=%llu draws{asked=%llu placed=%llu by_vertices=%llu without_matrix=%llu unread=%llu instanced=%llu moved=%llu} "
            "last{pieces=%u matched=%u hopped=%u with_scene=%u moved=%u unit=%.3f speed=%.2f largest=%.2f resting=%d} asleep=%u naps=%u cpu_ms=%.3f",
            (unsigned long long)t.pictures, (unsigned long long)t.draws, (unsigned long long)t.places, (unsigned long long)t.with_vertices, (unsigned long long)t.without_matrix,
            (unsigned long long)t.unread, (unsigned long long)t.instanced, (unsigned long long)t.moved, r.pieces, r.matched, r.hopped, r.pinned, r.shifted,
            r.unit, r.speed, r.largest, r.resting ? 1 : 0, g.places.Asleep(), g.places.Naps(), g.cpu_ms);
        g.tally = {};
    }
}

void Release() { g = State{}; }

} // namespace na::native11::gliding
