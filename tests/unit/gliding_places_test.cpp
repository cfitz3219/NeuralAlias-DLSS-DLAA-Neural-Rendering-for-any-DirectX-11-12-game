// What belongs to a place in the scene glides with it, although the game puts it on whole units (core/gliding_places.hpp).
#include "test_support.hpp"
#include "core/placed_draw.hpp"
#include <random>
using namespace neural_alias;
namespace {
constexpr float W = 3440, H = 1440;
struct Thing { float x, y; uint64_t key; };
std::vector<Thing> Scatter(int n, unsigned seed)
{
    std::mt19937 r(seed);
    std::uniform_real_distribution<float> x(200, W - 200), y(150, H - 150);
    std::vector<Thing> v;
    for (int i = 0; i < n; ++i) v.push_back({x(r), y(r), uint64_t(i % 3 ? 100 + i : 7)}); // every third one is the same marker
    return v;
}
// The scene's way: it starts, runs, slows down over 60 pictures and stops.
float Way(int t) { float s = 0; for (int k = 1; k <= t; ++k) s += k < 40 ? 0 : k < 60 ? 9.f : 9.f * std::exp(-float(k - 60) / 12.f) * (k < 130 ? 1.f : 0.f); return s; }
void Seen(const Thing& a, int t, float& x, float& y)
{
    const float s = Way(t), z = 1.f + s * .0004f; // sideways, a little up, and nearer
    x = W / 2 + (a.x - W / 2) * z - s; y = H / 2 + (a.y - H / 2) * z + s * .4f;
}
float Unit(float v, float u) { return u > 0 ? std::round(v / u) * u : v; }
struct Outcome { float game = 0, shown = 0, largest = 0, last = 0; uint32_t shifted = 0; };
// The jump against the scene from one picture to the next, in the pictures in which it slows down.
Outcome Play(GlidingPlaces& g, const std::vector<Thing>& things, float unit, int until = 260)
{
    Outcome o;
    int n = 0;
    std::vector<std::array<float, 4>> was(things.size());
    g.EndFrame(W, H);
    for (int t = 0; t < until; ++t) {
        o.last = 0;
        for (size_t i = 0; i < things.size(); ++i) {
            float x, y;
            Seen(things[i], t, x, y);
            const float px = Unit(x, unit), py = Unit(y, unit);
            const auto s = g.Place(things[i].key, px, py);
            o.shifted += s.on;
            o.largest = std::max({o.largest, std::fabs(s.x), std::fabs(s.y)});
            o.last = std::max({o.last, std::fabs(s.x), std::fabs(s.y)});
            const std::array<float, 4> now{px - x, py - y, px + s.x - x, py + s.y - y};
            if (t > 65 && t < 110) { o.game += std::hypot(now[0] - was[i][0], now[1] - was[i][1]); o.shown += std::hypot(now[2] - was[i][2], now[3] - was[i][3]); ++n; }
            was[i] = now;
        }
        g.EndFrame(W, H);
    }
    o.game /= float(n); o.shown /= float(n);
    return o;
}
}
int main() { return test::run({
    {"pieces on units of 1.5 pixels glide with the scene and lie on their units again when it rests", [] {
        GlidingPlaces g;
        const auto o = Play(g, Scatter(300, 1), 1.5f);
        CHECK(o.game > .5f);
        CHECK(o.shown < o.game * .35f);
        CHECK(o.largest <= .7501f);
        CHECK(o.last == 0.f);
    }},
    {"a few pieces are enough, and whole pixels are units, too", [] {
        GlidingPlaces few, whole;
        const auto a = Play(few, Scatter(40, 2), 1.5f), b = Play(whole, Scatter(300, 3), 1.f);
        CHECK(a.shown < a.game * .5f);
        CHECK(b.shown < b.game * .5f); CHECK(b.largest <= .5001f);
    }},
    {"places that glide by themselves are left alone", [] {
        GlidingPlaces g;
        const auto o = Play(g, Scatter(300, 4), 0.f);
        CHECK(o.shifted == 0);
    }},
    {"what stays on the screen is never moved, however much of it there is", [] {
        GlidingPlaces g;
        const auto things = Scatter(120, 5);
        g.EndFrame(W, H);
        uint32_t moved = 0, glided = 0;
        for (int t = 0; t < 260; ++t) {
            for (int i = 0; i < 300; ++i) moved += g.Place(5000 + i, 40.5f + float(i % 60) * 48.f, 21.f + float(i / 60) * 30.f).on;
            for (const auto& a : things) { float x, y; Seen(a, t, x, y); glided += g.Place(a.key, Unit(x, 1.5f), Unit(y, 1.5f)).on; }
            g.EndFrame(W, H);
        }
        CHECK(moved == 0); CHECK(glided > 1000);
    }},
    {"pieces that each go their own way are never moved", [] {
        GlidingPlaces g;
        std::mt19937 r(6);
        std::uniform_real_distribution<float> v(0, 6.28f);
        auto things = Scatter(80, 6);
        std::vector<std::array<float, 2>> way;
        for (size_t i = 0; i < things.size(); ++i) { way.push_back({v(r), v(r)}); things[i].key = 100 + i; }
        g.EndFrame(W, H);
        uint32_t moved = 0;
        for (int t = 0; t < 200; ++t) {
            for (size_t i = 0; i < things.size(); ++i) moved += g.Place(things[i].key, Unit(things[i].x + 90 * std::sin(way[i][0] + t * .05f), 1.5f), Unit(things[i].y + 90 * std::sin(way[i][1] + t * .06f), 1.5f)).on;
            g.EndFrame(W, H);
        }
        CHECK(moved * 50 < 80 * 200);
    }},
    {"the parts of one badge keep together, also a part that was drawn anew", [] {
        GlidingPlaces g;
        auto things = Scatter(150, 7);
        for (size_t i = 0; i < things.size(); ++i) things[i].key = 100 + i;
        g.EndFrame(W, H);
        float apart = 0;
        for (int t = 0; t < 120; ++t) {
            for (const auto& a : things) {
                float x, y;
                Seen(a, t, x, y);
                const float px = Unit(x, 1.5f), py = Unit(y, 1.5f);
                const auto s = g.Place(a.key, px, py);
                // Its figure lies 12 units beside it, and is another number every 9 pictures.
                const auto f = g.Place(a.key * 1000 + uint64_t(t / 9), px + 18.f, py + 6.f);
                if (t > 65) apart = std::max({apart, std::fabs(s.x - f.x), std::fabs(s.y - f.y)});
            }
            g.EndFrame(W, H);
        }
        CHECK(apart < .3f);
    }},
    {"a window that slides in by fractions while the scene rests does not keep the pieces from gliding soon after", [] {
        GlidingPlaces g;
        const auto things = Scatter(150, 9);
        g.EndFrame(W, H);
        int first = -1;
        const auto picture = [&](int t, float slide, bool sliding) {
            for (size_t i = 0; i < things.size(); ++i) {
                float x, y;
                Seen(things[i], t, x, y);
                if (g.Place(things[i].key, Unit(x, 1.5f), Unit(y, 1.5f)).on && first < 0) first = t;
            }
            for (int i = 0; sliding && i < 17; ++i) g.Place(9000 + i, 300.f + i * 20.f, 200.f + slide);
            g.EndFrame(W, H);
        };
        float slide = 0;
        for (int k = 0; k < 50; ++k) picture(0, slide += 7.3f * std::exp(-float(k) / 12.f), true);
        for (int k = 0; k < 100; ++k) picture(0, slide, true); // it stays open a while
        for (int t = 0; t < 130; ++t) picture(t, 0, false);
        CHECK(first >= 40); CHECK(first < 60); // the scene starts at 40
    }},
    {"a resting scene costs nothing in three of four pictures", [] {
        GlidingPlaces g;
        const auto things = Scatter(50, 8);
        g.EndFrame(W, H);
        int asked = 0;
        for (int t = 0; t < 400; ++t) {
            if (g.Watching()) { asked += t >= 200; for (const auto& a : things) g.Place(a.key, Unit(a.x, 1.5f), Unit(a.y, 1.5f)); }
            g.EndFrame(W, H);
        }
        CHECK(asked == 50);
    }},
    {"a flat matrix is read in both orders, and what is not one is no place", [] {
        const float s = 2.f / W, t = -2.f / H;
        const float by_column[16]{s, 0, 0, 0, 0, t, 0, 0, 0, 0, 1, 0, -.5f, .25f, 0, 1}, by_row[16]{s, 0, 0, -.5f, 0, t, 0, .25f, 0, 0, 1, 0, 0, 0, 0, 1};
        float block[32]{};
        const auto find = [](const float* m, uint32_t size, FlatMatrix& out) { FlatSearch f{W, H}; f.Look(m, size); out = f.best; return f.any; };
        FlatMatrix a, b;
        CHECK(find(by_column, sizeof by_column, a) && a.xw == -.5f && a.yw == .25f && a.xx == s);
        std::copy(by_row, by_row + 16, block + 8); // behind two other numbers
        CHECK(find(block, sizeof block, b) && b.xw == -.5f && b.yw == .25f && b.yy == t);
        float camera[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, -.1f, 0}, nothing[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        CHECK(!find(camera, sizeof camera, a)); CHECK(!find(nothing, sizeof nothing, a)); CHECK(!find(by_row, 60, a));
        // An object's matrix in the world, left bound in an earlier block, does not stand in for the one behind it.
        const float object[16]{1.2f, 0, 0, 0, 0, 1.2f, 0, 0, 0, 0, 1.2f, 0, 3, .5f, 7, 1};
        FlatSearch f{W, H};
        CHECK(!f.Look(object, sizeof object) && f.any && f.best.xw == 3);
        CHECK(f.Look(by_row, sizeof by_row) && f.best.xw == -.5f);
    }},
    {"a place is the same whether the matrix or the vertices carry it, and many things in one draw have no lasting name", [] {
        PlacedDraw d;
        d.name = 1; d.vw = W; d.vh = H;
        d.matrix = {2 / W, 0, 2 * 600.f / W - 1, 0, -2 / H, 1 - 2 * 300.f / H};
        uint64_t n1, n2, n3;
        float x, y;
        CHECK(PlaceOf(d, n1, x, y)); CHECK(std::fabs(x - 600) < .01f && std::fabs(y - 300) < .01f);
        d.matrix = {2 / W, 0, -1, 0, -2 / H, 1};
        d.vertices = true;
        const float at[3][2]{{600, 300}, {640, 320}, {680, 300}};
        std::copy(&at[0][0], &at[0][0] + 6, &d.vertex[0][0]);
        CHECK(PlaceOf(d, n1, x, y)); CHECK(std::fabs(x - 600) < .01f && std::fabs(y - 300) < .01f);
        for (auto& v : d.vertex) { v[0] += 1.5f; v[1] -= 3.f; }
        CHECK(PlaceOf(d, n2, x, y)); CHECK(n1 == n2 && std::fabs(x - 601.5f) < .01f);
        d.vertex[2][0] += 1.5f; // the last thing in it hopped and the first did not
        CHECK(PlaceOf(d, n3, x, y)); CHECK(n3 != n2);
        // Vertices that could be read and were not this time: no place, rather than one under the name all such draws share.
        d.vertices_due = true; d.vertices = false;
        CHECK(!PlaceOf(d, n3, x, y));
        d.vertices = true;
        CHECK(PlaceOf(d, n3, x, y));
        const VertexSpan quads(true, 12, 24, 100);
        CHECK(quads.ok && quads.at[0] == 116 && quads.at[1] == 120 && quads.at[2] == 123);
    }},
}); }
