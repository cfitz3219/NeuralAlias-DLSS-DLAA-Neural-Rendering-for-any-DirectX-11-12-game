// How sharp a game's own temporal anti-aliasing makes its picture, so that DLAA's picture in its place is as sharp.
//
// Many games sharpen inside their TAA pass. DLAA's picture takes the place of what that pass writes, and without the
// same sharpening it looks softer than the game did, although nothing in it is wrong (measured in a DX11 game: 1.2 to
// 1.4 times DLAA's fine detail on still parts, rising toward the finest).
//
// The pass can only be measured while its history is its own. Once DLAA's picture goes into it, the pass blends and
// clamps our picture, and what comes out says nothing certain about its sharpening. So a pass that is new to us is
// listened to first: for a few seconds DLAA runs and the game's pass keeps the screen. Both pictures of one frame are
// compared, ours without any sharpening. The strength found is the one at which our own sharpener's arithmetic, run on
// our picture, adds what the game's has more. Only what stands still counts: in motion the two pictures differ in fine
// detail for reasons that have nothing to do with sharpening, and as much as a real sharpener makes (measured, turning
// camera: -0.22 to +0.22 with a sharpening pass as without one). After that nothing is measured again: DLAA's picture goes in, as sharp.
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

// How many measurements in a row each box has shown the same fine detail: DLSS's picture goes on gaining detail long after the camera stops
// (measured: within 2 % of its final detail after 110 to 125 pictures; the game's TAA after 40), and until then the game looks sharper.
using Rest = std::array<uint16_t, kBoxes>;

// What the boxes of one picture say: how much more fine detail the game's has, and what our sharpener would add in the same box.
constexpr double kStrengths[] = {0, 10, 25, 45, 74};
struct SharpnessBox { double wanted = 0; std::array<double, std::size(kStrengths)> made{}; };

namespace fine {
constexpr int N = int(kBoxSize), A = 2, B = N - 2; // the sharpener needs one pixel around, the average another
using Box = double[N][N];
// Brightness as the sharpener's shader takes it: no channel below zero. `top`: the brightest channel of each pixel.
inline void Light(const Boxes& p, uint32_t box, Box& y, Box* top = nullptr)
{
    for (int j = 0; j < N; ++j)
        for (int i = 0; i < N; ++i) {
            const float* c = p.at(box, uint32_t(i), uint32_t(j));
            const double r = (std::max)(0.0, double(c[0])), g = (std::max)(0.0, double(c[1])), b = (std::max)(0.0, double(c[2]));
            y[j][i] = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            if (top) (*top)[j][i] = (std::max)({r, g, b});
        }
}
// Added to the brightness before the logarithm: less, and dark pixels count for more than the eye gives them; our own sharpener then
// seems to take detail away (test scene: a tenth of the mean gave a third of the right strength). Each box's own mean, but no less than
// this: a small part of what the middle one of the boxes has (one very bright lamp changes nothing), and a few steps of the format.
inline double Least(const Boxes& p)
{
    std::vector<double> means;
    for (uint32_t box = 0; box < kBoxes; ++box) {
        Box y{};
        Light(p, box, y);
        double mean = 0;
        for (const auto& row : y) for (const double v : row) mean += v / (N * N);
        if (mean > 0) means.push_back(mean);
    }
    return (std::max)((means.empty() ? 0.0 : pixels::Median(means) * 0.05) + 1e-6, 4.0 * double(p.step));
}
inline double Level(const Box& y, double least)
{
    double mean = 0;
    for (const auto& row : y) for (const double v : row) mean += v / (N * N);
    return (std::max)(mean, least);
}
inline double Logs(Box& y, double level, int from, int to) // returns the mean
{
    double mean = 0;
    for (int j = from; j < to; ++j)
        for (int i = from; i < to; ++i) mean += (y[j][i] = std::log(y[j][i] + level));
    return mean / double((to - from) * (to - from));
}
inline double Detail(const Box& y, int j, int i)
{
    return y[j][i] - (4 * y[j][i] + 2 * (y[j - 1][i] + y[j + 1][i] + y[j][i - 1] + y[j][i + 1]) + y[j - 1][i - 1] + y[j - 1][i + 1] +
                      y[j + 1][i - 1] + y[j + 1][i + 1]) / 16.0;
}
constexpr double kFlat = 0.0066 * 0.0066; // of one pixel's detail squared: above what the packed colour formats round away
} // namespace fine

// How much fine detail each box of our picture has, on a log scale (kNoDetail: hardly any).
using Amounts = std::array<double, kBoxes>;
constexpr double kNoDetail = -1e9;
inline double AmountOf(double all) { return all >= fine::kFlat * double((fine::B - fine::A) * (fine::B - fine::A)) ? .5 * std::log(all) : kNoDetail; }
// The middle change between two measurements far apart, in the boxes that have rested: a picture that gains a little at every
// measurement passes the comparison with the one before, and is not at rest. False: too few boxes to say.
inline bool Drift(const Amounts& then, const Amounts& now, const Rest& rest, uint32_t least_rest, size_t least_boxes, double& drift)
{
    std::vector<double> d;
    for (uint32_t box = 0; box < kBoxes; ++box)
        if (rest[box] >= least_rest && then[box] > kNoDetail && now[box] > kNoDetail) d.push_back(now[box] - then[box]);
    if (d.size() < least_boxes) return false;
    drift = pixels::Median(d);
    return true;
}

// Counts on in `rest` where our picture shows what it showed at the last measurement. Returns how many boxes did.
inline uint32_t CountRest(const Boxes& ours, const Boxes& before, Rest& rest, Amounts* amounts = nullptr)
{
    using namespace fine;
    if (amounts) amounts->fill(kNoDetail);
    if (!ours.ok() || !before.ok() || ours.w != before.w || ours.h != before.h) { rest.fill(0); return 0; }
    const double least = Least(ours);
    uint32_t still = 0;
    for (uint32_t box = 0; box < kBoxes; ++box) {
        Box now{}, was{};
        Light(ours, box, now);
        Light(before, box, was);
        const double level = Level(now, least);
        bool same = std::fabs(Logs(now, level, 0, N) - Logs(was, level, 0, N)) <= 0.1;
        double all = 0, moved = 0;
        for (int j = A; same && j < B; ++j)
            for (int i = A; i < B; ++i) {
                const double a = Detail(now, j, i), b = Detail(was, j, i);
                all += a * a;
                moved += (a - b) * (a - b);
            }
        if (amounts) (*amounts)[box] = AmountOf(all);
        same = same && all >= kFlat * double((B - A) * (B - A)) && moved <= 0.05 * all;
        rest[box] = same ? uint16_t((std::min)(rest[box] + 1, 1000)) : uint16_t(0);
        still += same;
    }
    return still;
}

// The same with only the brightness of a box looked at: between two pictures of which one may be sharpened. Counts nothing on.
inline void KeepRest(const Boxes& ours, const Boxes& before, Rest& rest, Amounts* amounts = nullptr)
{
    using namespace fine;
    if (amounts) amounts->fill(kNoDetail);
    if (!ours.ok() || !before.ok() || ours.w != before.w || ours.h != before.h) { rest.fill(0); return; }
    const double least = Least(ours);
    for (uint32_t box = 0; box < kBoxes; ++box) {
        Box now{}, was{};
        Light(ours, box, now);
        Light(before, box, was);
        const double level = Level(now, least);
        if (!(std::fabs(Logs(now, level, 0, N) - Logs(was, level, 0, N)) <= 0.1)) rest[box] = 0;
        double all = 0;
        for (int j = A; amounts && j < B; ++j) for (int i = A; i < B; ++i) all += Detail(now, j, i) * Detail(now, j, i);
        if (amounts) (*amounts)[box] = AmountOf(all);
    }
}

// One box's fine detail in both pictures, added up over any number of measurements.
struct DetailSum {
    double go = 0, gg = 0, oo = 0; // theirs along ours, theirs, ours
    std::array<double, std::size(kStrengths)> made{}; // ours sharpened, along ours
    void Add(const DetailSum& s) { go += s.go; gg += s.gg; oo += s.oo; for (size_t k = 0; k < made.size(); ++k) made[k] += s.made[k]; }
    bool Shows() const { return oo > 0 && go > 0 && go >= 0.6 * std::sqrt(gg * oo); } // theirs has what ours has
    double Wanted() const { return oo > 0 ? std::log((std::max)(go / oo, 0.05)) : 0; }
    SharpnessBox Box() const
    {
        SharpnessBox b;
        b.wanted = Wanted();
        for (size_t k = 1; k < made.size(); ++k) b.made[k] = std::log((std::max)(made[k], 1e-12) / oo);
        return b;
    }
};
using DetailSums = std::array<DetailSum, kBoxes>;

// Fine detail: what a 3 x 3 average takes away, on a log scale of brightness. Of the game's picture only the part counts
// that ours shows too (its share along ours): grain and moving things add detail, but not ours. Hard outlines are left
// out: their steps look like sharpness and are none. `rest`: only boxes that have rested for `least_rest` count (nullptr: all).
// A box that says nothing stays empty. One in which the game's picture shows something else is there too: a picture that shows
// ours only every other time must not be judged by those times alone.
inline DetailSums MeasureSharpness(const Boxes& game, const Boxes& ours, const Rest* rest = nullptr, uint32_t least_rest = 0)
{
    DetailSums out{};
    if (!game.ok() || !ours.ok() || game.w != ours.w || game.h != ours.h) return out;
    using namespace fine;
    const double least = Least(ours);
    for (uint32_t box = 0; box < kBoxes; ++box) {
        if (rest && (*rest)[box] < least_rest) continue;
        Box g{}, o{}, lit{}, top{}, d{};
        Light(game, box, g);
        Light(ours, box, lit, &top);
        std::copy(&lit[0][0], &lit[0][0] + N * N, &o[0][0]);
        const double level = Level(lit, least);
        const double mg = Logs(g, level, 0, N), mo = Logs(o, level, 0, N);
        if (std::fabs(mg - mo) > 0.1) continue;
        bool use[N][N]{};
        uint32_t used = 0;
        double inner = 0;
        DetailSum sum;
        for (int j = A; j < B; ++j)
            for (int i = A; i < B; ++i) {
                double lo = o[j][i], hi = lo;
                for (int v = -1; v <= 1; ++v) for (int u = -1; u <= 1; ++u) { lo = (std::min)(lo, o[j + v][i + u]); hi = (std::max)(hi, o[j + v][i + u]); }
                if (hi - lo > 0.9) continue; // an outline: one side is two and a half times as bright
                use[j][i] = true;
                ++used;
                const double a = Detail(g, j, i), b = Detail(o, j, i);
                d[j][i] = b;
                sum.gg += a * a; sum.oo += b * b; sum.go += a * b;
                if (j >= 4 && j < N - 4 && i >= 4 && i < N - 4) inner += b * b;
            }
        if (used < 48 || sum.oo < kFlat * used) continue;
        // What lies along the box's border belongs to something beside it, and a softer picture spreads that into the box: only
        // boxes with detail in their middle say something (evenly spread, it holds 44 % of it).
        if (inner < .25 * sum.oo) continue;
        for (size_t k = 1; k < std::size(kStrengths); ++k) {
            const SharpenGains gains = GainsOf(kStrengths[k]);
            Box s{};
            for (int j = A - 1; j < B + 1; ++j)
                for (int i = A - 1; i < B + 1; ++i) {
                    const double c = lit[j][i];
                    double to = SharpenOne(c, lit[j][i - 1], lit[j][i + 1], lit[j - 1][i], lit[j + 1][i], gains);
                    // As in the shader: in a format that ends at 1, no channel goes beyond it.
                    if (ours.step > 0) to = (std::min)(to, c / (std::max)(top[j][i], 1e-6));
                    s[j][i] = to;
                }
            Logs(s, level, A - 1, B + 1);
            for (int j = A; j < B; ++j) for (int i = A; i < B; ++i) if (use[j][i]) sum.made[k] += Detail(s, j, i) * d[j][i];
        }
        out[box] = sum;
    }
    return out;
}
inline std::vector<SharpnessBox> BoxesOf(const DetailSums& sums)
{
    std::vector<SharpnessBox> out;
    for (const auto& s : sums) if (s.Shows()) out.push_back(s.Box());
    return out;
}
constexpr uint32_t kLeastBoxes = 8;
constexpr double kLeastSharper = 0.04; // less is not seen, and never blurred down to a softer game
// The one strength that comes closest to the game's in all boxes together. (Two medians, one of the game's surplus and one of ours, can come
// from different boxes: the same surplus once gave 22 and once 74.)
inline SharpnessFound FitSharpness(const std::vector<SharpnessBox>& boxes)
{
    SharpnessFound out;
    out.boxes = uint32_t(boxes.size());
    if (out.boxes < kLeastBoxes) return out;
    out.ok = true;
    std::vector<double> wanted;
    for (const auto& b : boxes) wanted.push_back(b.wanted);
    out.game_adds = pixels::Median(wanted);
    if (out.game_adds < kLeastSharper) return out;
    double least = -1;
    for (uint32_t s = 0; s <= kMostMatched; ++s) {
        size_t k = 1;
        while (k + 1 < std::size(kStrengths) && double(s) > kStrengths[k]) ++k;
        const double part = (double(s) - kStrengths[k - 1]) / (kStrengths[k] - kStrengths[k - 1]);
        double off = 0;
        for (const auto& b : boxes) off += std::fabs(b.made[k - 1] + (b.made[k] - b.made[k - 1]) * part - b.wanted);
        if (least < 0 || off < least) { least = off; out.strength = double(s); }
    }
    return out;
}
inline SharpnessFound MatchSharpness(const Boxes& game, const Boxes& ours) { return FitSharpness(BoxesOf(MeasureSharpness(game, ours))); }

// What was learned holds for the pass as it is now: the same program can write another kind of picture somewhere else.
inline uint64_t SharpnessKey(const RouteOne& r)
{
    if (!r.shader) return 0;
    const uint64_t key = r.shader ^ (uint64_t(r.format) * 256 + r.shown + 1) * 0x9E3779B97F4A7C15ull;
    return key ? key : 1;
}

// When a pass is listened to, and what was learned of it: the same on DX11 and DX12, which only copy the boxes.
// First DLAA's own picture is watched while it keeps the screen. Only once enough of it has rested does the game's pass get
// the screen for the short time of listening: never while the camera turns, where that would be seen and teach nothing.
class SharpnessWatch {
public:
    static constexpr uint64_t kSettle = 48;   // frames the game's history needs to be its own again (ours has settled by then)
    static constexpr uint64_t kLongest = 300; // frames of listening at most, whatever happens
    static constexpr uint32_t kNeeded = 8;    // frames measured,
    static constexpr uint32_t kMost = 24;     // or more, until they agree
    static constexpr uint64_t kApart = 7;     // apart: no part of a sample pattern of 8, 16 or 32, so all of its positions are seen
    static constexpr uint64_t kSeldom = 21;   // the same while nothing rests
    static constexpr uint32_t kRest = 18;     // measurements a box has to rest before it counts, about 125 frames
    static constexpr uint32_t kIdle = 5;      // pictures in a row that tell nothing though it rests: DLAA has the screen again
    static constexpr uint64_t kWait = 300;    // frames from the end of a try to the next, after a cut; twice as long each time without one
    static constexpr uint32_t kTries = 7;     // so often in all
    static constexpr double kAgree = 0.15;    // between the quarters of what the frames say, and between the pictures a pass writes
    static constexpr uint32_t kBack = 8;      // measurements over which the detail of a rested picture may change
    static constexpr double kDrift = 0.03;    // by this much (log scale) and no more,
    static constexpr double kDriftHeard = 0.04; // and by this much while the pass is listened to

    // Once a frame. `pass`: which temporal pass (0: not known now). `covering`: DLAA's picture goes in or over its place.
    // `doubt` changes whenever a picture was handed over that is not a settled one (sharpen_share.hpp).
    void Frame(uint64_t frame, uint64_t pass, uint64_t doubt, bool covering)
    {
        const bool doubted = doubt != doubt_;
        doubt_ = doubt;
        if (pass && pass != pass_) {
            pass_ = pass;
            Stop();
        }
        if (!pass_) return;
        Learned& l = of(pass_);
        l.used = frame;
        if (listening_) l.last = frame;
        if (listening_ && (!covering || doubted || frame >= began_ + kLongest)) Stop();
        l.armed = l.armed || doubted;
        const bool watch = !listening_ && covering && !l.known && l.tries < kTries && (!l.tries || frame >= l.last + (kWait << (l.armed ? 0 : l.tries - 1)));
        if (watch != watching_ || (watch && doubted)) { forget(); from_ = frame; }
        watching_ = watch;
        if (watching_ && rested_) {
            watching_ = rested_ = false;
            listening_ = changed_ = true;
            began_ = l.last = from_ = frame;
            l.armed = false;
            ++l.tries;
        }
    }
    // DLAA keeps the screen; only the boxes of its own picture are looked at.
    bool Watching() const { return watching_; }
    // The game's pass runs and keeps the screen; DLAA's picture is made and only looked at, without sharpening.
    bool Listening() const { return listening_; }
    // True once after each beginning and each end, whoever brought it about (for the log's line).
    bool Turned()
    {
        const bool turned = said_ != listening_;
        said_ = listening_;
        return turned;
    }
    bool Due(uint64_t frame) const { return (listening_ || (watching_ && !rested_)) && !in_flight_ && frame >= from_; }
    void Sent(uint64_t frame) { in_flight_ = true; sent_ = frame; sent_try_ = try_; from_ = frame + kApart; }
    // It never came back. The game's picture is on the screen while it is listened to: not for long without an answer.
    void Lost()
    {
        const bool counts = in_flight_ && sent_try_ == try_ && listening_;
        in_flight_ = false;
        if (counts && (++idle_ >= kIdle || ++asked_ >= kMost)) Stop();
    }
    // It cannot be listened to in the shape this frame has (a part of the picture, a list that goes on, a later DLSS).
    void Stop()
    {
        listening_ = watching_ = false;
        forget();
    }
    // The boxes are back: our picture, and that which the pass wrote and the screen shows. Where that one is not known, all it wrote:
    // they then have to say the same (one may be its history, another what it shows). True once the strength is known.
    // `doubt`: before our picture was made; `doubt_now`: it may have been the one that raised it.
    bool Answer(uint64_t pass, uint64_t doubt, uint64_t doubt_now, const Boxes& ours, const Boxes* const* made, size_t n)
    {
        const bool asked = in_flight_ && sent_try_ == try_; // else it belongs to a try that is over
        in_flight_ = false;
        if (!asked || pass != pass_ || doubt != doubt_ || doubt_now != doubt || (!listening_ && !watching_)) return false;
        const auto rested = [&] { return std::count_if(rest_.begin(), rest_.end(), [](uint16_t r) { return r >= kRest; }) >= std::ptrdiff_t(kLeastBoxes); };
        if (!before_.ok()) { before_ = ours; return false; }
        uint32_t still = 0;
        Amounts now;
        const bool changed = changed_;
        if (changed) KeepRest(ours, before_, rest_, &now); // that one was sharpened, this one is not
        else still = CountRest(ours, before_, rest_, &now);
        changed_ = false;
        before_ = ours;
        double drift = 0;
        if (watching_) {
            Amounts& back = amounts_[seen_++ % kBack]; // as it was kBack measurements ago
            rested_ = rested() && seen_ > kBack && Drift(back, now, rest_, kRest, kLeastBoxes, drift) && std::fabs(drift) <= kDrift;
            back = now;
            if (still < kLeastBoxes) from_ = sent_ + kSeldom;
            return false;
        }
        if (changed) amounts_[0] = now;
        if (!rested()) { Stop(); return false; } // the picture moves again
        if (sent_ < began_ + kSettle) { idle_ = 0; return false; }
        ++asked_;
        bool told = false;
        for (size_t i = 0; i < n && i < outs_.size(); ++i) {
            if (!made[i]) continue;
            const DetailSums sums = MeasureSharpness(*made[i], ours, &rest_, kRest);
            told = told || std::count_if(sums.begin(), sums.end(), [](const DetailSum& s) { return s.Shows(); }) >= std::ptrdiff_t(kLeastBoxes);
            Out& o = outs_[i];
            std::array<float, kBoxes> each;
            for (uint32_t box = 0; box < kBoxes; ++box) {
                o.all[box].Add(sums[box]);
                each[box] = sums[box].oo > 0 ? float(sums[box].Wanted()) : kNothing;
            }
            o.each.push_back(each);
        }
        idle_ = told ? 0 : idle_ + 1;
        if (idle_ >= kIdle) { Stop(); return false; }
        if (asked_ >= kNeeded && Tell(now)) return true;
        if (listening_ && asked_ >= kMost) Stop();
        return false;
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
    static constexpr float kNothing = -1e9f;
    // Of one picture the pass writes: its boxes added up over the measurements, and what each measurement said in each box.
    struct Out { DetailSums all{}; std::vector<std::array<float, kBoxes>> each; };
    // The measurements so far: true and learned where they agree.
    bool Tell(const Amounts& now)
    {
        const Out* best = nullptr;
        double least = 0, most = 0;
        SharpnessFound found;
        for (const auto& o : outs_) {
            // Added up first and judged then: a picture that shows ours only every other time would else be judged by those times.
            const SharpnessFound f = FitSharpness(BoxesOf(o.all));
            if (!f.ok || o.each.size() < kNeeded) continue;
            least = best ? (std::min)(least, f.game_adds) : f.game_adds;
            most = best ? (std::max)(most, f.game_adds) : f.game_adds;
            if (!best || f.game_adds >= most) { best = &o; found = f; }
        }
        if (!best || most - least > kAgree) return false; // which of them the screen shows is not known
        std::vector<double> adds;
        for (const auto& each : best->each) {
            std::vector<double> said;
            for (uint32_t box = 0; box < kBoxes; ++box) if (each[box] != kNothing && best->all[box].Shows()) said.push_back(double(each[box]));
            if (said.size() >= kLeastBoxes) adds.push_back(pixels::Median(said));
        }
        if (adds.size() < kNeeded) return false;
        const double low = pixels::Median(adds, .25), high = pixels::Median(adds, .75);
        if (high - low > kAgree) return false;
        double drift = 0;
        if (!Drift(amounts_[0], now, rest_, kRest, kLeastBoxes, drift) || std::fabs(drift) > kDriftHeard) { Stop(); return false; } // not at rest after all
        last_ = found;
        if (low < 0 || pixels::Median(adds, .49) < kLeastSharper) last_.strength = 0; // not most of the frames say so
        Learned& l = of(pass_);
        l.strength = uint32_t(last_.strength + 0.5);
        l.known = true;
        Stop();
        return true;
    }
    void forget()
    {
        for (auto& o : outs_) { o.all = {}; o.each.clear(); }
        before_ = {};
        rest_.fill(0);
        idle_ = asked_ = seen_ = 0;
        ++try_;
        rested_ = changed_ = false;
    }
    struct Learned { uint64_t pass = 0, used = 0, last = 0; uint32_t strength = 0, tries = 0; bool known = false, armed = false; };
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
    std::array<Learned, 16> learned_{}; // more than a game goes round in: one pushed out is listened to all over again
    std::array<Out, 4> outs_{};
    Boxes before_{}; // our picture as last measured
    Rest rest_{};
    std::array<Amounts, kBack> amounts_{}; // while watching the last ones, while listening the first one
    uint32_t idle_ = 0, asked_ = 0, seen_ = 0;
    uint64_t try_ = 0, sent_try_ = 0;
    SharpnessFound last_{};
    uint64_t pass_ = 0, doubt_ = 0, from_ = 0, began_ = 0, sent_ = 0;
    bool listening_ = false, watching_ = false, rested_ = false, changed_ = false, said_ = false, in_flight_ = false;
};

} // namespace na::taa
