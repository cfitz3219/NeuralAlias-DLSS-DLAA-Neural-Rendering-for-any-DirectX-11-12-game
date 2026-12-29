// A banner in the wind, seen by a player who stands still: it moved a fraction of a pixel a picture, DLSS was told that it
// stood still, and its stitching was gone within ten pictures (a DX11 game with its own TAA). Rebuilt here with stitched
// cloth beside a still wall; DLSS is stood in for by the long average it makes of what it is told has not moved.
#include "test_support.hpp"
#include "core/unseen_motion.hpp"
#include <random>
#include <vector>
using namespace na::motion::unseen;

namespace {
constexpr int W = 256, H = 128, TW = W / 8, TH = H / 8, Split = 96; // cloth left of Split, wall right of it
using Picture = std::vector<float>;
double Halton(int i, int b) { double f = 1, r = 0; while (i) { f /= b; r += f * (i % b); i /= b; } return r; }
struct Scene {
    double speed = .4, camera = 0, grain = .002;
    bool cloth = true;
    std::vector<float> wall;
    Scene() : wall(size_t(512) * 512)
    {
        std::mt19937 rng(7);
        std::normal_distribution<float> n;
        for (auto& v : wall) v = n(rng);
        for (int pass = 0; pass < 3; ++pass) {
            auto q = wall;
            for (int y = 0; y < 512; ++y) for (int x = 0; x < 512; ++x) {
                float s = 0;
                for (int b = -1; b <= 1; ++b) for (int a = -1; a <= 1; ++a) s += q[size_t((y + b) & 511) * 512 + size_t((x + a) & 511)];
                wall[size_t(y) * 512 + size_t(x)] = s / 9;
            }
        }
    }
    double Wall(double x, double y) const
    {
        x *= 2; y *= 2; // detail finer than a pixel
        const double fx = std::floor(x), fy = std::floor(y), a = x - fx, b = y - fy;
        auto at = [&](int i, int j) { return double(wall[size_t((int(fy) + j) & 511) * 512 + size_t((int(fx) + i) & 511)]); };
        return .45 + 1.1 * ((at(0, 0) * (1 - a) + at(1, 0) * a) * (1 - b) + (at(0, 1) * (1 - a) + at(1, 1) * a) * b);
    }
    double At(double x, double y, int t) const
    {
        x += camera * t;
        if (cloth && x < Split) {
            const double u = x + 6.4 * std::sin(y / 40 + t * speed * .05) + speed * t * .7, v = y + 6 * std::sin(x / 55 - t * speed * .06);
            return .5 + .18 * (std::sin(2 * 3.14159265 * u / 5.3) > 0 ? 1 : -1) * (std::sin(2 * 3.14159265 * v / 7.1) > -.2 ? 1 : 0) +
                   .08 * std::sin(2 * 3.14159265 * (u + v) / 23);
        }
        return Wall(x, y);
    }
    Picture Ideal(int t) const
    {
        Picture p(size_t(W) * H);
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            double s = 0;
            for (int j = 0; j < 6; ++j) for (int i = 0; i < 6; ++i) s += At(x + (i + .5) / 6 - .5, y + (j + .5) / 6 - .5, t);
            p[size_t(y) * W + size_t(x)] = float(s / 36);
        }
        return p;
    }
};
float At(const Picture& p, int x, int y) { return p[size_t(std::clamp(y, 0, H - 1)) * W + size_t(std::clamp(x, 0, W - 1))]; }
float Cubic(float a, float b, float c, float d, float t) { return b + .5f * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a))); }
float Middle(const Picture& p, int x, int y, float jx, float jy) // the picture where the pixel's middle is: its sample was taken at middle - jitter
{
    const int ix = jx < 0 ? -1 : 0, iy = jy < 0 ? -1 : 0;
    const float fx = jx - float(ix), fy = jy - float(iy);
    float row[4], least = 1e9f, most = -1e9f;
    for (int j = 0; j < 4; ++j) {
        float v[4];
        for (int i = 0; i < 4; ++i) { v[i] = At(p, x + ix + i - 1, y + iy + j - 1); if (i % 3 && j % 3) { least = std::min(least, v[i]); most = std::max(most, v[i]); } }
        row[j] = Cubic(v[0], v[1], v[2], v[3], fx);
    }
    return std::clamp(Cubic(row[0], row[1], row[2], row[3], fy), least, most);
}
struct Result { double detail_dlss = 0, detail = 0, error_dlss = 0, error = 0, unrest_dlss = 0, unrest = 0, cloth = 0, wall = 0; };
// The whole thing, picture by picture. `told`: the motion DLSS and we were given for the cloth, pixels a picture.
Result Run(const Scene& scene, int pictures = 72, float told = 0, int cycle = 16)
{
    std::mt19937 rng(3);
    std::normal_distribution<float> grain(0, float(scene.grain));
    Samples samples;
    std::vector<std::vector<Sums>> kept(Samples::kKept, std::vector<Sums>(TW * TH));
    std::vector<float> weight(TW * TH), before(TW * TH);
    Picture longer, shorter(size_t(W) * H), error_before[2];
    Result r;
    int judged = 0, unrest = 0;
    for (int t = 0; t < pictures; ++t) {
        const float jx = float(Halton(t % cycle + 1, 2) - .5), jy = float(Halton(t % cycle + 1, 3) - .5);
        Picture raw(size_t(W) * H), middle(size_t(W) * H);
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) raw[size_t(y) * W + size_t(x)] = float(scene.At(x - jx, y - jy, t)) + grain(rng);
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) middle[size_t(y) * W + size_t(x)] = Middle(raw, x, y, jx, jy);
        if (longer.empty()) longer = middle;
        for (size_t i = 0; i < longer.size(); ++i) longer[i] = longer[i] * .94f + middle[i] * .06f;
        const auto choice = samples.Next(uint64_t(t + 1), jx, jy);
        std::vector<float> difference(TW * TH);
        std::array<uint32_t, kBins> count{};
        for (int y = 0; y < TH; ++y) for (int x = 0; x < TW; ++x) {
            float tone[64];
            for (int i = 0; i < 64; ++i) tone[i] = raw[size_t(y * 8 + i / 8) * W + size_t(x * 8 + i % 8)];
            Sums s = SumsOf(tone, SetOf(uint32_t(x), uint32_t(y)));
            const size_t at = size_t(y) * TW + size_t(x);
            if (choice.then >= 0) {
                difference[at] = Difference(s, kept[size_t(choice.then)][at]);
                if (s.detail) ++count[Bin(difference[at])];
            }
            kept[choice.now][at] = s;
        }
        const Level level = LevelOf(count);
        before = weight;
        for (int y = 0; y < TH; ++y) for (int x = 0; x < TW; ++x) {
            uint32_t beside = 0;
            for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i)
                if ((i || j) && x + i >= 0 && y + j >= 0 && x + i < TW && y + j < TH && difference[size_t(y + j) * TW + size_t(x + i)] > level.limit) ++beside;
            const size_t at = size_t(y) * TW + size_t(x);
            const bool still = std::fabs((x + .5) * 8 < Split ? told : float(scene.camera)) <= kToldStill;
            weight[at] = Weight(before[at], Wanted(difference[at], level.limit, still, beside), still);
        }
        const auto soft = [&](const std::vector<float>& of, int x, int y) {
            const float fx = (float(x) + .5f) / 8 - .5f, fy = (float(y) + .5f) / 8 - .5f;
            const int ix = int(std::floor(fx)), iy = int(std::floor(fy));
            auto a = [&](int i, int j) { return of[size_t(std::clamp(iy + j, 0, TH - 1)) * TW + size_t(std::clamp(ix + i, 0, TW - 1))]; };
            const float u = fx - float(ix), v = fy - float(iy);
            return (a(0, 0) * (1 - u) + a(1, 0) * u) * (1 - v) + (a(0, 1) * (1 - u) + a(1, 1) * u) * v;
        };
        Picture shown = longer;
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            const float w = soft(weight, x, y);
            if (w <= 0) continue;
            float sum = 0, squares = 0;
            for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) { const float v = At(raw, x + i, y + j); sum += v; squares += v * v; }
            const float mean = sum / 9, deviation = std::sqrt(std::max(squares / 9 - mean * mean, 0.f));
            const size_t at = size_t(y) * W + size_t(x);
            shorter[at] = Short(middle[at], shorter[at], soft(before, x, y) > 0, mean, deviation);
            shown[at] += (shorter[at] - shown[at]) * w;
        }
        if (t < pictures - 8) continue;
        ++judged;
        const Picture ideal = scene.Ideal(t);
        const auto detail = [](const Picture& p) {
            double s = 0;
            for (int y = 8; y < H - 8; ++y) for (int x = 8; x < Split - 16; ++x)
                s += std::fabs(At(p, x, y) - .25 * (At(p, x - 2, y) + At(p, x + 2, y) + At(p, x, y - 2) + At(p, x, y + 2)));
            return s;
        };
        r.detail_dlss += detail(longer) / detail(ideal); r.detail += detail(shown) / detail(ideal);
        Picture e[2] = {longer, shown};
        for (int k = 0; k < 2; ++k) {
            double s = 0, u = 0;
            for (size_t i = 0; i < ideal.size(); ++i) e[k][i] -= ideal[i];
            for (int y = 8; y < H - 8; ++y) for (int x = 8; x < Split - 16; ++x) {
                const size_t i = size_t(y) * W + size_t(x);
                s += e[k][i] * e[k][i];
                if (!error_before[k].empty()) u += (e[k][i] - error_before[k][i]) * (e[k][i] - error_before[k][i]);
            }
            const double n = double(H - 16) * (Split - 24);
            (k ? r.error : r.error_dlss) += std::sqrt(s / n);
            if (!error_before[k].empty()) { (k ? r.unrest : r.unrest_dlss) += std::sqrt(u / n); unrest += k; }
            error_before[k] = e[k];
        }
        for (int y = 0; y < TH; ++y) for (int x = 0; x < TW; ++x) {
            if (x < Split / 8 - 1) r.cloth += weight[size_t(y) * TW + size_t(x)] / double(TH * (Split / 8 - 1));
            if (x > Split / 8) r.wall += weight[size_t(y) * TW + size_t(x)] / double(TH * (TW - Split / 8 - 1));
        }
    }
    for (double* v : {&r.detail_dlss, &r.detail, &r.error_dlss, &r.error, &r.cloth, &r.wall}) *v /= judged;
    r.unrest_dlss /= unrest; r.unrest /= unrest;
    std::printf("   detail %.2f -> %.2f, error %.4f -> %.4f, unrest %.4f -> %.4f, taken: cloth %.2f, wall %.4f\n", r.detail_dlss, r.detail,
                r.error_dlss, r.error, r.unrest_dlss, r.unrest, r.cloth, r.wall);
    return r;
}
}

int main() { return test::run({
    {"stripes of one and two pixels show in every set of sums", [] {
        for (uint32_t set = 0; set < kSets; ++set) {
            for (const auto& m : kMasks[set]) CHECK(Ones(m[0]) + Ones(m[1]) == 32);
            for (const uint32_t bits : {0x33u, 0x55u, 0x99u}) for (const bool rows : {true, false}) {
                float a[64], b[64];
                for (uint32_t i = 0; i < 64; ++i) { const bool on = bits >> (rows ? i / 8 : i % 8) & 1u; a[i] = on ? .6f : .4f; b[i] = on ? .4f : .6f; }
                CHECK(Difference(SumsOf(a, set), SumsOf(b, set)) > .08f);
            }
        }
    }},
    {"the middle tile's difference is told to a tenth", [] {
        for (int step = 0; step < 48; ++step) {
            const float d = .004f * std::pow(1.07f, float(step));
            std::array<uint32_t, kBins> count{};
            for (int i = 0; i < 1001; ++i) ++count[Bin(d * std::exp2(float(i - 500) / 500.f))];
            CHECK(std::fabs(LevelOf(count).middle / d - 1.f) < .1f);
            CHECK(LevelOf(count).limit > 0 || d > kStillView * .9f);
        }
    }},
    {"in a turning view cloth is told from walls, grain, dithering and patterns finer than a pixel", [] {
        // Squares of what the simulation with the real shader measured: detail in DLSS's picture to the short history's, change
        // since the picture before to its surroundings.
        const auto wanted = [](float lost, float change, uint32_t trial = 255) { return WantedTurning({lost * lost, 1, change * change * .01f, .01f}, trial); };
        CHECK(wanted(.45f, .69f) == 1.f && wanted(.41f, .83f) == 1.f && wanted(.48f, .85f) == 1.f);
        CHECK(wanted(.45f, .2f) == 0.f);                                         // softer, but the motion is right
        CHECK(wanted(1.04f, .2f) == 0.f && wanted(1.2f, .9f) == 0.f);            // walls, hard patterns that stand still
        CHECK(wanted(.52f, 1.3f) == 0.f && wanted(.45f, 1.22f) == 0.f);          // grain, dithering
        CHECK(wanted(.5f, 1.6f) == 0.f);                                         // finer than a pixel
        CHECK(wanted(.45f, .69f, kTrialDone - 1) == 0.f && WantedTurning({}, 255) == 0.f);
        // Cloth that slows down stays taken until DLSS is as sharp again; a wall never does, not even among taken tiles.
        const auto stays = [](float lost, float change, float weight, uint32_t taken) { return WantedToStay({lost * lost, 1, change * change * .01f, .01f}, weight, taken); };
        CHECK(stays(.6f, .1f, 1.f, 0) == 1.f && stays(.7f, .1f, 0, 3) == 1.f && stays(.7f, .1f, 0, 2) == 0.f);
        CHECK(stays(.9f, .1f, 1.f, 8) == 0.f && stays(.5f, 1.3f, 1.f, 8) == 0.f);
        CHECK(Suspect(.002f, .01f) && !Suspect(.003f, .01f) && !Suspect(0, kSeen * kSeen * .9f));
        uint32_t trial = 0;
        for (int i = 0; i < 5; ++i) { CHECK(trial < kTrialDone); trial = Trial(trial, true); }
        CHECK(trial == kTrialDone && Trial(255, true) == 255 && Trial(3, false) == 0);
        CHECK(Weight(1.f, .5f, false) > .9f && Weight(1.f, 0, false) == .5f);
    }},
    {"a strong pattern turned inside out is a large difference, never none", [] {
        float a[64], b[64];
        for (uint32_t i = 0; i < 64; ++i) { const bool on = kMasks[0][0][i >> 5] >> (i & 31) & 1u; a[i] = on ? .75f : .25f; b[i] = on ? .25f : .75f; }
        CHECK(Difference(SumsOf(a), SumsOf(b)) > 1.f && Difference(SumsOf(a), SumsOf(a)) == 0.f);
    }},
    {"stitched cloth that was told to stand still keeps its stitching, the still wall is left alone", [] {
        for (double speed : {.1, .4, 1.}) {
            Scene s;
            s.speed = speed;
            const Result r = Run(s);
            CHECK(r.cloth > .9 && r.wall < .002);
            CHECK(r.detail > .75 && r.detail < 1.2 && r.error < .7 * r.error_dlss);
        }
    }},
    {"grain does not pass for movement", [] {
        for (double grain : {0., .006, .015}) {
            Scene s;
            s.cloth = false;
            s.grain = grain;
            const Result r = Run(s);
            CHECK(r.cloth == 0 && r.wall == 0);
        }
        Scene s;
        s.grain = .01;
        const Result r = Run(s);
        CHECK(r.cloth > .7 && r.wall < .002);
    }},
    {"a moving view is left to DLSS, and so is cloth whose motion is known", [] {
        for (double camera : {.05, .3, 2.}) {
            Scene s;
            s.camera = camera;
            CHECK(Run(s, 72, float(camera)).wall < .002);
        }
        CHECK(Run(Scene{}, 72, .4f).cloth == 0);
    }},
    {"the same sample is looked for, whatever the sequence", [] {
        Samples s;
        CHECK(s.Next(1, .1f, .2f).then < 0);
        const auto first = s.Next(2, .3f, .2f);
        for (uint64_t f = 3; f < 10; ++f) CHECK(s.Next(f, .3f, .2f).then < 0); // too few pictures ago
        CHECK(s.Next(10, .3f, .2f).then == int(first.now));
        for (uint64_t f = 11; f < 200; ++f) { const auto c = s.Next(f, 0, 0); CHECK(int(c.now) != c.then); }
        CHECK(s.Next(200, .3f, .2f).then < 0); // too long ago
        s.Restart();
        CHECK(s.Next(201, 0, 0).then < 0);
        for (int cycle : {8, 20, 32}) CHECK(Run(Scene{}, 80, 0, cycle).cloth > .9);
        CHECK(Run(Scene{}, 80, 0, 80).cloth == 0); // never the same sample
    }},
    {"differences wrap, light alone is none, and a full view of change is no still view", [] {
        float a[64], b[64];
        for (int i = 0; i < 64; ++i) { a[i] = float(i % 7) / 8; b[i] = a[i] + .1f; }
        CHECK(Difference(SumsOf(a), SumsOf(b)) < 2.5f * kUnit);
        std::array<uint32_t, kBins> n{};
        n[Bin(.001f)] = 31;
        CHECK(LevelOf(n).limit == 0);
        n[Bin(.001f)] = 40;
        CHECK(LevelOf(n).limit == kFloor || LevelOf(n).limit > kFloor);
        n[Bin(.1f)] = 60;
        CHECK(LevelOf(n).limit == 0);
        for (uint32_t k = 0; k < kBins; ++k) CHECK(Bin(BinAt(float(k + 1)) * .99f) == k || k == kBins - 1);
        CHECK(Wanted(1, .01f, true, 1) == 0 && Wanted(1, .01f, false, 8) == 0 && Wanted(1, .01f, true, 2) == 1);
        CHECK(Weight(1, 0, false) == .5f && Weight(0, 1, true) == kRise);
    }},
}); }
