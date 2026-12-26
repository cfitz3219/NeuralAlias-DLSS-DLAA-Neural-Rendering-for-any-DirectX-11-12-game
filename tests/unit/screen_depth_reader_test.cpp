// The Referee's class for a full-screen pass that reads the scene depth onto a side picture
// (core/screen_depth_reader.hpp, VARIANT referee/depth-reading-screen-pass).
#include "test_support.hpp"
#include "core/screen_depth_reader.hpp"
using namespace na::referee;
namespace {
ScreenDepthReader Atmosphere()
{
    // The shape the probe found in the tester's WWII run of 8d6892a (pass 59): two triangles, no depth buffer bound,
    // reads the scene depth, paints a side picture of the scene's size.
    ScreenDepthReader r;
    r.sample_live = r.screen_pass = r.reads_scene_depth = r.has_target = r.scene_size = true;
    return r;
}
} // namespace

int main()
{
    return test::run({
        {"a full-screen pass reading the scene depth onto a side picture is a depth reader", [] {
            CHECK(IsSideDepthReader(Atmosphere()));
        }},
        {"what the known classes or the hand-over already cover is not", [] {
            auto r = Atmosphere(); r.tests_scene_depth = true; CHECK(!IsSideDepthReader(r));   // screen-pass rule
            r = Atmosphere(); r.writes_scene_colour = true; CHECK(!IsSideDepthReader(r));      // full_screen class
            r = Atmosphere(); r.screen_pass = false; CHECK(!IsSideDepthReader(r));             // a mesh
            r = Atmosphere(); r.reads_scene_depth = false; CHECK(!IsSideDepthReader(r));       // a plain post pass
            r = Atmosphere(); r.sample_live = false; CHECK(!IsSideDepthReader(r));             // after the hand-over
            r = Atmosphere(); r.scene_size = false; CHECK(!IsSideDepthReader(r));              // a smaller picture
            r = Atmosphere(); r.deferred = true; CHECK(!IsSideDepthReader(r));
        }},
        {"its copy-back is the full-screen pass that reads the side picture into the scene colour", [] {
            SideCopyBack c;
            c.sample_live = c.screen_pass = c.writes_scene_colour = c.reads_side_picture = true;
            CHECK(IsSideCopyBack(c));
            c.reads_side_picture = false;
            CHECK(!IsSideCopyBack(c));
        }},
        {"real depth for the reader only; on the sample moves the reader, never its copy-back", [] {
            auto a = SideReaderActs(true, false, false);
            CHECK(a.real_depth && !a.on_sample);
            a = SideReaderActs(true, false, true);
            CHECK(!a.real_depth && !a.on_sample); // the copy-back reads no depth
            a = SideReaderActs(false, true, false);
            CHECK(a.on_sample && a.real_depth);   // on the sample it sits on the scene depth's own grid
            a = SideReaderActs(false, true, true);
            CHECK(!a.on_sample && !a.real_depth); // the copy-back would move content already on the sample twice
            a = SideReaderActs(false, false, false);
            CHECK(!a.on_sample && !a.real_depth);
        }},
    });
}
