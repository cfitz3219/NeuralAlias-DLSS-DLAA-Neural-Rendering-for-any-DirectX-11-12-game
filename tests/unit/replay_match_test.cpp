// Which draw of a picture is which draw of the one before (core/replay_match.hpp).
#include "test_support.hpp"
#include "core/replay_copies.hpp"
#include "core/replay_match.hpp"
using namespace na::replay_match;
namespace {
struct Draw { uint64_t sig = 0, vb = 0, shape = 0; uint32_t verts = 300, width = 1920, height = 1080; };
std::vector<Twins> Look(const std::vector<Draw>& cur, const std::vector<Draw>& prev, bool whole, uint32_t* by_shape = nullptr)
{
    return Find(cur, prev, 1920, 1080, {whole, {}}, {whole, {}}, by_shape);
}
}
int main()
{
    return test::run({
        {"a name that comes once in both pictures is the same draw, wherever it stands", [] {
            const auto t = Look({{1, 10, 5}, {2, 10, 6}}, {{2, 10, 6}, {9, 9, 9}, {1, 10, 5}}, false);
            CHECK(t.size() == 2 && t[0].cur == 0 && t[0].prev == 2 && t[1].cur == 1 && t[1].prev == 0);
        }},
        {"a name that comes twice is left out, by name and by shape", [] {
            CHECK(Look({{1, 10, 5}, {1, 10, 5}}, {{1, 10, 5}}, true).empty());
            CHECK(Look({{1, 10, 5}}, {{1, 10, 5}, {1, 10, 5}}, true).empty());
            // One of them drawn with another program in the next picture: which one it was is not known.
            CHECK(Look({{2, 10, 5}}, {{1, 10, 5}, {1, 10, 5}}, true).empty());
        }},
        {"another count, buffer or picture size is another draw", [] {
            CHECK(Look({{1, 10, 5, 300}}, {{1, 10, 5, 600}}, true).empty());
            CHECK(Look({{1, 10, 5}}, {{1, 11, 5}}, true).empty());
            CHECK(Look({{1, 10, 5, 300, 512, 512}}, {{1, 10, 5, 300, 512, 512}}, true).empty());
        }},
        {"programs that take turns: every draw still finds its twin", [] {
            uint32_t by_shape = 0;
            std::vector<Draw> even, odd;
            for (uint64_t i = 0; i < 50; ++i) { even.push_back({100 + i, i, 500 + i}); odd.push_back({200 + i, i, 500 + i}); }
            const auto t = Look(even, odd, true, &by_shape);
            CHECK(t.size() == 50 && by_shape == 50);
            for (const auto& x : t) CHECK(x.cur == x.prev);
            CHECK(Look(even, odd, false, &by_shape).empty() && by_shape == 0); // a draw may be missing: no guess
        }},
        {"a depth pre-pass and the draw after it, same shape: only the one that is left over is looked for", [] {
            uint32_t by_shape = 0;
            const auto t = Look({{1, 10, 5}, {2, 10, 5}}, {{1, 10, 5}, {3, 10, 5}}, true, &by_shape);
            CHECK(t.size() == 2 && by_shape == 1 && t[0].prev == 0 && t[1].prev == 1);
        }},
        {"two left over with one shape: nothing says which is which", [] {
            CHECK(Look({{1, 10, 5}, {2, 10, 5}}, {{3, 10, 5}, {4, 10, 5}}, true).empty());
            CHECK(Look({{1, 10, 5}}, {{3, 10, 5}, {4, 10, 5}}, true).empty());
        }},
        {"a mesh of which several came keeps only its own shape from the second look, in this picture or the one before", [] {
            // A wood and a lone object, both with a program that takes turns; one tree is left over beside the wood.
            uint32_t by_shape = 0;
            const Kept wood{true, {Crowd(5, 10)}}, all{true, {}};
            const std::vector<Draw> now{{1, 10, 5}, {2, 11, 6}}, before{{3, 10, 5}, {4, 11, 6}};
            for (const bool earlier : {false, true}) {
                const auto t = Find(now, before, 1920, 1080, earlier ? all : wood, earlier ? wood : all, &by_shape);
                CHECK(t.size() == 1 && by_shape == 1 && t[0].cur == 1 && t[0].prev == 1);
            }
            // The same shape in other buffers is another mesh.
            CHECK(Find(now, before, 1920, 1080, Kept{true, {Crowd(5, 11)}}, all, &by_shape).size() == 2);
            // Draws left out for the budget have no name: no second look at all.
            CHECK(Find(now, before, 1920, 1080, Kept{false, {}}, all, &by_shape).empty());
        }},
        {"the copies left out of a picture are named, each kind once", [] {
            na::replay_copies::Table table;
            const auto draws = [&](uint64_t picture, int trees) {
                table.Look(9, 9, 100, 100, picture, 99);
                for (int i = 0; i < trees; ++i) table.Look(1, 10, 100, 100, picture, 77);
            };
            draws(1, 5);
            CHECK(table.TakeCrowds(1) == std::vector<uint64_t>{77} && table.TakeCrowds(1).empty());
            draws(2, 1); // more than one came in the last picture: still left out, and named
            CHECK(table.TakeCrowds(2) == std::vector<uint64_t>{77});
            draws(3, 1);
            CHECK(table.TakeCrowds(3).empty());
            draws(4, 2);
            CHECK(table.TakeCrowds(3).empty()); // another picture's are nobody's
            draws(5, 1);
            CHECK(table.TakeCrowds(5) == std::vector<uint64_t>{77});
        }},
        {"no shape known: no second look", [] { CHECK(Look({{1, 10, 0}}, {{2, 10, 0}}, true).empty()); }},
        {"a name that happens to be zero is a name", [] { CHECK(Look({{0, 10, 5}}, {{0, 10, 5}}, false).size() == 1); }},
        {"a picture is whole when nothing was left out since the last one", [] {
            Whole w;
            CHECK(!w.Next(0) && w.Next(0) && !w.Next(3) && w.Next(3));
        }},
    });
}
