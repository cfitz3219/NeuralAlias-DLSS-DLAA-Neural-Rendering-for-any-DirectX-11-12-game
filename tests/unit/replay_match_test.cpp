// Which draw of a picture is which draw of the one before (core/replay_match.hpp).
#include "test_support.hpp"
#include "core/replay_match.hpp"
using namespace na::replay_match;
namespace {
struct Draw { uint64_t sig = 0, vb = 0, shape = 0; uint32_t verts = 300, width = 1920, height = 1080; };
std::vector<Twins> Look(const std::vector<Draw>& cur, const std::vector<Draw>& prev, bool whole, uint32_t* by_shape = nullptr)
{
    return Find(cur, prev, 1920, 1080, whole, by_shape);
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
        {"no shape known: no second look", [] { CHECK(Look({{1, 10, 0}}, {{2, 10, 0}}, true).empty()); }},
        {"a name that happens to be zero is a name", [] { CHECK(Look({{0, 10, 5}}, {{0, 10, 5}}, false).size() == 1); }},
        {"a picture is whole when nothing was left out since the last one", [] {
            Whole w;
            CHECK(!w.Next(0) && w.Next(0) && !w.Next(3) && w.Next(3));
        }},
    });
}
