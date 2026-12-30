// When Neural Rendering forgets what it built up (core/effect_history.hpp).
#include "test_support.hpp"
#include "core/effect_history.hpp"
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
    {"a few pictures without new inputs are bridged, a menu is not", [] {
        Bridge b;
        for (unsigned i = 0; i < Bridge::kMost; ++i) { CHECK(b.May()); b.Note(); }
        CHECK(!b.May());
        b.Over();
        CHECK(b.May() && b.Run() == 0);
    }},
    {"after bridged pictures the next one carries on, also when DLSS got their inputs late, but not after more", [] {
        Bridge b;
        CHECK(b.Follows({10, 10}, {11, 11}) && !b.Follows({10, 10}, {12, 12}));
        b.Note();
        CHECK(b.Follows({10, 10}, {12, 11}));  // DLSS never got the one in between
        CHECK(b.Follows({10, 10}, {12, 12}));  // it did, too late
        CHECK(!b.Follows({10, 10}, {13, 13}));
        CHECK(!b.Follows({500, 500}, {1, 1}));
        CHECK(!b.Follows({}, {1, 1}));
    }},
    {"which part of the motion is the other possibility", [] {
        Bridge b;
        CHECK(b.Share(true) == 0.f && b.Share(false) == 1.f);
        b.Note();
        CHECK(b.Share(true) == 0.f && b.Share(false) == 0.5f);
    }},
    {"a count that began again starts over", [] {
        CHECK(!Follows({500, 500}, {1, 1}));
    }},
    {"the log's words name only what happened, and never write past their room", [] {
        Counts c;
        char text[96], tiny[8];
        c.Text(text, sizeof text);
        CHECK(!text[0]);
        c.Note(Why::Gap); c.Note(Why::Gap); c.Note(Why::Interface);
        c.Text(text, sizeof text);
        CHECK(std::string(text) == "gap=2 interface=1");
        CHECK(c.Total() == 3 && c.Of(Why::Gap) == 2);
        c.Text(tiny, sizeof tiny);
        CHECK(std::string(tiny) == "gap=2");
    }},
    {"a slider moved step by step starts the look over once, after it rests", [] {
        Settle s(300);
        CHECK(s.Use(50, true, 1000) == 50);           // the first value is taken at once
        CHECK(s.Use(60, true, 1010) == 50);           // moving: the one in use stays
        CHECK(s.Use(80, true, 1100) == 50);
        CHECK(s.Use(100, true, 1300) == 50);
        CHECK(s.Use(100, true, 1599) == 50);
        CHECK(s.Use(100, true, 1600) == 100);         // rested 0.3 s: taken
        CHECK(s.Use(100, true, 1601) == 100);
    }},
    {"a value that does not make it forget, or a restart anyway, takes the new one at once", [] {
        Settle s(300);
        s.Use(30, true, 0);
        CHECK(s.Use(40, false, 10) == 40);
        CHECK(s.Use(90, true, 20) == 40);
        CHECK(s.Use(95, false, 30) == 95);             // starting over anyway: nothing to keep
        CHECK(s.Used() == 95 && s.Has());
    }},
}); }
