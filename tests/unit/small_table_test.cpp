#include "core/small_table.hpp"
#include "test_support.hpp"

int main() { return test::run({
    {"the chain in use keeps its place however many others come and go", [] {
        na::SmallTable<8> table;
        int held[8] = {};
        const auto add = [&](int id) { const size_t i = table.Take([&](size_t k) { return held[k] == 0; }); held[i] = id; return i; };
        const size_t game = add(1);
        for (int other = 2; other < 60; ++other) { // made and dropped, as a video player or a browser window does
            const size_t i = add(other);
            CHECK(i != game);
            held[i] = 0;
        }
        CHECK(held[game] == 1);
    }},
    {"when all are held, the one not asked for the longest gives way", [] {
        na::SmallTable<8> table;
        int held[8] = {};
        const auto add = [&](int id) { const size_t i = table.Take([&](size_t k) { return held[k] == 0; }); held[i] = id; return i; };
        const size_t game = add(1);
        for (int other = 2; other < 40; ++other) { // never dropped: their end was not seen
            table.Used(game);                       // the game shows a picture
            CHECK(add(other) != game);
        }
        CHECK(held[game] == 1);
    }},
}); }
