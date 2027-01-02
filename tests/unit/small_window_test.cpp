// The judge of the smaller window (host_dx12/native_present/small_window.cpp): when does a level that the game was asked
// for go to the Fold? Only when the game had the time to follow, as play in front of the player, and did not.
#include "host_dx12/native_present/small_window.hpp"
#include "test_support.hpp"

namespace sw = na::native_present::small_window;

namespace {
struct Play {
    uint64_t now = 1000;
    uint32_t level = 0;
    bool scene = true, menu = false, counts = true;
    Play()
    {
        sw::Reset();
        sw::Buffers(now, 2560, 1440, 2560, 1440);
        Run(6000);
    }
    void Frame() { sw::Frame(now, level, scene, menu, false, 5.0, 0.0, counts); }
    void Run(uint64_t ms, uint64_t step = 16)
    {
        for (const uint64_t end = now + ms; now < end;) { now += step; Frame(); }
    }
    // The player picks Quality: the game is told, and both messages are taken.
    void Ask()
    {
        level = 1;
        Frame();
        sw::Told(now, 1708, 960, true, true);
        Run(500);
        sw::AllSent(now);
    }
    void Follow() { sw::Buffers(now, 1708, 960, 2560, 1440); }
    // Quality on screen.
    void Level() { Ask(); Follow(); sw::Scene(1708, 960); }
};
bool Fell(sw::Why why) { const auto s = sw::Get(); return s.verdict == sw::Verdict::Fold && s.why == why; }
bool Still() { return sw::Get().verdict != sw::Verdict::Fold; }
} // namespace

int main()
{
    return test::run({
        {"a game that plays on at full size goes to the Fold", [] {
            Play p;
            p.Ask();
            p.Run(1900);
            CHECK(Still());
            p.Run(300);
            CHECK(Fell(sw::Why::NotFollowed));
        }},
        {"a game that rounds the size told and is told its own has followed", [] {
            for (int retold = 0; retold < 2; ++retold) {
                Play p;
                p.Ask();
                if (retold) sw::Told(p.now, 1712, 976, true, false); // overlay small_take_rounding
                sw::Buffers(p.now, 1712, 976, 2560, 1440);
                sw::Scene(1712, 976);
                p.Run(13000);
                CHECK(retold ? Still() && sw::Get().followed_at != 0 : Fell(sw::Why::NotFollowed));
            }
        }},
        {"a refusal in fullscreen holds for fullscreen: one try in a window, none on the way back", [] {
            Play p;
            sw::Fullscreen(p.now, true);
            p.Ask();
            sw::KeepsResizing(p.now);
            CHECK(Fell(sw::Why::Unsettled));
            p.Run(500);
            CHECK(sw::Current().fold);
            sw::Fullscreen(p.now, false);
            CHECK(Still() && sw::Current().reduce && !sw::Current().fold);
            p.Follow();
            p.Run(3000);
            CHECK(Still());
            for (int i = 0; i < 5; ++i) { // back and forth
                sw::Fullscreen(p.now, true);
                CHECK(Fell(sw::Why::Unsettled) && !sw::Current().fold && !sw::Current().reduce); // full size first, then the Fold
                sw::Buffers(p.now, 2560, 1440, 2560, 1440);
                CHECK(sw::Current().fold);
                sw::Fullscreen(p.now, false);
                CHECK(Still());
                p.Follow();
            }
            p.Ask();
            sw::KeepsResizing(p.now); // refused in the window too: neither is tried again
            sw::Fullscreen(p.now, true);
            sw::Fullscreen(p.now, false);
            CHECK(Fell(sw::Why::Unsettled));
        }},
        {"leaving fullscreen does not lift another verdict", [] {
            Play p;
            sw::Fullscreen(p.now, true);
            p.Ask();
            sw::DeviceLost(p.now);
            sw::Fullscreen(p.now, false);
            CHECK(Fell(sw::Why::DeviceRemoved));
        }},
        {"an open menu is not a refusal", [] {
            Play p;
            p.menu = true;
            p.Ask();
            p.Run(5000);
            CHECK(Still());
            p.menu = false;
            p.Run(1000);
            p.Follow();
            p.Run(1000);
            CHECK(Still());
        }},
        {"a game that stands still while it builds its pictures anew is not a refusal", [] {
            Play p;
            p.Ask();
            p.now += 2600; // one long frame
            p.Frame();
            CHECK(Still());
            p.Follow();
            p.Run(500);
            CHECK(Still());
        }},
        {"nothing is waited for without end", [] {
            Play p;
            p.menu = true;
            p.Ask();
            p.Run(sw::Limits::kFollowMaxMs);
            CHECK(Fell(sw::Why::NotFollowed));
        }},
        {"a loading screen does not say that the scene stays full", [] {
            Play p;
            p.Ask();
            p.Follow();
            p.scene = false;
            p.Run(8000);
            CHECK(Still());
            p.scene = true;
            p.Run(500);
            sw::Scene(1708, 960);
            p.Run(1000);
            CHECK(Still());
        }},
        {"a scene that stays full while the window is small goes to the Fold", [] {
            Play p;
            p.Ask();
            p.Follow();
            sw::Scene(2560, 1440);
            p.Run(2200);
            CHECK(Fell(sw::Why::StaysFull));
        }},
        {"a level slower than DLAA is checked at full size, and given up only if DLAA is faster there", [] {
            Play p;
            p.Run(6000);
            p.Level();
            p.Run(17000, 25); // 40 against 62 frames per second
            CHECK(sw::Get().checking);
            sw::Buffers(p.now, 2560, 1440, 2560, 1440);
            p.Run(7000);
            CHECK(Fell(sw::Why::Slower));
        }},
        {"a check that finds full size slower than the level ends after two seconds of it", [] {
            Play p;
            p.Run(6000);
            p.Level();
            p.Run(17000, 25);
            CHECK(sw::Get().checking);
            sw::Buffers(p.now, 2560, 1440, 2560, 1440);
            p.Run(5200, 90); // full size crawls
            CHECK(!sw::Get().checking && Still());
            CHECK(sw::Get().checks_passed == 1);
        }},
        {"a level that is still coming back from a stumble is not checked", [] {
            Play p;
            p.Run(6000);
            p.Level();
            p.Run(8000, 40);
            for (uint64_t step : {38, 36, 32, 28, 24, 22, 20}) p.Run(1000, step);
            CHECK(!sw::Get().checking);
            p.Run(5000, 20);
            CHECK(!sw::Get().checking);
            p.Run(16000, 20); // steady now, and slower than DLAA
            CHECK(sw::Get().checking);
        }},
        {"no check where full size has no room on the card, unless the level crawls", [] {
            Play p;
            p.Run(6000);
            p.Level();
            sw::RoomForFullSize(false);
            p.Run(40000, 25);
            CHECK(sw::Get().checks == 0 && sw::Get().checks_no_room >= 1 && Still());
            sw::RoomForFullSize(true);
            p.Run(31000, 25); // room again: asked again
            CHECK(sw::Get().checks == 1);
            Play q;
            q.Run(6000);
            q.Level();
            sw::RoomForFullSize(false);
            q.Run(17000, 50); // 20 against 62
            CHECK(sw::Get().checking);
            sw::RoomForFullSize(true);
        }},
    });
}
