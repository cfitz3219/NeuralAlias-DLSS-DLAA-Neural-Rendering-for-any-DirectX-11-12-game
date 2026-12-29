// DLAA's picture took the place of a game's TAA that sharpens, and looked softer than the game (a DX11 game, 1.2 to 1.4
// times less fine detail on still parts). The sharpener now starts from the game's own sharpness.
#include "test_support.hpp"
#include "core/taa_sharpness.hpp"
#include <random>
using namespace na::taa;

namespace {
constexpr int W = int(kAtlasW), H = int(kAtlasH);
using Picture = std::vector<double>;
double at(const Picture& p, int x, int y) { return p[size_t((y + H) % H) * W + size_t((x + W) % W)]; }
Picture Scene(uint32_t seed)
{
    std::mt19937 rng(seed);
    std::normal_distribution<double> n;
    Picture p(size_t(W) * H);
    for (auto& v : p) v = n(rng);
    for (int pass = 0; pass < 2; ++pass) {
        Picture q = p;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                double s = 0;
                for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) s += at(p, x + i, y + j) / 9;
                q[size_t(y) * W + x] = s;
            }
        p = q;
    }
    for (auto& v : p) v = 0.2 * std::exp(0.8 * v);
    return p;
}
// Our sharpener's arithmetic (sharpen_edge_shader.inc), on brightness.
Picture Sharpen(const Picture& in, double s)
{
    if (s <= 0) return in;
    const double above = s > 74 ? (s - 74) / 76 : 0, edge_gain = s > 74 ? 1.36 + 6.64 * above : 1.36 * s / 74;
    const double grain = s > 74 ? 1.36 + .84 * above : edge_gain, step = .06 + .19 * s / 150;
    Picture out = in;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const double c = at(in, x, y), l = at(in, x - 1, y), r = at(in, x + 1, y), u = at(in, x, y - 1), d = at(in, x, y + 1);
            const double lo = std::min({c, l, r, u, d}), hi = std::max({c, l, r, u, d}), span = hi - lo;
            const double structure = std::min(1.0, std::max(std::fabs(l - r), std::fabs(d - u)) / std::max(span, 1e-6));
            double e = std::min(1.0, std::max(0.0, (span / std::max(hi, 1e-4) - .04) / .14));
            e = e * e * (3 - 2 * e);
            const double delta = (c - .25 * (l + r + u + d)) * (.52 + .68 * structure) * (grain + (edge_gain - grain) * e);
            out[size_t(y) * W + x] = std::max(0.0, std::min(std::max(c + delta, lo - step * span), hi + step * span));
        }
    return out;
}
// A game's own: a plain unsharp mask.
Picture Unsharp(const Picture& in, double gain)
{
    Picture out = in;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const double c = at(in, x, y);
            out[size_t(y) * W + x] = std::max(0.0, c + gain * (c - .25 * (at(in, x - 1, y) + at(in, x + 1, y) + at(in, x, y - 1) + at(in, x, y + 1))));
        }
    return out;
}
Boxes Of(const Picture& p, uint32_t w = 1920, uint32_t h = 1080)
{
    Boxes b;
    b.w = w; b.h = h;
    for (const double v : p) for (int k = 0; k < 3; ++k) b.rgb.push_back(float(v));
    return b;
}
double Detail(const Picture& a, const Picture& b) { return CompareDetail(Of(a), Of(b)).log_ratio; }
uint32_t Total(uint32_t base, uint32_t set) { return base + (set * (150 - base) + 75) / 150; }

// Plays frames until it stands still. Returns the base.
uint32_t Play(SharpnessMatch& m, double game_gain, uint32_t set, uint32_t frames = 1200)
{
    for (uint64_t f = 1; f <= frames; ++f) {
        if (m.Wants(f)) {
            m.Sent(f);
            const auto clean = Scene(uint32_t(f));
            const uint32_t s = Total(m.Base(), set);
            m.AddCovered(Of(Unsharp(clean, game_gain)), Of(Sharpen(clean, s)), s);
        }
        m.Tick();
    }
    return m.Base();
}
} // namespace

int main() { return test::run({
    {"a game that sharpens is matched, with the slider at 0", [] {
        for (const double gain : {0.3, 0.6}) {
            SharpnessMatch m;
            const uint32_t base = Play(m, gain, 0);
            CHECK(m.Settled() && base > 5);
            const auto clean = Scene(77);
            CHECK(std::fabs(Detail(Sharpen(clean, base), Unsharp(clean, gain))) < 0.06);
            CHECK(Detail(clean, Unsharp(clean, gain)) < -0.12); // the old way: softer than the game
        }
    }},
    {"the slider does not hide what the game does", [] {
        SharpnessMatch zero, half;
        const int a = int(Play(zero, 0.5, 0)), b = int(Play(half, 0.5, 74));
        CHECK(std::abs(a - b) <= 20);
    }},
    {"a game that does not sharpen leaves everything as it was", [] {
        SharpnessMatch plain, soft;
        CHECK(Play(plain, 0, 0) == 0);
        CHECK(Play(soft, -0.4, 0) == 0); // softer than ours: never blurred down to it
        SharpnessMatch slider;
        CHECK(Play(slider, 0, 74) <= 12);
    }},
    {"never above the sharpener's standard position", [] {
        SharpnessMatch m;
        CHECK(Play(m, 6.0, 0) == SharpnessMatch::kMost);
    }},
    {"moves in small steps, and is measured rarely once known", [] {
        SharpnessMatch m;
        const auto clean = Scene(5);
        for (int i = 0; i < 3; ++i) m.AddCovered(Of(Unsharp(clean, 0.6)), Of(clean), 0);
        CHECK(m.Target() > 10 && m.Base() == 0);
        m.Tick();
        CHECK(m.Base() == 1);
        Play(m, 0.6, 0);
        CHECK(m.Settled());
        m.Sent(5000);
        CHECK(!m.Wants(5000 + 500)); // one at a time
        m.Lost();
        CHECK(!m.Wants(5000 + SharpnessMatch::kSoon) && m.Wants(5000 + SharpnessMatch::kLater));
    }},
    {"another picture, noise, a flat screen and another size say nothing", [] {
        const auto a = Scene(1);
        CHECK(!CompareDetail(Of(a), Of(Scene(2))).ok);
        CHECK(!CompareDetail(Of(a), Of(a, 1280, 720)).ok);
        CHECK(!CompareDetail(Of(Picture(a.size(), 0.3)), Of(Picture(a.size(), 0.3))).ok);
        CHECK(!CompareDetail(Boxes{}, Of(a)).ok);
        SharpnessMatch m;
        for (int i = 0; i < 20; ++i) m.AddCovered(Of(Scene(uint32_t(i))), Of(Scene(uint32_t(i + 100))), 0);
        CHECK(m.Target() == 0 && m.samples() == 0);
    }},
    {"a pass that blends our picture into its own is known, and forgotten once we are gone", [] {
        SharpnessMatch m;
        CHECK(!m.HoldsOurs(7, 100));
        m.Covered(7, 100);
        m.Covered(9, 101);
        CHECK(m.HoldsOurs(7, 102) && m.HoldsOurs(9, 102) && !m.HoldsOurs(8, 102) && !m.HoldsOurs(0, 102));
        for (uint64_t i = 0; i < 40; ++i) m.Covered(100 + i, 102 + i); // the newest are kept
        CHECK(m.HoldsOurs(139, 142) && !m.HoldsOurs(7, 142));
        CHECK(!m.HoldsOurs(139, 141 + SharpnessMatch::kForgotten));
    }},
    {"what the pass did to our picture counts until both can be measured side by side", [] {
        SharpnessMatch m;
        const auto clean = Scene(3);
        for (int i = 0; i < 3; ++i) m.AddPass(Of(clean), Of(Unsharp(clean, 0.5)));
        const uint32_t before = m.Target();
        CHECK(before > 10);
        for (int i = 0; i < 3; ++i) m.AddCovered(Of(clean), Of(clean), 0); // side by side it does not sharpen
        CHECK(m.Target() == 0);
    }},
    {"a history that is our own picture does not run away, however sharp ours is", [] {
        for (const uint32_t set : {0u, 74u}) {
            SharpnessWatch w;
            uint32_t most = 0;
            for (uint64_t f = 1; f <= 2000; ++f) {
                w.Frame(f, 5, 0);
                if (w.Due(f)) {
                    size_t which = 9;
                    const uint64_t read[] = {40, 41};
                    CHECK(w.Look(read, 2, false, f, which) == SharpnessWatch::History::Ours && which == 1);
                    w.Sent(f);
                    const auto ours = Sharpen(Scene(uint32_t(f)), Total(w.match().Base(), set));
                    const Boxes held = Of(ours), made = Of(Unsharp(ours, 0.4));
                    const Boxes* const out[] = {&made};
                    w.Answer(5, 0, true, Total(w.match().Base(), set), held, out, 1);
                }
                w.Covered(41, f);
                most = std::max(most, w.match().Base());
            }
            CHECK(w.match().Settled() && w.match().Base() > 5 && most < SharpnessMatch::kMost);
            CHECK(most <= w.match().Base() + 12);
        }
    }},
    {"a pass that writes its history and a sharpened picture is measured by the sharpened one", [] {
        const auto clean = Scene(8);
        const Boxes ours = Of(clean), history = Of(clean), shown = Of(Unsharp(clean, 0.5)), other = Of(Scene(9));
        const Boxes* const made[] = {&history, nullptr, &shown, &other};
        CHECK(Sharpest(ours, made, 4) == 2);
        const Boxes* const none[] = {&other};
        CHECK(Sharpest(ours, none, 1) == 1);
    }},
    {"measured only on settled pictures of the pass that is there now", [] {
        SharpnessWatch w;
        const Boxes a = Of(Scene(1)), b = Of(Unsharp(Scene(1), 0.5));
        const Boxes* const made[] = {&b};
        w.Frame(1, 5, 0);
        CHECK(!w.Due(1) && w.Due(1 + SharpnessWatch::kSettle));
        w.Frame(100, 5, 1); // DLSS began a new history
        CHECK(!w.Due(100) && w.Due(100 + SharpnessWatch::kSettle));
        w.Sent(140);
        w.Answer(5, 0, false, 0, a, made, 1); // taken before that
        CHECK(w.match().samples() == 0 && w.Due(200));
        w.Answer(5, 1, false, 0, a, made, 1);
        CHECK(w.match().samples() == 1);
        w.Frame(201, 6, 1); // another pass
        CHECK(w.match().samples() == 0);
        w.Frame(202, 0, 1); // not known for a moment: what was learned stays
        CHECK(w.pass() == 6);
        size_t which = 9;
        const uint64_t read[] = {7, 8};
        CHECK(w.Look(read, 2, true, 203, which) == SharpnessWatch::History::Unsure);
        CHECK(w.Look(read, 1, true, 203, which) == SharpnessWatch::History::Ours && which == 0);
        CHECK(w.Look(read, 2, false, 203, which) == SharpnessWatch::History::Own);
    }},
}); }
