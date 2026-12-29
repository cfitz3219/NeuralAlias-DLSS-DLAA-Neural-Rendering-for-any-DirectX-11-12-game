#pragma once
// What a game lays over its scene: the draws into the scene's own colour picture without a depth test, before the scene is
// handed over, in groups of one pipeline each and in drawing order. Written to the log for one frame a minute (WHY log
// scene_laid_over): arrows, borders, names and selections of a map game, markers and trails of others. It answers which of
// them come last, what is drawn over them, and by what state (stencil mark, blending) they differ.
#include <array>
#include <cstdint>

namespace neural_alias {

struct LaidOverFacts {
    uint64_t pixel_shader = 0, vertex_shader = 0;  // as the host names them; the same name is the same program within a run
    uint8_t blend = 0;                             // 0 opaque, else 1 + source factor of the first target
    uint8_t blend_dest = 0;                        // destination factor
    uint8_t stencil = 0;                           // 0 no stencil test, else the comparison (1 never .. 8 always)
    bool stencil_marks = false;                    // it writes the stencil where it passes
    bool moved = false;                            // it took the scene's sample
};

class LaidOverCensus {
public:
    static constexpr unsigned kGroups = 40;
    struct Group {
        uint64_t key = 0, vertices = 0;
        uint32_t first = 0, last = 0, draws = 0, tested_after = 0; // positions among the scene's draws of this frame
        LaidOverFacts facts;
    };
    // The next draw into the scene's colour picture tests the depth: nothing laid over, but it may cover what was.
    enum Way : uint8_t { OpaqueWrites, BlendedWrites, BlendedOnly, OpaqueOnly, Ways }; // blended or not, and whether it writes the depth
    void Tested(Way way = OpaqueWrites) { ++position_; ++tested_; last_tested_ = position_; if (marked_) ++over_mark_[way]; }
    // The next one does not. `facts` is asked for the first of its pipeline only.
    template <class Facts>
    void Laid(uint64_t key, uint64_t vertices, Facts&& facts)
    {
        ++position_;
        ++laid_;
        Group* g = nullptr;
        for (unsigned i = 0; i < used_ && !g; ++i) if (groups_[i].key == key) g = &groups_[i];
        if (!g) {
            if (used_ == kGroups) { ++left_out_; return; }
            g = &groups_[used_++];
            *g = {};
            g->key = key;
            g->first = position_;
            g->facts = facts();
        }
        g->last = position_;
        if (g->facts.stencil_marks) { marked_ = true; over_mark_ = {}; }
        g->tested_after = tested_;
        g->vertices += vertices;
        ++g->draws;
    }
    void Clear() { *this = {}; }
    bool Empty() const { return !position_; }
    unsigned Groups() const { return used_; }
    const Group& At(unsigned i) const { return groups_[i]; }
    uint32_t Draws() const { return position_; }
    uint32_t LaidDraws() const { return laid_; }
    uint32_t LeftOut() const { return left_out_; } // draws of pipelines past the last place
    uint32_t LastTested() const { return last_tested_; }
    uint32_t OverMark(Way way) const { return over_mark_[way]; } // depth-tested draws after the last piece that marks the stencil
    // Draws of the scene after this group's last one: with a depth test, and laid over like itself.
    uint32_t TestedAfter(const Group& g) const { return tested_ - g.tested_after; }
    uint32_t LaidAfter(const Group& g) const { return position_ - g.last - TestedAfter(g); }

private:
    std::array<Group, kGroups> groups_{};
    std::array<uint32_t, Ways> over_mark_{};
    bool marked_ = false;
    unsigned used_ = 0;
    uint32_t position_ = 0, tested_ = 0, laid_ = 0, left_out_ = 0, last_tested_ = 0;
};

} // namespace neural_alias
