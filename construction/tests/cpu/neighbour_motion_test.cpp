// Neighbour motion (core/neighbour_motion.hpp, VARIANT motion/neighbour-motion): the CPU reference of the flow pass's
// nb_* programs, on synthetic picture pairs. Every place starts as `measure` leaves an undecided one: it follows the
// screen's motion (here: none, 0) and is eligible.
// What must hold:
//  - a still pair moves nothing at all (no shimmer on still scenery);
//  - a textured thing moving by itself 1.5 px over a still background, which the engine also sees, gets its own
//    motion back on most of its inside, and the background away from it is untouched;
//  - where the engine's own vector does not support the change, a place moves at most 0.5 px toward it unless its
//    own small picture check clearly prefers it;
//  - a repeating pattern does not certify its own displacement (its anchors carry no weight).
#include "test_support.hpp"
#include "core/neighbour_motion.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
using namespace na::motion::neighbour;

constexpr uint32_t kW = 256, kH = 192;

// Smooth random texture: value noise on two lattices (spacing 3 and 7 px), deterministic.
struct Noise {
    uint32_t seed;
    float Lattice(int x, int y, int salt) const
    {
        uint32_t v = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + seed * 2246822519u + uint32_t(salt) * 3266489917u;
        v = (v ^ (v >> 13)) * 1274126177u;
        return float((v ^ (v >> 16)) & 0xffffu) / 65535.0f;
    }
    float Layer(float x, float y, float s, int salt) const
    {
        const float fx = x / s, fy = y / s;
        const int i = int(std::floor(fx)), j = int(std::floor(fy));
        float u = fx - float(i), t = fy - float(j);
        u = u * u * (3 - 2 * u);
        t = t * t * (3 - 2 * t);
        return (1 - t) * ((1 - u) * Lattice(i, j, salt) + u * Lattice(i + 1, j, salt)) + t * ((1 - u) * Lattice(i, j + 1, salt) + u * Lattice(i + 1, j + 1, salt));
    }
    float operator()(float x, float y) const { return 0.2f + 0.35f * Layer(x, y, 3.0f, 1) + 0.35f * Layer(x, y, 7.0f, 2); }
};

struct Pair {
    Plane cur, prev;
    std::vector<Aux> aux;
    std::vector<float> raw, field;
};

// A square [x0, x1) x [y0, y1) of its own texture moving by (vx, vy) (v = previous - current) over a still background.
Pair MakePair(float vx, float vy, bool engine_sees_it, bool striped = false)
{
    const Noise back{7}, thing{11};
    const int x0 = 96, x1 = 176, y0 = 56, y1 = 136;
    const auto inside = [&](float x, float y) { return x >= x0 && x < x1 && y >= y0 && y < y1; };
    const auto object = [&](float x, float y) { return striped ? 0.5f + 0.3f * std::sin(x * 1.3f) * std::sin(y * 0.9f) : thing(x, y); };
    Pair p;
    p.cur.w = p.prev.w = kW;
    p.cur.h = p.prev.h = kH;
    p.cur.v.resize(size_t(kW) * kH);
    p.prev.v.resize(size_t(kW) * kH);
    p.aux.resize(size_t(kW) * kH);
    p.raw.assign(size_t(kW) * kH * 2, 0.0f);
    p.field.assign(size_t(kW) * kH * 2, 0.0f);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const float fx = float(x), fy = float(y);
            const size_t i = size_t(y) * kW + x;
            p.cur.v[i] = inside(fx, fy) ? object(fx, fy) : back(fx, fy);
            p.prev.v[i] = inside(fx - vx, fy - vy) ? object(fx - vx, fy - vy) : back(fx, fy);
            p.aux[i] = {0.0f, 0.0f, kHaveHypothesis | kEngineValid | 7u};
            if (engine_sees_it && inside(fx, fy)) {
                p.raw[2 * i] = vx;
                p.raw[2 * i + 1] = vy;
            }
        }
    return p;
}

struct Errors {
    uint64_t n = 0, within = 0;
    float worst = 0;
};
// Inside the thing, at least 12 px from its edges.
Errors InsideErrors(const Pair& p, float vx, float vy)
{
    Errors e;
    for (uint32_t y = 68; y < 124; ++y)
        for (uint32_t x = 108; x < 164; ++x) {
            const size_t i = size_t(y) * kW + x;
            const float d = std::hypot(p.field[2 * i] - vx, p.field[2 * i + 1] - vy);
            ++e.n;
            if (d <= 0.5f) ++e.within;
            e.worst = std::max(e.worst, d);
        }
    return e;
}
uint64_t MovedAwayFrom(const Pair& p, int margin)
{
    uint64_t moved = 0;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            if (int(x) >= 96 - margin && int(x) < 176 + margin && int(y) >= 56 - margin && int(y) < 136 + margin) continue;
            const size_t i = size_t(y) * kW + x;
            if (p.field[2 * i] != 0.0f || p.field[2 * i + 1] != 0.0f) ++moved;
        }
    return moved;
}

void StillPairMovesNothing()
{
    Pair p = MakePair(0.0f, 0.0f, false);
    const uint64_t moved = Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field);
    std::printf("  still pair: %llu pixels moved\n", static_cast<unsigned long long>(moved));
    CHECK(moved == 0);
}

void MoverGetsItsOwnMotion()
{
    Pair p = MakePair(1.5f, 0.4f, true);
    const uint64_t moved = Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field);
    const Errors e = InsideErrors(p, 1.5f, 0.4f);
    const uint64_t away = MovedAwayFrom(p, 24);
    std::printf("  1.5 px mover, engine agrees: %llu moved; inside %llu of %llu within 0.5 px, worst %.3f; %llu moved > 24 px away\n",
                static_cast<unsigned long long>(moved), static_cast<unsigned long long>(e.within), static_cast<unsigned long long>(e.n), e.worst,
                static_cast<unsigned long long>(away));
    CHECK(e.within * 10 >= e.n * 8);
    CHECK(away == 0);
}

void EngineBoundsTheChange()
{
    Pair p = MakePair(1.5f, 0.4f, false); // the engine says 0 everywhere
    Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field);
    uint64_t beyond = 0, released = 0;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t i = size_t(y) * kW + x;
            const float len = std::hypot(p.field[2 * i], p.field[2 * i + 1]);
            if (len > 0.5f + 1e-4f) {
                ++beyond;
                // Only a place whose own small check clearly prefers the proposed change may go past 0.5 px; at the
                // part of it the place is given the check is a little different, so almost all, not all, must prefer it.
                const Pyramid cur(p.cur), prev(p.prev);
                const float e0 = Score(cur, prev, float(x), float(y), 0, 0), e1 = Score(cur, prev, float(x), float(y), p.field[2 * i], p.field[2 * i + 1]);
                if (e1 < e0) ++released;
            }
        }
    std::printf("  1.5 px mover, engine says 0: %llu places past 0.5 px, %llu of them preferred by their own check\n",
                static_cast<unsigned long long>(beyond), static_cast<unsigned long long>(released));
    CHECK(released * 100 >= beyond * 99);
}

void RepeatingPatternCarriesNoWeight()
{
    Pair p = MakePair(1.5f, 0.0f, true, true);
    const Pyramid cur(p.cur), prev(p.prev);
    float most = 0;
    for (int cy = 72; cy <= 120; cy += 16)
        for (int cx = 120; cx <= 152; cx += 16) {
            const size_t i = size_t(cy) * kW + size_t(cx);
            const Anchor a = MeasureAnchor(cur, prev, kW, kH, cx, cy, 0, 0, p.aux[i], p.raw[2 * i], p.raw[2 * i + 1]);
            most = std::max(most, a.observable);
        }
    std::printf("  repeating pattern: largest observability of its anchors %.4f\n", most);
    CHECK(most < 0.05f);
}
// VARIANT motion/neighbour-two-grid and motion/withheld-engine-recovery: a still pair, with everything switched on and
// every place either undecided or withheld with an engine that says 0, ends with zero motion everywhere.
void StillPairStaysStillWithEverything()
{
    Options all;
    all.two_grid = true;
    all.withheld_recovery = true;
    for (const bool withheld : {false, true}) {
        Pair p = MakePair(0.0f, 0.0f, false);
        if (withheld)
            for (auto& a : p.aux) a.flags = kHaveHypothesis | kEngineValid | 6u;
        Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field, all);
        float most = 0;
        for (const float v : p.field) most = std::max(most, std::fabs(v));
        std::printf("  still pair, two grids and recovery on (%s): largest motion %.7f px\n", withheld ? "withheld" : "undecided", most);
        CHECK(most <= 1e-6f);
    }
}

// The two grids keep what the single grid gives a mover, and leave the background alone.
void TwoGridKeepsTheMover()
{
    Options two;
    two.two_grid = true;
    Pair p = MakePair(1.5f, 0.4f, true);
    Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field, two);
    const Errors e = InsideErrors(p, 1.5f, 0.4f);
    const uint64_t away = MovedAwayFrom(p, 24);
    std::printf("  1.5 px mover, two grids: inside %llu of %llu within 0.5 px, worst %.3f; %llu moved > 24 px away\n",
                static_cast<unsigned long long>(e.within), static_cast<unsigned long long>(e.n), e.worst, static_cast<unsigned long long>(away));
    CHECK(e.within * 10 >= e.n * 8);
    CHECK(away == 0);
}

// A withheld place takes the engine's vector when the pictures confirm it, and not when they do not.
void WithheldPlaceTakesAConfirmedEngineVector()
{
    for (const bool right : {true, false}) {
        Pair p = MakePair(1.5f, 0.4f, true);
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x) {
                const size_t i = size_t(y) * kW + x;
                p.aux[i].flags = kHaveHypothesis | kEngineValid | 6u;
                if (!right && p.raw[2 * i] != 0.0f) {
                    p.raw[2 * i] = -4.0f; // the engine is wrong about the thing
                    p.raw[2 * i + 1] = 3.0f;
                }
            }
        std::vector<float> valid(size_t(kW) * kH, 0.0f);
        Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field, Options{}, &valid);
        const Errors e = InsideErrors(p, 1.5f, 0.4f);
        uint64_t taken = 0;
        for (uint32_t y = 68; y < 124; ++y)
            for (uint32_t x = 108; x < 164; ++x)
                if (valid[size_t(y) * kW + x] == 0.5f) ++taken;
        std::printf("  withheld mover, engine %s: inside %llu of %llu given a vector, %llu within 0.5 px of the truth\n", right ? "right" : "wrong",
                    static_cast<unsigned long long>(taken), static_cast<unsigned long long>(e.n), static_cast<unsigned long long>(e.within));
        if (right) CHECK(e.within * 10 >= e.n * 9 && taken == e.n);
        else CHECK(taken * 100 <= e.n);
    }
}
// A flat place (a clear sky) cannot confirm the engine's vector: withheld with an engine that says 5 px, it stays.
void FlatWithheldPlaceStays()
{
    Pair p = MakePair(0.0f, 0.0f, false);
    for (size_t i = 0; i < p.aux.size(); ++i) {
        p.cur.v[i] = p.prev.v[i] = 0.4f;
        p.aux[i].flags = kHaveHypothesis | kEngineValid | 6u;
        p.raw[2 * i] = 5.0f;
    }
    const uint64_t moved = Apply(p.cur, p.prev, 0.0f, 0.0f, p.aux, p.raw, p.field);
    std::printf("  flat withheld places, engine says 5 px: %llu moved\n", static_cast<unsigned long long>(moved));
    CHECK(moved == 0);
}
} // namespace

int main()
{
    return test::run({
        {"still pair moves nothing", StillPairMovesNothing},
        {"a mover gets its own motion, the background is untouched", MoverGetsItsOwnMotion},
        {"the engine's vector bounds the change", EngineBoundsTheChange},
        {"a repeating pattern carries no weight", RepeatingPatternCarriesNoWeight},
        {"a still pair stays still with two grids and withheld recovery", StillPairStaysStillWithEverything},
        {"two grids keep a mover's own motion", TwoGridKeepsTheMover},
        {"a withheld place takes a confirmed engine vector only", WithheldPlaceTakesAConfirmedEngineVector},
        {"a flat withheld place stays withheld", FlatWithheldPlaceStays},
    });
}
