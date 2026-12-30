// When Neural Rendering forgets what it built up (core/effect_history.hpp).
#include "test_support.hpp"
#include "core/effect_history.hpp"
#include <cstring>
#include <string>

using namespace na::effect_history;

int main() { return test::run({
    {"the first picture has nothing before it", [] {
        CHECK(!Follows({}, {1, 1}));
        CHECK(!Follows({}, {5, 1}));
    }},
    {"a game that shows every scene twice, or a menu in between, does not start over each time", [] {
        CHECK(Follows({10, 10}, {12, 11}));
        CHECK(Follows({10, 10}, {25, 11}));
    }},
    {"a DLSS picture it was not given is a gap", [] {
        CHECK(!Follows({10, 10}, {12, 12}));
        CHECK(!Follows({10, 10}, {13, 13}));
    }},
    {"two views in one picture are no gap", [] {
        CHECK(Follows({10, 20}, {11, 22}));
        CHECK(!Follows({10, 20}, {12, 24}));
    }},
    {"a count that began again starts over", [] {
        CHECK(!Follows({500, 500}, {1, 1}));
    }},
    {"the log's words name only what happened, and never write past their room", [] {
        Counts c;
        char text[96], tiny[6];
        c.Text(text, sizeof text);
        CHECK(!text[0]);
        c.Note(Why::Gap); c.Note(Why::Gap); c.Note(Why::Interface);
        c.Text(text, sizeof text);
        CHECK(std::string(text) == "gap=2 interface=1");
        CHECK(c.Total() == 3 && c.Of(Why::Gap) == 2);
        c.Text(tiny, sizeof tiny);
        CHECK(std::strlen(tiny) < sizeof tiny);
    }},
}); }
