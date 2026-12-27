#pragma once
// Which draw of this picture is which draw of the one before (draw replay, both APIs).
//
// A draw's name is what made it: its programs and how much of what it draws (sig), and its buffers (vb). A name that comes
// once in both pictures is the same draw. One that comes twice in a picture is left out: two objects sharing a mesh would
// swap places when the game draws them in another order.
//
// VARIANT: replay/same-shape-other-material
// The name holds the pixel program too (DX12: the whole pipeline), because that tells a depth pre-pass from the draw after
// it. But a game may draw the same object with another one in the next picture: a fade, a highlight, a variant that takes
// turns with the picture for its own temporal anti-aliasing. Then no draw had a twin and all exact motion was lost. So the
// draws left over on both sides get a second look by their shape (`shape`: the vertex program and all that decides where
// the points land, without the pixel program), under the same rule: only a shape that is left over once on each side.
// What was left out of a picture could have been that draw too, and then the one left over may be another object with the
// same mesh (Kept). Draws left out for the budget or for want of room are not known by name: no second look in or after such
// a picture. Those left out as one of several (core/replay_copies.hpp) are, so only their own shapes get none. Nearly every
// game draws some mesh several times in every picture: until 2026-12-27 that alone kept the second look from ever running.
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace na::replay_match {

struct Twins { uint32_t cur = 0, prev = 0; }; // places in the two lists

// The name of a shape and its buffers, of which several came.
inline uint64_t Crowd(uint64_t shape, uint64_t vb) { return shape ^ (vb * 0x9e3779b97f4a7c15ull); }

// What a picture's list lacks. `whole`: nothing but draws that came several times, and `crowds` names those.
struct Kept {
    bool whole = false;
    std::vector<uint64_t> crowds;
};

// Draws left out so far (counters that only grow), asked once a picture: was any left out since the last time?
class Whole {
public:
    bool Next(uint64_t left_out) { const bool whole = known_ && left_out == seen_; seen_ = left_out; known_ = true; return whole; }
private:
    uint64_t seen_ = 0;
    bool known_ = false;
};

// Record: sig, vb, shape (0: not known), verts, width, height.
template <class Record>
std::vector<Twins> Find(const std::vector<Record>& cur, const std::vector<Record>& prev, uint32_t width, uint32_t height,
                        const Kept& kept, const Kept& kept_before, uint32_t* by_shape = nullptr)
{
    struct Key {
        uint64_t name, vb;
        bool operator==(const Key& o) const { return name == o.name && vb == o.vb; }
    };
    struct Hash {
        size_t operator()(const Key& k) const { return static_cast<size_t>(k.name ^ (k.vb * 0x9e3779b97f4a7c15ull)); }
    };
    constexpr uint32_t kTwice = ~0u, kNone = ~0u;
    using Places = std::unordered_map<Key, uint32_t, Hash>;
    // The place of every name that `name` gives (0: that draw is not asked about), kTwice where more than one draw has it.
    const auto places = [&](const std::vector<Record>& draws, auto name) {
        Places out;
        out.reserve(draws.size());
        for (uint32_t i = 0; i < draws.size(); ++i) {
            const Record& d = draws[i];
            if (d.width != width || d.height != height) continue;
            const uint64_t n = name(i);
            if (!n) continue;
            const auto [it, first] = out.emplace(Key{n, d.vb}, i);
            if (!first) it->second = kTwice;
        }
        return out;
    };
    std::vector<uint32_t> twin(cur.size(), kNone);
    std::vector<bool> taken(prev.size(), false);
    uint32_t found = 0;
    const auto pair_up = [&](const Places& now, const Places& before) {
        uint32_t pairs = 0;
        for (const auto& [key, i] : now) {
            if (i == kTwice) continue;
            const auto p = before.find(key);
            if (p == before.end() || p->second == kTwice || prev[p->second].verts != cur[i].verts) continue;
            twin[i] = p->second;
            taken[p->second] = true;
            ++pairs;
        }
        found += pairs;
        return pairs;
    };
    // (A name of 0 is a hash that happens to be 0: it is asked about as 1.)
    const auto now = places(cur, [&](uint32_t i) { return cur[i].sig ? cur[i].sig : 1; });
    const auto before = places(prev, [&](uint32_t i) { return prev[i].sig ? prev[i].sig : 1; });
    pair_up(now, before);
    // Left over: a draw whose name came once and found nothing. One of several with the same name stays out for good.
    uint32_t left = 0;
    const auto shape_now = [&](uint32_t i) -> uint64_t {
        if (twin[i] != kNone) return 0;
        const auto it = now.find(Key{cur[i].sig ? cur[i].sig : 1, cur[i].vb});
        return it != now.end() && it->second == i ? cur[i].shape : 0;
    };
    const bool whole = kept.whole && kept_before.whole;
    for (uint32_t i = 0; whole && i < cur.size() && !left; ++i) if (cur[i].width == width && cur[i].height == height) left += shape_now(i) != 0;
    uint32_t second = 0;
    if (left && found < prev.size()) {
        const auto shape_before = [&](uint32_t i) -> uint64_t {
            if (taken[i]) return 0;
            const auto it = before.find(Key{prev[i].sig ? prev[i].sig : 1, prev[i].vb});
            return it != before.end() && it->second == i ? prev[i].shape : 0;
        };
        std::unordered_set<uint64_t> crowds(kept.crowds.begin(), kept.crowds.end());
        crowds.insert(kept_before.crowds.begin(), kept_before.crowds.end());
        const auto alone = [&](uint64_t shape, uint64_t vb) { return shape && !crowds.count(Crowd(shape, vb)) ? shape : 0; };
        second = pair_up(places(cur, [&](uint32_t i) { return alone(shape_now(i), cur[i].vb); }),
                         places(prev, [&](uint32_t i) { return alone(shape_before(i), prev[i].vb); }));
    }
    if (by_shape) *by_shape = second;
    std::vector<Twins> out;
    out.reserve(found);
    for (uint32_t i = 0; i < cur.size(); ++i) if (twin[i] != kNone) out.push_back({i, twin[i]});
    return out;
}

} // namespace na::replay_match
