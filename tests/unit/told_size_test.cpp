// What a game is told about its size. A small Windows and a game that owns its resolution: it compares what it wants with
// one of the things it can ask, on every picture, and rebuilds its buffers when they differ. It must come to rest.
#include "test_support.hpp"
#include "host_dx12/native_present/resize_loop.hpp"
#include "host_dx12/native_present/told_size.hpp"
#include "host_dx12/native_present/own_size.hpp"
#include "host_dx12/native_present/size_controller.hpp"
using namespace na::native_present::told;
namespace {
constexpr Extent kDesktop{3440, 1440};
enum class Asks { Buffers, Desc, Client, CurrentMode, ModeList };
struct World {
    Facts f{};
    Extent window = kDesktop; // the real one
    int rebuilds = 0;
    Told now() const { Facts g = f; g.window = window; return Tell(g); }
    void resize(Extent asked) // the game's ResizeBuffers, then its GetBuffer
    {
        const Told t = now();
        Extent chain = ChainFor(t, f.mode, asked, false);
        if (!Valid(chain)) chain = window; // Windows fills it in
        f.buffers = t.level ? t.client : chain;
        f.chain = chain;
        f.asked = false;
        ++rebuilds;
    }
    bool content(Asks how, Extent own) const
    {
        const Told t = now();
        switch (how) {
        case Asks::Buffers: return Same(f.buffers, own);
        case Asks::Desc: return Same(t.level ? t.client : f.chain, own);
        case Asks::Client: return Same(t.client, f.buffers);
        case Asks::CurrentMode: return Same(t.client, f.buffers); // the current mode told is the pretended one
        case Asks::ModeList: return Same(ListedMode(t, {1920, 1200}), {1920, 1200});
        }
        return false;
    }
    int play(Asks how, Extent own) // rebuilds in a hundred pictures
    {
        rebuilds = 0;
        for (int i = 0; i < 100; ++i) if (!content(how, own)) resize(own);
        return rebuilds;
    }
};
World fullscreen(Extent mode) { World w; w.f.mode = mode; w.f.chain = w.f.buffers = mode; return w; }
}
int main()
{
    return test::run({
        {"a game that goes from a small resolution of its own to a larger one gets it at once", [] {
            for (const Asks how : {Asks::Buffers, Asks::Desc}) {
                World w; w.f.chain = w.f.buffers = {1920, 1200}; // a borderless window over the screen
                CHECK(w.play(how, {3440, 1440}) == 1);
                CHECK(w.play(how, {1680, 1050}) == 1);
                CHECK(w.play(how, {1920, 1200}) == 1);
                CHECK(!w.now().level);
                CHECK(Same(w.now().client, kDesktop)); // its window is the screen, whatever its buffers are
            }
        }},
        {"in a pretended fullscreen window, screen and current mode are the mode it chose", [] {
            for (const Asks how : {Asks::Buffers, Asks::Desc, Asks::Client, Asks::CurrentMode, Asks::ModeList}) {
                World w = fullscreen({1920, 1200});
                CHECK(w.play(how, {1920, 1200}) == 0);
                w.f.mode = kDesktop; // another resolution picked
                CHECK(w.play(how, kDesktop) <= 1);
                w.f.mode = {1680, 1050};
                CHECK(w.play(how, {1680, 1050}) <= 1);
            }
        }},
        {"a rebuild without a size takes the mode in a pretended fullscreen, the window's size otherwise", [] {
            World w = fullscreen({1920, 1200});
            w.resize({});
            CHECK(Same(w.f.chain, {1920, 1200}));
            w.f.mode = {};
            CHECK(Same(ChainFor(w.now(), {}, {}, false), {}));
        }},
        {"a smaller picture of ours: everything told is that size, the real chain stays full", [] {
            World w; w.f.chain = w.f.buffers = kDesktop;
            w.f.asked = true; w.f.ask = {2294, 960}; w.f.ask_full = kDesktop;
            CHECK(w.now().level && Same(w.now().client, {2294, 960}) && Same(w.now().screen, kDesktop));
            CHECK(Same(ListedMode(w.now(), kDesktop), {2294, 960}));
            w.resize({2294, 960});
            CHECK(Same(w.f.chain, kDesktop) && Same(w.f.buffers, {2294, 960}));
            CHECK(w.now().level && w.play(Asks::Desc, {2294, 960}) == 0);
            // And the way back: full size told while the buffers are still small.
            w.f.asked = true; w.f.ask = w.f.ask_full = kDesktop;
            CHECK(!w.now().level && Same(w.now().client, kDesktop));
            w.resize(kDesktop);
            CHECK(Same(w.f.buffers, kDesktop) && !w.now().level);
        }},
        {"a smaller picture inside a pretended fullscreen is made from its mode, and the list finds it", [] {
            World w = fullscreen({1920, 1200});
            w.f.asked = true; w.f.ask = {960, 600}; w.f.ask_full = {1920, 1200};
            CHECK(Same(w.now().screen, {1920, 1200}) && Same(ListedMode(w.now(), {1920, 1200}), {960, 600}));
            CHECK(Same(MeantMode(w.now(), {960, 600}), {1920, 1200}));
            CHECK(Same(MeantMode(w.now(), ListedMode(w.now(), kDesktop)), kDesktop));
            w.resize({960, 600});
            CHECK(Same(w.f.chain, {1920, 1200}) && Same(w.f.buffers, {960, 600}));
        }},
        {"a pretended fullscreen's screen is its mode, also while the window does not cover the monitor", [] {
            const Extent small_one{1920, 1200};
            const auto screen = [](Ratio r) { return Extent{uint32_t(kDesktop.w * r.x + .5), uint32_t(kDesktop.h * r.y + .5)}; };
            CHECK(Same(screen(ScreenRatio(kDesktop, small_one, kDesktop, true)), kDesktop)); // was 6163x1728
            CHECK(Same(screen(ScreenRatio(small_one, kDesktop, kDesktop, true)), small_one));
            const Ratio half = ScreenRatio({960, 600}, small_one, kDesktop, false); // a window with a smaller picture of ours
            CHECK(half.x == .5 && half.y == .5);
            CHECK(ScreenRatio({}, small_one, kDesktop, true).x == 1 && ScreenRatio(small_one, kDesktop, {}, true).x == 1);
        }},
        {"a resize waits on while waiting helps, and only then", [] {
            using na::native_present::ResizePatience;
            CHECK(ResizePatience::Again(2000, 2000) && ResizePatience::Again(6000, 18000));
            CHECK(!ResizePatience::Again(0, 0) && !ResizePatience::Again(3, 6003)); // lost device: refused at once
            CHECK(!ResizePatience::Again(2000, 20000));
        }},
        {"a size of ours passed again late goes to the full chain; the same numbers as a player's choice stay", [] {
            namespace ctl = na::native_present::ctl;
            const ctl::Extent k4{3840, 2160}, two_thirds{2560, 1440};
            uint64_t t = 1000;
            ctl::Reset(k4, k4, 1.f);
            CHECK(!ctl::AskedSmall(two_thirds)); // 1440p picked on a 4K screen, no level ever used
            ctl::Choose(two_thirds, .667f, t); ctl::Asked(1, t); ctl::Allocated(two_thirds, t);
            CHECK(ctl::AskedSmall(two_thirds));
            for (int i = 0; i < 3; ++i) { ctl::Observe(two_thirds); ctl::Tick(t += 16); }
            ctl::Choose(k4, 1.f, t); ctl::Asked(2, t);
            CHECK(ctl::AskedSmall({2561, 1440})); // still on its way back
            const ctl::Extent own{1920, 1080}; // back at full size the game takes its own setting
            ctl::Allocated(own, t);
            ctl::Action a{};
            for (int i = 0; i < 3; ++i) { ctl::Observe(own); a = ctl::Tick(t += 16); }
            CHECK(a.kind == ctl::ActionKind::Commit && ctl::Same(a.size, own) && ctl::AtOwnSize(ctl::Get()));
            CHECK(!ctl::AskedSmall(two_thirds));
        }},
        {"a fullscreen game that rebuilds in circles is told the size it asks for, until it asks for another", [] {
            InsistedMode insisted;
            const Extent chosen{3440, 1440}, wanted{1920, 1200};
            CHECK(!Valid(insisted.Release(chosen, wanted)));
            CHECK(!Valid(insisted.Take(chosen, wanted, true))); // a level of ours is given up first
            CHECK(!Valid(insisted.Take({}, wanted, false)) && !Valid(insisted.Take(chosen, chosen, false)) && !Valid(insisted.Take(chosen, {}, false)));
            const Extent mode = insisted.Take(chosen, wanted, false);
            CHECK(Same(mode, wanted));
            Facts f;
            f.window = chosen; f.mode = mode; f.chain = f.buffers = wanted;
            CHECK(Same(Tell(f).client, wanted) && Same(ChainFor(Tell(f), mode, wanted, false), wanted)); // content
            CHECK(!Valid(insisted.Release(mode, wanted)) && !Valid(insisted.Release(mode, {})));
            CHECK(Same(insisted.Release(mode, chosen), chosen) && !Valid(insisted.Release(chosen, {1280, 720})));
        }},
        {"a mode the game chose itself meanwhile stands", [] {
            InsistedMode insisted;
            CHECK(Valid(insisted.Take({3440, 1440}, {1920, 1200}, false)));
            CHECK(!Valid(insisted.Release({2560, 1440}, {2560, 1440})));
        }},
        {"the game's own smaller fullscreen size is enlarged when it has the screen's shape and DLSS can carry it", [] {
            namespace own = na::native_present::own;
            CHECK(own::Fills({1720, 720}, kDesktop) && own::Fills({2294, 960}, kDesktop) && own::Fills({2560, 1080}, kDesktop));
            CHECK(own::Fills({1280, 720}, {3840, 2160})); // a third each way
            CHECK(!own::Fills({1024, 576}, {3840, 2160})); // more than DLSS enlarges
            CHECK(!own::Fills({1920, 1080}, kDesktop) && !own::Fills({1920, 1200}, {2560, 1440})); // another shape
            CHECK(!own::Fills(kDesktop, kDesktop) && !own::Fills({3440, 1080}, kDesktop) && !own::Fills({3840, 2160}, kDesktop));
            CHECK(!own::Fills({}, kDesktop) && !own::Fills({1720, 720}, {}));
        }},
        {"enlarging changes nothing the game can ask, so it has no reason to rebuild", [] {
            for (const Extent picked : {Extent{1720, 720}, Extent{2294, 960}, Extent{2560, 1080}})
                for (const Asks how : {Asks::Buffers, Asks::Desc, Asks::Client, Asks::CurrentMode}) {
                    World w;
                    w.f.mode = picked; // its pretended fullscreen has the size the player picked
                    w.resize(picked);
                    CHECK(!w.now().level && Same(w.now().client, picked) && Same(w.now().screen, picked));
                    CHECK(w.play(how, picked) == 0);
                }
        }},
        {"the sizes of the levels are even, and the screen itself is no smaller one", [] {
            namespace own = na::native_present::own;
            CHECK(Same(own::LevelOf(kDesktop, .667), {2294, 960}) && Same(own::LevelOf(kDesktop, .5), {1720, 720}));
            CHECK(Same(own::LevelOf({1366, 768}, .667), {912, 512}));
            CHECK(Same(own::LevelOf(kDesktop, 1.), kDesktop) && Same(own::LevelOf({}, .5), {}));
        }},
        {"a level's size joins a display's list in its place, with every refresh rate of the screen, and only once", [] {
            namespace own = na::native_present::own;
            struct Mode { uint32_t Width, Height, Hz; };
            std::vector<Mode> list{{800, 600, 60}, {1920, 1080, 60}, {2560, 1080, 60}, {3440, 1440, 60}, {3440, 1440, 165}};
            own::AddSize(list, kDesktop, {1720, 720});
            own::AddSize(list, kDesktop, {2294, 960});
            CHECK(list.size() == 9);
            CHECK(list[1].Width == 1720 && list[1].Hz == 60 && list[2].Width == 1720 && list[2].Height == 720 && list[2].Hz == 165);
            CHECK(list[4].Width == 2294 && list[5].Width == 2294 && list[6].Width == 2560 && list[8].Hz == 165);
            own::AddSize(list, kDesktop, {1720, 720}); // the display has it now
            CHECK(list.size() == 9);
            std::vector<Mode> other{{800, 600, 60}}; // this format has no mode of the screen's size: nothing to offer
            own::AddSize(other, kDesktop, {1720, 720});
            CHECK(other.size() == 1);
        }},
        {"a size the player picked in the game is not taken for a level's, even with the same numbers", [] {
            namespace ctl = na::native_present::ctl;
            const ctl::Extent half{1720, 720};
            ctl::Reset({3440, 1440}, {3440, 1440}, 1.f);
            ctl::Choose(half, .5f, 1000); ctl::Asked(1, 1000); ctl::Allocated(half, 1000);
            CHECK(ctl::AskedSmall(half));
            ctl::OwnChoice();
            ctl::Reset(half, half, 1.f);
            CHECK(!ctl::AskedSmall(half) && !ctl::Get().ours);
        }},
        {"enlarging without DLSS ends after five seconds of play, not while DLSS starts or the menu is open", [] {
            na::native_present::own::Unused u;
            uint64_t t = 1000;
            const auto run = [&](uint64_t ms, bool filling, bool upscaled, bool playing, bool starting) {
                bool up = false;
                for (const uint64_t end = t + ms; t < end; t += 16) up |= u.Note(t, filling, upscaled, playing, starting);
                return up;
            };
            CHECK(!run(60000, false, false, true, false)); // nothing enlarged
            CHECK(!run(4900, true, false, true, false) && !run(100, true, true, true, false)); // DLSS came in time
            CHECK(!run(60000, true, false, false, false)); // a menu, loading, another window
            CHECK(!run(29000, true, false, true, true));   // DLSS is being set up
            CHECK(run(5200, true, false, true, false));
        }},
    });
}
