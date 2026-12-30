#include "host_dx12/j2/gliding12.hpp"

#include <windows.h>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/j2/full_hud12.hpp"
#include "host_dx12/observe/flat_draw.hpp"
#include "host_dx12/observe/producers.hpp"

namespace na::j2::gliding12 {
namespace {
using neural_alias::GlidingPlaces;

struct State {
    std::mutex m;
    GlidingPlaces places;
    neural_alias::GlideTally tally;
    std::unordered_map<uint64_t, uint8_t> without; // pipelines, and how often one of their draws had no flat place
    float w = 0, h = 0;
    uint32_t missed = 0;
    uint64_t said_ms = 0, frames = 0, seen = 0;
    bool timed = false;
    int64_t spent = 0;
    double cpu_ms = -1;
};
State& g = *new State;
std::atomic<bool> g_on{false}, g_asks{false}, g_handed{false}, g_replayed{false};
std::atomic<uint64_t> g_never[16384]{}; // one bit for pipelines that place nothing flat; so many that two hardly ever share one
uint32_t bit_of(uint64_t id) { return uint32_t((id * 0x9E3779B97F4A7C15ull) >> 44); }
constexpr uint8_t kGiveUp = 8;
std::atomic<uint64_t> g_seen{0}; // the game's pictures counted so far (as g.seen)
void Close_locked();

struct Moved { ID3D12GraphicsCommandList* list = nullptr; D3D12_VIEWPORT game{}; float x = 0, y = 0; bool set = false, copy_only = false; };
thread_local Moved t_moved;

struct Spend { // under g.m
    LARGE_INTEGER t0{};
    Spend() { if (g.timed) QueryPerformanceCounter(&t0); }
    ~Spend() { if (t0.QuadPart) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); g.spent += t1.QuadPart - t0.QuadPart; } }
};
} // namespace

void Configure(bool on) { g_on.store(on, std::memory_order_relaxed); }

bool Idle(uint64_t pipeline)
{
    if (const uint64_t n = na::observe::GamePictures(); n != g_seen.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(g.m);
        if (n != g.seen) { g.seen = n; Close_locked(); }
        g_seen.store(n, std::memory_order_relaxed);
    }
    if (!g_asks.load(std::memory_order_relaxed)) return true;
    const uint32_t bit = bit_of(pipeline);
    return (g_never[bit >> 6].load(std::memory_order_relaxed) >> (bit & 63) & 1) != 0;
}

void Ask(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call)
{
    t_moved.list = nullptr;
    if (na::observe::InOwnPicture()) return; // our menu, recorded through the same calls as the game's interface
    if (call.kind == na::observe::ShaderKind::Dispatch || call.indirect || Idle(uint64_t(na::observe::ListPipelineId(l)))) return;
    uint64_t depth = 0, colour = 0;
    na::observe::GetLiveSelection(&depth, &colour);
    na::observe::FlatDraw d;
    if (!colour || !na::observe::ListFlatDraw(l, colour, d) || !d.graphics) return;
    std::lock_guard<std::mutex> lock(g.m);
    const Spend spend;
    const auto never = [&](uint8_t weight) {
        if (g.without.size() > 8192) g.without.clear();
        auto& n = g.without[d.pipeline];
        if (n >= kGiveUp) return;
        n = uint8_t(n + weight);
        if (n >= kGiveUp) { const uint32_t bit = bit_of(d.pipeline); g_never[bit >> 6].fetch_or(1ull << (bit & 63), std::memory_order_relaxed); }
    };
    if (d.writes_depth) { never(kGiveUp); return; }
    if (d.targets != 1 || d.viewport_count != 1 || d.viewport.TopLeftX != 0.f || d.viewport.TopLeftY != 0.f ||
        d.viewport.Width != float(d.width) || d.viewport.Height != float(d.height)) return;
    // Before the hand-over the interface is drawn into the scene's picture only where it is drawn again at the screen's
    // size (the smaller window): then that copy glides, and the game's own draw is left as it is.
    const bool copy_only = !g_handed.load(std::memory_order_relaxed) && d.target == colour && full_hud12::Replaying(l);
    if ((d.target == colour && !g_handed.load(std::memory_order_relaxed) && !copy_only) || d.width < d.scene_width || d.height < d.scene_height) return;
    ++g.tally.draws;
    const bool indexed = call.kind == na::observe::ShaderKind::DrawIndexed;
    if (call.args[1] != 1) { ++g.tally.instanced; return; }
    neural_alias::PlacedDraw p;
    neural_alias::FlatSearch flat{d.viewport.Width, d.viewport.Height};
    bool unread = false;
    if (d.own_size) flat.Look(d.own, d.own_size);
    for (uint32_t i = 0; i < d.block_count && !flat.sure; ++i) {
        uint8_t bytes[neural_alias::kFlatBytes];
        const uint32_t n = na::observe::ReadBuffer(d.blocks[i].resource, d.blocks[i].offset, bytes, (std::min)(d.blocks[i].size, neural_alias::kFlatBytes));
        if (!n) unread = true;
        else flat.Look(bytes, n);
    }
    if (!flat.any) {
        ++(unread ? g.tally.unread : g.tally.without_matrix);
        if (!unread) never(1);
        return;
    }
    p.matrix = flat.best;
    const neural_alias::VertexSpan span(indexed, uint32_t(call.args[0]), uint32_t(call.args[2]), indexed ? int32_t(call.args[3]) : 0);
    if (d.vertices && d.stride >= 8 && span.ok && (span.at[2] + 1) * d.stride <= d.vertices_size) {
        p.vertices = p.vertices_due = true;
        for (int i = 0; i < 3 && p.vertices; ++i)
            p.vertices = na::observe::ReadBuffer(d.vertices, d.vertices_offset + span.at[i] * d.stride, p.vertex[i], 8) == 8;
    }
    p.name = neural_alias::MixName(neural_alias::MixName(d.pipeline, d.picture), uint64_t(call.args[0]));
    p.vw = d.viewport.Width; p.vh = d.viewport.Height;
    uint64_t name;
    float x, y;
    if (!neural_alias::PlaceOf(p, name, x, y)) { ++(p.vertices_due ? g.tally.unread : g.tally.without_matrix); return; }
    g.tally.with_vertices += p.vertices;
    ++g.tally.places;
    g.w = p.vw; g.h = p.vh;
    const auto s = g.places.Place(name, x, y);
    g.tally.moved += s.on;
    if (s.on) t_moved = {l, d.viewport, s.x, s.y, false, copy_only};
}

void Shift(ID3D12GraphicsCommandList* l, float& x, float& y)
{
    x = y = 0;
    if (t_moved.list == l && l) { x = t_moved.x; y = t_moved.y; }
}

void Move(ID3D12GraphicsCommandList* l)
{
    if (t_moved.list != l || !l || t_moved.copy_only) return;
    D3D12_VIEWPORT v = t_moved.game;
    v.TopLeftX += t_moved.x; v.TopLeftY += t_moved.y;
    l->RSSetViewports(1, &v);
    t_moved.set = true;
}

void After(ID3D12GraphicsCommandList* l)
{
    if (t_moved.list != l || !l) return;
    if (t_moved.set) l->RSSetViewports(1, &t_moved.game);
    t_moved = {};
}

void Replayed() { g_replayed.store(true, std::memory_order_relaxed); }
void HandedOver() { g_handed.store(true, std::memory_order_relaxed); }

namespace {
// One picture of the game is complete: from the game's own thread where it presents (the next picture's first draw sees
// its Present counted), so that a presenter thread showing pictures later never cuts one picture's pieces in two.
void Close_locked()
{
    ++g.frames;
    const bool on = g_on.load(std::memory_order_relaxed);
    const bool handed = g_handed.exchange(false, std::memory_order_relaxed) | g_replayed.exchange(false, std::memory_order_relaxed);
    g.missed = handed ? 0 : (std::min)(g.missed + 1, 8u);
    if (g.w > 0 && (handed || g.missed >= 4)) {
        const Spend spend;
        ++g.tally.pictures;
        g.places.EndFrame(g.w, g.h);
    }
    if (!on && g.w > 0) { g.places.Reset(); g.w = g.h = 0; }
    g_asks.store(on && g.missed < 4 && g.places.Watching(), std::memory_order_relaxed);
    if (g.timed) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double ms = double(g.spent) * 1000.0 / double(f.QuadPart);
        if (g.spent) g.cpu_ms = g.cpu_ms < 0 ? ms : g.cpu_ms + (ms - g.cpu_ms) / 8;
    }
    g.spent = 0;
    g.timed = g.frames % 15 == 0; // not in step with the looks at every fourth picture while the scene rests
}
} // namespace

void EndFrame()
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.seen) Close_locked(); // no Present counted on the game's side: the shown picture ends it
    if (!g_on.load(std::memory_order_relaxed) && g.w > 0) { g.places.Reset(); g.w = g.h = 0; }
    const uint64_t now = GetTickCount64();
    if (g.tally.draws && now - g.said_ms >= 10000) {
        g.said_ms = now;
        const auto& r = g.places.Last();
        const auto& t = g.tally;
        na::eventlog::Emit("gliding_places", "api=dx12 pictures=%llu draws{asked=%llu placed=%llu by_vertices=%llu without_matrix=%llu unread=%llu instanced=%llu moved=%llu} "
            "last{pieces=%u matched=%u hopped=%u with_scene=%u moved=%u unit=%.3f speed=%.2f largest=%.2f resting=%d} asleep=%u naps=%u cpu_ms=%.3f",
            (unsigned long long)t.pictures, (unsigned long long)t.draws, (unsigned long long)t.places, (unsigned long long)t.with_vertices, (unsigned long long)t.without_matrix,
            (unsigned long long)t.unread, (unsigned long long)t.instanced, (unsigned long long)t.moved, r.pieces, r.matched, r.hopped, r.pinned, r.shifted,
            r.unit, r.speed, r.largest, r.resting ? 1 : 0, g.places.Asleep(), g.places.Naps(), g.cpu_ms);
        g.tally = {};
    }
}

} // namespace na::j2::gliding12
