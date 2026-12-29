// How sharp a game's own temporal anti-aliasing makes its picture, so that DLAA's picture in its place is as sharp.
//
// Many games sharpen inside their TAA pass. DLAA's picture takes the place of what that pass writes, and without the
// same sharpening it looks softer than the game did, although nothing in it is wrong (measured in a DX11 game: 1.2 to
// 1.4 times DLAA's fine detail on still parts, rising toward the finest).
//
// The pass can only be measured while its history is its own. Once DLAA's picture goes into it, the pass blends and
// clamps our picture, and what comes out says nothing certain about its sharpening. So a pass that is new to us is
// listened to first: for about a second DLAA runs and the game's pass keeps the screen. Both pictures of one frame are
// compared, ours without any sharpening. The strength found is the one at which our own sharpener's arithmetic, run on
// our picture, adds what the game's has more. After that nothing is measured again: DLAA's picture goes in, as sharp.
//
// Pure CPU logic: the API layers copy the boxes (temporal_aa_pictures.hpp) and hand them over here.
#pragma once
#include "temporal_aa_pictures.hpp"
#include <array>

namespace na::taa {

// Our sharpener's numbers at a strength (0..150). j2/sharpen_pipeline.cpp hands the same ones to its shader.
struct SharpenGains { double edge = 0, grain = 0, step = 0; };
constexpr SharpenGains GainsOf(double strength)
{
    const double above = strength > 74 ? (strength - 74) / 76 : 0;
    const double edge = strength > 74 ? 1.36 + 6.64 * above : 1.36 * strength / 74;
    return {edge, strength > 74 ? 1.36 + .84 * above : edge, .06 + .19 * strength / 150};
}
// One pixel's brightness and its four neighbours', as j2/sharpen_edge_shader.inc sharpens it.
inline double SharpenOne(double c, double l, double r, double u, double d, const SharpenGains& g)
{
    const double low = (std::min)({c, l, r, u, d}), high = (std::max)({c, l, r, u, d}), span = high - low;
    const double structure = (std::min)(1.0, (std::max)(std::fabs(l - r), std::fabs(d - u)) / (std::max)(span, 1e-6));
    double edge = (std::min)(1.0, (std::max)(0.0, (span / (std::max)(high, 1e-4) - .04) / .14));
    edge = edge * edge * (3 - 2 * edge);
    const double delta = (c - .25 * (l + r + u + d)) * (.52 + .68 * structure) * (g.grain + (g.edge - g.grain) * edge);
    return (std::max)(0.0, (std::min)((std::max)(c + delta, low - g.step * (std::min)(span, low)), high + g.step * span));
}

// The strength at which our picture has the game's fine detail.
struct SharpnessFound {
    bool ok = false;
    double strength = 0;  // 0..kMostMatched
    double game_adds = 0; // what the game's picture has more, as a log ratio (below 0: it is softer)
    uint32_t boxes = 0;   // that show the same thing, with something fine in it
};
constexpr uint32_t kMostMatched = 74; // the sharpener's standard position: above it, it is an effect

// Fine detail: what a 3 x 3 average takes away, on a log scale of brightness. Of the game's picture only the part counts
// that ours shows too (its share along ours): grain and moving things add detail, but not ours. Hard outlines are left
// out: their steps look like sharpness and are none.
inline SharpnessFound MatchSharpness(const Boxes& game, const Boxes& ours)
{
    SharpnessFound out;
    if (!game.ok() || !ours.ok() || game.w != ours.w || game.h != ours.h) return out;
    constexpr int N = int(kBoxSize), A = 2, B = N - 2; // the sharpener needs one pixel around, the average another
    using Box = double[N][N];
    constexpr double kAt[] = {0, 10, 25, 45, 74};
    constexpr size_t kTries = std::size(kAt);
    double level = 0;
    for (const float v : ours.rgb) level += std::fabs(double(v));
    level = level / double(ours.rgb.size()) * 0.1 + 1e-6;
    const auto light = [](const Boxes& p, uint32_t box, Box& y) {
        for (int j = 0; j < N; ++j)
            for (int i = 0; i < N; ++i) {
                const float* c = p.at(box, uint32_t(i), uint32_t(j));
                y[j][i] = (std::max)(0.0, 0.2126 * double(c[0]) + 0.7152 * double(c[1]) + 0.0722 * double(c[2]));
            }
    };
    const auto logs = [&](Box& y, int from, int to) { // returns the mean
        double mean = 0;
        for (int j = from; j < to; ++j)
            for (int i = from; i < to; ++i) mean += (y[j][i] = std::log(y[j][i] + level));
        return mean / double((to - from) * (to - from));
    };
    const auto detail = [](const Box& y, int j, int i) {
        return y[j][i] - (4 * y[j][i] + 2 * (y[j - 1][i] + y[j + 1][i] + y[j][i - 1] + y[j][i + 1]) + y[j - 1][i - 1] + y[j - 1][i + 1] +
                          y[j + 1][i - 1] + y[j + 1][i + 1]) / 16.0;
    };
    std::vector<double> wanted, made[kTries];
    for (uint32_t box = 0; box < kBoxes; ++box) {
        Box g{}, o{}, lit{}, d{};
        light(game, box, g);
        light(ours, box, lit);
        std::copy(&lit[0][0], &lit[0][0] + N * N, &o[0][0]);
        const double mg = logs(g, 0, N), mo = logs(o, 0, N);
        if (std::fabs(mg - mo) > 0.1) continue;
        bool use[N][N]{};
        uint32_t used = 0;
        double gg = 0, oo = 0, go = 0;
        for (int j = A; j < B; ++j)
            for (int i = A; i < B; ++i) {
                double lo = o[j][i], hi = lo;
                for (int v = -1; v <= 1; ++v) for (int u = -1; u <= 1; ++u) { lo = (std::min)(lo, o[j + v][i + u]); hi = (std::max)(hi, o[j + v][i + u]); }
                if (hi - lo > 0.9) continue; // an outline: one side is two and a half times as bright
                use[j][i] = true;
                ++used;
                const double a = detail(g, j, i), b = detail(o, j, i);
                d[j][i] = b;
                gg += a * a; oo += b * b; go += a * b;
            }
        if (used < 48) continue;
        const double flat = 0.012 * 0.012 * used; // above what the packed colour formats round away
        if (oo < flat || go <= 0 || go < 0.6 * std::sqrt(gg * oo)) continue;
        wanted.push_back(std::log(go / oo));
        made[0].push_back(0);
        for (size_t k = 1; k < kTries; ++k) {
            const SharpenGains gains = GainsOf(kAt[k]);
            Box s{};
            for (int j = A - 1; j < B + 1; ++j)
                for (int i = A - 1; i < B + 1; ++i) s[j][i] = SharpenOne(lit[j][i], lit[j][i - 1], lit[j][i + 1], lit[j - 1][i], lit[j + 1][i], gains);
            logs(s, A - 1, B + 1);
            double so = 0;
            for (int j = A; j < B; ++j) for (int i = A; i < B; ++i) if (use[j][i]) so += detail(s, j, i) * d[j][i];
            made[k].push_back(std::log((std::max)(so, 1e-12) / oo));
        }
    }
    out.boxes = uint32_t(wanted.size());
    if (out.boxes < 8) return out;
    out.ok = true;
    out.game_adds = pixels::Median(wanted);
    if (out.game_adds < 0.04) return out; // less is not seen, and never blurred down to a softer game
    double before = 0;
    out.strength = kAt[kTries - 1];
    for (size_t k = 1; k < kTries; ++k) {
        const double now = pixels::Median(made[k]);
        if (now >= out.game_adds) {
            out.strength = kAt[k - 1] + (kAt[k] - kAt[k - 1]) * (out.game_adds - before) / (std::max)(now - before, 1e-9);
            break;
        }
        before = now;
    }
    return out;
}

// When a pass is listened to, and what was learned of it: the same on DX11 and DX12, which only copy the boxes.
class SharpnessWatch {
public:
    static constexpr uint64_t kSettle = 48;   // frames DLSS's picture and the game's history need to be settled and their own
    static constexpr uint64_t kLongest = 300; // frames of listening at most, whatever happens
    static constexpr uint32_t kNeeded = 8;    // frames measured,
    static constexpr uint64_t kApart = 6;     // so far apart that one jolt of the camera is not in all of them
    static constexpr uint32_t kTries = 4;     // a menu or a black screen tells nothing: again after another cut

    // Once a frame. `pass`: which temporal pass (0: not known now). `covering`: DLAA's picture goes in or over its place.
    // `doubt` changes whenever a picture was handed over that is not a settled one (sharpen_share.hpp).
    void Frame(uint64_t frame, uint64_t pass, uint64_t doubt, bool covering)
    {
        const bool doubted = doubt != doubt_;
        doubt_ = doubt;
        if (pass && pass != pass_) {
            pass_ = pass;
            listening_ = false;
            samples_.clear();
        }
        if (!pass_) return;
        Learned& l = of(pass_);
        l.used = frame;
        l.armed = l.armed || (doubted && !listening_);
        if (listening_ && (!covering || frame >= began_ + kLongest)) Stop();
        if (listening_ && doubted) { from_ = frame + kSettle; samples_.clear(); }
        if (!listening_ && covering && !l.known && l.tries < kTries && (!l.tries || (l.armed && frame >= l.began + 2 * kLongest))) {
            listening_ = true;
            began_ = l.began = frame;
            l.armed = false;
            from_ = frame + kSettle;
            samples_.clear();
            ++l.tries;
        }
    }
    // The game's pass runs and keeps the screen; DLAA's picture is made and only looked at, without sharpening.
    bool Listening() const { return listening_; }
    bool Due(uint64_t frame) const { return listening_ && !in_flight_ && frame >= from_; }
    void Sent(uint64_t frame) { in_flight_ = true; from_ = frame + kApart; }
    void Lost() { in_flight_ = false; }
    // It cannot be listened to in the shape this frame has (a part of the picture, a list that goes on, a later DLSS).
    void Stop()
    {
        listening_ = false;
        samples_.clear();
    }
    // The boxes are back: our picture, and those the pass wrote (one may be its history, another what it shows: the
    // sharpest counts). True once the strength is known.
    // `doubt`: before our picture was made; `doubt_now`: it may have been the one that raised it.
    bool Answer(uint64_t pass, uint64_t doubt, uint64_t doubt_now, const Boxes& ours, const Boxes* const* made, size_t n)
    {
        in_flight_ = false;
        if (pass != pass_ || doubt != doubt_ || doubt_now != doubt || !listening_) return false;
        SharpnessFound best;
        for (size_t i = 0; i < n; ++i) {
            if (!made[i]) continue;
            const SharpnessFound f = MatchSharpness(*made[i], ours);
            if (f.ok && (!best.ok || f.game_adds > best.game_adds)) best = f;
        }
        if (!best.ok) return false;
        last_ = best;
        samples_.push_back(best.strength);
        if (samples_.size() < kNeeded) return false;
        std::vector<double> sorted = samples_;
        Learned& l = of(pass_);
        l.strength = uint32_t(pixels::Median(sorted) + 0.5);
        l.known = true;
        Stop();
        return true;
    }
    // What the sharpener has to do for this pass (0: nothing, or nothing known).
    uint32_t Base() const
    {
        for (const auto& l : learned_) if (pass_ && l.pass == pass_ && l.known) return l.strength;
        return 0;
    }
    bool Known() const { return std::any_of(learned_.begin(), learned_.end(), [&](const Learned& l) { return pass_ && l.pass == pass_ && l.known; }); }
    uint64_t pass() const { return pass_; }
    uint64_t doubt() const { return doubt_; }
    const SharpnessFound& last() const { return last_; }

private:
    struct Learned { uint64_t pass = 0, used = 0, began = 0; uint32_t strength = 0, tries = 0; bool known = false, armed = false; };
    Learned& of(uint64_t pass) // a game may go from one pass to another and back (another aim, another camera)
    {
        Learned* oldest = &learned_[0];
        for (auto& l : learned_) {
            if (l.pass == pass) return l;
            if (l.used < oldest->used) oldest = &l;
        }
        *oldest = {pass};
        return *oldest;
    }
    std::array<Learned, 4> learned_{};
    std::vector<double> samples_;
    SharpnessFound last_{};
    uint64_t pass_ = 0, doubt_ = 0, from_ = 0, began_ = 0;
    bool listening_ = false, in_flight_ = false;
};

} // namespace na::taa
