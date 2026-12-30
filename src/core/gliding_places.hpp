#pragma once
// VARIANT: overlays/places-glide. Many games put what belongs to a place in the scene (names, markers, badges, figures) on
// whole units of their interface: whole pixels, or 1.5 pixels at an interface scale of 1.5. The scene under it glides, and
// each piece hops to its next unit at its own moment, so that they jump about while the scene slows down.
//
// Nothing is known of the game here but where each piece was put, draw by draw. All pieces that belong to the scene follow
// one shared motion. Each is off by up to half a unit and each by another amount, so together they tell that motion far
// finer than any one of them. A piece is then drawn where the shared motion carried it, never further than half a unit from
// where the game put it. What does not follow the shared motion (a bar at the screen's edge, a window, the mouse) is left
// alone, and so is a game whose places are not on such units. When the scene rests, every piece goes back, slowly, to
// exactly where the game put it.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace neural_alias {

class GlidingPlaces {
public:
    struct Shift { float x = 0, y = 0; bool on = false; };
    struct Report {
        uint32_t pieces = 0, matched = 0, pinned = 0, hopped = 0, shifted = 0;
        float unit = 0, speed = 0, largest = 0; // pixels
        bool locked = false, resting = true;
    };

    // Whether this picture's draws are to be told at all. A resting scene is looked at in every fourth picture.
    bool Watching() const { return !sleep_ && (!idle_ || (frame_ & 3) == 0); }

    // The next piece in drawing order: a name for what it draws (the same thing has the same one from picture to picture,
    // and several things may share it) and the place it was put, in pixels. Returns how far to move it.
    Shift Place(uint64_t key, float px, float py)
    {
        if (!Watching() || now_.size() >= kMost || !std::isfinite(px) || !std::isfinite(py)) return {};
        Piece p;
        p.key = key; p.px = px; p.py = py; p.x = p.from_x = px; p.y = p.from_y = py;
        if (const int at = Find(key, px, py); at >= 0) {
            Piece& o = was_[size_t(at)];
            o.used = true;
            Follow(p, o);
        } else Join(p);
        now_.push_back(p);
        Shift s;
        if (p.pinned && unit_ > 0) {
            s.x = Clamp((p.x - p.px) * p.weight); s.y = Clamp((p.y - p.py) * p.weight);
            s.on = std::fabs(s.x) > .01f || std::fabs(s.y) > .01f;
        }
        if (s.on) { ++report_.shifted; report_.largest = std::max({report_.largest, std::fabs(s.x), std::fabs(s.y)}); }
        return s;
    }

    // The picture is complete. `width`, `height`: of the picture the pieces are drawn onto.
    void EndFrame(float width, float height)
    {
        ++frame_;
        if (sleep_) { --sleep_; return; }
        if (width != w_ || height != h_) { const uint32_t f = frame_; *this = GlidingPlaces{}; frame_ = f; w_ = width; h_ = height; return; }
        if (idle_ && ((frame_ - 1) & 3)) return;
        LearnUnit();
        if (sleep_) return;
        uint32_t pinned = 0;
        for (const auto& p : now_) pinned += p.pinned;
        if (locked_ && last_.pinned >= 4 && (inside_ < outside_ || matched_ * 3 < now_.size())) { locked_ = false; for (auto& p : now_) Forget(p); }
        if ((!locked_ || pinned < 8) && hopped_ >= 4) Lock();
        quiet_ = hopped_ ? 0 : quiet_ + 1;
        if (quiet_ >= kQuiet) { s_ = {}; locked_ = false; }
        bool back = true;
        for (const auto& p : now_) back = back && !p.pinned;
        idle_ = quiet_ > kQuiet && back;
        report_.pieces = uint32_t(now_.size()); report_.matched = matched_; report_.pinned = pinned; report_.hopped = hopped_;
        report_.unit = unit_; report_.locked = locked_; report_.resting = quiet_ >= kQuiet;
        report_.speed = std::hypot(s_[0], s_[3]);
        last_ = report_;
        report_ = {};
        was_.swap(now_);
        now_.clear();
        index_.clear();
        for (size_t i = was_.size(); i-- > 0;) { // the first of a name heads its chain
            was_[i].used = false;
            auto [it, fresh] = index_.try_emplace(was_[i].key, int(i));
            was_[i].next = fresh ? -1 : it->second;
            it->second = int(i);
        }
        matched_ = hopped_ = inside_ = outside_ = fed_ = 0;
        hops_.clear();
        // The next picture is expected to move as this one did, and to differ the more, the faster it goes.
        const float q = std::clamp(.02f + .01f * report_speed(), .02f, .5f);
        for (int i = 0; i < 8; ++i) cov_[i][i] += q;
    }

    const Report& Last() const { return last_; }
    void Reset() { *this = GlidingPlaces{}; }
    // Pictures left before it looks again, after its places were found to glide by themselves; and how often that was.
    uint32_t Asleep() const { return sleep_; }
    uint32_t Naps() const { return nothing_; }

private:
    static constexpr size_t kMost = 4096;
    static constexpr uint32_t kQuiet = 12, kFeed = 200, kSamples = 192;
    using Vec = std::array<float, 8>;
    struct Piece {
        uint64_t key = 0;
        float px = 0, py = 0;      // where the game put it
        float x = 0, y = 0;        // where the shared motion has it
        float travel = 0;          // how far the shared motion carried it since it last disagreed
        float from_x = 0, from_y = 0; // where the game had it then
        float weight = 0;
        uint32_t hops_x = 0, hops_y = 0; // one bit for each of the last pictures: it hopped
        uint16_t agreed = 0, strikes = 0;
        bool pinned = false, used = false;
        int next = -1;
    };

    float report_speed() const { return std::hypot(s_[0], s_[3]); }
    float Half() const { return unit_ * .5f; }
    float Clamp(float v) const { return std::clamp(v, -Half(), Half()); }
    static void Forget(Piece& p) { p.pinned = false; p.weight = 0; p.travel = 0; p.agreed = p.strikes = 0; p.x = p.from_x = p.px; p.y = p.from_y = p.py; }

    // The shared motion at a place: a camera's motion over a surface, to the second order.
    void Rows(float x, float y, Vec& a, Vec& b) const
    {
        const float s = std::max(1.f, w_ * .5f), u = (x - w_ * .5f) / s, v = (y - h_ * .5f) / s;
        a = {1, u, v, 0, 0, 0, u * u, u * v};
        b = {0, 0, 0, 1, u, v, u * v, v * v};
    }
    static float Dot(const Vec& a, const Vec& b) { float s = 0; for (int i = 0; i < 8; ++i) s += a[i] * b[i]; return s; }
    void Motion(float x, float y, float& dx, float& dy) const { Vec a, b; Rows(x, y, a, b); dx = Dot(a, s_); dy = Dot(b, s_); }

    int Find(uint64_t key, float px, float py)
    {
        const auto it = index_.find(key);
        if (it == index_.end()) return -1;
        while (it->second >= 0 && was_[size_t(it->second)].used) it->second = was_[size_t(it->second)].next;
        if (it->second < 0) return -1;
        int best = -1, first = -1;
        float least = 1e30f;
        for (int i = it->second, seen = 0; i >= 0 && seen < 64; i = was_[size_t(i)].next, ++seen) {
            const Piece& o = was_[size_t(i)];
            if (o.used) continue;
            if (first < 0) first = i;
            float dx, dy;
            Motion(o.x, o.y, dx, dy);
            const float stay = std::hypot(px - o.px, py - o.py);
            const float go = locked_ ? std::hypot(px - o.x - dx, py - o.y - dy) : stay;
            const float d = o.pinned ? go : std::min(stay, go);
            if (d < least) { least = d; best = i; }
            if (d < .01f) break;
        }
        const bool sure = locked_ && last_.pinned >= 8; // of how the scene moves
        if (least < .01f || (sure && least <= 3.f + 2.f * unit_ + .1f * report_speed())) return best;
        if (sure) return -1;
        // Not known yet: things drawn in the same order are taken for the same.
        const float hop = first < 0 ? 1e30f : std::hypot(px - was_[size_t(first)].px, py - was_[size_t(first)].py);
        return hop < (was_[size_t(it->second)].next < 0 ? 200.f : 80.f) ? first : -1;
    }

    void Follow(Piece& p, const Piece& o)
    {
        ++matched_;
        const float mx = p.px - o.px, my = p.py - o.py;
        const bool hx = std::fabs(mx) > .02f, hy = std::fabs(my) > .02f;
        p.hops_x = o.hops_x << 1 | uint32_t(hx); p.hops_y = o.hops_y << 1 | uint32_t(hy);
        p.pinned = o.pinned; p.weight = o.weight; p.travel = o.travel; p.agreed = o.agreed; p.strikes = o.strikes; p.from_x = o.from_x; p.from_y = o.from_y;
        if ((hx || hy) && std::fabs(mx) < 200 && std::fabs(my) < 200) {
            ++hopped_;
            if (hops_.size() < 512) hops_.push_back({o.px, o.py, mx, my});
            for (const float m : {mx, my}) if (std::fabs(m) > .02f && std::fabs(m) < 14.f && samples_.size() < kSamples) samples_.push_back(std::fabs(m));
        }
        if (quiet_ >= kQuiet) { // the scene rests: back to the game's own place, a little in every picture
            const auto home = [](float at, float to) { return at + std::clamp(to - at, -.04f, .04f); };
            p.x = home(o.x, p.px); p.y = home(o.y, p.py);
            if (p.x == p.px && p.y == p.py) Forget(p);
            return;
        }
        if (!locked_ || unit_ <= 0) { Forget(p); return; }
        Vec a, b;
        Rows(o.x, o.y, a, b);
        const float half = Half();
        // Each piece that belongs to the scene makes the shared motion a little surer. Before any is known to, all that hop do.
        if ((p.pinned || (last_.pinned < 8 && (hx || hy))) && fed_ < kFeed) {
            const float before_x = p.px - o.x - Dot(a, s_), before_y = p.py - o.y - Dot(b, s_);
            const float loose = half + 1.f + (p.pinned ? .1f : .35f) * report_speed();
            if (std::fabs(before_x) < loose && std::fabs(before_y) < loose) { Learn(a, before_x); Learn(b, p.py - o.y - Dot(b, s_)); ++fed_; }
        }
        const float dx = Dot(a, s_), dy = Dot(b, s_);
        const float x = o.x + dx, y = o.y + dy;
        const float off = std::max(std::fabs(x - p.px), std::fabs(y - p.py));
        const float bear = half + (p.pinned ? .8f : .4f) + .05f * std::hypot(dx, dy);
        if (off > bear) {
            outside_ += p.pinned;
            if (!p.pinned || ++p.strikes >= 3) { Forget(p); return; } // one odd picture is forgiven
        } else { inside_ += p.pinned; p.strikes = 0; }
        p.x = std::clamp(x, p.px - half, p.px + half); p.y = std::clamp(y, p.py - half, p.py + half);
        p.travel += std::hypot(dx, dy);
        p.agreed = uint16_t(std::min(p.agreed + 1, 1000));
        if (!p.pinned && p.agreed >= 3 && p.travel >= 2.5f * unit_ && std::hypot(p.px - p.from_x, p.py - p.from_y) >= 1.9f * unit_) p.pinned = true;
        if (p.pinned) p.weight = std::min(1.f, p.weight + .2f);
        Together(p);
    }

    // The parts of one thing (a badge, its frame, its figure) hop in the same pictures: they are moved alike.
    void Together(Piece& p) const
    {
        const auto several = [](uint32_t v) { v &= 0xFFFF; return v & (v - 1); };
        if (!p.pinned || !(several(p.hops_x) || several(p.hops_y))) return;
        for (size_t i = now_.size(), n = 0; i-- > 0 && n < 12; ++n) {
            const Piece& o = now_[i];
            if (!o.pinned || ((o.hops_x ^ p.hops_x) & 0xFFFF) || ((o.hops_y ^ p.hops_y) & 0xFFFF) || std::hypot(o.px - p.px, o.py - p.py) > 96.f) continue;
            const float sx = o.x - o.px, sy = o.y - o.py;
            if (std::fabs(p.x - p.px - sx) > .4f || std::fabs(p.y - p.py - sy) > .4f) continue;
            p.x = p.px + sx; p.y = p.py + sy; p.weight = o.weight;
            return;
        }
    }

    // Seen for the first time: drawn beside a part that belongs to the scene it is taken for a part of the same thing.
    void Join(Piece& p) const
    {
        if (!locked_) return;
        const Piece* best = nullptr;
        float least = 48.f;
        for (size_t i = now_.size(), n = 0; i-- > 0 && n < 8; ++n) {
            const Piece& o = now_[i];
            const float d = std::hypot(o.px - p.px, o.py - p.py);
            if (o.pinned && d < least) { least = d; best = &o; }
        }
        if (!best) return;
        p.x = p.px + best->x - best->px; p.y = p.py + best->y - best->py;
        p.pinned = true; p.weight = best->weight; p.hops_x = best->hops_x; p.hops_y = best->hops_y;
    }

    // One more number about the shared motion (a recursive least-squares step); a place is off by its share of a unit.
    void Learn(const Vec& h, float error)
    {
        Vec k{};
        float s = .18f * unit_ * unit_;
        for (int i = 0; i < 8; ++i) { for (int j = 0; j < 8; ++j) k[i] += cov_[i][j] * h[j]; s += h[i] * k[i]; }
        for (int i = 0; i < 8; ++i) s_[i] += k[i] / s * error;
        for (int i = 0; i < 8; ++i) for (int j = 0; j < 8; ++j) cov_[i][j] -= k[i] * k[j] / s;
    }

    // The scene starts to move: the motion most of the moving pieces agree on.
    void Lock()
    {
        if (unit_ <= 0 || hops_.size() < 4) return;
        std::vector<float> mx, my;
        for (const auto& h : hops_) { mx.push_back(h[2]); my.push_back(h[3]); }
        const auto middle = [](std::vector<float>& v) { std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
        Vec best{};
        best[0] = middle(mx); best[3] = middle(my);
        float width = 12.f + unit_; // how far from the present answer a piece may be to count
        size_t in = 0;
        for (int round = 0; round < 6; ++round, width = std::max(width * .55f, unit_ * 1.1f)) {
            s_ = best;
            for (int i = 0; i < 8; ++i) for (int j = 0; j < 8; ++j) cov_[i][j] = i == j ? 100.f : 0.f;
            const Vec from = s_;
            in = 0;
            for (const auto& h : hops_) {
                Vec a, b;
                Rows(h[0], h[1], a, b);
                if (std::fabs(h[2] - Dot(a, from)) > width || std::fabs(h[3] - Dot(b, from)) > width) continue;
                ++in;
                Learn(a, h[2] - Dot(a, s_)); Learn(b, h[3] - Dot(b, s_));
            }
            best = s_;
        }
        locked_ = in >= 4 && in * 10 >= hops_.size() * 6;
        if (!locked_) s_ = {};
    }

    // The unit the places are on: the largest one of which nearly every hop is a whole multiple.
    void LearnUnit()
    {
        if (samples_.size() < (unit_ > 0 ? kSamples : 48)) return;
        const auto fits = [&](float u, float slack) { size_t n = 0; for (const float s : samples_) { const float k = std::round(s / u); n += k >= 1 && std::fabs(s - k * u) < slack; } return float(n) / float(samples_.size()); };
        if (unit_ > 0 && fits(unit_, .03f) >= .8f) { samples_.clear(); return; }
        float found = 0;
        for (float u = 4.f; u >= .98f && found == 0; u -= .005f) if (fits(u, .04f) >= .9f) found = u;
        if (found > 0) { // finer: the least squares over the multiples
            for (int k = 0; k < 3; ++k) { float a = 0, b = 0; for (const float s : samples_) { const float m = std::round(s / found); if (std::fabs(s - m * found) < .05f) { a += s * m; b += m * m; } } if (b > 0) found = a / b; }
            if (fits(found, .02f) < .85f) found = 0;
        }
        if (found > 0) { unit_ = found; nothing_ = 0; samples_.clear(); return; }
        if (samples_.size() < kSamples) return; // more hops first
        // These places glide by themselves. Asked again later, less and less often: soon at first, since a window that
        // slides open over a resting scene looks the same.
        const uint32_t n = std::min(nothing_ + 1, 9u), f = frame_;
        const float w = w_, h = h_;
        *this = GlidingPlaces{};
        frame_ = f; w_ = w; h_ = h; nothing_ = n; sleep_ = 30u << n;
    }

    std::vector<Piece> was_, now_;
    std::unordered_map<uint64_t, int> index_;
    std::vector<std::array<float, 4>> hops_; // place, hop
    std::vector<float> samples_;
    Vec s_{};                                // the shared motion of one picture
    std::array<Vec, 8> cov_{};
    float w_ = 0, h_ = 0, unit_ = 0;
    uint32_t frame_ = 0, sleep_ = 0, nothing_ = 0, quiet_ = 0, matched_ = 0, hopped_ = 0, inside_ = 0, outside_ = 0, fed_ = 0;
    bool locked_ = false, idle_ = false;
    Report report_, last_;
};

} // namespace neural_alias
