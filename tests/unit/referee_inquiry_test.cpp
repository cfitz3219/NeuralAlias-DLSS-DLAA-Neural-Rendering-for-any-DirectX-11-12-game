#include "test_support.hpp"
#include "core/referee_inquiry.hpp"

using namespace na::referee;

int main() { return test::run({
    {"a contradicted provisional choice is withdrawn", [] {
        Inquiry q;
        q.Open(Unknown::WhereIsWorld, {{0, .6f, true}, {1, .2f, true}, {2, .2f, true}});
        CHECK(q.Choose(0));
        CHECK(q.Result(0, 0, 1, 10) && !q.Chosen(Unknown::WhereIsWorld));
        CHECK(!q.Result(1, 4, 2, 20));
        CHECK(q.Chosen(Unknown::WhereIsWorld) && q.Chosen(Unknown::WhereIsWorld)->id == 2);
    }},
    {"the cheapest eligible separating check wins, with stable ties", [] {
        Inquiry q;
        q.Open(Unknown::WhereIsWorld, {{0, .6f, true}, {1, .4f, true}});
        const std::array<Check, 5> checks{{
            {0, 0.f, 1, true, Control::WorldRoute},
            {1, 2.f, 3, true, Control::WorldRoute},
            {3, 1.f, 3, true, Control::WorldRoute},
            {2, 1.f, 3, true, Control::WorldRoute},
            {4, 0.f, 3, false, Control::WorldRoute}}};
        CHECK(q.Next(checks) == 2);
        q.Result(2, 2, 1, 5);
        CHECK(q.Next(checks) == -1);
    }},
    {"three consecutive supports complete probation", [] {
        Inquiry q;
        q.Open(Unknown::WhereIsWorld, {{0, .5f, true}, {1, .5f, true}});
        CHECK(q.Choose(1));
        q.Result(1, 2, 0, 1);
        q.Result(1, 0, 0, 2);
        q.Result(1, 2, 0, 3);
        q.Result(1, 2, 0, 4);
        CHECK(q.Chosen(Unknown::WhereIsWorld)->on_probation);
        q.Result(1, 2, 0, 5);
        CHECK(!q.Chosen(Unknown::WhereIsWorld)->on_probation);
    }},
}); }
