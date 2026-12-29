// Whether a finished scene and the picture on the screen are one picture in two sizes. A game drawing at 150 % of the
// screen was refused as "not the screen's proportions" although they matched, so Neural Rendering never ran there.
#include "test_support.hpp"
#include "core/scene_on_screen.hpp"
using na::scene_on_screen::UniformEnlargement;
using na::scene_on_screen::UniformReduction;

int main() { return test::run({
    {"a scene drawn above the screen's size is the same picture", [] {
        CHECK(UniformReduction(5160, 2160, 5160, 2160, 3440, 1440));  // 150 %
        CHECK(UniformReduction(3840, 2160, 3840, 2160, 1920, 1080));  // 200 %
        CHECK(UniformReduction(2560, 1072, 5160, 2160, 3440, 1440));  // with a level of ours on top
        CHECK(UniformReduction(3441, 1441, 3441, 1441, 3440, 1440));
        CHECK(UniformReduction(3784, 1584, 3784, 1584, 3440, 1440));  // 110 %
        CHECK(UniformReduction(2112, 1188, 2112, 1188, 1920, 1080));
    }},
    {"another shape, a smaller scene or no scene is not", [] {
        CHECK(!UniformReduction(4096, 2160, 4096, 2160, 3440, 1440));
        CHECK(!UniformReduction(4096, 4096, 4096, 4096, 1920, 1080)); // a shadow map
        CHECK(!UniformReduction(3440, 1440, 3440, 1440, 3440, 1440)); // the exact size is another case
        CHECK(!UniformReduction(2293, 960, 2293, 960, 3440, 1440));
        CHECK(!UniformReduction(5160, 2160, 3440, 1440, 1720, 720));  // drawn above its own output
        CHECK(!UniformReduction(0, 0, 5160, 2160, 3440, 1440) && !UniformReduction(5160, 2160, 5160, 2160, 0, 0));
    }},
    {"a smaller scene is still taken as before, and never by both", [] {
        CHECK(UniformEnlargement(2293, 960, 2293, 960, 3440, 1440));
        CHECK(!UniformEnlargement(2293, 1080, 2293, 1080, 3440, 1440));
        CHECK(!UniformEnlargement(5160, 2160, 5160, 2160, 3440, 1440));
        CHECK(!UniformEnlargement(3440, 1440, 3440, 1440, 3440, 1440));
    }},
}); }
