#include "core/scale_trial.hpp"
#include "test_support.hpp"

using na::scale::Method;
using Trial = na::scale::ScaleTrial;
struct Game {
    Trial trial;
    uint64_t now = 1;
    Trial::Result run(unsigned count, uint64_t frame_us, uint32_t level, Method method, uint32_t shown) {
        Trial::Result last = Trial::Result::None;
        while (count--) {
            now += frame_us;
            const auto result = trial.Frame(now, level, method, shown);
            if (result != Trial::Result::None) last = result;
        }
        return last;
    }
    void baseline() { run(300, 10000, 0, Method::Native, 0); }
};

int main() { return test::run({
    {"request compares the real cadence before and after closing Home", [] {
        Game g; g.baseline(); g.trial.Gap(); g.now += 3000000;
        CHECK(g.run(350, 10000, 1, Method::World, 1) == Trial::Result::TryOther);
        CHECK(g.trial.baseline == 100 && g.trial.method == Method::Fold);
        CHECK(g.run(500, 8000, 1, Method::Fold, 1) == Trial::Result::TargetMet);
        CHECK(g.trial.FoldFps() == 125);
    }},
    {"exactly sixteen more real FPS keeps the selected method", [] {
        Game g; g.run(200, 15625, 0, Method::Native, 0); // 64 FPS
        CHECK(g.run(330, 12500, 1, Method::World, 1) == Trial::Result::TargetMet); // 80 FPS
        CHECK(g.trial.method == Method::World);
    }},
    {"neither clears the target, retain the faster delivered method without thrashing", [] {
        Game g; g.baseline();
        CHECK(g.run(380, 9000, 2, Method::World, 2) == Trial::Result::TryOther);
        CHECK(g.run(400, 10000, 2, Method::Fold, 2) == Trial::Result::BestAvailable);
        CHECK(g.trial.method == Method::World);
        CHECK(g.run(1600, 9000, 2, Method::World, 2) == Trial::Result::None);
    }},
    {"an unavailable or wrong-level route cannot earn a gain; Balanced can try Fold Quality", [] {
        Game g; g.baseline();
        CHECK(g.run(1300, 8000, 3, Method::World, 1) == Trial::Result::TryOther);
        CHECK(g.trial.WorldFps() == 0);
        CHECK(g.run(470, 8000, 3, Method::Fold, 1) == Trial::Result::TargetMet);
        CHECK(g.trial.level == 3);
    }},
    {"a two-second hitch counts against a route in otherwise fast gameplay", [] {
        Game g; g.baseline();
        g.run(240, 5000, 1, Method::World, 1);
        g.run(140, 5000, 1, Method::World, 1);
        CHECK(g.run(1, 2000000, 1, Method::World, 1) == Trial::Result::TryOther);
        CHECK(g.trial.WorldFps() > 0 && g.trial.WorldFps() < 100);
    }},
    {"without a prior baseline, compare the methods and withhold a gain verdict", [] {
        Game g;
        CHECK(g.run(400, 10000, 1, Method::World, 1) == Trial::Result::TryOther);
        CHECK(g.run(700, 7000, 1, Method::Fold, 1) == Trial::Result::BestAvailable);
        CHECK(!g.trial.baseline && g.trial.method == Method::Fold);
    }},
}); }
