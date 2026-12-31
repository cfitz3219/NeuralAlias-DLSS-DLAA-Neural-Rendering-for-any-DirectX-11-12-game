// Whose motion a plain surface has (core/surface_motion.hpp, VARIANT surface/whose-motion): the CPU reference of the
// motion arbiter's surface passes, on made votes. What must hold:
//  - a held thing whose few marked places stand still while the camera turns: its plain parts stand still too, also
//    in tiles that hold no mark at all, on both depth conventions;
//  - the world around it, and a picture without such a thing, keep the camera's motion, a few false matches included;
//  - a plain wall at the same distance as the held thing stays with the camera when its faint pattern says so;
//  - places the camera sees from outside the last picture need a tile near them that moves alike, and votes that
//    disagree give nothing;
//  - a few votes at a distance where the tiles around see the camera confirmed are no surface;
//  - the edge of the held thing never votes for a plain wall behind it, and neither does a wrong block or two of the flow.
#include "test_support.hpp"
#include "core/surface_motion.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {
using namespace na::motion::surface;

constexpr uint32_t kW = 1280, kH = 720;
constexpr float kNear = 0.1f;

uint32_t Mix(uint32_t x, uint32_t y)
{
    uint32_t v = x * 374761393u + y * 668265263u;
    v = (v ^ (v >> 13)) * 1274126177u;
    return v ^ (v >> 16);
}

struct Scene {
    bool held = true, wall = false, disagree = false, all_outside = false;
    bool mute = false;                     // the world is plain and says nothing: only the edges and wrong blocks below could
    bool edges = false, blocks = false;    // matches of the held thing just outside it; two wrong blocks of flow in a plain part
    bool patch = false;                    // about 100 wrong matches that agree, in one tile of the world
    uint32_t outside_below = ~0u;          // the camera points outside the last picture from this line on
    float clear = 0;                       // 0: reversed depth, 1: ordinary
    float turn = 18, own[2] = {0.5f, 0};   // the camera's motion and the held thing's, pixels

    // The held thing is three tiles wide; only its left 30 pixels carry marks.
    bool Held(uint32_t x, uint32_t y) const { return held && x >= 800 && x < 1040 && y >= 360; }
    bool Wall(uint32_t x, uint32_t y) const { return wall && x < 800 && x >= 640 && y >= 360; }
    float Depth(uint32_t x, uint32_t y) const
    {
        const float metres = Held(x, y) ? 0.9f - 0.0005f * float(x - 800) : Wall(x, y) ? 0.75f : 3.f + 0.01f * float(kH - y);
        const float d = kNear / metres;
        return clear == 0 ? d : 1.f - d;
    }
    Place At(uint32_t x, uint32_t y) const
    {
        Place p;
        p.depth = Depth(x, y);
        p.camera[0] = turn;
        p.outside = all_outside || y >= outside_below;
        const bool asked = !(x & 3u) && !(y & 3u);
        const uint32_t chance = Mix(x, y) % 1000;
        if (Held(x, y)) {
            if (x < 830 && chance < 200) {
                p.said = 0.5f;
                const float wild = disagree ? float(Mix(y, x) % 41) - 20.f : 0.f;
                p.residual[0] = own[0] + wild - turn; p.residual[1] = own[1] - wild;
            } else if (asked) p.said = -0.5f; // plain: both fit alike
        } else if (Wall(x, y)) {
            if (asked) { p.said = -0.5f; p.better = 0.002f; }
        } else if (edges && Held(x < 800 ? x + 4 : x - 4, y)) {
            p.said = 1.f; p.residual[0] = own[0] - turn; p.residual[1] = own[1];
            p.behind = BesideNearer(int(x), int(y), int(kW), int(kH), clear, [&](int a, int b) { return Depth(uint32_t(a), uint32_t(b)); });
        } else if (blocks && x >= 400 && x < 416 && y >= 400 && y < 408) {
            p.said = 1.f; p.residual[0] = -30;
        } else if (patch && x >= 400 && x < 480 && y >= 400 && y < 480) {
            if (chance < 60) { p.said = 1.f; p.residual[0] = -12; }
        } else if (mute) {
            if (asked) p.said = -0.5f;
        } else if (asked && chance < 500) p.said = -1.f;
        else if (chance >= 990) { p.said = 0.5f; p.residual[0] = -3; p.residual[1] = 2; } // one false match in a hundred
        return p;
    }
    Field Make() const
    {
        Field f;
        f.Build(kW, kH, clear, [&](uint32_t x, uint32_t y) { return At(x, y); });
        return f;
    }
    // How many of a grid of pixels follow a surface, and the worst error of those of the held thing.
    void Ask(const Field& f, unsigned& held_n, unsigned& held_ok, float& worst, unsigned& other_n, unsigned& other_moved) const
    {
        held_n = held_ok = other_n = other_moved = 0;
        worst = 0;
        const float camera[2] = {turn, 0};
        for (uint32_t y = 3; y < kH; y += 7) for (uint32_t x = 3; x < kW; x += 7) {
            float v[2];
            const bool got = f.Motion(x, y, Depth(x, y), clear, camera, v);
            if (Held(x, y)) {
                ++held_n; held_ok += got;
                if (got) worst = (std::max)(worst, std::hypot(v[0] - own[0], v[1] - own[1]));
            } else { ++other_n; other_moved += got; }
        }
    }
};

struct Result {
    unsigned held = 0, held_ok = 0, others = 0, moved = 0, surfaces = 0;
    float worst = 0;
    explicit Result(const Scene& s) : Result(s, s.Make()) {}
    Result(const Scene& s, const Field& f)
    {
        s.Ask(f, held, held_ok, worst, others, moved);
        for (const auto& t : f.voted) surfaces += t.votes != 0;
        std::printf("  held thing: %u of %u places follow it, worst %.3f px; elsewhere %u of %u; %u tiles\n", held_ok, held, worst, moved, others, surfaces);
    }
};
} // namespace

int main()
{
    return test::run({
        {"a refused match is no vote, however well it fits", [] {
            for (const float said : {0.25f, 0.375f, 0.5f}) {
                Votes v;
                Place p;
                p.said = said; p.depth = 0.1f; p.residual[0] = 8.f;
                for (int i = 0; i < 1000; ++i) v.Add(p, 0.f);
                CHECK((v.Decide(40).votes != 0) == (said == 0.5f));
            }
        }},
        {"a plain part with a measurement of its own still says what it says about the camera", [] {
            // The same places, asked with and without such a measurement, decide the same: for the camera and against it.
            for (const float better : {0.002f, 0.f, -0.002f}) {
                Votes asked, measured;
                for (int i = 0; i < 64; ++i) {
                    Place p;
                    p.depth = 0.1f; p.residual[0] = 8.f;
                    p.said = -0.5f; p.better = better;
                    asked.Add(p, 0.f);
                    p.said = better == 0.f ? 0.000001f : better / 16; p.better = 3.f; // there Z is its count
                    measured.Add(p, 0.f);
                }
                const uint32_t bin = DepthBin(0.1f, 0.f);
                CHECK(measured.plain[bin] == 64 && measured.own[bin] == 0);
                CHECK(asked.Decide(40).Cameras(bin) == (better > 0));
                CHECK(measured.Decide(40).Cameras(bin) == (better > 0));
            }
        }},
        {"plain parts of a held thing follow its marked ones, on both depth conventions", [] {
            for (const float clear : {0.f, 1.f}) {
                Scene s;
                s.clear = clear;
                const Field f = s.Make();
                const Result r(s, f);
                CHECK(r.held_ok * 100 >= r.held * 95);
                CHECK(r.worst <= 0.1f);
                CHECK(r.moved == 0);
                // The tile this reads has no mark of its own: the answer came from the tiles around it.
                const uint32_t x = 1000, y = 500;
                CHECK(f.voted[size_t(y / f.tile) * f.columns + x / f.tile].votes == 0);
                float v[2];
                const float camera[2] = {s.turn, 0};
                CHECK(f.Motion(x, y, s.Depth(x, y), clear, camera, v));
            }
        }},
        {"a plain wall at the same distance stays with the camera", [] {
            Scene s;
            s.wall = true;
            const Result r(s);
            CHECK(r.held_ok * 100 >= r.held * 95);
            CHECK(r.moved == 0);
        }},
        {"a picture without such a thing gets no surface, one false match in a hundred included", [] {
            Scene s;
            s.held = false;
            const Result r(s);
            CHECK(r.surfaces == 0 && r.moved == 0);
        }},
        {"places the camera sees from outside the last picture do not stand alone", [] {
            Scene s;
            s.all_outside = true;
            CHECK(Result(s).held_ok == 0);
            s.all_outside = false; s.outside_below = 560; // the lower tiles beside tiles that stand
            const Result r(s);
            CHECK(r.held_ok * 100 >= r.held * 95 && r.moved == 0);
        }},
        {"a wrong search beside the edge is no surface where the tiles around confirm the camera", [] {
            Scene s;
            s.held = false; s.patch = true;
            const Field f = s.Make();
            const Result r(s, f);
            CHECK(r.surfaces == 1 && !f.Stands(5, 5));
            CHECK(r.moved == 0);
        }},
        {"a thing reaches a little beyond its marks, never into a bin of the camera", [] {
            Votes v;
            v.own[110] = 200; v.x[110] = 200 * 16; v.square[110] = 200 * 16; v.apart[110] = 200 * 80;
            Tile t = v.Decide(40);
            CHECK(t.nearest == 114 && t.farthest == 108 && t.voted_near == 110 && t.voted_far == 110);
            v.camera[109] = 30; v.camera[112] = 30;
            t = v.Decide(40);
            CHECK(t.nearest == 111 && t.farthest == 110);
        }},
        {"one stray vote does not silence the tiles around that speak for the camera", [] {
            for (const uint32_t stray : {0u, 1u}) for (const bool nearer : {false, true}) {
                Votes v;
                const auto vote = [&](uint32_t bin, uint32_t n) { v.own[bin] = n; v.x[bin] = int(n) * 32; v.square[bin] = n * 64; v.apart[bin] = n * 80; };
                vote(110, 60); vote(109, 60);
                if (stray) vote(nearer ? 111 : 108, stray);
                const Tile t = v.Decide(40);
                CHECK(t.voted_near == 110 && t.voted_far == 109);
                CHECK(t.nearest == (stray && nearer ? 115u : 114u) && t.farthest == (stray && !nearer ? 106u : 107u)); // what it covers stays
                Field f;
                f.tile = 160; f.columns = 5; f.rows = 3; f.voted.assign(15, {});
                f.voted[7] = t;
                CHECK(f.Stands(2, 1));
                for (const int at : {6, 8}) f.voted[size_t(at)].camera_bins[110 >> 5] |= 1u << (110 & 31); // the camera, at one of its two bins
                CHECK(!f.Stands(2, 1));
            }
            Votes v; // a real share of the votes still counts
            for (const uint32_t bin : {110u, 108u}) { v.own[bin] = bin == 110 ? 100 : 10; v.x[bin] = int(v.own[bin]) * 32; v.square[bin] = v.own[bin] * 64; v.apart[bin] = v.own[bin] * 80; }
            CHECK(v.Decide(40).voted_far == 108);
        }},
        {"equal votes agree at any speed, also between the steps of the rounding", [] {
            for (int step = 0; step < 157; ++step) {
                const float speed = 2.f + 0.37f * float(step);
                Votes v;
                for (int i = 0; i < 400; ++i) { Place p; p.said = 1.f; p.depth = 0.1f; p.camera[0] = speed; p.camera[1] = -speed; p.residual[0] = 1.3f; v.Add(p, 0.f); }
                CHECK(v.Decide(100).votes == 400);
            }
        }},
        {"votes that disagree give nothing", [] {
            Scene s;
            s.disagree = true;
            CHECK(Result(s).surfaces == 0);
        }},
        {"the edge of the held thing does not vote for a plain wall behind it", [] {
            for (const float clear : {0.f, 1.f}) {
                Scene s;
                s.clear = clear; s.mute = s.edges = true;
                const Result r(s);
                CHECK(r.held_ok * 100 >= r.held * 95);
                CHECK(r.moved == 0);
            }
        }},
        {"where the pictures speak for the camera at the receiving places, the surface lets go; elsewhere it stays", [] {
            Scene s;
            const float camera[2] = {s.turn, 0};
            const auto depth = [&](uint32_t x, uint32_t y) { return s.Depth(x, y); };
            struct Case { float surface, camera; bool stays; };
            // The means of saved pictures: a held rifle; floor, a wall and trousers that a figure's motion was given to; plain parts.
            for (const Case c : {Case{.0280f, .0384f, true}, Case{.1887f, .1508f, false}, Case{.0372f, .0288f, false},
                                 Case{.0189f, .0141f, false}, Case{.002f, .002f, true}, Case{.0015f, .001f, true}}) {
                Field f = s.Make();
                f.Check(s.clear, camera, depth, [&](uint32_t, uint32_t, const float* v) { return v ? c.surface : c.camera; });
                const Result r(s, f);
                CHECK(c.stays ? r.held_ok * 100 >= r.held * 95 : r.held_ok == 0);
            }
            // Only the tiles where the camera is right let go, and a place that cannot be compared says nothing.
            Field f = s.Make();
            f.Check(s.clear, camera, depth, [&](uint32_t x, uint32_t, const float* v) { return x < 880 ? (v ? .2f : .1f) : -1.f; });
            float v[2];
            CHECK(!f.Motion(850, 500, s.Depth(850, 500), s.clear, camera, v));
            CHECK(f.Motion(1000, 500, s.Depth(1000, 500), s.clear, camera, v));
        }},
        {"two wrong blocks of the flow are not a surface", [] {
            Scene s;
            s.held = false; s.mute = s.blocks = true;
            const Result r(s);
            CHECK(r.surfaces == 0 && r.moved == 0);
        }},
        {"the tiles cover every picture", [] {
            for (const uint32_t w : {640u, 1280u, 1920u, 2560u, 3440u, 3840u, 5120u, 5760u, 7680u, 11520u})
                for (const uint32_t h : {480u, 720u, 1080u, 1440u, 2160u, 4320u}) {
                    const uint32_t tile = TileSize(w, h);
                    CHECK(tile % 8 == 0 && (w + tile - 1) / tile <= kColumns && (h + tile - 1) / tile <= kRows);
                }
        }},
        {"nearer is a higher bin, sky and no depth are none", [] {
            CHECK(DepthBin(0.f, 0.f) == 0 && DepthBin(1.f, 1.f) == 0 && DepthBin(1.f, 0.f) == 0);
            CHECK(DepthBin(0.2f, 0.f) == DepthBin(0.1f, 0.f) + 4);
            CHECK(DepthBin(0.75f, 1.f) == DepthBin(0.25f, 0.f));
        }},
    });
}
