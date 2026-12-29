// How sharp a game's own temporal anti-aliasing makes its picture, so that DLAA's picture in its place is as sharp.
//
// Many games sharpen inside their TAA pass. DLAA's picture takes the place of what that pass writes, and without the
// same sharpening it looks softer than the game did, although nothing in it is wrong (measured in a DX11 game: 1.2 to
// 1.4 times DLAA's fine detail on still parts, rising toward the finest).
//
// Where the pass still runs and keeps a history of its own (Way::Cover), its picture and ours are compared on the same
// frame. Where its history is OUR picture of the frame before, its picture already holds our sharpening: following it
// would sharpen what was sharpened, more on every frame. There its picture is compared with that history instead: what
// it has more is what the pass adds in one go, however sharp ours was. A pass that is left out (Way::StandIn) runs on
// the few frames that are measured.
//
// Pure CPU logic: the API layers copy the boxes (temporal_aa_pictures.hpp) and hand them over here.
#pragma once
#include "temporal_aa_pictures.hpp"

namespace na::taa {

struct DetailRatio {
    bool ok = false;
    double log_ratio = 0; // of a's fine detail to b's, the middle box
    uint32_t boxes = 0;   // that show the same thing, with something fine in it
};
// Fine detail: what a 3 x 3 average takes away, on a log scale of brightness. Only boxes where both pictures show the
// same detail count: what moved, noise and flat areas say nothing about sharpness.
inline DetailRatio CompareDetail(const Boxes& a, const Boxes& b)
{
    DetailRatio out;
    if (!a.ok() || !b.ok() || a.w != b.w || a.h != b.h) return out;
    constexpr int N = int(kBoxSize);
    double level = 0;
    for (const float v : a.rgb) level += std::fabs(double(v));
    level = level / double(a.rgb.size()) * 0.1 + 1e-6;
    const auto fill = [&](const Boxes& p, uint32_t box, double detail[N][N]) { // returns the box's mean
        double y[N][N], mean = 0;
        for (int j = 0; j < N; ++j)
            for (int i = 0; i < N; ++i) {
                const float* c = p.at(box, uint32_t(i), uint32_t(j));
                y[j][i] = std::log((std::max)(0.0, 0.2126 * double(c[0]) + 0.7152 * double(c[1]) + 0.0722 * double(c[2])) + level);
                mean += y[j][i] / double(N * N);
            }
        for (int j = 1; j < N - 1; ++j)
            for (int i = 1; i < N - 1; ++i) {
                double blur = 0;
                for (int v = -1; v <= 1; ++v)
                    for (int u = -1; u <= 1; ++u) blur += y[j + v][i + u] * (v ? 1.0 : 2.0) * (u ? 1.0 : 2.0) / 16.0;
                detail[j][i] = y[j][i] - blur;
            }
        return mean;
    };
    std::vector<double> ratios;
    for (uint32_t box = 0; box < kBoxes; ++box) {
        double da[N][N], db[N][N];
        const double ma = fill(a, box, da), mb = fill(b, box, db);
        if (std::fabs(ma - mb) > 0.1) continue;
        double aa = 0, bb = 0, ab = 0;
        for (int j = 1; j < N - 1; ++j)
            for (int i = 1; i < N - 1; ++i) {
                aa += da[j][i] * da[j][i];
                bb += db[j][i] * db[j][i];
                ab += da[j][i] * db[j][i];
            }
        constexpr double kFlat = 0.012 * 0.012 * (N - 2) * (N - 2); // above what the packed colour formats round away
        if (aa < kFlat || bb < kFlat || ab < 0.75 * std::sqrt(aa * bb)) continue;
        ratios.push_back(0.5 * std::log(aa / bb));
    }
    out.boxes = uint32_t(ratios.size());
    if (out.boxes < 8) return out;
    out.log_ratio = pixels::Median(ratios);
    out.ok = true;
    return out;
}

// A pass may write its history and a sharpened picture to show: the sharpest of them, beside the same picture. `n`: none
// of them can be compared.
inline size_t Sharpest(const Boxes& beside, const Boxes* const* made, size_t n)
{
    size_t best = n;
    double most = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!made[i]) continue;
        const DetailRatio r = CompareDetail(*made[i], beside);
        if (r.ok && (best == n || r.log_ratio > most)) { best = i; most = r.log_ratio; }
    }
    return best;
}

// What our sharpener adds to the fine detail at a strength (0..150), as a log ratio: its own arithmetic run on test
// pictures. Pictures differ by a common factor, which SharpnessMatch learns.
inline double SharpenerAdds(double strength)
{
    constexpr double at[] = {0, 10, 20, 30, 45, 60, 74, 90, 110, 130, 150};
    constexpr double adds[] = {0, .09, .17, .243, .35, .447, .535, .86, 1.03, 1.13, 1.21};
    for (size_t i = 1; i < sizeof at / sizeof at[0]; ++i)
        if (strength <= at[i]) return adds[i - 1] + (adds[i] - adds[i - 1]) * (std::max)(0.0, strength - at[i - 1]) / (at[i] - at[i - 1]);
    return adds[sizeof at / sizeof at[0] - 1];
}

// The strength our sharpener needs to match the game's own picture (Base). The player's slider comes on top.
class SharpnessMatch {
public:
    static constexpr uint32_t kMost = 74;      // the sharpener's standard position: above it, it is an effect
    static constexpr uint32_t kSamples = 16, kLearned = 12, kNeeded = 3;
    static constexpr uint32_t kSoon = 6, kLater = 120; // frames between two measurements, and once it is known
    static constexpr uint64_t kForgotten = 64; // frames after which a game's history holds nothing of ours any more

    bool Wants(uint64_t frame) const { return !in_flight_ && frame >= next_; }
    void Sent(uint64_t frame) { in_flight_ = true; next_ = frame + (settled_ ? kLater : kSoon); }
    void Lost() { in_flight_ = false; }

    // Our picture went into this picture of the game on `frame`.
    void Covered(uint64_t id, uint64_t frame)
    {
        if (!id) return;
        Ours* to = &ours_[0];
        for (auto& o : ours_) {
            if (o.id == id) { to = &o; break; }
            if (o.frame < to->frame) to = &o;
        }
        *to = {id, frame};
    }
    // The pass reads this picture, and it holds ours.
    bool HoldsOurs(uint64_t id, uint64_t frame) const
    {
        return id && std::any_of(std::begin(ours_), std::end(ours_), [&](const Ours& o) { return o.id == id && frame < o.frame + kForgotten; });
    }

    // Both pictures of one frame: the one the game's pass made from its own history, and ours at `strength`.
    bool AddCovered(const Boxes& game, const Boxes& ours, uint32_t strength)
    {
        Lost();
        return add(CompareDetail(ours, game), SharpenerAdds(strength), false);
    }
    // Our finished picture as the game's pass got it (its history), and what the pass made of it.
    bool AddPass(const Boxes& given, const Boxes& made) { return add(CompareDetail(given, made), 0, true); }

    // Once a frame: the strength goes to the wanted one in small steps, never as a jump in the picture.
    void Tick() { if (base_ != target_) base_ += base_ < target_ ? 1 : -1; }
    uint32_t Base() const { return uint32_t(base_); }
    uint32_t Target() const { return uint32_t(target_); }
    bool Settled() const { return settled_; }
    uint32_t samples() const { return count_; }
    double game_adds() const { return game_adds_; } // the game's sharpening, as a log ratio
    double response() const { return response_; }
    const DetailRatio& last() const { return last_; }
    // The pictures were made anew (another size or level): measured again, from where it stands.
    void Restart()
    {
        count_ = at_ = 0;
        settled_ = in_flight_ = false;
        next_ = 0;
        std::fill(std::begin(ours_), std::end(ours_), Ours{});
    }

private:
    struct Ours { uint64_t id = 0, frame = 0; };
    struct Sample { double adds = 0, ratio = 0; bool pass = false; };
    // True when the wanted strength changed.
    bool add(const DetailRatio& r, double adds, bool pass)
    {
        last_ = r;
        if (!r.ok) return false;
        samples_[at_] = {adds, r.log_ratio, pass};
        at_ = (at_ + 1) % kSamples;
        count_ = (std::min)(count_ + 1, kSamples);
        // Measured side by side counts more than what the pass did before: that only where there is nothing better.
        uint32_t direct = 0;
        for (uint32_t i = 0; i < count_; ++i) direct += !samples_[i].pass;
        const bool only_direct = direct >= kNeeded;
        double n = 0, mx = 0, my = 0;
        for (uint32_t i = 0; i < count_; ++i) {
            if (only_direct && samples_[i].pass) continue;
            n += 1; mx += samples_[i].adds; my += samples_[i].ratio;
        }
        if (n < kNeeded) return false;
        mx /= n; my /= n;
        // ratio = response * adds - game_adds. The response is near 1; only measurements at different strengths move it.
        constexpr double kPrior = 0.05 * 0.05 / (0.3 * 0.3);
        double xy = kPrior, xx = kPrior;
        for (uint32_t i = 0; i < count_; ++i) {
            if (only_direct && samples_[i].pass) continue;
            xy += (samples_[i].adds - mx) * (samples_[i].ratio - my);
            xx += (samples_[i].adds - mx) * (samples_[i].adds - mx);
        }
        response_ = (std::min)((std::max)(xy / xx, 0.3), 1.5);
        game_adds_ = response_ * mx - my;
        int want = 0;
        if (game_adds_ >= 0.04) // less is not seen
            while (want < int(kMost) && response_ * SharpenerAdds(want) < game_adds_) ++want;
        const int off = want > target_ ? want - target_ : target_ - want;
        settled_ = count_ >= kLearned && (off < 3 || (settled_ && off < 10));
        if (off < 3 && !(want == 0 && target_)) return false;
        target_ = want;
        return true;
    }
    Ours ours_[16]{};
    Sample samples_[kSamples]{};
    uint32_t count_ = 0, at_ = 0;
    uint64_t next_ = 0;
    int base_ = 0, target_ = 0;
    bool in_flight_ = false, settled_ = false;
    double game_adds_ = 0, response_ = 1;
    DetailRatio last_{};
};

// When a frame is measured and what its pictures say: the same on DX11 and DX12, which only copy the boxes.
class SharpnessWatch {
public:
    static constexpr uint64_t kSettle = 32; // frames after a restart of DLSS's history, or one without DLSS
    enum class History : uint8_t { Own, Ours, Unsure }; // what the pass's history holds

    // Once a frame. `pass`: which temporal pass (0: not known now). `doubt` changes whenever a picture was handed over that
    // is not a settled, sharpened one (sharpen_share.hpp).
    void Frame(uint64_t frame, uint64_t pass, uint64_t doubt)
    {
        if (pass && pass != pass_) {
            match_ = {};
            pass_ = pass;
            from_ = frame + kSettle;
        }
        if (doubt != doubt_) { doubt_ = doubt; from_ = frame + kSettle; }
        match_.Tick();
    }
    bool Due(uint64_t frame) const { return pass_ && frame >= from_ && match_.Wants(frame); }
    // Of the colour pictures the pass reads beside the one it blends: which is its history, when that one holds ours.
    // `copied`: the game copies the pass's output into its history, so that ours gets there without being put there.
    History Look(const uint64_t* ids, size_t n, bool copied, uint64_t frame, size_t& which) const
    {
        for (size_t i = 0; i < n; ++i) if (match_.HoldsOurs(ids[i], frame)) { which = i; return History::Ours; }
        if (!copied) return History::Own;
        which = 0;
        return n == 1 ? History::Ours : History::Unsure;
    }
    void Covered(uint64_t id, uint64_t frame) { match_.Covered(id, frame); }
    void Sent(uint64_t frame) { match_.Sent(frame); }
    void Lost() { match_.Lost(); }
    uint64_t pass() const { return pass_; }
    // The boxes are back. `beside`: our picture, or the history that held it (`history`); `made`: what the pass wrote.
    // True when there is something new for the log: another wanted strength, or it is known now.
    bool Answer(uint64_t pass, uint64_t doubt, bool history, uint32_t strength, const Boxes& beside, const Boxes* const* made, size_t n)
    {
        if (pass != pass_) return false; // asked about another pass: that question is gone
        match_.Lost();
        if (doubt != doubt_) return false;
        const size_t k = Sharpest(beside, made, n);
        if (k == n) return false;
        const bool known = match_.Settled();
        const bool changed = history ? match_.AddPass(beside, *made[k]) : match_.AddCovered(*made[k], beside, strength);
        return changed || known != match_.Settled();
    }
    void Later(uint64_t frame) { from_ = frame + SharpnessMatch::kLater; } // it could not be measured here: not on every frame
    void Restart(uint64_t frame) { match_.Restart(); from_ = frame + kSettle; }
    const SharpnessMatch& match() const { return match_; }

private:
    SharpnessMatch match_;
    uint64_t pass_ = 0, doubt_ = 0, from_ = 0;
};

} // namespace na::taa
