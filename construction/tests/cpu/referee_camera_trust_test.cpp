// The Referee's judgement of a found camera against the pictures (core/referee_camera_trust.hpp).
#include "test_support.hpp"
#include "core/referee_camera_trust.hpp"

using namespace na::referee;

namespace {
constexpr uint64_t kPixels = 3440ull * 1440ull;
uint64_t Share(double s) { return uint64_t(double(kPixels) * s); }
}

int main() { return test::run({
    {"a camera that is right keeps its trust: corrections stay the smaller share", [] {
        CameraTrust t;
        for (int i = 0; i < 1000; ++i) CHECK(!t.Pair(Share(0.08), Share(0.60), kPixels)); // a few things move by themselves
        CHECK(t.Trusted() && t.Told().drops == 0 && t.Told().against == 0);
    }},
    {"the measured case: flow corrects two thirds of the screen, pair after pair, and the camera is dropped", [] {
        CameraTrust t;
        bool dropped = false;
        unsigned at = 0;
        for (unsigned i = 0; i < 40 && !dropped; ++i) { dropped = t.Pair(Share(0.66), Share(0.04), kPixels); at = i + 1; }
        CHECK(dropped && !t.Trusted());
        CHECK(at == t.Rules().needed); // as soon as the needed pairs have spoken, not later
        CHECK(t.Told().drops == 1);
    }},
    {"pairs in which nothing moved do not speak either way", [] {
        CameraTrust t;
        for (int i = 0; i < 500; ++i) CHECK(!t.Pair(Share(0.01), Share(0.05), kPixels)); // a still view: too little judged
        CHECK(t.Trusted() && t.Told().speaking == 0);
        // Still views between moving ones do not dilute what the moving ones say.
        bool dropped = false;
        for (int i = 0; i < 12 && !dropped; ++i) {
            dropped = t.Pair(Share(0.60), Share(0.10), kPixels);
            for (int k = 0; k < 20 && !dropped; ++k) t.Pair(Share(0.0), Share(0.02), kPixels);
        }
        CHECK(dropped);
    }},
    {"a busy stretch does not drop a right camera: a few pairs against are not enough", [] {
        CameraTrust t;
        for (int round = 0; round < 50; ++round) {
            for (int i = 0; i < 5; ++i) CHECK(!t.Pair(Share(0.55), Share(0.30), kPixels)); // an explosion fills the screen
            for (int i = 0; i < 16; ++i) CHECK(!t.Pair(Share(0.05), Share(0.70), kPixels));
        }
        CHECK(t.Trusted());
    }},
    {"high-coverage contradictions cannot cast votes for the pairs that agreed", [] {
        CameraTrust t;
        for (unsigned i = 0; i < 16; ++i) {
            if (i % 2 == 0) CHECK(!t.Pair(Share(0.95), 0, kPixels));
            else CHECK(!t.Pair(0, Share(0.25), kPixels));
        }
        CHECK(t.Trusted() && t.Told().against == 8 && t.Told().speaking == 16);
    }},
    {"twelve individually contradicted pairs drop the camera", [] {
        CameraTrust t;
        for (unsigned i = 0; i < 11; ++i) CHECK(!t.Pair(Share(0.66), Share(0.04), kPixels));
        CHECK(t.Pair(Share(0.66), Share(0.04), kPixels));
        CHECK(!t.Trusted() && t.Told().speaking == 12);
    }},
    {"a dropped camera stays dropped until the pictures show a new scene, and is heard again a limited number of times", [] {
        CameraTrust t;
        for (unsigned round = 0; round < t.Rules().hearings; ++round) {
            bool dropped = false;
            for (int i = 0; i < 40 && !dropped; ++i) dropped = t.Pair(Share(0.7), Share(0.05), kPixels);
            CHECK(dropped);
            for (int i = 0; i < 100; ++i) CHECK(!t.Pair(Share(0.0), Share(0.9), kPixels)); // nothing fed changes a dropped camera
            CHECK(!t.Trusted());
            const bool back = t.NewScene();
            CHECK(back == (round + 1 < t.Rules().hearings));
        }
        CHECK(t.Final() && !t.Trusted());
        CHECK(!t.NewScene());
    }},
    {"a new scene changes nothing for a camera that has its trust", [] {
        CameraTrust t;
        for (int i = 0; i < 8; ++i) t.Pair(Share(0.7), Share(0.05), kPixels);
        CHECK(!t.NewScene());
        CHECK(t.Trusted() && t.Told().rehearings == 0);
        bool dropped = false;
        for (int i = 0; i < 4 && !dropped; ++i) dropped = t.Pair(Share(0.7), Share(0.05), kPixels);
        CHECK(dropped); // the eight before the scene still count: the camera was not heard anew
    }},
}); }
