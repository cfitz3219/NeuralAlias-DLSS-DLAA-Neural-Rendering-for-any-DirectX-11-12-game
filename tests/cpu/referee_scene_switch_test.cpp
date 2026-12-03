#include "test_support.hpp"
#include "core/fold_shading.hpp"
#include "core/referee_kind.hpp"
#include "core/referee_placement.hpp"
#include "core/replay_governor.hpp"
#include "core/screen_motion.hpp"
#include "core/temporal_jitter.hpp"

using namespace na::referee;
namespace {
shadow::ScreenVote SparsePicture(unsigned changed, float background, bool show_output, TileLocations locations = {}) {
    std::vector<float> pixels(kResultFloats, background);
    auto* output = pixels.data() + BlockOffset(kTileOutput);
    auto* screen = pixels.data() + BlockOffset(kTileScreen);
    for (unsigned tile = 0; tile < kTiles; ++tile) if (changed & (1u << tile)) {
        for (unsigned i = tile*kTile*kTile; i < (tile+1)*kTile*kTile; ++i) {
            output[i] += .3f;
            if (show_output) screen[i] = output[i];
        }
    }
    Sample sample{};
    sample.data = pixels.data();
    sample.have_screen = sample.tiles_comparable = true;
    return shadow::DistinguishTrialOutput({}, sample, 1280, 720, locations);
}
}
int main() { return test::run({
    {"fog, darkness and bright panels do not turn local delivery into whole-screen proof", [] {
        using V = shadow::ScreenVote;
        TileLocations inset{};
        inset.cell[0] = 31 * kThumbW + 59 + 1;
        inset.cell[7] = 37 * kThumbW + 65 + 1;
        for (float background : {-4.f, .0f, 3.f}) {
            CHECK(SparsePicture(0, background, true) == V::Unknown);
            CHECK(SparsePicture(0x33, background, true) == V::Unknown); // left split
            CHECK(SparsePicture(0x0f, background, false) == V::Unknown); // upper inset
            CHECK(SparsePicture(0x81, background, true, inset) == V::Unknown); // centered inset
            CHECK(SparsePicture(0x81, background, true) == V::Output);
            CHECK(SparsePicture(0x81, background, false) == V::Input);
        }
    }},
    {"two alternating placements keep separate retry clocks and reject old receipts", [] {
        PlacementTrial placement;
        const PlacementScope first{11,12,1}, second{21,22,1};
        CHECK(placement.BeginVerified(first, 1, 1000));
        const auto old_ticket = placement.Ticket(2 + RouteTrial::warmup_frames);
        CHECK(old_ticket != 0);
        CHECK(!placement.BeginVerified(second, 2, 1001));
        placement.Invalidate(1100);
        CHECK(!placement.KeepProvedRoles(first, true, 60, 2000));
        CHECK(placement.BeginVerified(second, 100, 9200));
        placement.Invalidate(9300);
        CHECK(placement.BeginVerified(first, 200, 17400));
        CHECK(placement.Ticket(201 + RouteTrial::warmup_frames) != old_ticket);
        placement.Invalidate(17500);
        CHECK(!placement.BeginVerified(first, 300, 26000));
        CHECK(!placement.KeepProvedRoles(first, true, 300, 26000));
        CHECK(placement.BeginVerified(second, 300, 26000));
        placement.ClearPresentation();
        CHECK(placement.BeginVerified(first, 1, 27000));
        CHECK(placement.Ticket(2 + RouteTrial::warmup_frames) != old_ticket);
    }},
    {"a flat interface over changing world frames delays speculative Replay but scouts for sprites", [] {
        FrameKind kind;
        std::vector<float> pixels(kResultFloats, 0.f);
        for (unsigned w = 0; w < FrameKind::kRaise + 1; ++w) {
            for (unsigned i = 0; i < 8; ++i) {
                auto* input = pixels.data() + BlockOffset(kThumbInput);
                std::fill(input, input + kThumbFloats, i & 1 ? .75f : .25f);
                kind.Add(pixels.data(), true, false, 1280, 720, {});
            }
            kind.Close();
        }
        const bool panel = kind.Has(Trait::Interface) && kind.Has(Trait::LowTexture);
        CHECK(panel);
        na::replay_governor::Governor on_evidence, scout;
        for (unsigned second = 0; second < 14; ++second) {
            scout.Step(75,-1,-1,panel);
            on_evidence.Step(75,-1,-1,panel);
            CHECK(!scout.On() && !on_evidence.On());
        }
        CHECK(scout.Reason() == na::replay_governor::Why::SparseInterface);
        scout.Step(75,-1,-1,panel);
        on_evidence.Step(75,35,-1,panel);
        CHECK(scout.On() && on_evidence.On());
        for (unsigned i = 0; i < 10; ++i) {
            scout.Step(75,-1,-1,panel);
            on_evidence.Step(75,-1,3,panel);
        }
        CHECK(!scout.On() && scout.Reason() == na::replay_governor::Why::ScoutInconclusive);
        CHECK(scout.RestLeft() == 60 && on_evidence.On());
    }},
    {"side scrolling and fixed-angle panning retain measured motion at constant depth", [] {
        using namespace na::motion::screen;
        for (const float vertical : {0.f, 4.f}) {
            std::vector<na::motion::screen::Sample> points;
            for (unsigned y = 4; y < 180; y += 8)
                for (unsigned x = 4; x < 320; x += 8)
                    points.push_back({float(x), float(y), .5f, -7.f, vertical, true});
            const auto model = Fit(points.data(), points.size(), 320, 180);
            CHECK(model.valid);
            for (const unsigned x : {12u, 160u, 303u}) {
                float vx = 0, vy = 0;
                Evaluate(model, float(x), 90.f, .5f, 320, 180, vx, vy);
                CHECK(std::abs(vx + 7.f) < .05f && std::abs(vy - vertical) < .05f);
            }
            for (auto& point : points) point.confirmed = false;
            CHECK(!Fit(points.data(), points.size(), 320, 180).valid);
        }
    }},
    {"a 30 fps game through a second presenter stays below Replay's floor", [] {
        using namespace na::replay_governor;
        FrameClock clock;
        Governor governor;
        uint32_t fps = 0, seconds = 0;
        for (unsigned i = 0; i <= 300; ++i) {
            const uint64_t time = 1000 + uint64_t(i)*1000/30;
            const auto sample = clock.Frame(true, time, fps);
            CHECK(clock.Frame(false, time, fps) == FrameClock::Sample::Skip);
            if (sample == FrameClock::Sample::Second) {
                ++seconds;
                CHECK(fps == 30);
                governor.Step(fps, 40);
                CHECK(!governor.On());
            }
        }
        CHECK(seconds == 10);
        CHECK(clock.Frame(false, 14000, fps) == FrameClock::Sample::Baseline);
        CHECK(clock.Frame(true, 14010, fps) == FrameClock::Sample::Baseline);
        CHECK(clock.Frame(true, 18000, fps) == FrameClock::Sample::Baseline);
    }},
    {"four minutes of noisy flow and frame rate near the cutoff do not flap Replay", [] {
        na::replay_governor::Governor governor;
        for (unsigned minute = 0; minute < 4; ++minute) {
            unsigned flips = 0;
            for (unsigned second = 0; second < 60; ++second) {
                const bool before = governor.On();
                const unsigned fps = second < 12 ? 61 : second < 16 ? 50 : 51 + second % 7;
                governor.Step(fps, second < 16 ? 20 : 4 + int(second % 5), 4);
                flips += governor.On() != before;
            }
            CHECK(flips <= 2);
        }
        CHECK(governor.FpsStops() > 0);
    }},
    {"all level orders retain their Halton and R2 period on a return visit", [] {
        std::array<unsigned,4> levels{0,1,2,3};
        constexpr unsigned expected[]{16,20,32,24};
        unsigned orders = 0;
        do {
            for (bool r2 : {false,true}) for (auto level : levels) {
                const auto n = na::fold::JitterCycle(level);
                CHECK(n == expected[level]);
                for (unsigned frame = 0; frame < n; ++frame) {
                    const auto sample = r2 ? neural_alias::temporal_jitter_r2 : neural_alias::temporal_jitter;
                    const auto a = sample(frame, n), b = sample(frame+n, n);
                    CHECK(a.x_pixels == b.x_pixels && a.y_pixels == b.y_pixels);
                }
            }
            ++orders;
        } while (std::next_permutation(levels.begin(),levels.end()));
        CHECK(orders == 24);
    }}
}); }
