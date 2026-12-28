#include "test_support.hpp"
#include "host_dx12/overlay/glass/glass_accent.hpp"
#include "host_dx12/overlay/glass/glass_model.hpp"

using namespace na::glass;

int main()
{
    return test::run({
        {"A new menu opens from the bottom", [] {
            CHECK(Snapshot{}.menu_edge == 0);
        }},
        {"The first picture sets the tint during the entrance", [] {
            SceneAccent accent;
            accent.Step(false);
            CHECK(accent.awaiting_sample);
            CHECK(accent.hue == SceneAccent::ember);
            accent.Sample(219.0f);
            CHECK(!accent.awaiting_sample);
            CHECK(accent.hue == 219.0f);
        }},
        {"A change near red takes the short way and losing the picture eases back to Ember", [] {
            SceneAccent accent;
            accent.Sample(358.0f);
            accent.Sample(3.0f);
            accent.Step(true);
            NEAR(accent.hue, 358.2f, 0.001f);
            for (int i = 0; i < 200; ++i) accent.Step(false);
            NEAR(accent.hue, SceneAccent::ember, 0.01f);
            accent.Sample(350.0f);
            accent.Step(true);
            CHECK(accent.hue < SceneAccent::ember);
        }},
        {"The scale leaves room for the widest row and tallest stack", [] {
            CHECK(FitScale(1.0f, 2580, 1080) == 1.0f);
            CHECK(FitScale(2.0f, 5120, 1080) * 40 * 25 <= 1081);
            CHECK(FitScale(1.0f, 1280, 720) * 93 * 25 <= 1280);
        }},
    });
}
