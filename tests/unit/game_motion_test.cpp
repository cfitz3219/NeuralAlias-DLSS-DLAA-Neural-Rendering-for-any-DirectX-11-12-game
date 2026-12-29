// Game motion decider (SE5 menu smear, 2026-11-06): a candidate texture is used only under an
// encoding that predicts the picture better than no motion, on most measured frames. Pure logic
// plus the CPU reference of the GPU score pass.
#include "test_support.hpp"
#include "host_dx12/j2/game_motion_decide.hpp"
#include <cmath>
#include <initializer_list>
#include <utility>
#include <vector>
using namespace na::j2::game_motion;
namespace {
constexpr uint32_t W = 160, H = 96;
float pattern(float x, float y) { return 0.5f + 0.25f * std::sin(x * 0.37f) * std::cos(y * 0.29f) + 0.2f * std::sin((x + 2 * y) * 0.11f); }
// A textured square [40,100)x[30,70) moving by (dx, dy) px per frame over a textured still wall.
struct Scene {
    std::vector<float> prev, cur;
    void make(float t, float dx, float dy) {
        prev.assign(W * H, 0); cur.assign(W * H, 0);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const float fx = static_cast<float>(x) + 0.5f, fy = static_cast<float>(y) + 0.5f;
                auto img = [&](float s) { // the object at offset s*(dx,dy)
                    const float ox = fx - s * dx, oy = fy - s * dy;
                    const bool in = ox >= 40 && ox < 100 && oy >= 30 && oy < 70;
                    return in ? 1.0f - pattern(ox * 1.7f, oy * 1.3f) * 0.8f : pattern(fx, fy) * 0.6f;
                };
                prev[y * W + x] = img(t); cur[y * W + x] = img(t + 1);
            }
    }
    bool on_object(uint32_t x, uint32_t y, float t, float dx, float dy) const {
        const float ox = static_cast<float>(x) + 0.5f - (t + 1) * dx, oy = static_cast<float>(y) + 0.5f - (t + 1) * dy;
        return ox >= 40 && ox < 100 && oy >= 30 && oy < 70;
    }
};
// Candidate holding the object's motion in UV, game convention current - previous (so the arbiter
// encoding is "uv, both signs negative" = h 4 + 1 + 2 = 7).
std::vector<float> uv_candidate(const Scene& s, float t, float dx, float dy) {
    std::vector<float> c(W * H * 2, 0.f);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
            if (s.on_object(x, y, t, dx, dy)) { c[(y * W + x) * 2] = dx / W; c[(y * W + x) * 2 + 1] = dy / H; }
    return c;
}
Measure measure(const std::vector<float>& cand, const Scene& s, bool unorm = false) {
    Measure m; ScoreCpu(cand.data(), s.cur.data(), s.prev.data(), W, H, unorm, 2, &m, 0.f, 0.f, 1); return m;
}
// Finely woven cloth, moving slowly in front of a wall while the player stands still. Each picture is drawn at its own
// sample position (jx, jy); the candidate holds the cloth's own motion, "nothing written" (raw 0) on the wall.
struct Cloth {
    std::vector<float> prev, cur, cand;
    float shift[2] = {0, 0};
    static float weave(float x, float y) { return 0.5f + 0.22f * std::sin(x * 1.9f) + 0.22f * std::sin(y * 1.7f); }
    void make(int f, bool root, bool held = false) { // held: every pixel's motion holds the difference of the samples too
        prev.assign(W * H, 0); cur.assign(W * H, 0); cand.assign(W * H * 2, 0.f);
        const auto at = [](int n, float j[2]) { j[0] = float((n * 5) % 8) / 8.0f - 0.44f; j[1] = float((n * 3) % 8) / 8.0f - 0.44f; };
        const auto offset = [](int n, float o[2]) { o[0] = 1.1f * std::sin(float(n) * 0.35f); o[1] = 0.8f * std::cos(float(n) * 0.27f); };
        float j0[2], j1[2], o0[2], o1[2];
        at(f, j0); at(f + 1, j1); offset(f, o0); offset(f + 1, o1);
        shift[0] = j0[0] - j1[0]; shift[1] = j0[1] - j1[1];
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const bool in = x >= 30 && x < 130 && y >= 15 && y < 80;
                const float fx = float(x) + 0.5f, fy = float(y) + 0.5f;
                prev[y * W + x] = in ? weave(fx - j0[0] - o0[0], fy - j0[1] - o0[1]) : pattern(fx - j0[0], fy - j0[1]);
                cur[y * W + x] = in ? weave(fx - j1[0] - o1[0], fy - j1[1] - o1[1]) : pattern(fx - j1[0], fy - j1[1]);
                if (!in && !held) continue;
                const float v[2] = {((in ? o1[0] - o0[0] : 0.f) - (held ? shift[0] : 0.f)) / float(W), ((in ? o1[1] - o0[1] : 0.f) - (held ? shift[1] : 0.f)) / float(H)};
                for (int k = 0; k < 2; ++k) {
                    const float stored = root ? std::copysign(std::sqrt(std::fabs(v[k])), v[k]) : v[k];
                    cand[(y * W + x) * 2 + uint32_t(k)] = std::round((stored * 0.5f + 0.5f) * 65535.0f) / 65535.0f;
                }
            }
    }
    // The camera turning slowly: everything moves by (dx, dy) a picture and is written.
    void pan(int f, float x0, float y0, float dx, float dy, bool held = false) {
        prev.assign(W * H, 0); cur.assign(W * H, 0); cand.assign(W * H * 2, 0.f);
        const auto at = [](int n, int k) { return float((n * (k ? 3 : 5)) % 8) / 8.0f - 0.44f; };
        for (int k = 0; k < 2; ++k) shift[k] = at(f, k) - at(f + 1, k);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const float fx = float(x) + 0.5f, fy = float(y) + 0.5f;
                prev[y * W + x] = weave(fx - at(f, 0) - x0, fy - at(f, 1) - y0);
                cur[y * W + x] = weave(fx - at(f + 1, 0) - x0 - dx, fy - at(f + 1, 1) - y0 - dy);
                cand[(y * W + x) * 2] = ((dx - (held ? shift[0] : 0.f)) / float(W)) * 0.5f + 0.5f;
                cand[(y * W + x) * 2 + 1] = ((dy - (held ? shift[1] : 0.f)) / float(H)) * 0.5f + 0.5f;
            }
    }
    Measure measure(const Decider& d, uint32_t seat = 0) const {
        Measure m;
        ScoreCpu(cand.data(), cur.data(), prev.data(), W, H, true, 2, &m, shift[0], shift[1], d.AlongKind(seat));
        return m;
    }
    Measure measure(bool told) const {
        Measure m;
        ScoreCpu(cand.data(), cur.data(), prev.data(), W, H, true, 2, &m, told ? shift[0] : 0.f, told ? shift[1] : 0.f);
        return m;
    }
};
}
int main() {
    return test::run({
        {"true motion in UV locks the right encoding; the scale maps it to pixels", [] {
            Decider d; Scene s;
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            CHECK(d.UsedCandidate() == 0);
            CHECK(d.UsedEncoding() == 7);
            float sx, sy; Scale(7, W, H, &sx, &sy);
            CHECK(std::fabs(3.5f / W * sx + 3.5f) < 1e-4f && std::fabs(-1.0f / H * sy - 1.0f) < 1e-4f); // v = previous - current
            CHECK(d.LastRatio() < 0.5);
        }},
        {"an empty texture is never used", [] {
            Decider d; Scene s;
            const std::vector<float> empty(W * H * 2, 0.f);
            for (int f = 0; f < 80; ++f) { s.make(static_cast<float>(f), 3.5f, 0); d.Add(0, measure(empty, s)); }
            CHECK(d.UsedCandidate() == -1 && d.GoodFrames() == 0);
        }},
        {"motion that does not match the picture (another frame's, or not motion) is never used", [] {
            Decider d; Scene s;
            for (int f = 0; f < 80; ++f) {
                s.make(static_cast<float>(f), 3.5f, 0);
                d.Add(0, measure(uv_candidate(s, static_cast<float>(f), 0.0f, 6.0f), s)); // wrong direction (and a different region)
                std::vector<float> noise(W * H * 2);
                for (size_t i = 0; i < noise.size(); ++i) noise[i] = std::sin(static_cast<float>(i) * 12.9898f) * 0.05f;
                d.Add(1, measure(noise, s));
            }
            CHECK(d.UsedCandidate() == -1);
        }},
        {"a still picture with a written but zero texture leaves nothing to score", [] {
            Decider d; Scene s; s.make(0, 0, 0);
            for (int f = 0; f < 40; ++f) d.Add(0, measure(std::vector<float>(W * H * 2, 0.f), s));
            CHECK(d.Last().scored == 0 && d.UsedCandidate() == -1);
        }},
        {"UNORM encoding (0.5 = still) is decoded before scoring", [] {
            Decider d; Scene s;
            for (int f = 0; f < 40; ++f) {
                s.make(static_cast<float>(f % 3), -2.0f, 2.5f);
                auto c = uv_candidate(s, static_cast<float>(f % 3), -2.0f, 2.5f);
                for (auto& v : c) v = v * 0.5f + 0.5f;
                d.Add(0, measure(c, s, true));
            }
            CHECK(d.UsedCandidate() == 0 && d.UsedEncoding() == 7);
        }},
        {"a used encoding is dropped when the texture stops predicting, and when the candidate changes", [] {
            Decider d; Scene s;
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            CHECK(d.UsedCandidate() == 0);
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 0.0f, 6.0f), s)); } // no longer this picture's motion
            CHECK(d.UsedCandidate() == -1 && d.Dropped() == 1);
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            CHECK(d.UsedCandidate() == 0);
            d.ResetCandidate(0);
            CHECK(d.UsedCandidate() == -1 && d.Dropped() == 2);
        }},
        {"stop and go: frames where nothing moves do not count against an encoding in use", [] {
            Decider d; Scene s;
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            CHECK(d.UsedCandidate() == 0 && d.UsedEncoding() == 7);
            const std::vector<float> still(W * H * 2, 0.f);
            for (int round = 0; round < 5; ++round) { // the player stops for five seconds, then moves again, five times
                s.make(0, 0, 0);
                for (int f = 0; f < 300; ++f) CHECK(!d.Add(0, measure(still, s)));
                CHECK(d.UsedCandidate() == 0 && d.UsedEncoding() == 7); // still in use on the first moving frame
                for (int f = 0; f < 10; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            }
            CHECK(d.Locked() == 1 && d.Dropped() == 0 && d.Quiet() == 1500);
        }},
        {"stop and go: still frames do not help a texture that never predicted", [] {
            Decider d; Scene s;
            const std::vector<float> still(W * H * 2, 0.f);
            for (int round = 0; round < 20; ++round) {
                for (int f = 0; f < 6; ++f) { s.make(static_cast<float>(f), 3.5f, 0); d.Add(0, measure(uv_candidate(s, static_cast<float>(f), 0.0f, 6.0f), s)); }
                s.make(0, 0, 0);
                for (int f = 0; f < 60; ++f) d.Add(0, measure(still, s));
            }
            CHECK(d.UsedCandidate() == -1 && d.Locked() == 0);
        }},
        {"a texture that stops predicting while the picture is still paused is dropped as before", [] {
            Decider d; Scene s;
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            CHECK(d.UsedCandidate() == 0);
            const auto stale = uv_candidate(s, 4.0f, 3.5f, -1.0f); // the last motion, kept by a game that froze its picture
            s.make(0, 0, 0);
            for (int f = 0; f < 40; ++f) d.Add(0, measure(stale, s));
            CHECK(d.UsedCandidate() == -1 && d.Dropped() == 1);
        }},
        {"cloth in the wind, the player standing still: found with the sample positions told, and kept", [] {
            Decider told, untold; Cloth c;
            for (int f = 0; f < 400; ++f) {
                c.make(f, false);
                told.Add(0, c.measure(true));
                untold.Add(0, c.measure(false));
            }
            CHECK(told.UsedCandidate() == 0 && told.UsedEncoding() == 7 && told.Locked() == 1 && told.Dropped() == 0);
            CHECK(untold.UsedCandidate() == -1); // the samples' own shift hides motion this slow: what the check did before
        }},
        {"motion that holds the shift of the samples is found out, and motion that does not is left alone", [] {
            for (const bool holds : {false, true}) {
                Decider d; Cloth c;
                int proven = -1;
                for (int f = 0; f < 600; ++f) {
                    c.make(f, false, holds);
                    d.Add(0, c.measure(d));
                    if (proven < 0 && d.UsedCandidate() == 0 && d.UsedHeld() == holds) proven = f;
                }
                if (proven < 0 || proven >= 60) std::printf("holds %d proven %d dropped %d\n", holds, proven, int(d.Dropped()));
                CHECK(d.UsedHeld() == holds && d.UsedCandidate() == 0 && d.UsedEncoding() == 7);
                CHECK(proven >= 0 && proven < 60 && d.Locked() == 1 && d.Dropped() == 0);
            }
        }},
        {"a slow turn to the side is enough, and the other axis is put right as soon as it moves", [] {
            for (const float drift : {0.f, .03f, -.03f}) {
                Decider d; Cloth c;
                float x0 = 0, y0 = 0;
                int proven = -1, right = -1;
                for (int f = 0; f < 200; ++f) {
                    const float dx = .9f + .2f * std::sin(float(f) * .05f), dy = f < 120 ? drift : .8f;
                    c.pan(f, x0, y0, dx, dy);
                    x0 += dx; y0 += dy;
                    d.Add(0, c.measure(d));
                    if (proven < 0 && d.UsedCandidate() == 0) proven = f;
                    if (d.UsedCandidate() == 0) CHECK((d.UsedEncoding() & ~2) == 5); // UV, x negative: right at every moment
                    if (f >= 120 && right < 0 && d.UsedEncoding() == 7) right = f;
                }
                if (proven < 0 || proven >= 40 || right > 125) std::printf("drift %.2f proven %d right %d\n", drift, proven, right);
                CHECK(proven >= 0 && proven < 40 && !d.UsedHeld());
                CHECK(right >= 120 && right <= 125 && d.UsedEncoding() == 7 && d.Dropped() == 0);
            }
        }},
        {"a slow turn whose motion holds the shift of the samples is found too", [] {
            Decider d; Cloth c;
            float x0 = 0;
            for (int f = 0; f < 300; ++f) {
                c.pan(f, x0, 0, .6f, .02f, true);
                x0 += .6f;
                d.Add(0, c.measure(d));
            }
            CHECK(d.UsedHeld() && d.UsedCandidate() == 0 && d.UsedEncoding() == 7);
        }},
        {"a slow start that gets faster proves the encoding and the shift together", [] {
            for (const bool holds : {false, true})
                for (const float last : {.9f, 1.24f, 2.25f}) {
                    Decider d; Cloth c;
                    float x0 = 0;
                    for (int f = 0; f < 200; ++f) {
                        const float dx = std::fmin(last, .1f + float(f) * .03f);
                        c.pan(f, x0, 0, dx, .02f, holds);
                        x0 += dx;
                        d.Add(0, c.measure(d));
                    }
                    if (d.UsedEncoding() != 7) std::printf("holds %d last %.2f used %d held %d\n", holds, last, d.UsedEncoding(), d.UsedHeld());
                    CHECK(d.UsedCandidate() == 0 && (d.UsedEncoding() & ~2) == 5 && d.UsedHeld() == holds && d.Dropped() == 0);
                }
        }},
        {"a picture without detail along an axis does not prove motion along it", [] {
            Decider d;
            std::vector<float> cur(W * H), prev(W * H), cand(W * H * 2);
            for (int f = 0; f < 200; ++f) {
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) { // upright stripes that move to the side; the texture claims 4 px down as well
                        prev[y * W + x] = .5f + .4f * std::sin((float(x) - float(f)) * .7f);
                        cur[y * W + x] = .5f + .4f * std::sin((float(x) - float(f) - 1) * .7f);
                        cand[(y * W + x) * 2] = 1.f / W; cand[(y * W + x) * 2 + 1] = 4.f / H;
                    }
                Measure m; ScoreCpu(cand.data(), cur.data(), prev.data(), W, H, false, 2, &m, 0.f, 0.f, d.AlongKind());
                d.Add(0, m);
            }
            CHECK(d.UsedCandidate() == -1);
        }},
        {"a partner takes over only when it is clearly better itself, several times", [] {
            const auto frame = [](std::initializer_list<std::pair<int, uint64_t>> better, uint64_t along = 0) {
                Measure m; m.scored = 5000; m.err_zero = 100000; m.along_kind = 1; m.along_x = 5000; m.along_y = along;
                for (auto& e : m.err) e = 120000;
                for (const auto& b : better) { m.err[b.first] = b.second; m.err[b.first + int(kHypotheses)] = b.second * 2; }
                return m;
            };
            Decider d;
            for (int f = 0; f < 24; ++f) d.Add(0, frame({{7, 20000}, {5, 40000}, {6, 40000}}, 5000));
            CHECK(d.UsedEncoding() == 7);
            for (int f = 0; f < 3; ++f) d.Add(0, frame({{5, 20000}, {7, 40000}}, 5000));
            d.Add(0, frame({{6, 20000}, {7, 40000}}, 5000)); // another partner: it begins anew
            CHECK(d.UsedEncoding() == 7);
            d.Add(0, frame({{7, 20000}, {5, 40000}, {6, 40000}}, 5000));
            for (int f = 0; f < 6; ++f) d.Add(0, frame({{5, 0}, {7, 0}})); // no error at all on either: a tie
            CHECK(d.UsedEncoding() == 7);
            for (int f = 0; f < 6; ++f) d.Add(0, frame({{5, 20000}, {7, 40000}}, f % 3 == 2 ? 0 : 5000)), d.Add(0, frame({{5, 20000}, {7, 20500}})); // wins with ties between
            CHECK(d.UsedEncoding() == 5 && d.Swapped() == 1);
            for (int f = 0; f < 100; ++f) d.Add(0, frame({{5, 20500}, {7, 20000}}));
            CHECK(d.UsedEncoding() == 5 && d.Dropped() == 0 && d.Locked() == 1); // ties take nothing back
        }},
        {"a sign that proved itself outlasts a few pictures of a repeating pattern that look like motion the other way", [] {
            Decider d; Cloth c;
            float x0 = 0;
            for (int f = 0; f < 1200; ++f) {
                const float dx = f < 100 ? .8f : 1.2f - 1.2f * std::cos(float(f - 100) * .06f + .8f); // up to 2.4 px; the pattern repeats every 3.3
                c.pan(f, x0, 0, dx, 0);
                x0 += dx;
                d.Add(0, c.measure(d));
                if (f >= 100) CHECK(d.UsedCandidate() == 0 && (d.UsedEncoding() & ~2) == 5 && !d.UsedHeld());
            }
        }},
        {"the right way takes over from a wrong one of another kind, and from a sign that wins only now and then", [] {
            const auto frame = [](std::initializer_list<std::pair<int, uint64_t>> better, int kind) {
                Measure m; m.scored = 5000; m.err_zero = 100000; m.along_kind = kind; m.along_x = 5000; m.along_y = 0;
                for (auto& e : m.err) e = 120000;
                for (const auto& b : better) { m.err[b.first] = b.second; m.err[b.first + int(kHypotheses)] = b.second * 2; }
                return m;
            };
            Decider d;
            for (int f = 0; f < 40; ++f) d.Add(0, frame({{7, 20000}, {5, 20100}}, d.AlongKind()));
            CHECK(d.UsedEncoding() == 7);
            for (int f = 0; f < 80; ++f) d.Add(0, frame({{11, 20000}, {9, 20100}, {7, 60000}, {5, 60000}}, d.AlongKind()));
            CHECK(d.UsedEncoding() == 11);
            for (int f = 0; f < 40; ++f) d.Add(0, frame({{11, 20000}, {9, 40000}}, d.AlongKind()));
            for (int f = 0; f < 64; ++f) d.Add(0, f % 16 < 13 ? frame({{9, 20000}, {11, 40000}}, d.AlongKind()) : frame({{11, 20000}, {9, 40000}}, d.AlongKind()));
            CHECK(d.UsedEncoding() == 9 && d.Swapped() == 1);
        }},
        {"pictures with nothing to score in between do not hide a slow turn", [] {
            Decider d; Cloth c;
            float x0 = 0;
            for (int f = 0; f < 100; ++f) {
                c.pan(f, x0, 0, .8f, 0);
                x0 += .8f;
                Measure none;
                none.along_kind = d.AlongKind();
                d.Add(0, f % 2 ? none : c.measure(d));
            }
            CHECK(d.UsedCandidate() == 0 && (d.UsedEncoding() & ~2) == 5);
        }},
        {"another texture beside it, in either seat, does not hide a slow turn", [] {
            for (const uint32_t seat : {0u, 1u}) {
                Decider d; Cloth c;
                float x0 = 0;
                for (int f = 0; f < 60; ++f) {
                    c.pan(f, x0, 0, .8f, 0);
                    x0 += .8f;
                    std::vector<float> noise(W * H * 2);
                    for (size_t i = 0; i < noise.size(); ++i) noise[i] = std::sin(static_cast<float>(i) * 12.9898f + float(f)) * 3.f;
                    for (const uint32_t at : {0u, 1u}) {
                        if (at == seat) { d.Add(at, c.measure(d, at)); continue; }
                        Measure m; ScoreCpu(noise.data(), c.cur.data(), c.prev.data(), W, H, false, 2, &m, c.shift[0], c.shift[1], d.AlongKind(at));
                        d.Add(at, m);
                    }
                }
                CHECK(d.UsedCandidate() == static_cast<int>(seat) && (d.UsedEncoding() & ~2) == 5 && !d.UsedHeld());
            }
        }},
        {"motion stored as a square root is found as such", [] {
            Decider d; Cloth c;
            for (int f = 0; f < 400; ++f) { c.make(f, true); d.Add(0, c.measure(true)); }
            CHECK(d.UsedCandidate() == 0 && d.UsedEncoding() == 15 && d.Dropped() == 0);
            CHECK(Rooted(15) && !Rooted(7));
        }},
        {"a pixel the game wrote no motion to is not motion to the corner of the screen", [] {
            Cloth c; c.make(3, false);
            const auto m = c.measure(true);
            CHECK(m.moving > 0 && m.moving <= 50u * 33u); // the cloth only: the wall around it stays raw 0
        }},
        {"slow motion that proves little says nothing against the encoding in use; motion that is wrong does", [] {
            Decider d; Scene s;
            for (int f = 0; f < 40; ++f) { s.make(static_cast<float>(f % 5), 3.5f, -1.0f); d.Add(0, measure(uv_candidate(s, static_cast<float>(f % 5), 3.5f, -1.0f), s)); }
            Measure weak; weak.scored = 5000; weak.err_zero = 100000;
            for (auto& e : weak.err) e = 99000;
            weak.err[7] = 92000;
            for (int f = 0; f < 500; ++f) d.Add(0, weak);
            CHECK(d.UsedCandidate() == 0);
            weak.err[7] = 120000;
            for (int f = 0; f < 40; ++f) d.Add(0, weak);
            CHECK(d.UsedCandidate() == -1);
        }},
        {"small wins count: a bad picture now and then never adds up to taking the right motion out of use", [] {
            const auto frame = [](uint64_t own) {
                Measure m; m.scored = 5000; m.err_zero = 100000;
                for (auto& e : m.err) e = 130000;
                m.err[7] = own;
                return m;
            };
            Decider d;
            for (int f = 0; f < 40; ++f) d.Add(0, frame(20000));
            CHECK(d.UsedCandidate() == 0);
            for (int f = 0; f < 2500; ++f) d.Add(0, frame(f % 10 == 9 ? 120000 : 90000));
            CHECK(d.UsedCandidate() == 0 && d.UsedEncoding() == 7 && d.Dropped() == 0);
            for (int f = 0; f < 40; ++f) d.Add(0, frame(120000)); // and wrong for good is still wrong
            CHECK(d.UsedCandidate() == -1);
        }},
        {"motion no better than none is let go in the end", [] {
            Measure m; m.scored = 5000; m.err_zero = 100000;
            for (auto& e : m.err) e = 130000;
            Decider d;
            m.err[7] = 20000;
            for (int f = 0; f < 40; ++f) d.Add(0, m);
            m.err[7] = 101000;
            for (int f = 0; f < 200; ++f) d.Add(0, m);
            CHECK(d.UsedCandidate() == 0);
            for (int f = 0; f < 200; ++f) d.Add(0, m);
            CHECK(d.UsedCandidate() == -1);
        }},
        {"a picture shaded in blocks proves the same motion, and keeps it in use", [] {
            const std::pair<uint32_t, uint32_t> sizes[] = {{1, 1}, {2, 1}, {2, 2}};
            for (const auto& size : sizes) {
                const uint32_t bx = size.first, by = size.second;
                Decider d; Cloth c;
                float x0 = 0;
                const auto shade = [&](std::vector<float>& p, float jx, float jy, float ox) {
                    for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
                        const float fx = float(x / bx * bx) + .5f * float(bx), fy = float(y / by * by) + .5f * float(by);
                        p[y * W + x] = pattern((fx - jx - ox) * 2, (fy - jy) * 2);
                    }
                };
                for (int f = 0; f < 200; ++f) {
                    const auto at = [](int n, int k) { return float((n * (k ? 3 : 5)) % 8) / 8.0f - 0.44f; };
                    const float dx = .9f; // of a pixel: hardly half a block
                    c.pan(f, x0, 0, dx, 0);
                    shade(c.prev, at(f, 0), at(f, 1), x0);
                    x0 += dx;
                    shade(c.cur, at(f + 1, 0), at(f + 1, 1), x0);
                    Measure m;
                    ScoreCpu(c.cand.data(), c.cur.data(), c.prev.data(), W, H, true, 4, &m, c.shift[0], c.shift[1], d.AlongKind(), bx, by);
                    d.Add(0, m);
                }
                CHECK(d.UsedCandidate() == 0 && (d.UsedEncoding() & ~2) == 5 && !d.UsedHeld() && d.Dropped() == 0 && d.LastRatio() < .7);
            }
        }},
    });
}
