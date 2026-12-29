// The log's list of what a game lays over its scene (core/laid_over_census.hpp): order, counts, and what follows a group.
#include "test_support.hpp"
#include "core/laid_over_census.hpp"
using namespace neural_alias;
int main() { return test::run({
    {"arrows drawn between borders and names: each group says what is drawn after it", [] {
        LaidOverCensus c;
        unsigned asked = 0;
        const auto facts = [&] { ++asked; return LaidOverFacts{}; };
        c.Tested();
        c.Tested();
        for (int i = 0; i < 3; ++i) c.Laid(1, 60, facts); // borders
        c.Laid(2, 400, facts);                            // arrows
        c.Laid(2, 200, facts);
        c.Tested();                                       // a unit
        c.Laid(3, 6, facts);                              // a name
        CHECK(c.Groups() == 3 && asked == 3 && c.Draws() == 9 && c.LaidDraws() == 6 && c.LastTested() == 8);
        const auto& arrows = c.At(1);
        CHECK(arrows.draws == 2 && arrows.vertices == 600 && arrows.first == 6 && arrows.last == 7);
        CHECK(c.TestedAfter(arrows) == 1 && c.LaidAfter(arrows) == 1);
        CHECK(c.TestedAfter(c.At(2)) == 0 && c.LaidAfter(c.At(2)) == 0);
        c.Clear();
        CHECK(c.Empty() && !c.Groups());
    }},
    {"depth-tested draws after the last piece that marks, by kind", [] {
        using C = LaidOverCensus;
        C c;
        const auto piece = [] { LaidOverFacts f; f.stencil_marks = true; return f; };
        c.Tested(C::BlendedOnly);
        c.Laid(1, 60, piece);
        c.Tested();
        c.Laid(1, 60, piece);
        c.Tested(C::BlendedOnly); c.Laid(2, 6, [] { return LaidOverFacts{}; }); c.Tested(C::BlendedWrites);
        CHECK(c.OverMark(C::BlendedOnly) == 1 && c.OverMark(C::BlendedWrites) == 1 && c.OverMark(C::OpaqueWrites) == 0 && c.OverMark(C::OpaqueOnly) == 0);
    }},
    {"more pipelines than places: the rest are counted, not lost in silence", [] {
        LaidOverCensus c;
        for (uint64_t k = 1; k <= LaidOverCensus::kGroups + 5; ++k) c.Laid(k, 3, [] { return LaidOverFacts{}; });
        CHECK(c.Groups() == LaidOverCensus::kGroups && c.LeftOut() == 5);
    }},
}); }
