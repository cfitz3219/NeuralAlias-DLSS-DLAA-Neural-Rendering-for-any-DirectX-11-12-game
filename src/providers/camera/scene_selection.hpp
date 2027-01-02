// VARIANT: camera/scene-pair-ranking
// A valid inverse authenticates a transform, not its view. Only ordinary unjittered
// viewport cameras compete here. Keep the observations independent of the winner.
#pragma once
#include "providers/camera/camera_tracker.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace na::camera::scene {

inline double AspectError(const Matrix& vp, uint32_t width, uint32_t height)
{
    VpGeometry lens{};
    if (!width || !height || !DecomposeViewProjection(vp, lens) || !(lens.sx > 0)) return 1.;
    return std::abs((lens.sy / lens.sx) * height / width - 1.);
}

inline bool Fits(const Matrix& vp, uint32_t width, uint32_t height)
{
    // Allow dynamic resolution, alignment and a modest crop. A square shadow
    // camera on a widescreen scene is outside even this generous bound.
    return !width || !height || AspectError(vp, width, height) <= .10;
}

// Two-scale optical agreement plus the local depth plane in device coordinates.
// dx,dy are derivatives per raster pixel. A negative depth means no geometry.
struct Site { float x, y, z, dx, dy, spread; };
using Grid = std::array<Site, 40>;
static_assert(sizeof(Grid) == 40 * 24, "still_regions output");
struct Evidence {
    uint64_t source = 0, frame = 0, previous = 0;
    uint32_t width = 0, height = 0;
    Grid sites{};
};

// The producer runs only after the ordinary flow lease retires. No GPU waits.
// Out-of-order completions occupy their own frame slots. A late frame never
// replaces a newer pair from the same stream.
class Pictures {
    std::mutex lock_;
    std::array<Evidence, 4> ring_{};
public:
    void Publish(const Evidence& e) {
        if (!e.source || !e.previous || e.frame != e.previous + 1) return;
        std::lock_guard<std::mutex> guard(lock_);
        auto& entry = ring_[e.frame % ring_.size()];
        if (entry.source != e.source || entry.frame <= e.frame) entry = e;
    }
    bool Latest(uint64_t source, uint64_t frame, uint32_t w, uint32_t h, std::array<Evidence, 3>& out) {
        if (!source || !frame) return false;
        std::lock_guard<std::mutex> guard(lock_);
        uint64_t newest = 0;
        for (const auto& e : ring_)
            if (e.source == source && e.width == w && e.height == h && e.frame < frame &&
                frame - e.frame <= 5 && e.frame > newest) newest = e.frame;
        if (!newest) return false;
        for (size_t i = 0; i < out.size(); ++i) {
            const auto& e = ring_[(newest - i) % ring_.size()];
            if (e.frame != newest - i || e.source != source || e.width != w || e.height != h) break;
            out[i] = e;
        }
        return true;
    }
};
inline Pictures& Retired(bool dx11) {
    static Pictures d11, d12;
    return dx11 ? d11 : d12;
}

struct Grade {
    unsigned seen = 0, matched = 0, stable = 0, contradicted = 0, geometry = 0, consistent = 0;
    unsigned quadrants = 0, stable_quadrants = 0, covered = 0;
    double sum_x = 0, sum_y = 0, expansion = 0, rotation = 0;
    bool Broad() const { return seen >= 20 && quadrants == 15; }
    bool Still() const {
        // Average the inliers, not their lengths. Random subpixel noise
        // cancels; coherent translation, zoom or roll disqualifies the vote.
        return Broad() && stable >= 20 && stable_quadrants == 15 && stable * 3 >= seen * 2 &&
               std::hypot(sum_x,sum_y) < .060 * stable && std::hypot(expansion,rotation) < .045 * stable;
    }
    bool Refutes() const { return Still() && contradicted * 3 > stable * 2; }
};

// `off_x`, `off_y`: pixels taken off the motion the two poses give (Compare).
inline Grade CompareAt(const Matrix& m, double off_x, double off_y, const Evidence& e, const Evidence& before)
{
    Grade g;
    for (unsigned i = 0; i < e.sites.size(); ++i) {
        const auto& s = e.sites[i];
        if (!(s.z > 0 && s.z < 1 && std::isfinite(s.x) && std::isfinite(s.y))) continue;
        const double x = .94 * (2. * (i % 8 + .5) / 8 - 1);
        const double y = .86 * (1 - 2. * (i / 8 + .5) / 5);
        const auto at = [&](unsigned j) { return x*m[j] + y*m[4+j] + s.z*m[8+j] + m[12+j]; };
        const double w = at(3);
        if (!(w > 1e-8)) continue;
        const double u = (at(0)/w - x) * .5 * e.width - off_x, v = (y - at(1)/w) * .5 * e.height - off_y;
        const double err = std::hypot(u-s.x, v-s.y);
        if (!std::isfinite(err)) continue;
        ++g.seen;
        const unsigned quadrant = 1u << ((i%8 >= 4 ? 1 : 0) + (i/8 >= 2 ? 2 : 0));
        g.quadrants |= quadrant;
        const double speed = std::hypot(s.x, s.y);
        if (err <= .12 + .08*speed) { ++g.matched; g.covered |= quadrant; }
        // Depth reprojection is useful only within the smooth neighbourhood
        // actually sampled. Disocclusions and movers cannot veto the camera.
        const auto& old = before.sites[i];
        if (before.frame != e.previous || !(old.z > 0 && old.z < 1) || speed > 3.) continue;
        const double tol = 2e-6 + .012 * (std::min)(s.z, 1.f - s.z);
        if (!(old.spread <= tol && s.spread <= tol)) continue;
        ++g.geometry;
        // The depth picture carries the game's own shift: its plane is read at the poses' own motion too.
        const auto plane = [&](double x_px, double y_px) { return std::abs(at(2)/w - (old.z + x_px*old.dx + y_px*old.dy)) <= tol; };
        if (std::hypot(u,v) <= 4. && (plane(u, v) || plane(u + off_x, v + off_y))) ++g.consistent;
        if (speed < .18 && std::abs(old.z-s.z) <= tol) {
            ++g.stable;
            g.stable_quadrants |= quadrant;
            g.sum_x += s.x;
            g.sum_y += s.y;
            const double radius = std::hypot(x,y);
            g.expansion += (x*s.x - y*s.y) / radius;
            g.rotation += (x*s.y + y*s.x) / radius;
            if (err > .20) ++g.contradicted;
        }
    }
    return g;
}

inline Grade Compare(const Matrix& current, const Matrix& previous, const Evidence& e, const Evidence& before)
{
    Matrix inv{};
    if (!Invert(current, inv) || !e.width || !e.height) return {};
    const Matrix m = ComposeReprojectionRow(TransposeMatrix(inv), TransposeMatrix(previous));
    const Grade plain = CompareAt(m, 0, 0, e, before);
    // A game with temporal anti-aliasing of its own shifts its projection by a part of a pixel on every picture. Where the
    // pictures were compared with that shift taken out, it has to come out of the poses too, or the right camera of a view
    // that stands still is refuted by its own shift. Either way of comparing is fair to every candidate.
    VpGeometry a{}, b{};
    if (!DecomposeViewProjection(current, a) || !DecomposeViewProjection(previous, b)) return plain;
    const double x = (b.dx - a.dx) * .5 * e.width, y = (a.dy - b.dy) * .5 * e.height, shift = std::hypot(x, y);
    if (!(shift > .02 && shift < 2.)) return plain;
    const Grade level = CompareAt(m, x, y, e, before);
    return level.matched > plain.matched ? level : plain;
}

// With the levels off the pictures speak in turns: twelve pictures of every 64 are measured for the choice, and all of them
// while the camera in use stands refuted. Each turn costs the graphics card a few hundredths of a millisecond a picture and,
// where the candidates have to be read from the game's lists, its own thread a short search.
inline bool LookNow(uint64_t frame, bool withheld) { return withheld || frame % 64 < 12; }

struct Key {
    uint64_t slot = 0, start = 0, count = 0, offset = 0;
    bool operator==(const Key& k) const {
        return slot == k.slot && start == k.start && count == k.count && offset == k.offset;
    }
};
struct Choice {
    Key key{};
    Matrix vp{};
    uint32_t draws = 0;
    bool incumbent = false;
};
struct Decision { unsigned index = 0; bool withhold = false; unsigned sites = 0; };

// The host serializes selection. Match the exact two poses a retired pair saw,
// never today's pose against last week's screen. Ambiguous bindings abstain.
class Selector {
    struct Snapshot {
        uint64_t frame = 0;
        unsigned count = 0;
        std::array<Choice, 4> entries{};
        const Matrix* Find(const Key& key, uint64_t id) const {
            if (!id || frame != id) return nullptr;
            const Matrix* found = nullptr;
            for (unsigned i = 0; i < count; ++i) if (key == entries[i].key) {
                if (found) return nullptr;
                found = &entries[i].vp;
            }
            return found;
        }
    };
    std::array<Snapshot, 10> history_{};
    uint64_t source_ = 0, latest_ = 0;
    uint32_t width_ = 0, height_ = 0;
    Key doubted_{};        // the camera the pictures refuted last ...
    bool doubt_ = false;   // ... and have not agreed with since
    const Matrix* Pose(const Key& key, uint64_t id) const {
        return history_[id % history_.size()].Find(key, id);
    }
public:
    Decision Pick(Pictures& pictures, uint64_t source, uint64_t frame, uint32_t w, uint32_t h,
                  const Choice* choices, unsigned count) {
        // A picture without a camera (a menu, one lost frame) ends nothing: every pose is looked up by its own frame.
        if (source != source_ || w != width_ || h != height_ || frame < latest_) {
            for (auto& s : history_) s.frame = 0;
            source_ = source; width_ = w; height_ = h;
            doubt_ = false;
        }
        latest_ = frame;
        auto& now = history_[frame % history_.size()];
        now.frame = frame;
        now.count = (std::min)(count, 4u);
        uint32_t most = 1;
        for (unsigned i = 0; i < now.count; ++i) {
            now.entries[i] = choices[i];
            most = (std::max)(most, choices[i].draws);
        }
        std::array<Evidence, 3> samples{};
        const bool have = pictures.Latest(source, frame, w, h, samples);
        unsigned incumbent = 0;
        for (unsigned i = 0; i < now.count; ++i) if (choices[i].incumbent) { incumbent = i; break; }
        double best = -1.;
        // A still view refutes a wrong camera and a moving one does not: without a memory the wrong camera came back with the
        // first step. It is believed again once the pictures agree with it while the view moves.
        Decision result{incumbent, now.count && doubt_ && choices[incumbent].key == doubted_, 0};
        for (unsigned i = 0; i < now.count; ++i) {
            const auto& c = choices[i];
            Grade votes[2]{};
            if (have && Pose(c.key, frame)) for (unsigned j = 0; j < 2; ++j) {
                const auto& e = samples[j];
                const auto* a = Pose(c.key, e.frame);
                const auto* b = Pose(c.key, e.previous);
                if (a && b) votes[j] = Compare(*a, *b, e, samples[j+1]);
            }
            const auto& g = votes[0];
            if (i == incumbent) result.sites = g.seen;
            if (!g.Broad() || !votes[1].Broad()) continue;
            if (g.Refutes() && votes[1].Refutes()) {
                if (i == incumbent) {
                    doubted_ = c.key;
                    doubt_ = true;
                    if (result.index == incumbent) result.withhold = true;
                }
                continue;
            }
            if (i == incumbent && doubt_ && c.key == doubted_) {
                if (g.Still() || votes[1].Still() || g.matched*2 < g.seen || votes[1].matched*2 < votes[1].seen) continue;
                doubt_ = false;
            }
            // Stillness can disprove a moving view. It cannot establish
            // that a different, stationary transform tracks the world.
            if (i != incumbent && (g.Still() || votes[1].Still() ||
                g.matched*2 < g.seen || votes[1].matched*2 < votes[1].seen)) continue;
            const unsigned n = g.seen + votes[1].seen;
            const unsigned z = g.geometry + votes[1].geometry;
            const double agreement = double(g.matched + votes[1].matched) / n;
            const double depth = z >= 20 ? double(g.consistent + votes[1].consistent)/z : .5;
            unsigned regions = 0;
            for (unsigned mask = g.covered & votes[1].covered; mask; mask >>= 1) regions += mask & 1;
            const double coverage = .75 * regions/4. + .25 * double(c.draws)/most;
            const double lens = 1. - (std::min)(1., AspectError(c.vp, w, h)*10.);
            const double score = .40*agreement + .25*depth + .20*coverage + .10*lens + .05*(i == incumbent);
            if (score > best) { best = score; result = {i, false, g.seen}; }
        }
        return result;
    }
};

} // namespace na::camera::scene
