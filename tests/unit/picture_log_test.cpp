// Notes kept per picture (core/picture_log.hpp) and the count of games that work a picture ahead (core/works_ahead.hpp).
#include "test_support.hpp"
#include "core/picture_log.hpp"
#include "core/works_ahead.hpp"

int main() { return test::run({
    {"a late question gets the note of its own picture", [] {
        na::PictureLog<int, 8> log;
        for (uint64_t p = 1; p <= 10; ++p) log.Note(p, int(p) * 10);
        int v = 0;
        CHECK(log.Find(7, v) && v == 70);
        CHECK(log.Find(10, v) && v == 100);
        CHECK(log.Find(3, v) && v == 30);
    }},
    {"a picture that was not noted, or is too old, has no note", [] {
        na::PictureLog<int, 8> log;
        int v = 5;
        CHECK(!log.Find(0, v));
        log.Note(1, 1);
        log.Note(9, 9);
        CHECK(!log.Find(1, v) && !log.Find(17, v) && v == 5);
        log.Clear();
        CHECK(!log.Find(9, v));
    }},
    {"the count speaks once per answer", [] {
        na::WorksAhead w;
        int lines = 0;
        for (uint32_t i = 0; i < na::WorksAhead::kWindow * 3; ++i) lines += w.Note(false, false, true);
        CHECK(lines == 1);
        CHECK(w.Last().pictures == na::WorksAhead::kWindow && !w.Last().handed_early);
        for (uint32_t i = 0; i < na::WorksAhead::kWindow * 2; ++i) lines += w.Note(true, i % 10 == 0, i & 1);
        CHECK(lines == 2);
        CHECK(w.Last().without_dlss == na::WorksAhead::kWindow / 2);
        CHECK(na::WorksAhead::Word(w.Last().recorded_early)[0] == 'm' && na::WorksAhead::Word(w.Last().handed_early)[0] == 's');
    }},
}); }
