// The programs of flow_shaders.hpp, by name: one list for the build step that compiles them (cmake/built_shaders.cmake, which reads the lines below),
// for compute_flow, which uses the result, and for the compile test.
//
// Why they are compiled when the program is BUILT: compiling them from their text took 2 to 6 s the
// first time a run needed them (the tester's PC, 2026-12-03: the first motion working set of all 77 test
// runs was slow, all 85 later ones in the same runs fast, whatever the picture size). That time sat
// in first-time set-up beside every game, and inside the first frame of every test that asks for
// set-up in its first call.
#pragma once

namespace na::j2 {
struct FlowEntry {
    int source; // 0 = kFlowShader, 1 = kCandidateShader
    const char* name;
};
inline constexpr FlowEntry kFlowEntries[] = {
    {0, "encode"},     {0, "pair_light"}, {0, "accept"},     {0, "measure"},   {0, "cut_state"},  {0, "cut_show"},
    {0, "fit_sample"}, {0, "fit_accum"},  {0, "fit_solve"}, {0, "fit_reduce"},
    {0, "nb_down"},    {0, "nb_anchor"},  {0, "nb_weight"}, {0, "nb_apply"},
    {0, "still_tile"}, {0, "still_regions"}, {0, "same_sums"}, {0, "same_tiles"}, {0, "same_view"}, {0, "same_still"},
    {0, "refine_ask"}, {0, "refine_tiles"}, {0, "refine_join"}, {0, "refine_settle"}, {0, "refine_hand_ask"}, {0, "refine_hand"},
    {1, "cand_clear"}, {1, "cand_count"}, {1, "cand_pick"}, {1, "cand_ask"}, {1, "cand_apply"}, {1, "cand_settle_ask"}, {1, "cand_settle"}, {1, "cand_engine_in"}, {1, "cand_engine_out"},
};
} // namespace na::j2
