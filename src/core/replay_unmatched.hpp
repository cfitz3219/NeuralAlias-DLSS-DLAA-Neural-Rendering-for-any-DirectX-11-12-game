#pragma once
// Why draw replay does not find a draw again in the next picture. A draw's name (sig, vb) is a hash of all it is made of:
// when one piece moves, the name says only "another draw". In one picture out of `kEvery` the pieces are kept beside the
// name, and each draw without its twin is held against the draws of the picture before that run the same programs over as
// many vertices: the pieces in which the nearest of them differs are the reason. For the log only: nothing is decided here.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace na::replay_unmatched {

constexpr uint64_t kEvery = 64; // pictures from one comparison to the next; a comparison needs two in a row
constexpr bool Kept(uint64_t picture) { return picture % kEvery < 2; }

struct Pieces {
    uint64_t programs = 0;             // shaders and layout, or the pipeline; 0: not kept in this picture
    uint64_t buffers = 0, offsets = 0; // which vertex and index buffers, and where in them (DX12: one address, in `buffers`)
    uint32_t count = 0, instances = 0, start = 0, first_instance = 0;
    int32_t base = 0;
};

class Reasons {
public:
    // `cur`: every draw of this picture. `twin(i)`, asked once for each in order: draw i found its twin. `Record` holds
    // Pieces as `.pieces` and a size. A crowded picture is sampled, so that no picture waits for this.
    template <class Record, class Twin>
    void Look(const std::vector<Record>& cur, const std::vector<Record>& prev, Twin twin)
    {
        if (cur.empty() || prev.empty() || !cur.front().pieces.programs || !prev.front().pieces.programs) return;
        ++pictures_;
        std::vector<size_t> lost;
        for (size_t i = 0; i < cur.size(); ++i) if (!twin(i)) lost.push_back(i);
        unmatched_ += lost.size();
        struct Like { std::vector<size_t> before; uint32_t now = 0; };
        std::unordered_map<uint64_t, Like> kinds;
        const size_t step = lost.size() / kDraws + 1;
        for (size_t n = 0; n < lost.size(); n += step) kinds.try_emplace(Kind(cur[lost[n]].pieces));
        for (size_t k = 0; k < prev.size(); ++k) if (const auto it = kinds.find(Kind(prev[k].pieces)); it != kinds.end()) it->second.before.push_back(k);
        for (const auto& d : cur) if (const auto it = kinds.find(Kind(d.pieces)); it != kinds.end()) ++it->second.now;
        for (size_t n = 0; n < lost.size(); n += step) {
            const Record& draw = cur[lost[n]];
            const Like& like = kinds.find(Kind(draw.pieces))->second;
            ++looked_;
            if (like.before.empty()) { ++not_there_; continue; }
            if (like.before.size() == 1 && like.now == 1) ++alone_;
            // A game draws in much the same order each time: those drawn at about the same place first.
            const size_t place = size_t(std::lower_bound(like.before.begin(), like.before.end(), lost[n]) - like.before.begin());
            const size_t from = place > kNear ? place - kNear : 0, to = (std::min)(like.before.size(), place + kNear);
            uint32_t nearest = 0, fewest = ~0u;
            for (size_t k = from; k < to && fewest > 1; ++k) {
                const uint32_t apart = Apart(draw, prev[like.before[k]]), differ = Bits(apart);
                if (differ < fewest) { nearest = apart; fewest = differ; }
            }
            ++apart_[nearest];
        }
    }
    uint64_t Pictures() const { return pictures_; }
    // "unmatched=.. looked=.. not_there=.. alone=.. | buffers+start=.. first_instance=.." with the commonest six.
    void Say(char* out, size_t size) const
    {
        int at = snprintf(out, size, "pictures=%llu unmatched=%llu looked=%llu not_there=%llu alone=%llu |", ull(pictures_), ull(unmatched_), ull(looked_), ull(not_there_), ull(alone_));
        std::array<bool, kSets> said{};
        for (int turn = 0; turn < 6 && at > 0 && size_t(at) < size; ++turn) {
            uint32_t most = 0;
            for (uint32_t s = 0; s < kSets; ++s) if (!said[s] && (said[most] || apart_[s] > apart_[most])) most = s;
            if (said[most] || !apart_[most]) break;
            said[most] = true;
            const char* join = " ";
            for (uint32_t b = 0; b < kPieces; ++b) {
                if (!(most >> b & 1) || at < 0 || size_t(at) >= size) continue;
                at += snprintf(out + at, size - size_t(at), "%s%s", join, kNames[b]);
                join = "+";
            }
            if (size_t(at) < size) at += snprintf(out + at, size - size_t(at), "%s=%llu", most ? "" : " nothing", ull(apart_[most]));
        }
    }

private:
    static constexpr size_t kDraws = 128, kNear = 32; // draws looked at in a picture; draws before and after its place
    static constexpr uint32_t kPieces = 7, kSets = 1u << kPieces;
    static constexpr const char* kNames[kPieces] = {"buffers", "offsets", "start", "base_vertex", "first_instance", "instances", "size"};
    static unsigned long long ull(uint64_t v) { return static_cast<unsigned long long>(v); }
    static uint64_t Kind(const Pieces& p) { return p.programs * 0x9e3779b97f4a7c15ull ^ p.count; }
    static uint32_t Bits(uint32_t v) { uint32_t n = 0; for (; v; v &= v - 1) ++n; return n; }
    template <class Record>
    static uint32_t Apart(const Record& a, const Record& b)
    {
        const Pieces &p = a.pieces, &q = b.pieces;
        return uint32_t(p.buffers != q.buffers) | uint32_t(p.offsets != q.offsets) << 1 | uint32_t(p.start != q.start) << 2 |
               uint32_t(p.base != q.base) << 3 | uint32_t(p.first_instance != q.first_instance) << 4 |
               uint32_t(p.instances != q.instances) << 5 | uint32_t(a.width != b.width || a.height != b.height) << 6;
    }
    std::array<uint64_t, kSets> apart_{}; // by the pieces that differ; none: the same draw came more than once
    uint64_t pictures_ = 0, unmatched_ = 0, looked_ = 0, not_there_ = 0, alone_ = 0; // alone: the only one of its programs and count in both pictures
};

} // namespace na::replay_unmatched
