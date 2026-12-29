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
Picture Sharpen(const Picture& in, double s)
{
    if (s <= 0) return in;
    Picture out = in;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            out[size_t(y) * W + x] = SharpenOne(at(in, x, y), at(in, x - 1, y), at(in, x + 1, y), at(in, x, y - 1), at(in, x, y + 1), GainsOf(s));
    return out;
}
Picture Grain(Picture p, double amount, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::normal_distribution<double> n(0, amount);
    for (auto& v : p) v *= std::exp(n(rng));
    return p;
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
// Plays a run: the pass's picture is `game(clean)`, ours is clean. Returns the frame it was known on (0: never).
template<class G> uint64_t Play(SharpnessWatch& w, G game, uint64_t from = 1, uint64_t frames = 600, uint64_t doubt = 0, uint64_t pass = 5, bool turning = false)
{
    for (uint64_t f = from; f < from + frames; ++f) {
        w.Frame(f, pass, doubt, true);
        if (!w.Due(f)) continue;
        w.Sent(f);
        const auto clean = Scene(turning ? uint32_t(f) : 7);
        const Boxes ours = Of(clean), theirs = Of(game(clean));
        const Boxes* const made[] = {nullptr, w.Listening() ? &theirs : nullptr};
        if (w.Answer(pass, doubt, doubt, ours, made, 2)) return f;
    }
    return 0;
}
} // namespace

int main() { return test::run({
    {"our own sharpener is found again at every strength", [] {
        const auto clean = Scene(3);
        for (const double s : {8., 20., 37., 60., 74.}) {
            const auto f = MatchSharpness(Of(Sharpen(clean, s)), Of(clean));
            CHECK(f.ok && std::fabs(f.strength - s) < 4);
        }
    }},
    {"a game that sharpens is matched, and more never asks for an effect", [] {
        for (const double gain : {0.3, 0.6}) {
            const auto clean = Scene(77);
            const auto theirs = Of(Unsharp(clean, gain));
            const auto f = MatchSharpness(theirs, Of(clean));
            CHECK(f.ok && f.strength > 8);
            const double left = MatchSharpness(theirs, Of(Sharpen(clean, f.strength))).game_adds;
            CHECK(std::fabs(left) < 0.06 && f.game_adds > 0.12);
        }
        CHECK(MatchSharpness(Of(Unsharp(Scene(4), 6)), Of(Scene(4))).strength == kMostMatched);
    }},
    {"the same picture and a softer game ask for nothing", [] {
        const auto a = Scene(11);
        CHECK(MatchSharpness(Of(a), Of(a)).ok && MatchSharpness(Of(a), Of(a)).strength == 0);
        CHECK(MatchSharpness(Of(Unsharp(a, -0.4)), Of(a)).strength == 0);
        Picture checks(a.size());
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) checks[size_t(y) * W + x] = ((x + y) & 1) ? 0.21 : 0.19;
        const auto f = MatchSharpness(Of(checks), Of(checks));
        CHECK(f.ok && f.strength == 0);
    }},
    {"a lamp and a dark room elsewhere in the picture change nothing", [] {
        const auto clean = Scene(3), sharp = Sharpen(clean, 37);
        Picture a = clean, b = sharp;
        for (int y = 0; y < H / 4; ++y) for (int x = 0; x < W; ++x) { a[size_t(y) * W + x] *= 200; b[size_t(y) * W + x] *= 200; }
        for (int y = H / 2; y < H; ++y) for (int x = 0; x < W; ++x) { a[size_t(y) * W + x] *= .3; b[size_t(y) * W + x] *= .3; }
        const auto f = MatchSharpness(Of(b), Of(a));
        CHECK(f.ok && std::fabs(f.strength - 37) < 5);
    }},
    {"grain in the game's picture is not sharpness", [] {
        const auto a = Scene(12);
        const auto f = MatchSharpness(Of(Grain(a, 0.05, 1)), Of(a));
        CHECK(f.ok && f.strength < 5);
    }},
    {"a dark pixel beside a bright one never goes black", [] {
        CHECK(SharpenOne(0.08, 8, 0.08, 0.08, 0.08, GainsOf(50)) > 0.065);
        CHECK(SharpenOne(0.08, 8, 0.08, 0.08, 0.08, GainsOf(150)) > 0.055);
        CHECK(std::fabs(SharpenOne(0.5, 0.52, 0.52, 0.52, 0.52, GainsOf(74)) - (0.5 - (.06 + .19 * 74 / 150) * 0.02)) < 1e-9); // small steps as before
    }},
    {"another picture, a flat screen and another size say nothing", [] {
        const auto a = Scene(1);
        CHECK(!MatchSharpness(Of(a), Of(Scene(2))).ok);
        CHECK(!MatchSharpness(Of(a), Of(a, 1280, 720)).ok);
        CHECK(!MatchSharpness(Of(Picture(a.size(), 0.3)), Of(Picture(a.size(), 0.3))).ok);
        CHECK(!MatchSharpness(Boxes{}, Of(a)).ok);
    }},
    {"a pass is listened to once, then never again", [] {
        SharpnessWatch w;
        const uint64_t at = Play(w, [](const Picture& p) { return Unsharp(p, 0.5); });
        CHECK(at >= 18 * 7 + SharpnessWatch::kSettle && at < 300 && !w.Listening() && w.Known());
        const uint32_t base = w.Base();
        CHECK(base > 8);
        w.Frame(1000, 5, 1, true); // DLSS began a new history
        CHECK(!w.Listening() && w.Base() == base);
        w.Frame(1001, 0, 1, true); // not known for a moment: what was learned stays
        CHECK(w.Base() == base);
        w.Frame(1002, 6, 1, true); // another pass is listened to
        CHECK(w.Watching() && w.Base() == 0);
        w.Frame(1003, 5, 1, true); // and back
        CHECK(!w.Listening() && !w.Watching() && w.Base() == base);
    }},
    {"of several pictures a pass writes, one that is not shown teaches nothing", [] {
        const auto clean = Scene(7);
        const Boxes ours = Of(clean), sharp = Of(Unsharp(clean, 0.5)), other = Of(Scene(9999));
        const auto play = [&](std::vector<const Boxes*> made) {
            SharpnessWatch w;
            for (uint64_t f = 1; f < 500 && !w.Known(); ++f) {
                w.Frame(f, 5, 0, true);
                if (w.Due(f)) { w.Sent(f); w.Answer(5, 0, 0, ours, made.data(), made.size()); }
            }
            CHECK(!w.Listening());
            return w;
        };
        // Which one is on the screen is not known (else only that one is handed over): the sharp one may be the history.
        CHECK(!play({&ours, nullptr, &sharp, &other}).Known());
        CHECK(play({&sharp, nullptr, &sharp, &other}).Base() > 8); // the same in both
        CHECK(play({&ours}).Known() && play({&ours}).Base() == 0);
    }},
    {"a picture that gains detail slowly and for long is not at rest", [] {
        SharpnessWatch w;
        const auto clean = Scene(7);
        for (uint64_t f = 1; f < 700; ++f) { // 3 % more from one measurement to the next; the game shows the final one
            w.Frame(f, 5, 0, true);
            CHECK(!w.Listening());
            if (!w.Due(f)) continue;
            w.Sent(f);
            const double gain = std::exp(-.03 * double(700 - f) / 7);
            Picture p = clean;
            for (size_t i = 0; i < p.size(); ++i) p[i] = 0.2 * std::pow(clean[i] / 0.2, gain);
            const Boxes ours = Of(p), theirs = Of(clean);
            const Boxes* const made[] = {&theirs};
            w.Answer(5, 0, 0, ours, made, 1);
        }
        CHECK(!w.Known());
    }},
    {"a game's picture that shows the detail only every other time is not taken for a sharp one", [] {
        SharpnessWatch w;
        int n = 0;
        const Picture grey(size_t(W) * H, 0.2);
        const auto clean = Scene(7);
        const auto soft = [&] { // the mean of each box without its detail
            Picture q = clean;
            for (int by = 0; by < H; by += 16) for (int bx = 0; bx < W; bx += 16) {
                double m = 0;
                for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) m += std::log(at(clean, bx + x, by + y)) / 256;
                for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) q[size_t(by + y) * W + bx + x] = std::exp(m);
            }
            return q;
        }();
        Play(w, [&](const Picture& p) { return ++n % 2 ? soft : Unsharp(p, 1.2); }, 1, 700);
        CHECK(w.Base() == 0);
    }},
    {"a blur that brings something in from outside the box is not sharpness", [] {
        // One line of light along each box's border, in our picture just outside the part that is compared.
        const auto scene = [](double inside) {
            Picture p(size_t(W) * H);
            for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) p[size_t(y) * W + x] = 0.2 * (1 + (x % 16 == 1 ? .5 : x % 16 == 2 ? inside : 0));
            return p;
        };
        CHECK(MatchSharpness(Of(scene(.35)), Of(scene(.1))).strength == 0);
    }},
    {"one very bright lamp takes nothing from the dark parts", [] {
        const auto clean = Scene(3), sharp = Sharpen(clean, 37);
        Picture a = clean, b = sharp;
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) { a[size_t(y) * W + x] *= 1e5; b[size_t(y) * W + x] *= 1e5; }
        const auto f = MatchSharpness(Of(b), Of(a));
        CHECK(f.boxes > 40 && std::fabs(f.strength - 37) < 5);
    }},
    {"a format that ends at 1 stops our sharpener as the shader does", [] {
        // A strong red near the end of the scale: its brightest channel leaves the sharpener little room.
        Picture clean = Scene(3);
        const double most = *std::max_element(clean.begin(), clean.end()) * .5;
        for (auto& v : clean) v = std::min(v / most, 1.);
        const auto sharp = Sharpen(clean, 60);
        const auto of = [&](const Picture& p) {
            Boxes b;
            b.w = 1920; b.h = 1080;
            for (size_t i = 0; i < p.size(); ++i) {
                const double red = clean[i], scale = std::min(p[i] / clean[i], 1 / red);
                b.rgb.push_back(float(red * scale));
                for (int k = 0; k < 2; ++k) b.rgb.push_back(float(red * .1 * scale));
            }
            return b;
        };
        Boxes ours = of(clean), theirs = of(sharp);
        const double open = MatchSharpness(theirs, ours).strength;
        ours.step = theirs.step = 1.f / 1023;
        const double ends = MatchSharpness(theirs, ours).strength;
        CHECK(std::fabs(ends - 60) < 5);
        CHECK(std::fabs(ends - 60) < std::fabs(open - 60));
    }},
    {"copies that never come back give DLAA the screen again soon", [] {
        SharpnessWatch w;
        const Boxes ours = Of(Scene(7));
        uint64_t listened = 0;
        for (uint64_t f = 1; f < 400; ++f) {
            w.Frame(f, 5, 0, true);
            listened += w.Listening();
            if (!w.Due(f)) continue;
            w.Sent(f);
            if (w.Listening()) w.Lost();
            else w.Answer(5, 0, 0, ours, nullptr, 0);
        }
        CHECK(listened > 0 && listened < 60 && !w.Listening());
    }},
    {"an answer that belongs to a try that is over counts for nothing", [] {
        SharpnessWatch w;
        const Boxes ours = Of(Scene(7));
        for (uint64_t f = 1; f < 200; ++f) { // each time the watch starts anew while the copy is on its way
            w.Frame(f, 5, 0, true);
            if (w.Due(f)) w.Sent(f);
            w.Frame(f, 5, 0, false);
            w.Frame(f, 5, 0, true);
            CHECK(!w.Answer(5, 0, 0, ours, nullptr, 0) && !w.Listening());
        }
    }},
    {"a game that goes round eight passes does not have them listened to for ever", [] {
        SharpnessWatch w;
        const Boxes ours = Of(Scene(7));
        uint32_t begun = 0;
        for (uint64_t round = 0, f = 1; round < 200; ++round)
            for (uint64_t pass = 1; pass <= 8; ++pass)
                for (int i = 0; i < 200; ++i, ++f) {
                    const bool was = w.Listening();
                    w.Frame(f, pass, 0, true);
                    begun += !was && w.Listening();
                    if (w.Due(f)) { w.Sent(f); w.Answer(pass, 0, 0, ours, nullptr, 0); }
                }
        CHECK(begun <= 8 * SharpnessWatch::kTries);
    }},
    {"the game's pass gets the screen only once DLAA's picture has rested, and only for a short time", [] {
        SharpnessWatch w;
        uint64_t f = 1, first = 0, listened = 0;
        const auto clean = Scene(7);
        for (; f < 2000 && !w.Known(); ++f) { // the camera turns until picture 1000; the player's sharpening is on
            w.Frame(f, 5, 0, true);
            CHECK(!(w.Listening() && w.Watching()));
            if (w.Listening()) { if (!first) first = f; ++listened; }
            if (!w.Due(f)) continue;
            w.Sent(f);
            const auto now = f < 1000 ? Scene(uint32_t(f)) : clean;
            const Boxes ours = Of(w.Listening() ? now : Sharpen(now, 30)), theirs = Of(Unsharp(now, 0.5));
            const Boxes* const made[] = {w.Listening() ? &theirs : nullptr};
            w.Answer(5, 0, 0, ours, made, 1);
        }
        CHECK(w.Known() && w.Base() > 8);
        CHECK(first > 1000 + 18 * 7 && first < 1000 + 18 * 7 + 40);
        CHECK(listened < 120);
    }},
    {"a camera that turns while the pass is listened to, and a new history, give DLAA the screen back at once", [] {
        for (const bool cut : {false, true}) {
            SharpnessWatch w;
            uint64_t f = 1;
            const auto clean = Scene(7);
            const auto step = [&](const Picture& p, uint64_t doubt) {
                w.Frame(f, 5, doubt, true);
                if (w.Due(f)) {
                    w.Sent(f);
                    const Boxes a = Of(p);
                    const Boxes* const made[] = {w.Listening() ? &a : nullptr};
                    w.Answer(5, doubt, doubt, a, made, 1);
                }
                ++f;
            };
            while (f < 400 && !w.Listening()) step(clean, 0);
            CHECK(w.Listening());
            for (int i = 0; i < 20; ++i) step(clean, 0);
            CHECK(w.Listening());
            if (cut) step(clean, 1);
            else for (int i = 0; i < 8; ++i) step(Scene(50 + i), 0);
            CHECK(!w.Listening() && !w.Known());
        }
    }},
    {"a black or still-standing empty picture is never listened to", [] {
        SharpnessWatch w;
        for (uint64_t f = 1; f < 3000; ++f) {
            w.Frame(f, 5, 0, true);
            CHECK(!w.Listening());
            if (!w.Due(f)) continue;
            w.Sent(f);
            const Boxes ours = Of(Picture(size_t(W) * H, 0.0));
            w.Answer(5, 0, 0, ours, nullptr, 0);
        }
    }},
    {"listening ends in time where nothing can be told, and starts again later and later, a few times", [] {
        SharpnessWatch w;
        const auto black = [](const Picture& p) { return Picture(p.size(), 0.0); };
        CHECK(!Play(w, black, 1, 300) && !w.Listening() && w.Base() == 0);
        uint32_t times = 1;
        const Boxes ours = Of(Scene(7)), theirs = Of(black(Scene(7)));
        for (uint64_t f = 301; f < 60000; ++f) {
            const bool was = w.Listening();
            w.Frame(f, 5, 0, true);
            times += !was && w.Listening();
            if (!w.Due(f)) continue;
            w.Sent(f);
            const Boxes* const made[] = {w.Listening() ? &theirs : nullptr};
            w.Answer(5, 0, 0, ours, made, 1);
        }
        CHECK(times == SharpnessWatch::kTries && !w.Watching());
    }},
    {"a moving picture is never listened to; the same pass is learned once it is calm", [] {
        SharpnessWatch w;
        const auto game = [](const Picture& p) { return Unsharp(p, 0.5); };
        CHECK(!Play(w, game, 1, 1000, 0, 5, true) && !w.Turned() && !w.Known() && w.Watching());
        uint64_t f = 1001;
        CHECK(Play(w, game, f) && w.Base() > 8 && !w.Listening());
    }},
    {"DLAA still gaining detail after the camera stopped is not the game's sharpness", [] {
        SharpnessWatch w;
        const auto clean = Scene(7);
        uint64_t f = 1;
        for (; f < 500 && !w.Known(); ++f) { // the camera stops at picture 40; the game is as sharp as ours will be
            w.Frame(f, 5, 0, true);
            if (!w.Due(f)) continue;
            w.Sent(f);
            const double lack = .5 * std::exp(-(double(f) - 40) / 35);
            const Boxes ours = Of(Unsharp(clean, -lack)), theirs = Of(clean);
            const Boxes* const made[] = {&theirs};
            w.Answer(5, 0, 0, ours, made, 1);
        }
        CHECK(w.Known() && w.Base() == 0 && f < 450);
    }},
    {"frames that do not agree, or mostly say nothing, give no strength", [] {
        SharpnessWatch w;
        int n = 0;
        Play(w, [&](const Picture& p) { return ++n % 2 ? Unsharp(p, 0.8) : p; });
        CHECK(!w.Known() && w.Base() == 0);
        SharpnessWatch v;
        CHECK(Play(v, [&](const Picture& p) { return ++n % 3 ? p : Unsharp(p, 0.15); }) && v.Base() == 0);
    }},
    {"a cut soon after a try that told nothing is remembered, and tried when it is time", [] {
        SharpnessWatch w;
        const auto black = [](const Picture& p) { return Picture(p.size(), 0.0); };
        const auto starts = [&](uint64_t from, uint64_t doubt) {
            const Boxes ours = Of(Scene(7));
            for (uint64_t f = from; f < from + 5000; ++f) {
                w.Frame(f, 5, doubt, true);
                if (w.Listening()) return f - from;
                if (w.Due(f)) { w.Sent(f); w.Answer(5, doubt, doubt, ours, nullptr, 0); }
            }
            return uint64_t(5000);
        };
        Play(w, black, 1, 300);
        const uint64_t second = starts(301, 0);
        Play(w, black, 301 + second, 300);
        CHECK(second < 600 && !w.Listening()); // two tries: now 600 pictures to wait, after a cut 300
        CHECK(starts(601 + second, 1) < 500);
    }},
    {"only settled pictures of the pass that is there now count, and only while DLAA is in its place", [] {
        SharpnessWatch w;
        w.Frame(1, 5, 0, false);
        CHECK(!w.Listening() && !w.Watching());
        w.Frame(2, 5, 0, true);
        CHECK(!w.Listening() && w.Watching() && w.Due(2));
        const auto clean = Scene(1);
        const Boxes a = Of(clean);
        w.Sent(2);
        w.Frame(3, 5, 1, true); // a new history of DLSS's
        for (int i = 0; i < 40; ++i) { CHECK(!w.Answer(5, 0, 1, a, nullptr, 0)); w.Sent(3); } // taken before that
        w.Frame(4, 5, 1, true);
        CHECK(!w.Listening());
        for (int i = 0; i < 40; ++i) { w.Sent(4); w.Answer(5, 1, 1, a, nullptr, 0); }
        w.Frame(5, 5, 1, true);
        CHECK(w.Listening());
        w.Frame(6, 5, 1, false);
        CHECK(!w.Listening() && !w.Watching());
    }},
}); }
