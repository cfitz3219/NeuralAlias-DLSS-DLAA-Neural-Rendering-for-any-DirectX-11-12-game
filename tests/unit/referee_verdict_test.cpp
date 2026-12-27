#include "test_support.hpp"
#include "core/referee_verdict.hpp"

using namespace na::referee::verdict;

int main() { return test::run({
    {"paired blocks measure dispersion in the difference", [] {
        Paired p;
        p.Add(1.f);
        p.Add(3.f);
        CHECK(p.Get().blocks == 2 && p.Get().mean_gain == 2.f);
        CHECK(std::fabs(p.Get().sd - std::sqrt(2.f)) < .0001f);
    }},
    {"the prespecified final look keeps only a clear useful improvement", [] {
        CHECK(std::fabs(detail::Critical(1) - 63.6567) < .002);
        CHECK(std::fabs(detail::Critical(38) - 2.7116) < .01);
        CHECK(Judge({1.f, .8f, 39}, .5f) == Verdict::Keep);
        CHECK(Judge({0.f, .8f, 39}, .5f) == Verdict::TakeBack);
        CHECK(Judge({.5f, .8f, 39}, .5f) == Verdict::NotEnough);
        CHECK(Judge({1.f, .8f, 1}, .5f) == Verdict::NotEnough);
        CHECK(Finish({.5f, .8f, 39}, .5f) == Verdict::TakeBack);
    }},
}); }
