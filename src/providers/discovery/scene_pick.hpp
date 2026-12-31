// Scene depth publication from accumulated evidence (2026-11-04).
//
// The live J2 pick used to be replaced by whatever ONE frame's ranking said at
// each 250 ms publication. In Sniper Elite 5 one frame in ~9 lacked the scene
// pass entirely (only shadow maps ranked), so the pick became 0 for a whole
// publication (~11 frames) and DLSS stretched and restarted. Here the depth
// role is decided from the top depth of every completed frame in a recent
// window, never from one snapshot:
//  - a retired resource is dropped at once (resize / destruction);
//  - no pick yet: adopt the window's majority leader;
//  - another depth replaces the pick only when it leads the window clearly AND
//    the pick has (almost) vanished from it, for two publications in a row
//    (one frame where a shadow or reflection pass wins is not a contradiction);
//  - a window with no scene evidence at all clears the pick only after it
//    persists for kAbsentPublications.
// Pure logic, no host types.
#pragma once
#include <cstdint>
#include <cstddef>
#include <map>

namespace na::discovery {

struct DepthWindow {
    static constexpr size_t kFrames = 16;
    uint64_t top[kFrames]{}; // top eligible depth of each completed frame (0 = none)
    size_t count = 0, next = 0;
    void Push(uint64_t depth) {
        top[next] = depth;
        next = (next + 1) % kFrames;
        if (count < kFrames) ++count;
    }
    void Clear() { *this = DepthWindow{}; }
    size_t Count(uint64_t depth) const {
        size_t n = 0;
        for (size_t i = 0; i < count; ++i) n += top[i] == depth ? 1u : 0u;
        return n;
    }
    // Most frequent nonzero entry; ties go to the most recent.
    uint64_t Leader(size_t* n_out) const {
        std::map<uint64_t, size_t> n;
        for (size_t i = 0; i < count; ++i) if (top[i]) ++n[top[i]];
        uint64_t best = 0; size_t best_n = 0;
        for (size_t k = 0; k < count; ++k) {
            const size_t i = (next + kFrames - 1 - k) % kFrames; // newest first
            if (!top[i]) continue;
            const size_t c = n[top[i]];
            if (c > best_n) { best = top[i]; best_n = c; }
        }
        if (n_out) *n_out = best_n;
        return best;
    }
};

enum class PickReason : uint8_t { kept, first, replaced, retired, absent, none };
inline const char* PickReasonName(PickReason r) {
    switch (r) {
    case PickReason::kept: return "kept";
    case PickReason::first: return "first";
    case PickReason::replaced: return "replaced";
    case PickReason::retired: return "retired";
    case PickReason::absent: return "absent";
    default: return "none";
    }
}

struct DepthPick {
    static constexpr unsigned kReplaceAfter = 2;      // publications a clear challenger must hold
    static constexpr unsigned kAbsentPublications = 8; // ~2 s with no scene evidence before clearing
    uint64_t depth = 0;
    uint64_t challenger = 0;
    // Object ids do not revive. Keep retirement exclusions until their votes
    // leave the bounded window, including publications with no current pick.
    uint64_t retired[DepthWindow::kFrames]{};
    unsigned challenger_streak = 0, absent_streak = 0;
    // Diagnostics of the last decision.
    uint64_t leader = 0;
    size_t leader_n = 0, current_n = 0, frames = 0;
    PickReason last = PickReason::none;

    // Right after the screen's buffers changed (the window holds only frames drawn since): the game makes its
    // scene pictures anew, and every frame until they are chosen is shown without DLAA. So the choice is asked
    // for often then, and three frames that agree decide it. Nothing here counts towards the slower rules of
    // Publish, and a window without an answer changes nothing.
    static constexpr size_t kSettleFrames = 3;
    static constexpr uint64_t kSettleMs = 3000; // how long after the change it is asked for often
    PickReason Settle(const DepthWindow& w) {
        size_t n = 0;
        const uint64_t top = w.Leader(&n);
        for (const auto id : retired) if (id && id == top) return PickReason::kept;
        // Pictures without a scene of their own say nothing about which depth it is: a game often shows one or two while it
        // makes everything anew, and counted as votes against, they doubled the wait.
        const size_t voted = w.count - w.Count(0);
        if (!top || top == depth || n < kSettleFrames || n * 4 < voted * 3) return PickReason::kept;
        const auto why = depth ? PickReason::replaced : PickReason::first;
        depth = top;
        leader = top; leader_n = n; current_n = n; frames = w.count;
        challenger = 0; challenger_streak = absent_streak = 0;
        return last = why;
    }
    PickReason Publish(const DepthWindow& w, bool current_alive) {
        frames = w.count;
        current_n = depth ? w.Count(depth) : 0;
        const bool retiring = depth && !current_alive;
        for (auto& id : retired) if (id && !w.Count(id)) id = 0;
        if (retiring && current_n) {
            bool known=false;
            for (const auto id : retired) known |= id==depth;
            if (!known) for (auto& id : retired) if (!id) {id=depth;break;}
        }
        auto eligible=w;
        size_t retired_n=0;
        for (auto& vote : eligible.top) {
            if (!vote) continue;
            for (const auto id : retired) if (id==vote) {vote=0;++retired_n;break;}
        }
        leader = eligible.Leader(&leader_n);
        const bool majority = leader_n >= 2 && leader_n * 2 >= frames;
        const bool recent_replacement = retired_n && leader_n >= 4 && leader_n * 2 >= frames - retired_n &&
            w.top[(w.next + DepthWindow::kFrames - 1) % DepthWindow::kFrames] == leader;
        if (retiring) {
            depth = 0;
            challenger = 0; challenger_streak = absent_streak = 0;
            // Old votes cannot keep a destroyed texture selected or delay
            // an established replacement. Empty observations still count.
            if (leader && (majority || recent_replacement)) depth = leader;
            return last = PickReason::retired;
        }
        if (!depth) {
            challenger = 0; challenger_streak = absent_streak = 0;
            if (leader && (majority || recent_replacement)) { depth = leader; return last = PickReason::first; }
            return last = PickReason::none;
        }
        if (leader && leader != depth && leader_n * 4 >= frames * 3 && current_n * 8 <= frames) {
            absent_streak = 0;
            if (leader == challenger) ++challenger_streak; else { challenger = leader; challenger_streak = 1; }
            if (challenger_streak >= kReplaceAfter) {
                depth = leader;
                challenger = 0; challenger_streak = 0;
                return last = PickReason::replaced;
            }
            return last = PickReason::kept;
        }
        challenger = 0; challenger_streak = 0;
        if (current_n == 0 && leader_n == 0) {
            if (++absent_streak >= kAbsentPublications) {
                depth = 0;
                absent_streak = 0;
                return last = PickReason::absent;
            }
            return last = PickReason::kept;
        }
        absent_streak = 0;
        return last = PickReason::kept;
    }
};

} // namespace na::discovery
