#pragma once
// WHY log scene_laid_over: one frame's list of what the game lays over its scene (core/laid_over_census.hpp), DX11 and DX12.
#include "core/laid_over_census.hpp"
#include "host_dx12/diag/event_log.hpp"

namespace na::diag {

inline void TellLaidOver(const char* api, const neural_alias::LaidOverCensus& c)
{
    if (!c.LaidDraws()) return;
    na::eventlog::Emit("scene_laid_over", "api=%s part=sum scene_draws=%u without_depth_test=%u pipelines=%u draws_of_further_pipelines=%u last_depth_tested_draw=%u "
                       "depth_tested_after_the_last_mark{opaque=%u see_through_writing_depth=%u see_through=%u opaque_without_depth=%u} "
                       "what=\"draws into the scene colour before the hand-over, in drawing order; one frame a minute\"",
                       api, c.Draws(), c.LaidDraws(), c.Groups(), c.LeftOut(), c.LastTested(),
                       c.OverMark(c.OpaqueWrites), c.OverMark(c.BlendedWrites), c.OverMark(c.BlendedOnly), c.OverMark(c.OpaqueOnly));
    static constexpr const char* kCompare[9] = {"none", "never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always"};
    for (unsigned i = 0; i < c.Groups(); ++i) {
        const auto& g = c.At(i);
        na::eventlog::Emit("scene_laid_over", "api=%s part=%u first=%u last=%u draws=%u vertices=%llu after_it{depth_tested=%u laid_over=%u} "
                           "stencil=%s stencil_marks=%d blend=%u/%u moved_with_scene=%d ps=%llx vs=%llx",
                           api, i + 1, g.first, g.last, g.draws, static_cast<unsigned long long>(g.vertices), c.TestedAfter(g), c.LaidAfter(g),
                           kCompare[g.facts.stencil <= 8 ? g.facts.stencil : 0], g.facts.stencil_marks ? 1 : 0, unsigned(g.facts.blend), unsigned(g.facts.blend_dest),
                           g.facts.moved ? 1 : 0, static_cast<unsigned long long>(g.facts.pixel_shader), static_cast<unsigned long long>(g.facts.vertex_shader));
    }
}

} // namespace na::diag
