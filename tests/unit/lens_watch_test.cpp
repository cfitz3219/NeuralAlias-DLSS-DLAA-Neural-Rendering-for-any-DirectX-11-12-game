// What the logs say about a change of lens (providers/camera/lens_watch.hpp). Synthetic data only.
#include "test_support.hpp"
#include "providers/camera/lens_watch.hpp"

using na::camera::LensWatch;

int main()
{
    return test::run({
        {"an aim is told with what happened to the camera during it", [] {
            LensWatch watch;
            LensWatch::Stay left{};
            uint64_t frame = 0;
            unsigned told = 0;
            const auto show = [&](double fov, int pictures, bool used = true) {
                for (int i = 0; i < pictures; ++i) told += watch.Observe(fov, used, ++frame, left);
            };
            show(1.0, 100);
            CHECK(told == 0);
            for (const double fov : {0.9, 0.8, 0.7, 0.6}) show(fov, 1); // raising the sights
            show(0, 5);                 // the camera is lost ...
            show(0.55, 20, false);      // ... found, but the pictures are measured
            CHECK(told == 1);           // told once the new lens has settled: the hip
            CHECK(left.from == 0 && left.to == 1.0 && left.pictures == 100 && left.without == 0 && left.aside == 0);
            show(0.55, 60);
            CHECK(told == 1);
            show(1.0, 8);               // and back in one picture
            CHECK(told == 2);
            CHECK(left.from == 1.0 && left.to == 0.55 && left.changing == 9);
            CHECK(left.pictures == 89 && left.without == 5 && left.aside == 20);
            CHECK(watch.Now().from == 0.55 && watch.Now().to == 1.0 && watch.Now().pictures == 8);
        }},
        {"a lens that breathes, one odd picture and a second look at a picture are no change", [] {
            LensWatch watch;
            LensWatch::Stay left{};
            uint64_t frame = 0;
            for (int i = 0; i < 200; ++i) CHECK(!watch.Observe(1.0 + 0.002 * (i % 3), true, ++frame, left));
            CHECK(!watch.Observe(0.4, true, ++frame, left));
            for (int i = 0; i < 40; ++i) CHECK(!watch.Observe(0.4, true, frame, left)); // the same picture again
            for (int i = 0; i < 40; ++i) CHECK(!watch.Observe(1.0, true, ++frame, left));
            CHECK(watch.Now().pictures == 241 && watch.Now().without == 0);
        }},
    });
}
