#pragma once
// VARIANT: referee/depth-reading-screen-pass (Cort 2026-12-11 3:20 AM PT: "Can't we assume it IS that pass and assign fixes?")
//
// A class of draws the Referee's coverage trial did not know: a full-screen pass that has NO depth buffer bound for
// testing, reads the scene depth as a picture, and paints onto a side picture of the scene's size (not the scene
// colour itself); later a full-screen pass copies that side picture back into the scene colour. Fog, atmosphere and
// light scattering are commonly made this way, in any engine. The Referee's "who painted this" probe (Cort's WWII run
// of 8d6892a, Dec 11) found such a pass and its copy-back had the last word on 99 % of the farthest pixels, whose
// colour ignored the jitter, while every Referee class needed the scene depth bound to see a draw at all.
//
// Two ways to try it, each a coverage class (core/referee_coverage.hpp), measured and taken back like any other:
//   depth_reader_real_depth  the pass reads the game's own depth (on the frame's sample, like the colour it reads)
//                            instead of our jitter-removed copy of it;
//   depth_reader_on_sample   the pass itself takes the frame's sample, like the meshes. Its copy-back is NOT moved:
//                            the side picture it lays back already holds content drawn on the sample, and shifting the
//                            whole copy moves that part twice (Astra's answer in the forum, 2026-12-11 03:31:34 PT: fix a
//                            view ray's sample where it is formed; a whole-triangle shift can move a registered layer
//                            twice). The full_screen class still tries the copy-back on its own.
// Nothing here names a game: the rule is the shape of the pass.

namespace na::referee {

struct ScreenDepthReader {
    bool sample_live = false;          // the frame's sample is in force (before the hand-over)
    bool deferred = false;             // recorded into a list: no draw order to rely on
    bool screen_pass = false;          // two triangles or fewer
    bool tests_scene_depth = false;    // the scene depth is bound and tested (the known classes cover those)
    bool reads_scene_depth = false;    // the pixel shader has the scene depth bound as a picture
    bool writes_scene_colour = false;  // paints the scene colour itself (the full_screen class covers that)
    bool has_target = false;
    bool scene_size = false;           // its target is the size of the scene depth
};

// The pass that reads the scene depth onto a side picture.
inline bool IsSideDepthReader(const ScreenDepthReader& r)
{
    return r.sample_live && !r.deferred && r.screen_pass && !r.tests_scene_depth && r.reads_scene_depth &&
           r.has_target && !r.writes_scene_colour && r.scene_size;
}

struct SideCopyBack {
    bool sample_live = false;
    bool deferred = false;
    bool screen_pass = false;
    bool writes_scene_colour = false;
    bool reads_side_picture = false;   // reads a picture a side depth reader painted this frame
};

// The pass that lays that side picture back over the scene colour.
inline bool IsSideCopyBack(const SideCopyBack& c)
{
    return c.sample_live && !c.deferred && c.screen_pass && c.writes_scene_colour && c.reads_side_picture;
}

// What the host does with such a pass, from the Referee's classes on the sample (kept or on trial).
struct SideReaderAction {
    bool on_sample = false;   // move the pass onto the frame's sample (never its copy-back)
    bool real_depth = false;  // hand the pass the game's own depth, not the jitter-removed copy
};
inline SideReaderAction SideReaderActs(bool real_depth_class, bool on_sample_class, bool copy_back)
{
    SideReaderAction a;
    a.on_sample = on_sample_class && !copy_back;
    // On the sample the pass sits on the same grid as the scene depth: the copy is for passes off it.
    a.real_depth = !copy_back && (real_depth_class || on_sample_class);
    return a;
}

} // namespace na::referee
