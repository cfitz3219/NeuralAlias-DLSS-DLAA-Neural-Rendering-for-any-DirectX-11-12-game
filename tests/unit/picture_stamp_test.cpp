// The name tag of a picture (core/picture_stamp.hpp): which picture is drawn, which one is shown, and things kept by tag.
#include "test_support.hpp"
#include "core/picture_stamp.hpp"

using na::picture::Clock;
using na::picture::EarlyStart;
using na::picture::Shelf;

int main() { return test::run({
    {"an ordinary game: the number moves on at Present", [] {
        Clock c;
        for (uint64_t p = 1; p < 100; ++p) {
            CHECK(!c.SceneStarts());
            CHECK(c.Drawing() == p);
            c.HandedOver();
            CHECK(c.Present() == p);
        }
    }},
    {"a game that begins the next picture before it shows this one", [] {
        Clock c;
        c.SceneStarts(); c.HandedOver();                  // picture 1
        for (uint64_t p = 1; p < 100; ++p) {
            CHECK(c.SceneStarts() && c.Drawing() == p + 1);  // picture p + 1 begins
            c.HandedOver();                               // and is handed over
            CHECK(c.Present() == p);                      // now picture p is shown
            CHECK(c.Drawing() == p + 1);
        }
        CHECK(c.Trusts());
    }},
    {"begun before the Present and handed over after it", [] {
        Clock c;
        c.HandedOver();
        for (uint64_t p = 1; p < 100; ++p) {
            CHECK(c.SceneStarts());
            CHECK(c.Present() == p);
            CHECK(c.Drawing() == p + 1);
            c.HandedOver();
        }
    }},
    {"a late layer behind a new depth clear changes nothing for the next picture", [] {
        Clock c;
        for (uint64_t p = 1; p < 100; ++p) {
            c.SceneStarts();
            CHECK(c.Drawing() == p);
            c.HandedOver();
            c.SceneStarts();                              // the weapon, never handed over
            CHECK(c.Present() == p);
        }
        CHECK(c.Trusts());
    }},
    {"a late layer that is handed over too: back to counting Presents", [] {
        Clock c;
        for (int i = 0; i < 40; ++i) {
            c.SceneStarts(); c.HandedOver();
            c.SceneStarts(); c.HandedOver();
            c.Present();
            CHECK(c.Ahead() <= Clock::kMostAhead);
        }
        CHECK(!c.Trusts());
        for (int i = 0; i < 40; ++i) {
            const uint64_t drawn = c.Drawing();
            c.SceneStarts(); c.HandedOver();
            c.SceneStarts(); c.HandedOver();
            CHECK(c.Present() == drawn);
        }
        for (uint32_t i = 0; i < Clock::kForgive; ++i) { c.HandedOver(); c.Present(); }
        CHECK(c.Trusts());
    }},
    {"menus and loading screens: Presents without a scene", [] {
        Clock c;
        c.HandedOver(); c.SceneStarts(); c.HandedOver();
        c.Present(); c.Present();
        for (int i = 0; i < 10; ++i) c.Present();
        CHECK(c.Ahead() == 0 && c.Shown() == 12);
        c.Restart(500);
        CHECK(c.Drawing() == 500 && c.Present() == 500);
    }},
    {"the early number needs proof, and an ordinary game never gets it", [] {
        EarlyStart e;
        for (uint32_t i = 0; i < 5000; ++i) {
            if (i % 200 == 0) e.Proof();                  // now and then is not enough
            CHECK(!e.Shown() && !e.Open());
        }
        for (uint32_t i = 0; i < EarlyStart::kProofs; ++i) e.Proof();
        CHECK(e.Shown() && e.Open());
        for (uint32_t i = 0; i < 5000; ++i) {
            if (i % 200 == 0) e.Mistake();
            CHECK(!e.Shown() && e.Open());                // it stays without new proof, and forgives a rare mistake
        }
    }},
    {"an early number that is wrong is taken back, longer each time", [] {
        EarlyStart e;
        uint32_t rest[2]{};
        for (uint32_t& r : rest) {
            while (!e.Open()) { e.Proof(); e.Shown(); ++r; }
            for (uint32_t i = 0; i < EarlyStart::kMistakes; ++i) e.Mistake();
            CHECK(e.Shown() && !e.Open());
        }
        uint32_t third = 0;
        while (!e.Open()) { e.Proof(); e.Shown(); ++third; }
        CHECK(rest[0] < 20 && rest[1] >= EarlyStart::kRest && third >= 2 * EarlyStart::kRest);
    }},
    {"a shelf gives back the thing of its picture", [] {
        Shelf<int, 3> s;
        CHECK(!s.Put(4, 40) && !s.Put(5, 50));
        int v = 0;
        CHECK(s.Take(4, v) && v == 40 && !s.Take(4, v));
        CHECK(s.Find(5) && *s.Find(5) == 50 && !s.Find(6));
    }},
    {"a full shelf lets the oldest go, and the same picture is replaced", [] {
        Shelf<int, 2> s;
        int out = 0;
        s.Put(1, 10); s.Put(2, 20);
        CHECK(s.Put(3, 30, &out) && out == 10 && s.Size() == 2);
        CHECK(s.Put(3, 31, &out) && out == 30 && *s.Find(3) == 31);
        CHECK(s.Any([](int x) { return x == 20; }));
        CHECK(s.Drop(2) == 1 && s.Size() == 1);
    }},
}); }
