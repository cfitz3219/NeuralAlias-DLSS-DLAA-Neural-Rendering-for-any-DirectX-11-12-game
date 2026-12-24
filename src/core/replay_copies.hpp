#pragma once
// Draws that draw replay cannot tell apart: the same part of the same buffers through the same shaders, drawn more than
// once in a picture (a wood made of one tree). Nothing says which of them was which in the picture before, so the pass that
// pairs a picture with the one before it leaves them all out. Replaying them is work for nothing, and takes the vertex
// budget (core/replay_budget.hpp) of draws that could be paired. The rule, with no game in it:
//   - the second one in a picture is left out, and what was kept of the first goes with it;
//   - in the next picture all of them are left out from the first on, and so on while more than one comes;
//   - a picture in which only one came makes it an ordinary draw again from the next picture on.
// So a draw is kept only while no other of its kind was left out in that picture: a lone one can never be a copy that
// would be paired with another copy. For that nothing may be forgotten inside a picture, only between two.
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace na::replay_copies {

enum class Say : uint32_t {
    Alone, // the first of its kind in this picture: go on
    Again, // the second: leave it out, and drop what was kept of the first
    Known, // more than one came in the last picture, or this is a later one: leave it out
};

// Not thread safe: the caller locks.
class Table {
public:
    explicit Table(size_t capacity = 8192) : capacity_(capacity) {}
    Say Look(uint64_t sig, uint64_t vb, uint32_t width, uint32_t height, uint64_t picture)
    {
        if (picture != picture_) {
            if (map_.size() > capacity_) map_.clear();
            picture_ = picture;
        }
        State& s = map_[Key{sig, vb, uint64_t(width) << 32 | height}];
        if (s.picture != picture || !s.count) {
            const bool copies = s.count > 1;
            s = {picture, 1, copies};
            return copies ? Say::Known : Say::Alone;
        }
        s.count = 2; // more than one is all that matters
        return std::exchange(s.left_out, true) ? Say::Known : Say::Again;
    }
    void Clear() { map_.clear(); }
    size_t Size() const { return map_.size(); }

private:
    struct Key {
        uint64_t sig, vb, size;
        bool operator==(const Key& o) const { return sig == o.sig && vb == o.vb && size == o.size; }
    };
    struct Hash {
        size_t operator()(const Key& k) const { return static_cast<size_t>(k.sig ^ (k.vb * 0x9e3779b97f4a7c15ull) ^ k.size); }
    };
    struct State { uint64_t picture = 0; uint32_t count = 0; bool left_out = false; };
    std::unordered_map<Key, State, Hash> map_;
    size_t capacity_;
    uint64_t picture_ = 0;
};

// What was kept of the first one (`draws`: records with sig, vb, width, height). True: it was there and is gone.
template <class Draws, class Record> bool Drop(Draws& draws, const Record& of)
{
    for (auto it = draws.end(); it != draws.begin();) {
        --it;
        if (it->sig != of.sig || it->vb != of.vb || it->width != of.width || it->height != of.height) continue;
        draws.erase(it);
        return true;
    }
    return false;
}

} // namespace na::replay_copies
