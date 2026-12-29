#include "test_support.hpp"
#include "core/jitter_domain.hpp"
using namespace na::jitter;
int main() {
    return test::run({
        {"late source evidence does not certify or overwrite a raster sample", [] {
            ColourDomain d; const Source s{10,2293,941,28}; d.Bind(s);
            const Sample written{.3125f,-.351852f};
            CHECK(d.Resolve(written).x==written.x);
            CHECK(!d.Observe(s,{60,100000,95000,1000,1000}));
            CHECK(d.Get()==Convention::Unknown);
            CHECK(d.Observe(s,{120,100000,94000,1000,1000}));
            CHECK(d.Get()==Convention::Unjittered && d.Resolve(written).x==0);
            CHECK(written.x==.3125f); // raster write is retained for calibration/other stages
        }},
        {"early and final colour retain independent jitter conventions", [] {
            ColourDomain early,final; const Source a{10,2293,941,10},b{10,2293,941,28}; early.Bind(a);final.Bind(b);
            early.Observe(a,{60,100000,1000,95000,1000}); CHECK(early.Observe(a,{120,100000,1000,95000,1000}));
            final.Observe(b,{60,100000,95000,1000,1000}); CHECK(final.Observe(b,{120,100000,95000,1000,1000}));
            CHECK(early.Resolve({.25f,.5f}).x==.25f && final.Resolve({.25f,.5f}).x==0);
        }},
        {"source changes reject old asynchronous windows and reacquire", [] {
            ColourDomain d; const Source a{10,2293,941,28},b{11,2293,941,28};d.Bind(a);
            d.Observe(a,{60,100000,95000,1000,1000});d.Bind(b);
            CHECK(!d.Observe(a,{120,100000,95000,1000,1000}));
            CHECK(!d.Observe(b,{121,100000,95000,1000,1000}));
            CHECK(!d.Observe(b,{120,100000,95000,1000,1000})); // late window cannot advance streak
            CHECK(d.Get()==Convention::Unknown);
            CHECK(d.Observe(b,{180,100000,95000,1000,1000}));
            const auto epoch=d.Epoch();CHECK(!d.Observe(b,{240,100000,95000,1000,1000}) && d.Epoch()==epoch);
        }},
        {"ambiguous movement does not oscillate a qualified source", [] {
            ColourDomain d; const Source s{10,2293,941,28};d.Bind(s);
            d.Observe(s,{60,100000,95000,1000,1000});d.Observe(s,{120,100000,95000,1000,1000});
            const auto epoch=d.Epoch();
            CHECK(!d.Observe(s,{180,100000,1000,95000,1000}));
            CHECK(!d.Observe(s,{240,100000,30000,30000,30000}));
            CHECK(!d.Observe(s,{300,100000,1000,95000,1000}));
            CHECK(d.Get()==Convention::Unjittered && d.Epoch()==epoch);
            CHECK(d.Observe(s,{360,100000,1000,95000,1000}));
            CHECK(d.Get()==Convention::Raster && d.Resolve({.25f,.5f}).y==.5f);
        }},
        {"a remembered verdict survives source changes and still yields to new evidence", [] {
            ColourDomain a(7), b(7), other(8);
            const Source s1{10,2293,941,28}, s2{11,2000,820,28}, s3{12,2000,820,10};
            { // memory is off until the host loads its settings: nothing is kept
                ColourDomain x(7), y(7); x.Bind(s1);
                x.Observe(s1,{60,100000,95000,1000,1000}); CHECK(x.Observe(s1,{120,100000,95000,1000,1000}));
                y.Bind(s2); CHECK(y.Get()==Convention::Unknown);
            }
            na::jitter::Remembered().enabled.store(true);
            a.Bind(s1);
            a.Observe(s1,{60,100000,95000,1000,1000}); CHECK(a.Observe(s1,{120,100000,95000,1000,1000}));
            b.Bind(s2); // new selection and size, same stage and format: no relearning
            CHECK(b.Get()==Convention::Unjittered && b.Resolve({.25f,.5f}).x==0);
            other.Bind(s2); CHECK(other.Get()==Convention::Unknown); // other stage: independent
            b.Bind(s3); CHECK(b.Get()==Convention::Unknown); // other format and nothing saved for the stage
            na::jitter::Remembered().Put(7, 0, static_cast<uint32_t>(Convention::Unjittered)); // game record
            na::jitter::Remembered().Put(7, 0, static_cast<uint32_t>(Convention::Opposite), true); // old settings only fill a gap
            const Source s4{13,2000,820,24}; b.Bind(s4); CHECK(b.Get()==Convention::Unjittered);
            CHECK(!b.Observe(s4,{45,100000,30000,30000,30000}) && b.Get()==Convention::Unjittered);
            CHECK(b.Observe(s4,{60,100000,1000,95000,1000}) && b.Get()==Convention::Unknown);
            ColourDomain another(7);
            another.Bind({14,1280,720,24});
            CHECK(another.Get()==Convention::Unknown); // never seed the withdrawn launch recipe again
            CHECK(b.Observe(s4,{120,100000,1000,95000,1000}) && b.Get()==Convention::Raster);
        }},
        {"a verified legacy launch hint is offered to the shared recipe writer once", [] {
            static uint32_t stage = 0, convention = 0, saves = 0;
            OnRemember().store([](uint32_t s, uint32_t c) { stage = s; convention = c; ++saves; });
            Remembered().enabled.store(true);
            Remembered().Put(9, 0, uint32_t(Convention::Unjittered), true);
            ColourDomain domain(9);
            const Source source{99, 1280, 720, 28};
            domain.Bind(source);
            for (uint64_t frame = 60; frame <= 120; frame += 60)
                CHECK(!domain.Observe(source, {frame, 100000, 95000, 1000, 1000}));
            CHECK(saves == 0);
            CHECK(!domain.Observe(source, {180, 100000, 95000, 1000, 1000}));
            CHECK(!domain.Observe(source, {240, 100000, 95000, 1000, 1000}));
            CHECK(saves == 1 && stage == 9 && convention == uint32_t(Convention::Unjittered));
            OnRemember().store(nullptr);
        }},
        {"opposite sign is established separately rather than guessed from any shifted match", [] {
            ColourDomain d;const Source s{1,640,360,28};d.Bind(s);
            d.Observe(s,{60,100000,1000,1000,95000});CHECK(d.Observe(s,{120,100000,1000,1000,95000}));
            CHECK(d.Resolve({.25f,-.5f}).x==-.25f && d.Resolve({.25f,-.5f}).y==.5f);
        }},
        {"two pictures are compared when the place of each is known", [] {
            const PictureSample shifted{true, {.25f, -.5f}}, still{true, {}}, none{false, {}}, guessed{false, {.25f, -.5f}};
            // The camera comes and goes while no draw carries a sample: every pair stays (before, each change lost DLSS's history).
            CHECK(Comparable(none, still) && Comparable(still, none) && Comparable(none, none));
            CHECK(Comparable(none, shifted) && Comparable(shifted, none));
            // A sample nobody saw in the draws, beside one that was seen: its sign is a guess.
            CHECK(!Comparable(guessed, shifted) && !Comparable(shifted, guessed));
            CHECK(Comparable(guessed, guessed) && Comparable(guessed, none));
            CHECK(Exact(shifted) && Exact(none) && !Exact(guessed));
        }},
    });
}
