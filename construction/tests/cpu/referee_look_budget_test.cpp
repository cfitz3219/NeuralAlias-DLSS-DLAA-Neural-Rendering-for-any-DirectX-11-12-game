#include "test_support.hpp"
#include "core/referee_look_budget.hpp"

using namespace na::referee;

int main() { return test::run({
    {"settled comparisons stay under two per hundred even with repeated requests", [] {
        LookBudget b;
        for (uint64_t frame = 1; frame <= 120; ++frame) {
            b.Presented(frame * 16);
            CHECK(b.MayLook(frame * 16) == (frame % LookBudget::kFramesPerLook == 0));
            CHECK(!b.MayLook(frame * 16));
        }
        CHECK(b.Looks() == 2);
        CHECK(b.Refused() == 238);
    }},
    {"a pause cannot build a backlog and damage checks are counted separately", [] {
        LookBudget b;
        for (uint64_t frame = 0; frame < 50; ++frame) b.Presented(frame * 16);
        CHECK(b.MayLook(800));
        CHECK(!b.MayLook(15000));
        CHECK(b.MayLook(15000, true, true));
        CHECK(b.MayLook(15000, false));
        CHECK(b.Damage() == 1 && b.Acquisition() == 1 && b.Looks() == 1);
        CHECK(b.MayLook(15000, true, true, 3));
        CHECK(b.MayLook(15000, false, false, 8));
        CHECK(b.Damage() == 4 && b.Acquisition() == 9 && b.Looks() == 1);
    }},
}); }
