// Camera interlopers (SE5 menu, run p25748): a second camera flips into the main camera's slot
// for 1-3 frames with a fixed offset (translation 356.5; fov +1.378 then -1.378). Pure logic.
#include "test_support.hpp"
#include "host_dx12/j2/camera_interloper.hpp"
using na::j2::CameraPose;
using na::j2::InterloperFilter;
using V = InterloperFilter::Verdict;
namespace {
CameraPose pose(double x, double y, double z, double fov = 0.8) {
    CameraPose p; p.position = {x, y, z}; p.forward = {0, 0, 1}; p.fov = fov; return p;
}
}
int main() {
    return test::run({
        {"a camera that flips away and back is learned; later flips keep the main camera", [] {
            InterloperFilter f;
            const CameraPose main = pose(10, 2, 5), other = pose(10 + 356.5, 2, 5);
            uint64_t fr = 1;
            CHECK(f.Judge(main, fr++) == V::First);
            for (int i = 0; i < 10; ++i) CHECK(f.Judge(main, fr++) == V::Continuous);
            CHECK(f.Judge(other, fr++) == V::Cut);          // first flip: indistinguishable from a real cut
            CHECK(f.Judge(other, fr++) == V::Continuous);
            CHECK(f.Judge(main, fr++) == V::Cut);           // back: the jump target is learned
            CHECK(f.KnownCount() == 0);                     // once may have been a glance
            CHECK(f.Judge(other, fr++) == V::Cut);
            CHECK(f.Judge(main, fr++) == V::Cut);           // twice: a second camera
            CHECK(f.KnownCount() == 1 && f.Learned() == 1);
            unsigned cuts = 0, kept = 0;
            for (int round = 0; round < 50; ++round) {
                for (int i = 0; i < 6; ++i) { const auto v = f.Judge(main, fr++); cuts += v == V::Cut; }
                for (int i = 0; i < 1 + round % 3; ++i) { CHECK(f.IsInterloper(other, fr)); const auto v = f.Judge(other, fr++); kept += v == V::Interloper; cuts += v == V::Cut; }
            }
            CHECK(cuts == 0);
            CHECK(kept == f.Rejected() && kept > 0);
            CHECK(!f.IsInterloper(main, fr));
        }},
        {"the offset follows a moving main camera (a follow camera keeps its offset)", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            double x = 0;
            auto main = [&] { return pose(x, 0, 0); };
            auto other = [&] { return pose(x + 100, 0, 0); };
            f.Judge(main(), fr++);
            for (int i = 0; i < 2; ++i) { f.Judge(other(), fr++); f.Judge(main(), fr++); } // learned
            CHECK(f.KnownCount() == 1);
            for (int i = 0; i < 200; ++i) {
                x += 3; // walking: continuous
                CHECK(f.Judge(main(), fr++) == V::Continuous);
                if (i % 7 == 0) CHECK(f.Judge(other(), fr++) == V::Interloper);
            }
        }},
        {"a second camera fixed to the player is known after the player has turned", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            const auto turned = [](double yaw, double ahead) { // 40 units in front of the player's camera, looking the same way
                CameraPose p; p.forward = {std::sin(yaw), 0, std::cos(yaw)}; p.fov = 0.8;
                p.position = {ahead * p.forward[0], 0, ahead * p.forward[2]};
                return p;
            };
            f.Judge(turned(0, 0), fr++);
            for (int i = 0; i < 2; ++i) { f.Judge(turned(0, 40), fr++); f.Judge(turned(0, 0), fr++); } // learned
            CHECK(f.KnownCount() == 1);
            for (int i = 0; i <= 50; ++i) CHECK(f.Judge(turned(i * .05, 0), fr++) == V::Continuous);
            CHECK(f.IsInterloper(turned(2.5, 40), fr));
            CHECK(!f.IsInterloper(turned(2.5, -40), fr)); // as far away, but behind
        }},
        {"in an engine that counts centimetres a fast car is not a row of cuts", [] {
            InterloperFilter metres, centimetres;
            uint64_t fr = 1;
            unsigned cuts = 0;
            for (int i = 0; i < 50; ++i, ++fr) {
                CameraPose p = pose(i * 60., 0, 0); // 60 cm a picture
                cuts += metres.Judge(p, fr) == V::Cut;
                p.near_plane = 10; // ten centimetres
                CHECK(centimetres.Judge(p, fr) != V::Cut);
            }
            CHECK(cuts == 49);
            CameraPose far_off = pose(50 * 60. + 4000, 0, 0); // a real jump is still one
            far_off.near_plane = 10;
            CHECK(centimetres.Judge(far_off, fr) == V::Cut);
        }},
        {"a fov-only interloper (+1.378 then back) is learned too", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            const CameraPose main = pose(0, 0, 0, 0.6), wide = pose(0, 0, 0, 0.6 + 1.378);
            f.Judge(main, fr++);
            for (int i = 0; i < 2; ++i) {
                CHECK(f.Judge(wide, fr++) == V::Cut);
                CHECK(f.Judge(main, fr++) == V::Cut);
            }
            CHECK(f.IsInterloper(wide, fr));
            CHECK(f.Judge(wide, fr++) == V::Interloper);
            CHECK(f.Judge(main, fr++) == V::Continuous);
        }},
        {"a real cut that stays is never learned, and the new view becomes main", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            const CameraPose a = pose(0, 0, 0), b = pose(500, 0, 0);
            f.Judge(a, fr++);
            CHECK(f.Judge(b, fr++) == V::Cut);
            for (int i = 0; i < 30; ++i) CHECK(f.Judge(b, fr++) == V::Continuous);
            CHECK(f.KnownCount() == 0);
            // Returning long after the window is another real cut, not an interloper.
            CHECK(f.Judge(a, fr++) == V::Cut);
            for (int i = 0; i < 30; ++i) CHECK(f.Judge(a, fr++) == V::Continuous);
            CHECK(f.KnownCount() == 0);
        }},
        {"another view shown for one picture does not hide a later cut to it", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            const CameraPose a = pose(0, 0, 0), b = pose(500, 0, 0);
            f.Judge(a, fr++);
            CHECK(f.Judge(b, fr++) == V::Cut && f.Judge(a, fr++) == V::Cut);
            for (int i = 0; i < 100; ++i) f.Judge(a, fr++);
            CHECK(!f.IsInterloper(b, fr) && f.Judge(b, fr) == V::Cut); // on its own picture
        }},
        {"a second camera that stays becomes the main one after a few pictures, however far away", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            const CameraPose a = pose(0, 0, 0), b = pose(5000, 0, 0);
            f.Judge(a, fr++);
            for (int i = 0; i < 2; ++i) { f.Judge(b, fr++); f.Judge(a, fr++); }
            for (int i = 0; i < 100; ++i) f.Judge(a, fr++);
            for (int i = 0; i < 3; ++i, ++fr) CHECK(f.IsInterloper(b, fr) && f.Judge(b, fr) == V::Interloper);
            CHECK(!f.IsInterloper(b, fr) && f.Judge(b, fr) == V::Cut);
            for (int i = 0; i < 30; ++i) CHECK(f.Judge(b, ++fr) == V::Continuous);
            // One whose visits last longer is still told apart: by its own longest.
            InterloperFilter g;
            fr = 1;
            g.Judge(a, fr++);
            for (int i = 0; i < 2; ++i) { for (int n = 0; n < 6; ++n) g.Judge(b, fr++); g.Judge(a, fr++); }
            for (int round = 0; round < 5; ++round) {
                for (int n = 0; n < 6; ++n) CHECK(g.Judge(b, fr++) == V::Interloper);
                CHECK(g.Judge(a, fr++) == V::Continuous);
            }
        }},
        {"starting on the interloper still learns the right camera", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            const CameraPose main = pose(0, 0, 0), other = pose(356.5, 0, 0);
            CHECK(f.Judge(other, fr++) == V::First);
            CHECK(f.Judge(main, fr++) == V::Cut);
            for (int i = 0; i < 20; ++i) f.Judge(main, fr++); // main dominates: no return within the window
            CHECK(f.KnownCount() == 0);
            for (int i = 0; i < 2; ++i) { f.Judge(other, fr++); f.Judge(main, fr++); }
            CHECK(f.IsInterloper(other, fr) && !f.IsInterloper(main, fr));
        }},
        {"reset forgets everything; at most four interlopers are kept", [] {
            InterloperFilter f;
            uint64_t fr = 1;
            f.Judge(pose(0, 0, 0), fr++);
            for (int k = 1; k <= 12; ++k) { f.Judge(pose(100.0 * ((k + 1) / 2), 0, 0), fr++); f.Judge(pose(0, 0, 0), fr++); }
            CHECK(f.KnownCount() == 4);
            f.Reset();
            CHECK(f.KnownCount() == 0 && !f.IsInterloper(pose(100, 0, 0), fr));
        }},
    });
}
