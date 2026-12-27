// The referee's scoring (core/referee.hpp) on pictures made here, where the truth is known:
//   picture: the lit scene through a tone curve and a HUD matches the screen; a different layer
//            (other edges) and a layer without edges do not;
//   result:  a screen made from DLSS's output says so; a screen made from the input before DLSS
//            says that instead;
//   motion:  the right vectors predict the frame; no vectors while the picture moves, and half
//            vectors, are caught; a still scene is not judged;
//   jitter:  a picture rendered with the jitter DLSS was told follows it; rendered without it, or
//            with the opposite sign, is caught.
#include "test_support.hpp"
#include "core/referee_selection.hpp"
#include "core/referee_recovery.hpp"
#include "core/referee_memory.hpp"
#include "core/referee_companion.hpp"
#include "core/referee_placement.hpp"
#include "core/referee_present_times.hpp"
#include "core/referee_parity.hpp"
#include "core/referee_jitter.hpp"
#include "core/referee_mixed_raster.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using namespace na::referee;

namespace {
constexpr uint32_t W = 640, H = 360;

// A scene with texture at several scales and hard edges (the edges alias without anti-aliasing).
float Scene(float x, float y)
{
    float v = .06f + .35f * (.5f + .5f * std::sin(.37f * x + .11f * y)) * (.5f + .5f * std::cos(.23f * y - .05f * x));
    v += std::sin(.09f * x + .31f * y) > 0 ? .3f : 0.f;
    v += std::sin(.021f * x - .017f * y) > .4f ? .25f : 0.f;
    v += .1f * std::sin(.6f * x) * std::sin(.45f * y);
    return v;
}
// Another layer: edges of its own, unrelated to the scene's.
float OtherLayer(float x, float y) { return .3f + (std::sin(.13f * x - .29f * y) > 0 ? .4f : 0.f) + .2f * std::cos(.71f * y); }
// A layer with no edges to speak of.
float SmoothLayer(float x, float y) { return .5f + .4f * std::sin(.004f * x) * std::cos(.006f * y); }

template <class F>
Image Render(F f, float jx, float jy, float ux = 0, float uy = 0)
{
    // Pixel p shows the scene point at its centre minus the jitter; the scene moved by u.
    Image im{W, H, std::vector<float>(size_t(W) * H)};
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) im.v[size_t(y) * W + x] = f(float(x) + .5f - jx - ux, float(y) + .5f - jy - uy);
    return im;
}
template <class F>
Image RenderSmooth(F f)
{
    Image im{W, H, std::vector<float>(size_t(W) * H)};
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            float s = 0;
            for (int b = 0; b < 4; ++b)
                for (int a = 0; a < 4; ++a) s += f(float(x) + (float(a) + .5f) / 4, float(y) + (float(b) + .5f) / 4);
            im.v[size_t(y) * W + x] = s / 16;
        }
    return im;
}
// The game's tone curve, a small grain and a HUD panel over the upper left of the screen.
Image Screen(const Image& from)
{
    Image s = from;
    uint32_t seed = 12345;
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            float v = from.v[size_t(y) * W + x] * 1.4f;
            v = std::pow(v / (1 + v), 1 / 2.2f);
            seed = seed * 1664525u + 1013904223u;
            v += (float(seed >> 8) / 16777216.f - .5f) * .01f;
            if (x >= 100 && x < 180 && y >= 80 && y < 140) v = .8f;
            s.v[size_t(y) * W + x] = v;
        }
    return s;
}

struct Built {
    std::vector<float> data = std::vector<float>(kResultFloats, 0.f);
    Sample sample;
};
Built Build(const Image& input, const Image& output, const Image* screen, const MotionInputs* motion)
{
    Built b;
    SampleThumb(input, b.data.data() + BlockOffset(kThumbInput));
    SampleThumb(output, b.data.data() + BlockOffset(kThumbOutput));
    SampleTiles(input, b.data.data() + BlockOffset(kTileInput));
    SampleTiles(output, b.data.data() + BlockOffset(kTileOutput));
    if (screen) {
        SampleThumb(*screen, b.data.data() + BlockOffset(kThumbScreen));
        SampleTiles(*screen, b.data.data() + BlockOffset(kTileScreen));
    }
    if (motion) SamplePoints(*motion, b.data.data() + BlockOffset(kPoints));
    b.sample.data = b.data.data();
    b.sample.have_screen = screen != nullptr;
    b.sample.tiles_comparable = screen && screen->w == output.w && screen->h == output.h;
    b.sample.have_motion = motion != nullptr;
    if (motion) b.sample.jitter_change = std::hypot(motion->jitter_now[0] - motion->jitter_before[0], motion->jitter_now[1] - motion->jitter_before[1]);
    return b;
}
Verdicts JudgeOne(const Built& b, Window* keep = nullptr)
{
    Window w;
    w.Add(Score(b.sample));
    if (keep) *keep = w;
    return Judge(w);
}
std::vector<float> Vectors(float vx, float vy)
{
    std::vector<float> m(size_t(W) * H * 2);
    for (size_t i = 0; i < m.size(); i += 2) { m[i] = vx; m[i + 1] = vy; }
    return m;
}
int failures = 0;
void check(bool ok, const char* what)
{
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

void TestPictureScoring()
{
    auto line = [](const Window& w, const Verdicts& v) {
        static char buf[2048];
        Format(buf, sizeof buf, w, v);
        std::printf("  %s\n", buf);
    };

    static_assert(BlockOffset(kThumbOutput) == kThumbFloats, "layout");
    static_assert(BlockOffset(kPoints) == 3 * kThumbFloats + 3 * kTileFloats, "layout");
    static_assert(kResultFloats == 3 * kThumbFloats + 3 * kTileFloats + kPointFloats, "layout");

    { // A changing light can have the same frequency as the raster sample.
        const auto patch = [](float tx, float ty, float log_light, bool other = false) {
            std::array<float, kTile * kTile> pixels;
            for (unsigned y = 0; y < kTile; ++y) for (unsigned x = 0; x < kTile; ++x) {
                const float px = x - tx, py = y - ty;
                pixels[y * kTile + x] = log_light + (other ? std::sin(.9f * px + .5f * py) :
                    .3f * std::sin(.19f * px + .1f * py) + .4f * std::cos(.3f * py - .09f * px));
            }
            return pixels;
        };
        const auto original = patch(0, 0, 0);
        const auto flash = patch(0, 0, .5f);
        const auto shifted = patch(.36f, -.52f, .5f);
        const auto unrelated = patch(0, 0, 0, true);
        const auto flash_shift = MeasureTileShift(original.data(), flash.data());
        const auto translation = MeasureTileShift(original.data(), shifted.data());
        check(flash_shift.valid && std::hypot(flash_shift.x, flash_shift.y) < .001f,
              "geometry: a half-stop light shift does not move edges");
        check(translation.valid && std::fabs(translation.x - .36f) < .01f &&
              std::fabs(translation.y + .52f) < .01f && !MeasureTileShift(original.data(), unrelated.data()).valid,
              "geometry: recover subpixel translation under a flash, reject an unrelated picture");
        JitterVibration leaking, steady, camera, wrong_input, stable_screen;
        for (unsigned i = 0; i < 8; ++i) {
            const float x = i & 1 ? -.48f : .48f, y = i & 2 ? -.37f : .37f;
            const auto in = patch(x + .07f, y - .05f, .1f);
            const auto bad = patch(x * .4f + .07f, y * .4f - .05f, .5f);
            const auto correct = patch(.07f, -.05f, .5f);
            JitterDisplacement d{MeasureTileShift(original.data(), in.data()),
                MeasureTileShift(original.data(), bad.data()), MeasureTileShift(original.data(), bad.data()), x, y};
            leaking.Add(d);
            auto hidden = d;
            hidden.presented = {0, 0, true};
            stable_screen.Add(hidden);
            wrong_input.Add({{0, 0, true}, {0, 0, true}, {0, 0, true}, x, y});
            d.reconstructed = d.presented = MeasureTileShift(original.data(), correct.data());
            steady.Add(d);
            d.presented.x += .24f;
            camera.Add(d);
        }
        check(!wrong_input.Measure(false).locked && !stable_screen.Measure(false).locked,
              "input mismatch or reconstruction movement behind a steady screen cannot authorize a draw trial");
        const auto faulty = leaking.Measure(false), good = steady.Measure(false);
        check(leaking.Measure(true).locked && faulty.valid && faulty.locked && faulty.shift > .22f &&
              good.valid && !good.locked && std::fabs(good.shift) <= .1f * faulty.shift && !camera.Measure(false).locked,
              "geometry: judge phase-locked movement across both axes and exclude constant camera motion");
    }

    { // referee/faint-tile-witness: a smooth, low-contrast picture holds less edge than the tile bar everywhere.
        const auto smooth = [](unsigned x, unsigned y, float shift) { return .5f * std::sin(.16f * (x + shift)) * std::cos(.27f * y); };
        std::vector<float> data(kResultFloats, 0.f);
        Sample sample;
        sample.data = data.data();
        sample.have_screen = sample.tiles_comparable = true;
        const auto fill = [&](int screen_kind) {
            uint32_t seed = 4711;
            for (unsigned k = 0; k < kTiles; ++k) for (unsigned y = 0; y < kTile; ++y) for (unsigned x = 0; x < kTile; ++x) {
                const unsigned i = (k * kTile + y) * kTile + x;
                seed = seed * 1664525u + 1013904223u;
                const float grain = float(seed >> 8) / 16777216.f - .5f;
                // Kind 3: DLSS left the tile as it was, so the screen matches both images alike.
                const float out = smooth(x + 40 * k, y, 0), in = smooth(x + 40 * k, y, screen_kind == 3 ? 0.f : 8.f);
                data[BlockOffset(kTileOutput) + i] = out;
                data[BlockOffset(kTileInput) + i] = in;
                data[BlockOffset(kTileScreen) + i] = screen_kind == 1 ? in + .004f * grain : screen_kind == 2 ? .02f * grain : out + .004f * grain;
            }
        };
        fill(0);
        const bool faint = EdgeEnergy(data.data() + BlockOffset(kTileOutput), kTile, kTile) < Params().tile_energy;
        auto score = Score(sample);
        check(faint && score.tiles_textured == kTiles && score.tiles_output == kTiles && !score.tiles_neither &&
              shadow::VoteScreen(score) == shadow::ScreenVote::Output,
              "tiles under the edge bar still testify when the screen surely matches DLSS's output and not its input");
        fill(1);
        score = Score(sample);
        check(score.tiles_input == kTiles && shadow::VoteScreen(score) == shadow::ScreenVote::Input,
              "and when it surely matches the image before DLSS");
        fill(2);
        score = Score(sample);
        check(!score.tiles_textured && !score.tiles_neither && shadow::VoteScreen(score) == shadow::ScreenVote::Unknown,
              "a faint tile the screen does not surely match is left out, not counted as showing neither");
        fill(3);
        score = Score(sample);
        check(!score.tiles_textured && shadow::VoteScreen(score) == shadow::ScreenVote::Unknown,
              "a faint tile that matches both images alike decides nothing");
    }

    const float jx = .3f, jy = -.35f;
    const Image input = Render(Scene, jx, jy);       // what DLSS was given: one sample a pixel, jittered
    const Image output = RenderSmooth(Scene);         // what DLSS made: anti-aliased, unjittered
    const Image screen_out = Screen(output);          // the screen, made from DLSS's output
    const Image screen_in = Screen(input);            // the screen, made from the image before DLSS

    { // the right picture, and its output reached the screen
        Window w;
        const Verdicts v = JudgeOne(Build(input, output, &screen_out, nullptr), &w);
        line(w, v);
        check(v.picture == Verdict::Pass, "picture: the lit scene through a tone curve and a HUD matches the screen");
        check(v.result == Verdict::Pass, "result: a screen made from DLSS's output shows the output");
        check(v.motion == Verdict::NotMeasured && v.jitter == Verdict::NotMeasured, "no pair: motion and jitter not measured");
    }
    { // the output was lost: the screen shows the image before DLSS
        Window w;
        const Verdicts v = JudgeOne(Build(input, output, &screen_in, nullptr), &w);
        line(w, v);
        check(v.picture == Verdict::Pass, "picture: still the right picture");
        check(v.result == Verdict::Fail && w.total.tiles_input > w.total.tiles_output, "result: a screen made from the input shows the input, not the output");
    }
    { // DLSS ran on another layer (its own edges): the screen does not look like it
        const Image layer = Render(OtherLayer, jx, jy);
        Window w;
        const Verdicts v = JudgeOne(Build(layer, RenderSmooth(OtherLayer), &screen_out, nullptr), &w);
        line(w, v);
        check(v.picture == Verdict::Fail, "picture: another layer does not look like the screen");
        check(v.result == Verdict::Fail, "result: the screen shows neither that input nor that output");
    }
    { // DLSS ran on a layer without edges
        const Image layer = Render(SmoothLayer, jx, jy);
        Window w;
        const Verdicts v = JudgeOne(Build(layer, layer, &screen_out, nullptr), &w);
        line(w, v);
        check(v.picture == Verdict::Fail, "picture: a layer without edges does not look like the screen");
    }
    { // no screen sampled
        const Verdicts v = JudgeOne(Build(input, output, nullptr, nullptr));
        check(v.picture == Verdict::NotMeasured && v.result == Verdict::NotMeasured, "no screen: picture and result not measured");
    }

    {
        Window window;
        SampleScore ambiguous;
        ambiguous.tiles = ambiguous.tiles_textured = 8;
        SampleScore output_vote = ambiguous;
        output_vote.tiles_output = 8;
        window.Add(output_vote);
        for (int frame = 0; frame < 4; ++frame) window.Add(ambiguous);
        check(Judge(window).result == Verdict::Partial, "result: one decisive frame cannot speak for five");
        for (int frame = 0; frame < 3; ++frame) window.Add(output_vote);
        check(Judge(window).result == Verdict::Pass, "result: enough agreeing frames support a sampled pass");
    }

    {
        using namespace na::referee::shadow;
        const auto output_sample = Build(input, output, &screen_out, nullptr);
        const auto input_sample = Build(input, output, &screen_in, nullptr);
        const auto good = Score(output_sample.sample), bypass = Score(input_sample.sample);
        const Placement between{Path::Between, 0}, inline_route{Path::Inline, 31};
        Evidence current, alternative;
        current.context = {inline_route, 20, 21, 3, 0, W, H};
        alternative.context = {between, 20, 21, 3, 0, W, H};
        current.Add(good);
        check(!std::strcmp(Preview(current).action, "hold"), "shadow: one good sample cannot certify a route");
        for (int frame = 0; frame < 2; ++frame) current.Add(good);
        for (int frame = 0; frame < 3; ++frame) alternative.Add(good);
        check(!std::strcmp(Preview(current, &alternative).action, "keep"), "shadow: keep a verified current route");
        current.Add(bypass);
        check(!std::strcmp(Preview(current).action, "check_continuity") && Judge(current.measured).result == Verdict::Partial,
              "shadow: three visible outputs and a confirmed bypass report intermittent delivery");
        current.measured = {};
        for (int frame = 0; frame < 3; ++frame) current.Add(bypass);
        check(!std::strcmp(Preview(current).action, "check_placement"), "shadow: bypass alone does not establish another boundary");
        check(!std::strcmp(Preview(current, &alternative).action, "prefer"), "shadow: a verified same-scene alternative beats a bypassed route");
        ++alternative.context.generation;
        check(!std::strcmp(Preview(current, &alternative).action, "check_placement"), "shadow: a reset makes an older alternative ineligible");
        --alternative.context.generation;
        alternative.context.color++;
        check(!std::strcmp(Preview(current, &alternative).action, "check_placement"), "shadow: an alternative for another scene cannot replace the current one");
        RecentSamples recent;
        Context producer = current.context, different = producer;
        different.color++;
        Context other = producer;
        other.placement = between;
        uint64_t ordinal = 0, first;
        for (int repeat = 0; repeat < 3; ++repeat) {
            recent.Add(producer, ++ordinal, bypass, between);
            recent.Add(different, ++ordinal, bypass);
            recent.Add(other, ++ordinal, good);
        }
        const auto candidates = recent.For(producer, first);
        check(first == 1 && candidates.measured.samples == 3 &&
              !std::strcmp(recent.Choose(candidates).action, "prefer"),
              "shadow: rotating exact contexts retain independent screen evidence for the observed alternative");
        for (size_t i = 0; i < RecentSamples::capacity; ++i) recent.Add(different, ++ordinal, bypass);
        check(!recent.For(producer, first).measured.samples, "shadow: stale context ages out");
        different.generation++;
        recent.Add(different, ++ordinal, good);
        check(recent.For(different, first).measured.samples == 1, "shadow: new generation starts clean");
        recent.Add(different, ordinal, bypass);
        check(recent.For(different, first).measured.samples == 1, "shadow: repeated ordinal cannot vote twice");

        DeliveryContinuity alternating, grouped;
        DeliveryContinuity paused;
        for (uint64_t i = 0; i < 2250; ++i) {
            const bool suspended = i > 0 && i < 2245;
            const na::native11::PresentReceipt frame{i, true, i == 0 || i == 2245, suspended || i == 0};
            paused.Observe(&producer, frame.ordinal, frame.EligibleForDlaa(), frame.submitted);
            if (i == 0) check(frame.EligibleForDlaa(), "a delivered frame counts even if paused before Present");
        }
        check(paused.changes == 1 && paused.longest_miss == 4,
              "a long deliberate pause breaks the sequence; four genuine misses after resuming still count");
        for (uint64_t i = 0; i < 12; ++i) {
            alternating.Observe(&producer, i, true, i % 2 == 0);
            grouped.Observe(&producer, i, true, i < 6);
        }
        check(alternating.changes == 11 && alternating.longest_miss == 1 &&
              grouped.changes == 1 && grouped.longest_miss == 6,
              "coverage: distinguish rapid cycling and one long gap at identical submission rates");
        grouped.Observe(&producer, 12, false, false);
        grouped.Observe(&producer, 13, true, true);
        grouped.Observe(&different, 14, true, false);
        grouped.Observe(&different, 18, true, true);
        check(grouped.changes == 1 && grouped.longest_miss == 6,
              "coverage: menus, another chain and an ordinal gap cannot manufacture transitions");
        current.measured = {};
        for (int frame = 0; frame < 3; ++frame) current.Add(bypass, between);
        check(!std::strcmp(Preview(current).action, "probe"), "shadow: a repeated observed boundary is a probe candidate");
        current.Add(bypass, {Path::Inline, 45});
        check(!std::strcmp(Preview(current).action, "check_placement"), "shadow: conflicting boundary observations do not select a probe");
        current.measured = {};
        auto composite = good;
        composite.tiles_textured = 8;
        composite.tiles_input = 6;
        composite.tiles_output = 2;
        current.Add(composite);
        current.Add(composite);
        check(VoteScreen(composite) == ScreenVote::Unknown &&
              !std::strcmp(Preview(current).action, "check_composite"),
              "shadow: partial composition is evidence to inspect local stages, never a whole-route rollback");
        std::swap(composite.tiles_input, composite.tiles_output);
        check(VoteScreen(composite) == ScreenVote::Output,
              "shadow: strong positive delivery survives two disagreeing regions");
    }

    // Motion and jitter: the scene moved by u between the frames; the jitter changed.
    const float ux = 3.3f, uy = -1.7f;
    const float jb[2] = {.25f, -.3f}, jn[2] = {-.35f, .2f};
    const Image before = Render(Scene, jb[0], jb[1]);
    const Image now = Render(Scene, jn[0], jn[1], ux, uy);
    auto motion_case = [&](const Image& cur, const Image& prev, float vx, float vy, const float* told_now, const float* told_before, Window* w) {
        static std::vector<float> m;
        m = Vectors(vx, vy);
        MotionInputs mi;
        mi.current = &cur; mi.previous = &prev; mi.motion = &m; mi.motion_w = W; mi.motion_h = H;
        mi.jitter_now[0] = told_now[0]; mi.jitter_now[1] = told_now[1];
        mi.jitter_before[0] = told_before[0]; mi.jitter_before[1] = told_before[1];
        const Verdicts v = JudgeOne(Build(cur, cur, nullptr, &mi), w);
        line(*w, v);
        return v;
    };
    { // the right vectors (previous position minus current: -u)
        Window w;
        const Verdicts v = motion_case(now, before, -ux, -uy, jn, jb, &w);
        check(v.motion == Verdict::Pass, "motion: the right vectors predict the frame");
        check(v.jitter == Verdict::Pass, "jitter: the picture follows the jitter DLSS was told");
    }
    { // no vectors while the scene moved
        Window w;
        const Verdicts v = motion_case(now, before, 0, 0, jn, jb, &w);
        check(v.motion == Verdict::Fail, "motion: zero vectors on a moving picture are caught");
    }
    { // Adjacent materials independently brighten or dim, while a displaced texture still fails.
        Image relit = before, pan = now;
        for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) {
            const float gain = ((x / 37 + y / 29) % 2) ? 2.f : .5f;
            relit.v[y * W + x] *= gain;
            pan.v[y * W + x] *= gain;
        }
        Window w;
        auto v = motion_case(relit, before, 0, 0, jb, jb, &w);
        check(v.motion == Verdict::NotMeasured && w.total.light_compatible > w.total.still_points * .8f,
              "local lighting on static detail does not convict the motion source");
        v = motion_case(pan, before, 0, 0, jn, jb, &w);
        check(v.motion == Verdict::Fail, "a pan with missing vectors remains visible under patchy relighting");
        auto foliage = before;
        for (unsigned y = H / 4; y < H / 2; ++y)
            for (unsigned x = W / 4; x < W * 3 / 4; ++x) foliage.v[y * W + x] = now.v[y * W + x];
        v = motion_case(foliage, before, 0, 0, jb, jb, &w);
        check(v.motion == Verdict::NotMeasured && w.total.changed_still > 0 && w.total.changed_still < w.total.still_points / 3,
              "a moving patch surrounded by stationary detail is recorded without blaming the entire motion source");
    }
    { // A prior-frame position far outside the image supplies no evidence.
        Window w;
        const Verdicts v = motion_case(now, before, 1e30f, 0, jn, jb, &w);
        check(w.total.points == 0 && v.motion == Verdict::NotMeasured && v.jitter == Verdict::NotMeasured,
              "motion: off-screen projections cannot vote against a working motion source");
    }
    { // half the vectors
        Window w;
        const Verdicts v = motion_case(now, before, -ux / 2, -uy / 2, jn, jb, &w);
        check(v.motion == Verdict::Fail && w.total.twice_better * 2 >= w.total.moving, "motion: half vectors are caught as half the real motion");
        check(v.jitter == Verdict::NotMeasured, "jitter: not judged while the vectors are wrong");
    }
    { // twice the vectors
        Window w;
        const Verdicts v = motion_case(now, before, -2 * ux, -2 * uy, jn, jb, &w);
        check(v.motion == Verdict::Fail && w.total.half_better * 2 >= w.total.moving, "motion: doubled vectors are caught as twice the real motion");
    }
    { // vectors with the wrong sign
        Window w;
        const Verdicts v = motion_case(now, before, ux, uy, jn, jb, &w);
        check(v.motion == Verdict::Fail, "motion: vectors with the wrong sign are caught");
    }
    { // the picture was rendered without jitter, DLSS was told it had one
        const Image b0 = Render(Scene, 0, 0), n0 = Render(Scene, 0, 0, ux, uy);
        Window w;
        const Verdicts v = motion_case(n0, b0, -ux, -uy, jn, jb, &w);
        check(v.motion == Verdict::Pass, "motion: still predicted without jitter in the picture");
        check(v.jitter == Verdict::Fail && w.total.jitter_none > w.total.jitter_follows, "jitter: a picture without the jitter is caught");
    }
    { // the picture was rendered with the opposite jitter
        const float rb[2] = {-jb[0], -jb[1]}, rn[2] = {-jn[0], -jn[1]};
        const Image br = Render(Scene, rb[0], rb[1]), nr = Render(Scene, rn[0], rn[1], ux, uy);
        Window w;
        const Verdicts v = motion_case(nr, br, -ux, -uy, jn, jb, &w);
        check(v.jitter == Verdict::Fail && w.total.jitter_reverse > w.total.jitter_follows, "jitter: the opposite jitter is caught");
        check(w.total.half_better * 2 < w.total.moving && w.total.twice_better * 2 < w.total.moving,
              "motion: changing scale does not explain the opposite jitter");
    }
    { // a still scene: motion is not judged, the jitter still is
        const Image ns = Render(Scene, jn[0], jn[1]);
        Window w;
        const Verdicts v = motion_case(ns, before, 0, 0, jn, jb, &w);
        check(v.motion == Verdict::NotMeasured, "motion: a still scene is not judged");
        check(v.jitter == Verdict::Pass, "jitter: judged on a still scene too");
        check(w.AtRest() >= 200 && w.total.rest_none * 50 < w.AtRest(), "at rest: a healthy still view has nothing off the jitter");
        // The lower third of the picture is drawn off the jitter: the same on both frames.
        Image part_now = ns, part_before = before;
        const Image fixed = Render(Scene, 0, 0);
        for (unsigned y = H * 2 / 3; y < H; ++y)
            for (unsigned x = 0; x < W; ++x) part_now.v[y * W + x] = part_before.v[y * W + x] = fixed.v[y * W + x];
        Window off;
        motion_case(part_now, part_before, 0, 0, jn, jb, &off);
        const float share = off.AtRest() ? float(off.total.rest_none) / float(off.AtRest()) : 0.f;
        check(share > .2f && share < .45f, "at rest: the part of a still view that stands off the jitter is seen");
        // Pieces of 60 x 60 pixels, a twelfth of the picture together.
        part_now = ns; part_before = before;
        for (unsigned y = 0; y < H; ++y)
            for (unsigned x = 0; x < W; ++x)
                if ((x / 60) % 4 == 1 && (y / 60) % 3 == 1) part_now.v[y * W + x] = part_before.v[y * W + x] = fixed.v[y * W + x];
        Window pieces;
        motion_case(part_now, part_before, 0, 0, jn, jb, &pieces);
        const float small_share = pieces.AtRest() ? float(pieces.total.rest_none) / float(pieces.AtRest()) : 0.f;
        check(small_share > .04f && small_share < .13f, "at rest: so are scattered pieces, at about their true size");
    }
    { // DLSS's motion scale: vectors in a quarter of a pixel, scale 4
        static std::vector<float> m;
        m = Vectors(-ux / 4, -uy / 4);
        MotionInputs mi;
        mi.current = &now; mi.previous = &before; mi.motion = &m; mi.motion_w = W; mi.motion_h = H;
        mi.scale_x = mi.scale_y = 4;
        mi.jitter_now[0] = jn[0]; mi.jitter_now[1] = jn[1]; mi.jitter_before[0] = jb[0]; mi.jitter_before[1] = jb[1];
        const Verdicts v = JudgeOne(Build(now, now, nullptr, &mi));
        check(v.motion == Verdict::Pass, "motion: the motion scale is applied");
    }
    { // a window adds samples: one sample of each kind
        Window w;
        w.Add(Score(Build(input, output, &screen_out, nullptr).sample));
        w.Add(Score(Build(input, output, &screen_out, nullptr).sample));
        check(w.samples == 2 && w.screens == 2 && w.total.tiles == 2 * kTiles, "a window counts its samples");
        char buf[2048];
        check(Format(buf, sizeof buf, w, Judge(w)) > 0 && std::strstr(buf, "picture{verdict=pass") != nullptr, "the log line names the verdicts");
    }
    { // Highly textured but identical patches cannot distinguish a route.
        std::vector<float> data(kResultFloats);
        float* in = data.data() + BlockOffset(kThumbInput);
        float* out = data.data() + BlockOffset(kThumbOutput);
        float* shown = data.data() + BlockOffset(kThumbScreen);
        for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x) {
            const unsigned i = y * kThumbW + x;
            const auto u = x % 32, v = y % 36;
            const float stripe = (x & 2) ? 1.f : -1.f;
            in[i] = (u < 13 ? 1.f : .2f) * stripe;
            out[i] = (u >= 20 && u <= 27 && v >= 18 && v <= 27) ? in[i] * .3f : in[i];
            shown[i] = in[i];
        }
        const auto ordinary = FindTexturedTiles(data.data());
        const auto adaptive = FindTexturedTiles(data.data(), true, ordinary);
        unsigned witnesses = 0, controls = 0;
        for (unsigned k = 0; k < kTiles; ++k) {
            const unsigned p = adaptive.cell[k] - 1;
            if (adaptive.cell[k] == ordinary.cell[k]) ++controls;
            if (p < kThumbFloats && std::fabs(in[p] - out[p]) > .05f) ++witnesses;
        }
        check(witnesses == 4 && controls == 4, "ambiguous textured views: four probes find distinguishing detail and four retain independent coverage");
        // The screen's own cells (interface panels): no probe is moved under them. Here the left half is a panel.
        std::vector<uint8_t> own(kThumbFloats, 0);
        for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW / 2; ++x) own[y * kThumbW + x] = 1;
        const auto clear = FindTexturedTiles(data.data(), false, {}, own.data());
        unsigned under = 0, moved = 0;
        for (unsigned k = 0; k < kTiles; ++k) {
            if (!clear.cell[k]) continue;
            ++moved;
            if ((clear.cell[k] - 1) % kThumbW < kThumbW / 2 + 1) ++under;
        }
        check(moved == 4 && under == 0, "probes are placed only where the screen is not the screen's own (the four regions under the panel keep their places)");
    }
    { // A black scene under a black screen with only the interface showing is neither a match nor a mismatch.
        std::vector<float> data(kResultFloats, 0.f);
        float* in = data.data() + BlockOffset(kThumbInput);
        float* out = data.data() + BlockOffset(kThumbOutput);
        float* shown = data.data() + BlockOffset(kThumbScreen);
        const float black = LogLuma(0.f);
        for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x) {
            const unsigned i = y * kThumbW + x;
            in[i] = out[i] = black;
            shown[i] = y > 60 ? -2.f + float((x * 5 + y * 3) % 7) * .3f : black; // a HUD strip along the bottom
        }
        const Sample faded{data.data(), true, false, false, 0.f, nullptr};
        check(!std::isfinite(Score(faded).picture) && !std::isfinite(Score(faded).picture_output),
              "picture: a black scene (fade, loading, unlit night) under a black screen with a HUD is not measured");
        Window w;
        w.Add(Score(faded));
        check(Judge(w).picture == Verdict::NotMeasured, "picture: such samples do not count as 'does not look like the screen'");
        // The same black image under a screen full of lit detail is still a mismatch (an empty layer).
        for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x)
            shown[y * kThumbW + x] = -3.f + float((x * 3 + y * 11) % 5) * .4f;
        const Sample empty{data.data(), true, false, false, 0.f, nullptr};
        check(Score(empty).picture == 0.f, "picture: a black image under a lit screen still looks nothing like it");
    }
}

void TestRouteTrials()
{
    {
        using Phase = RouteTrial::Phase;
        constexpr unsigned region = 18;
        const auto exercise = [&](float candidate, float repeat, bool lost, bool changed,
                                  float new_flicker, Phase expected) {
            RouteTrial trial;
            uint64_t ordinal = 0;
            trial.Start(51, ordinal, 100);
            check(!trial.Ticket(ordinal) && !trial.UsesCandidate(), "trial: start from ordinary route with warmup");
            const auto window = [&](float amplitude, bool delivered = true, uint64_t layout = 1, float side_effect = 0.f) {
                ordinal += RouteTrial::warmup_frames + 1;
                const auto ticket = trial.Ticket(ordinal);
                for (unsigned i = 0; i < RouteTrial::samples; ++i) {
                    TrialSample frame;
                    frame.ordinal = ordinal++;
                    frame.configuration = layout;
                    frame.delivered = delivered;
                    frame.bypassed = !delivered;
                    frame.width = 3440;
                    frame.height = 1440;
                    for (unsigned j = 0; j < frame.change[region].size(); ++j)
                        frame.change[region][j] = (i + j) % 2 ? -amplitude : amplitude;
                    frame.change[63].fill(side_effect);
                    trial.Add(ticket ^ 8, frame, ordinal); // different experiment
                    trial.Add(ticket, frame, ordinal);
                    trial.Add(ticket, frame, ordinal); // same pair cannot vote twice
                }
            };
            window(.25f);
            check(trial.Current() == Phase::Candidate && trial.UsesCandidate(), "trial: repeated incumbent reversal unlocks replacement");
            window(candidate, !lost, changed ? 2u : 1u, new_flicker);
            if (trial.Current() == Phase::ConfirmBaseline) {
                check(!trial.UsesCandidate(), "trial: restore ordinary route for the independent recheck");
                window(repeat);
                trial.Tick(100 + RouteTrial::maximum_ms, true);
            }
            if (changed) {
                check(trial.Current() == Phase::Rejected, "trial: changing settings immediately returns the ordinary route");
                trial.Tick(100 + RouteTrial::maximum_ms, true);
            }
            check(trial.Current() == expected, trial.Reason());
            check(trial.UsesCandidate() == (expected == Phase::Kept), "trial: failed comparison falls back");
            if (expected == Phase::Kept) {
                check(std::fabs(trial.VerifiedReduction() - (1.f - candidate / (std::min)(.25f, repeat))) < .001f &&
                      (trial.ResidualBaseline() > 0.f) ==
                          (candidate > RouteTrial::residual_fraction * (std::min)(.25f, repeat) &&
                           candidate >= FlickerTransition::scoped_minimum),
                      "trial: measure the 90 percent target against both baselines in the affected area");
                auto monitored = trial;
                window(.24f);
                check(trial.Current() == Phase::Rejected && !trial.UsesCandidate(),
                      "trial: the same flicker returning after approval restores the ordinary route");
                trial = monitored;
                window(0.f, true, 2);
                check(trial.Current() == Phase::Rejected && !trial.UsesCandidate(),
                      "trial: approval cannot leak into new settings");
                trial = monitored;
                window(0.f);
                check(trial.Current() == Phase::Kept, "trial: a quiet verified winner stays in use");
                trial.Tick(110, false);
                check(trial.Current() == Phase::Rejected && !trial.UsesCandidate(), "trial: withdraw when a proved reader is lost");
                check(trial.CanStart(8100 + 11), "trial: temporary loss can qualify again in the same scene");
            }
        };
        exercise(.07f, .24f, false, false, .05f, Phase::Kept);
        exercise(.02f, .24f, false, false, .06f, Phase::Kept);
        exercise(.20f, .24f, false, false, 0.f, Phase::Rejected);
        exercise(.07f, .01f, false, false, 0.f, Phase::Rejected);
        exercise(.07f, .24f, true, false, 0.f, Phase::Rejected);
        exercise(.07f, .24f, false, true, 0.f, Phase::Rejected);
        exercise(.04f, .24f, false, false, .32f, Phase::Rejected);
        {
            std::array<float, kThumbFloats> original_view{}, lit_view{};
            for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x) {
                const unsigned i = y * kThumbW + x;
                original_view[i] = std::sin(.73f*x + .41f*y);
                lit_view[i] = original_view[i] + .08f + (x >= 64 && x < 80 && y >= 18 && y < 27 ? .22f : 0.f);
            }
            TrialSample s;
            check(MeasureTrialScreen(original_view.data(), lit_view.data(), s) && s.broad_light &&
                  s.quiet_regions < FlickerTransition::count * 3 / 4 &&
                  std::fabs(TrialMagnitude(s.change[20]) - .30f) < .001f,
                  "bright regions with the same structure preserve the raw magnitude for a proved lighting reader");
            for (unsigned i = 0; i < kThumbFloats; ++i) lit_view[i] = original_view[i] + .08f;
            check(!MeasureTrialScreen(original_view.data(), lit_view.data(), s) && !s.broad_light,
                  "uniform exposure change alone cannot start a local lighting correction");
        }
        {
            // referee/steady-structure: a smooth, low-contrast picture. One place flashes and
            // carries enough of the picture's edge to pull the whole-picture agreement under the bar.
            const auto texture = [](unsigned x, unsigned y) { return .10f * std::sin(1.9f * x) * std::sin(2.3f * y); };
            const auto shimmer = [](unsigned x, unsigned y) { return .01f * std::sin(1.7f * x + 2.3f * y); };
            const auto flashes = [](unsigned x, unsigned y) { return x >= 48 && x < 80 && y >= 27 && y < 36; };
            std::array<float, kThumbFloats> still{}, flashed{}, moved{}, appeared{}, blank{};
            for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x) {
                const unsigned i = y * kThumbW + x;
                const float flash = flashes(x, y) ? .85f : 0.f;
                still[i] = texture(x, y);
                flashed[i] = texture(x, y) + shimmer(x, y) + flash;
                // The same flash, and the right half of the picture now shows other detail
                // at the same brightness: a different layout.
                moved[i] = (x >= kThumbW / 2 ? texture(x + 1, y + 1) : texture(x, y)) + shimmer(x, y) + flash;
                // The left half was blank and now holds detail.
                blank[i] = x < kThumbW / 2 ? 0.f : texture(x, y);
                appeared[i] = texture(x, y) + shimmer(x, y) + flash;
            }
            TrialSample s;
            check(MeasureTrialScreen(still.data(), flashed.data(), s) && s.screen_structure < .90f && !s.broad_light &&
                  s.steady_regions >= FlickerTransition::count * 3 / 4 && s.steady_structure >= .90f &&
                  TrialMagnitude(s.change[27]) > .8f && TrialMagnitude(s.change[28]) > .8f,
                  "a light flashing in one place of a low-contrast picture is still the same picture, and its change is measured");
            check(MeasureTrialScreen(flashed.data(), still.data(), s) && s.screen_structure < .90f,
                  "the same holds when the light goes out again");
            {
                // The trace asks the same question of every stage: the flash that begins
                // after DLAA is located at the composition, in the place that flashed.
                std::vector<float> earlier(3 * kThumbFloats), later(3 * kThumbFloats);
                for (unsigned stage = 0; stage < 3; ++stage)
                    for (unsigned i = 0; i < kThumbFloats; ++i) {
                        earlier[stage * kThumbFloats + i] = still[i];
                        later[stage * kThumbFloats + i] = stage == 2 ? flashed[i] : still[i] + shimmer(i % kThumbW, i / kThumbW);
                    }
                const auto located = LocateTransition(earlier.data(), later.data());
                check(located.stage == FlickerStage::Composition && (located.region == 27 || located.region == 28) &&
                      located.stops[2] > .8f,
                      "the trace locates a flash that lowers the whole-picture agreement");
            }
            check(!MeasureTrialScreen(still.data(), moved.data(), s) && s.screen_structure < .90f &&
                  s.steady_regions && s.steady_structure < .90f,
                  "a flashing light cannot excuse a picture whose layout really changed");
            check(!MeasureTrialScreen(blank.data(), appeared.data(), s) && s.screen_structure < .90f,
                  "detail that appears where the picture was blank is a change of layout");
            for (unsigned i = 0; i < kThumbFloats; ++i) {
                blank[i] = 0.f;
                appeared[i] = flashes(i % kThumbW, i / kThumbW) ? .85f : 0.f;
            }
            check(!MeasureTrialScreen(blank.data(), appeared.data(), s),
                  "a flash on a picture with no detail at all leaves nothing to compare");
        }
        // A stationary two-region bypass has no flash. Exercise the actual trial transitions.
        const auto regional_case = [&](unsigned candidate, bool restore_original) {
            RouteTrial t;
            t.Start(57, 0, 100);
            uint64_t ordinal = 0;
            for (unsigned arm = 0; arm < 3 && t.Active(); ++arm) {
                ordinal += RouteTrial::warmup_frames + 1;
                for (unsigned i = 0; i < 4; ++i) {
                    TrialSample f;
                    f.ordinal = ++ordinal; f.width = 960; f.height = 540;
                    f.delivered = true; // even a positive global verdict must not rescue a bad candidate
                    TileVotes votes{0x03, 0xfc};
                    if ((arm == 1 && candidate != 1) || (arm == 2 && !restore_original)) votes = {0, 0xff};
                    if (arm == 1 && candidate == 2) votes = {0x04, 0xfb};
                    f.tiles.Set(votes, f.width, f.height, {});
                    f.tiles.detail[2] = (arm == 1 && candidate == 5) ? .04f : .10f;
                    if (arm == 1 && candidate == 3) f.tiles.at[0].x++;
                    if (arm == 1 && candidate == 4) f.change[20].fill(.3f);
                    t.Tick(100 + ordinal, true);
                    t.Add(t.Ticket(f.ordinal), f, f.ordinal + 1);
                }
            }
            if (t.Active()) t.Tick(100 + ordinal + RouteTrial::maximum_ms, true);
            return t;
        };
        auto won = regional_case(0, true);
        check(won.Regional() && won.Current() == Phase::Kept, "mixed tiles: disputed areas recover, controls hold, original bypass returns");
        won.Tick(100000, true);
        check(!won.UsesCandidate(), "a regional winner expires without accepted screen receipts");
        for (unsigned c = 1; c <= 5; ++c)
            check(regional_case(c, true).Current() == Phase::Rejected, "reject unchanged, damaged, relocated or newly flickering regional trial");
        check(regional_case(0, false).Current() == Phase::Rejected, "an original bypass that does not recur cannot certify a replacement");
        using Path = shadow::Path;
        const auto placement_sample = [](uint64_t ordinal, uint64_t now, bool alternate, bool repaired) {
            TrialSample sample;
            sample.ordinal = ordinal;
            sample.observed_at = now;
            sample.width = 960;
            sample.height = 540;
            sample.layout = 1;
            sample.configuration = 1;
            sample.delivered = true;
            sample.context = {{alternate ? Path::Between : Path::Inline, alternate ? 0ull : 17ull},
                31, 41, 3, 0, sample.width, sample.height, 0, 0, sample.configuration};
            sample.alternate = {alternate ? Path::None : Path::Between, 0};
            sample.tiles.Set(repaired ? TileVotes{0, 0xff} : TileVotes{3, 0xfc}, sample.width, sample.height, {});
            sample.tiles.detail.fill(.10f);
            return sample;
        };
        for (bool repaired : {true, false}) {
            PlacementTrial trial;
            const PlacementTrial::Scope scope{31, 41, 3, 12};
            auto witness = placement_sample(1, 100, false, false);
            check(!trial.Begin({}, witness, 3, 102), "mixed output alone cannot nominate a reader");
            check(!trial.Begin(scope, witness, 300, 103), "old proof cannot start a trial");
            check(trial.Begin(scope, witness, 3, 103), "mixed output with a proved reader starts baseline");
            check(!trial.Matches({31, 41, 4, 12}) && !trial.Matches({31, 41, 3, 13}), "scene epoch and selection own the trial");
            uint64_t ordinal = 3;
            const auto arm = [&](bool candidate, bool improves) {
                ordinal += 2 + RouteTrial::warmup_frames;
                for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                    const auto tick = 100 + ordinal;
                    auto sample = placement_sample(ordinal, tick, candidate, improves);
                    trial.Tick(tick, true);
                    const auto ticket = trial.Ticket(ordinal);
                    trial.Add({31, 42, 3, 12}, ticket, sample, ordinal, tick);
                    trial.Add(scope, ticket ^ 8u, sample, ordinal, tick);
                    trial.Add(scope, ticket, sample, ordinal, tick);
                }
            };
            arm(false, false);
            check(trial.UsesCandidate() && trial.Comparison().Regional(), "DX12: comparable baseline unlocks independent candidate");
            arm(true, repaired);
            if (repaired) {
                check(trial.Comparison().Current() == Phase::ConfirmBaseline && !trial.UsesCandidate(),
                    "DX12: restore incumbent for a confirmation on the same area");
                arm(false, false);
                check(trial.Comparison().Current() == Phase::Kept && trial.UsesCandidate(),
                    "DX12: improved areas, preserved controls and repeatable bypass keep the handoff");
                trial.Tick(100 + ordinal, false);
                check(trial.Comparison().Current() == Phase::Rejected && !trial.UsesCandidate(),
                    "DX12: lost qualified submission returns the original route");
            } else {
                check(trial.Comparison().RuledOut() && !trial.UsesCandidate(),
                    "DX12: unchanged regional bypass rules out this handoff");
                witness = placement_sample(ordinal, 10000, false, false);
                check(!trial.Begin(scope, witness, ordinal, 10000), "remember failed handoff for the same view and settings");
                auto next_reader = trial;
                check(next_reader.BeginVerified({31, 41, 3, 12, 19}, ordinal, 10000),
                    "a failed handoff cannot rule out a different proved reader");
                witness.context.trial_configuration++;
                witness.configuration++;
                check(trial.Begin(scope, witness, ordinal, 10000), "a changed configuration can qualify for a new comparison");
            }
        }
        // Same localized strobe, same proved logical scene. Exercise both
        // adapters' receipt shapes, including two independently proved owners.
        for (auto path : {Path::Native11, Path::Inline}) {
            PlacementTrial trial;
            const PlacementTrial::Scope scope{31, 41, 3, 12};
            auto sample = placement_sample(1, 100, false, true);
            sample.context.placement = {path, 17};
            check(!trial.Begin(scope, sample, 1, 100), "quiet fully delivered output stays on its current route");
            sample.change[13].fill(.24f);
            check(trial.Begin(scope, sample, 1, 100), "localized flicker can start a placement trial with full delivery");
            uint64_t ordinal = 1;
            for (unsigned arm = 0; arm < 3; ++arm) {
                ordinal += RouteTrial::warmup_frames + 2;
                for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                    sample.ordinal = ordinal;
                    sample.observed_at = ordinal + 100;
                    sample.context.color = arm == 1 ? 31 + (i % 2) : 31;
                    sample.context.placement.path = arm == 1 && path == Path::Inline ? Path::Between : path;
                    sample.change[13].fill(arm == 1 ? .01f : (i % 2 ? .24f : -.24f));
                    const auto ticket = trial.Ticket(ordinal);
                    trial.Tick(sample.observed_at, true);
                    trial.Add(scope, ticket, sample, ordinal, sample.observed_at);
                }
            }
            check(trial.Comparison().Current() == Phase::Kept && trial.UsesCandidate(),
                "both receipt shapes keep the later placement only after the same flicker decreases");
            check(!trial.AllowsStageRecovery(), "a verified ninety percent result needs no second correction");
        }
        {
            PlacementTrial partial;
            const PlacementTrial::Scope scope{31, 41, 3, 12};
            check(partial.BeginVerified(scope, 1, 100), "start a bounded partial-lighting test");
            uint64_t ordinal = 1;
            for (unsigned arm = 0; arm < 3; ++arm) {
                ordinal += RouteTrial::warmup_frames + 2;
                for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                    auto sample = placement_sample(ordinal, ordinal + 100, arm == 1, true);
                    sample.broad_light = arm != 1;
                    sample.change[13].fill((i % 2 ? 1.f : -1.f) * (arm == 1 ? .06f : .25f));
                    partial.Tick(sample.observed_at, true);
                    partial.Add(scope, partial.Ticket(ordinal), sample, ordinal, sample.observed_at);
                }
            }
            check(partial.UsesCandidate() && partial.AllowsStageRecovery(),
                  "keep a verified partial improvement while allowing the next relevant correction");
            check(std::fabs(partial.RecoveryFloor() - .025f) < .0001f,
                  "follow the remaining flicker at the original region's ten percent limit");
            partial.Tick(100 + ordinal, false);
            check(!partial.UsesCandidate() && !partial.AllowsStageRecovery(),
                  "loss of the actual display proof removes secondary recovery authority");
        }
        for (auto path : {Path::Native11, Path::Inline}) {
            PlacementTrial wide;
            const PlacementTrial::Scope scope{31, 41, 3, 12};
            check(wide.BeginVerified(scope, 1, 100), "start a comparison across the affected display");
            uint64_t ordinal = 1;
            for (unsigned arm = 0; arm < 3; ++arm) {
                ordinal += RouteTrial::warmup_frames + 2;
                for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                    auto sample = placement_sample(ordinal, ordinal + 100, arm == 1, true);
                    sample.context.placement.path = arm == 1 && path == Path::Inline ? Path::Between : path;
                    const float sign = i % 2 ? 1.f : -1.f;
                    sample.change[13].fill(sign * (arm == 1 ? .01f : .25f));
                    sample.change[14].fill(sign * (arm == 0 ? .18f : arm == 1 ? .06f : .16f));
                    // Stronger changes that vanished from the ordinary-route recheck or
                    // appeared only once on the replacement cannot direct a new correction.
                    sample.change[21].fill(arm == 2 ? 0.f : sign * (arm == 0 ? .20f : .09f));
                    sample.change[22].fill(arm != 1 ? sign * .20f : i == 0 ? .10f : 0.f);
                    wide.Tick(sample.observed_at, true);
                    wide.Add(scope, wide.Ticket(ordinal), sample, ordinal, sample.observed_at);
                }
            }
            check(wide.UsesCandidate() && wide.Comparison().VerifiedReduction() >= .90f,
                  "the primary result is still verified");
            check(wide.AllowsStageRecovery() && wide.RecoveryRegion() == 14 &&
                  std::fabs(wide.RecoveryFloor() - .016f) < .0001f,
                  "the remaining recurring reflection selects its own region and baseline on both APIs");
        }
        {
            RouteTrial introduced;
            introduced.Start(551, 0, 1);
            uint64_t ordinal = RouteTrial::warmup_frames + 1;
            for (unsigned arm = 0; arm < 2; ++arm) {
                ordinal += RouteTrial::warmup_frames + 1;
                for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                    auto sample = placement_sample(ordinal, ordinal + 100, arm == 1, true);
                    const float sign = i % 2 ? 1.f : -1.f;
                    sample.change[13].fill(sign * (arm == 0 ? .25f : .01f));
                    sample.change[40].fill(sign * (arm == 0 ? 0.f : .14f));
                    introduced.Add(introduced.Ticket(ordinal), sample, ordinal + 1);
                }
            }
            check(introduced.Current() == Phase::Rejected && !introduced.UsesCandidate() &&
                  std::strstr(introduced.Reason(), "worsened recurring flicker"),
                  "a smaller newly flashing area vetoes an otherwise impressive replacement");
        }
        RegionalTiles overlap;
        overlap.Set({3, 12}, 960, 540, {});
        overlap.at[0] = overlap.at[1];
        check(!overlap.Mixed(), "overlapping tiles cannot act as independent witnesses");
        RouteTrial quiet;
        quiet.Start(52, 0, 0);
        for (uint64_t i = 40; i < 44; ++i) {
            TrialSample frame;
            frame.ordinal = i;
            frame.delivered = true;
            frame.change[region].fill(i == 40 ? .4f : 0.f);
            quiet.Add(quiet.Ticket(i), frame, i + 1);
        }
        check(quiet.Current() == Phase::Baseline && !quiet.UsesCandidate(), "trial: a single brightness jump does not trigger a replacement");
        quiet.Tick(RouteTrial::maximum_ms, true);
        check(quiet.Current() == Phase::Rejected && !quiet.CanStart(RouteTrial::maximum_ms),
              "trial: close a quiet measurement window with a cooldown");
        check(quiet.CanStart(RouteTrial::maximum_ms + 8000), "trial: a later change can still trigger a comparison");
    }
}

// Audit items 6 and 11: a comparison without a verdict may run again on fresh
// evidence, demonstrated harm stays excluded, and a phase that runs out of
// time names the gate that blocked it. The trial is shared, so the same
// expectations are exercised with both adapters' receipt shapes below.
void TestRetryAndReasons()
{
    using Phase = RouteTrial::Phase;
    constexpr unsigned region = 18;
    struct Run {
        RouteTrial trial;
        uint64_t ordinal = 0, now = 100;
        void Window(float amplitude, bool delivered = true, float far_image = 0.f, uint64_t wrong_ticket = 0)
        {
            ordinal += RouteTrial::warmup_frames + 1;
            const auto ticket = trial.Ticket(ordinal);
            for (unsigned i = 0; i < RouteTrial::samples; ++i) {
                TrialSample frame;
                frame.ordinal = ordinal++;
                frame.configuration = 1;
                frame.delivered = delivered;
                frame.bypassed = !delivered;
                frame.width = 3440;
                frame.height = 1440;
                frame.image.fill(far_image);
                for (unsigned j = 0; j < frame.change[region].size(); ++j)
                    frame.change[region][j] = (i + j) % 2 ? -amplitude : amplitude;
                trial.Tick(++now, true);
                trial.Add(ticket ^ wrong_ticket, frame, ordinal);
            }
        }
        void Begin() { trial.Start(51, ordinal, now); }
        void Expire() { now += RouteTrial::maximum_ms; trial.Tick(now, true); }
    };
    {
        // Unchanged recurring symptom: the recheck shows a much weaker symptom three times, then
        // the same symptom returns and the same candidate is accepted.
        Run r;
        for (unsigned attempt = 1; attempt <= RouteTrial::inconclusive_limit; ++attempt) {
            r.Begin();
            r.Window(.25f); r.Window(.07f); r.Window(.14f);
            check(r.trial.Current() == Phase::Rejected && !r.trial.RuledOut() &&
                  r.trial.Outcome() == TrialOutcome::Insufficient && r.trial.InconclusiveAttempts() == attempt,
                  "retry: an inconsistent recheck is insufficient evidence, not harm");
            check(!r.trial.CanStart(r.now + 1000), "retry: an inconclusive comparison waits before it repeats");
            r.now += 60000;
            check(r.trial.CanStart(r.now), "retry: an inconclusive comparison can run again after its wait");
        }
        auto exhausted = r;
        exhausted.Begin();
        exhausted.Window(.25f); exhausted.Window(.07f); exhausted.Window(.14f);
        check(exhausted.trial.Current() == Phase::Rejected && !exhausted.trial.CanStart(exhausted.now + 10000000),
              "retry: the number of inconclusive repeats for one scope is bounded");
        r.Begin();
        r.Window(.25f); r.Window(.07f); r.Window(.24f);
        check(r.trial.Current() == Phase::Kept && r.trial.Outcome() == TrialOutcome::Improved &&
              r.trial.InconclusiveAttempts() == 0,
              "retry: the recurring symptom lets the retried candidate win and clears the count");
    }
    {
        // Return to a harmful candidate: proof of bypass is never reopened.
        Run r;
        r.Begin();
        r.Window(.25f); r.Window(.07f, false);
        check(r.trial.RuledOut() && r.trial.Outcome() == TrialOutcome::Harm &&
              !r.trial.CanStart(r.now + 10000000), "retry: demonstrated harm stays excluded");
    }
    {
        // A cut during the replacement: the view no longer matches, the phase
        // times out, says why, and may be tried again.
        Run r;
        r.Begin();
        r.Window(.25f);
        r.Window(.07f, true, 1.f); r.Window(.07f, true, 1.f);
        check(r.trial.Current() == Phase::Candidate, "reasons: a different view cannot vote on the replacement");
        r.Expire();
        check(r.trial.Current() == Phase::Rejected && !r.trial.RuledOut() &&
              std::strstr(r.trial.Reason(), "view kept changing") &&
              r.trial.Evidence().Decisive() == TrialGate::View && r.trial.Evidence().receipts == 8 &&
              r.trial.Evidence().Used() == 0 && !std::strcmp(r.trial.EvidencePhase(), "replacement"),
              "reasons: a timed-out replacement names the changed view and counts its receipts");
        check(r.trial.CanStart(r.now + 60000), "retry: a cut does not exclude the candidate");
    }
    {
        Run none;
        none.Begin();
        none.Expire();
        check(std::strstr(none.trial.Reason(), "no screen receipt") && none.trial.Evidence().receipts == 0 &&
              !std::strcmp(none.trial.EvidencePhase(), "baseline"),
              "reasons: zero receipts is reported as its own cause");
        Run other;
        other.Begin();
        other.Window(.25f, true, 0.f, 8);
        other.Expire();
        check(std::strstr(other.trial.Reason(), "another experiment") &&
              other.trial.Evidence().Decisive() == TrialGate::Experiment,
              "reasons: receipts for another experiment are named");
        Run quiet;
        quiet.Begin();
        quiet.Window(.01f); quiet.Window(.01f);
        quiet.Expire();
        check(std::strstr(quiet.trial.Reason(), "symptom did not recur") &&
              quiet.trial.Evidence().Decisive() == TrialGate::Symptom,
              "reasons: a baseline that never shows the symptom says so");
        Run lost;
        lost.Begin();
        lost.Window(.25f);
        lost.trial.Tick(++lost.now, false);
        check(lost.trial.Outcome() == TrialOutcome::Unavailable, "reasons: a lost route is unavailable, not harmful");
    }
    {
        // Frame-time acceptance: same picture result, three pacing cases.
        const auto paced = [&](uint64_t ordinary_ms, uint64_t replacement_ms, uint64_t recheck_ms, bool spike, bool stagger = false) {
            RouteTrial trial;
            uint64_t ordinal = 0, now = 100;
            trial.Start(51, ordinal, now);
            const uint64_t pace[] = {ordinary_ms, replacement_ms, recheck_ms};
            const float amplitude[] = {.25f, .07f, .24f};
            for (unsigned phase = 0; phase < 3 && trial.Active(); ++phase) {
                ordinal += RouteTrial::warmup_frames + 1;
                for (unsigned i = 0; i < RouteTrial::samples; ++i) {
                    // Receipts arrive every tenth game frame.
                    ordinal += 10;
                    now += 10 * pace[phase] + (spike && phase == 1 && i == 2 ? 400 : 0);
                    TrialSample frame;
                    frame.ordinal = ordinal;
                    frame.presented_us = now * 1000;
                    // The readback is published late and unevenly; that must not matter.
                    frame.observed_at = now + (stagger ? (i * 37 + phase * 53) % 90 : 0);
                    frame.configuration = 1;
                    frame.delivered = true;
                    frame.width = 3440; frame.height = 1440;
                    for (unsigned j = 0; j < frame.change[region].size(); ++j)
                        frame.change[region][j] = (i + j) % 2 ? -amplitude[phase] : amplitude[phase];
                    trial.Tick(now, true);
                    trial.Add(trial.Ticket(ordinal), frame, ordinal + 1);
                }
            }
            return trial;
        };
        const auto same = paced(10, 10, 10, false);
        check(same.Current() == Phase::Kept && std::fabs(same.FrameMs(Phase::Candidate) - 10.f) < .01f,
              "frame time: an equally fast replacement is kept and its pace is recorded");
        const auto slow = paced(10, 13, 10, false);
        check(slow.Current() == Phase::Rejected && slow.Outcome() == TrialOutcome::Slower && !slow.RuledOut() &&
              std::strstr(slow.Reason(), "frame time"),
              "frame time: a replacement 30 percent slower than both ordinary measurements is not kept");
        check(paced(10, 13, 14, false).Current() == Phase::Kept,
              "frame time: a game that slowed down by itself does not condemn the replacement");
        check(paced(10, 16, 14, false).Current() == Phase::Kept,
              "frame time: a cost smaller than the disagreement between the two ordinary measurements is not evidence");
        check(paced(10, 20, 14, false).Outcome() == TrialOutcome::Slower,
              "frame time: a cost beyond the scene's own pace change is still caught");
        const auto staggered = paced(10, 10, 10, false, true);
        check(staggered.Current() == Phase::Kept && std::fabs(staggered.FrameMs(Phase::Candidate) - 10.f) < .01f &&
              std::fabs(staggered.FrameMs(Phase::Baseline) - 10.f) < .01f,
              "frame time: identical real cadence with staggered readbacks measures the same pace");
        TrialSample untimed;
        check(untimed.presented_us == 0, "frame time: a receipt without a present time takes no part in timing");
        check(paced(10, 10, 10, true).Current() == Phase::Kept,
              "frame time: one load spike during the replacement cannot decide");
    }
    // Same policy through the placement owner with each API's receipt shape.
    for (auto path : {shadow::Path::Native11, shadow::Path::Inline}) {
        PlacementTrial trial;
        const PlacementTrial::Scope scope{31, 41, 3, 12};
        TrialSample sample;
        sample.width = 960; sample.height = 540; sample.layout = 1; sample.configuration = 1;
        sample.delivered = true;
        sample.context = {{path, 17}, 31, 41, 3, 0, sample.width, sample.height, 0, 0, sample.configuration};
        sample.tiles.Set(TileVotes{0, 0xff}, sample.width, sample.height, {});
        sample.tiles.detail.fill(.10f);
        uint64_t ordinal = 1, now = 100;
        const auto witness = [&] {
            sample.ordinal = ordinal; sample.observed_at = now;
            sample.context.color = 31; sample.context.placement.path = path;
            sample.change[13].fill(.24f);
        };
        const auto arm = [&](unsigned which, float recheck) {
            ordinal += RouteTrial::warmup_frames + 2;
            for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                sample.ordinal = ordinal;
                sample.observed_at = ++now;
                sample.context.color = which == 1 ? 31 + (i % 2) : 31;
                sample.context.placement.path = which == 1 && path == shadow::Path::Inline ? shadow::Path::Between : path;
                const float amplitude = which == 1 ? .01f : which == 2 ? recheck : .24f;
                sample.change[13].fill(i % 2 ? amplitude : -amplitude);
                const auto ticket = trial.Ticket(ordinal);
                trial.Tick(now, true);
                trial.Add(scope, ticket, sample, ordinal, now);
            }
        };
        witness();
        check(trial.Begin(scope, sample, ordinal, now), "both APIs: localized flicker starts the comparison");
        arm(0, 0); arm(1, 0); arm(2, .14f);
        check(trial.Comparison().Current() == Phase::Rejected && !trial.Comparison().RuledOut() &&
              trial.Comparison().Outcome() == TrialOutcome::Insufficient,
              "both APIs: an inconsistent recheck ends without a verdict");
        now += 1000; ordinal += 10; witness();
        check(!trial.Begin(scope, sample, ordinal, now), "both APIs: the repeat waits");
        now += 60000; ordinal += 10; witness();
        check(trial.Begin(scope, sample, ordinal, now), "both APIs: fresh evidence reopens an inconclusive placement");
        // A receipt older than the freshness window is counted against the phase.
        ordinal += RouteTrial::warmup_frames + 2;
        sample.ordinal = ordinal; sample.observed_at = now; sample.change[13].fill(.24f);
        const auto ticket = trial.Ticket(ordinal);
        trial.Add(scope, ticket, sample, ordinal, now + 5000);
        trial.Refused(TrialGate::Scope);
        check(trial.Comparison().Evidence().refused[unsigned(TrialGate::Stale)] == 1 &&
              trial.Comparison().Evidence().refused[unsigned(TrialGate::Scope)] == 1 &&
              trial.Comparison().Evidence().receipts == 2,
              "both APIs: stale and wrong-scene receipts are counted by their own gates");
        ++ordinal; now += 10;
        arm(0, 0); arm(1, 0); arm(2, .24f);
        check(trial.Comparison().Current() == Phase::Kept && trial.UsesCandidate(),
              "both APIs: the retried placement is kept once the symptom recurs");
    }
}

// Edges that shake with the jitter (core/referee_mixed_raster.hpp): a few are chance, one place in ninety is a shake.
void TestShakingEdges()
{
    const auto shakes = [](unsigned bad) {
        MixedRasterField field;
        std::vector<float> values(size_t(mixed_cols(1600)) * mixed_rows(900) * mixed_values, 0.f);
        for (size_t i = 0; i < values.size() / mixed_values; ++i) {
            float* v = &values[i * mixed_values];
            const bool off = i % 29 == 0 && i / 29 < bad;
            for (unsigned p = 0; p < 3; ++p) {
                const float gain = p == 0 ? (off ? 0.f : 1.f) : (off ? -.8f : 0.f);
                v[3 * p] = 1.f; v[3 * p + 1] = gain; v[3 * p + 2] = gain * gain;
            }
            v[9] = .1f;
        }
        std::array<float, FlickerTransition::count> view{};
        for (unsigned pair = 0; pair < 6; ++pair)
            field.Add(values.data(), 1600, 900, pair % 2 ? .4f : -.4f, pair % 3 ? .4f : -.4f, view);
        JitterTrial::Measurement m;
        return field.Measure(nullptr, m) && m.locked;
    };
    check(!shakes(0) && !shakes(3) && !shakes(20), "shaking edges: a few of a healthy still view start nothing");
    check(shakes(60) && shakes(118), "shaking edges: a part of the picture off the jitter does");
}

void TestStageRecovery()
{
    {
        using T = RecoveryTool;
        using S = FlickerStage;
        check(NextTool(S::Unknown, 255) == T::None && NextTool(S::Reconstruction, Bit(T::RetiredInput)) == T::None &&
              NextTool(S::Input, Bit(T::Sharpen)) == T::None, "unknown and wrong-stage controls are never tried");
        check(NextTool(S::Input, Bit(T::AmbientHistory)) == T::AmbientHistory &&
              NextTool(S::Reconstruction, Bit(T::CameraResidual)) == T::CameraResidual &&
              NextTool(S::Reconstruction, Bit(T::ScreenFit)) == T::ScreenFit &&
              NextTool(S::Composition, Bit(T::Sharpen)) == T::Sharpen, "controls belong to their stage");
        StageRecovery r;
        const StageRecovery::Scene scene{1, 2, 1920, 1080};
        r.SetScene(scene);
        TrialSample s;
        s.width = 1920; s.height = 1080; s.configuration = 8;
        s.comparable = s.delivered = true; s.tools = Bit(T::Sharpen);
        s.origin = {S::Composition, 33, {0, 0, .3f}};
        uint64_t test_time = 101;
        auto send = [&](float amplitude, float contrast, uint8_t applied = 0) {
            s.ordinal += RouteTrial::warmup_frames + 1;
            test_time += 100;
            s.origin.stops[2] *= -1;
            s.change[33].fill(s.origin.stops[2] > 0 ? amplitude : -amplitude);
            s.contrast[33] = contrast;
            s.applied = applied;
            r.Tick(test_time);
            r.Add(r.Ticket(s.ordinal), s, s.ordinal + 1, test_time);
        };
        s.delivered = false;
        send(.3f, .2f); send(.3f, .2f);
        check(!r.Busy(), "delivery must be distinguished before an experiment");
        s.delivered = true;
        s.origin.stops[0] = -.2f;
        send(.3f, .2f); send(.3f, .2f);
        check(!r.Busy(), "strong ambiguous upstream motion cannot authorize a downstream fix");
        s.origin.stops[0] = 0;
        send(.3f, .2f); send(.3f, .2f);
        check(r.Selected() == T::Sharpen && r.ToolInUse() == T::None, "ordinary route measures the target before a change");
        for (int i = 0; i < 4; ++i) send(.3f, .2f);
        check(r.ToolInUse() == T::Sharpen, "matched target unlocks the change");
        for (int i = 0; i < 4; ++i) send(.01f, .01f, Bit(T::Sharpen));
        check(!r.Busy() && r.Excluded() == Bit(T::Sharpen), "removing detail cannot earn a win");
        r.SetScene({9, 2, 1920, 1080});
        r.SetScene(scene);
        send(.3f, .2f); send(.3f, .2f);
        check(!r.Busy() && r.Exhausted(), "returning to the same view remembers what failed");
        ++s.configuration;
        send(.3f, .2f); send(.3f, .2f);
        check(r.Busy() && !r.Excluded(), "new user settings get an independent result");
        auto stale = r.Ticket(s.ordinal + 80);
        r.Clear(); r.SetScene(scene);
        check(!r.Busy() && r.Ticket(s.ordinal) != stale, "device change invalidates even a late worker receipt");
        test_time += 5000;
        s.observed_at = 1;
        send(.3f, .2f); send(.3f, .2f);
        check(!r.Busy(), "stale accepted presents cannot start a live change");
        s.observed_at = 0;
        send(.3f, .2f); send(.3f, .2f);
        for (int i = 0; i < 4; ++i) send(.3f, .2f);
        check(r.ToolInUse() == T::Sharpen, "fresh receipts recover after a stale pair");
        send(.45f, .2f, Bit(T::Sharpen));
        for (int i = 0; i < 7; ++i) send(.01f, .2f, Bit(T::Sharpen));
        check(!r.Busy() && !r.Excluded(), "one unrelated flash is inconclusive, not a lasting rejection");
        r.Clear();
        r.SetScene(scene);
        s.tools = Bit(T::CameraResidual) | Bit(T::ScreenFit);
        s.motion_error = .08f;
        s.origin = {S::Reconstruction, 33, {0.f, .3f, .3f}};
        send(.3f, .2f); send(.3f, .2f);
        for (unsigned i = 0; i < RouteTrial::samples; ++i) send(.3f, .2f);
        check(r.ToolInUse() == T::CameraResidual, "first reconstruction trial changes only the motion supplier");
        s.delivered = false; s.bypassed = true; s.motion_error = -1;
        send(.3f, .2f, Bit(T::CameraResidual));
        check(!r.Busy() && r.Excluded() == Bit(T::CameraResidual),
              "measured screen bypass restores a motion trial even when motion accuracy is unavailable");
        s.delivered = true; s.bypassed = false; s.motion_error = .08f;
        send(.3f, .2f); send(.3f, .2f);
        check(r.Selected() == T::ScreenFit, "fresh evidence after rollback selects the remaining measured motion supplier");
        for (unsigned i = 0; i < RouteTrial::samples; ++i) send(.3f, .2f);
        s.motion_error = .03f;
        for (unsigned i = 0; i < RouteTrial::samples; ++i) send(.01f, .2f, Bit(T::ScreenFit));
        s.motion_error = .08f;
        for (unsigned i = 0; i < RouteTrial::samples; ++i) send(.3f, .2f);
        check(r.Comparison().Current() == RouteTrial::Phase::Kept && r.ToolInUse() == T::ScreenFit &&
              r.Comparison().VerifiedReduction() > .90f,
              "the second supplier is kept after the original flicker returns on recheck, with delivery and detail intact");
        // The player looks elsewhere for a minute: a repair that was proved stays in force.
        const auto there = s.image;
        s.image.fill(3.f);
        s.origin.stage = S::Unknown;
        for (unsigned i = 0; i < 40; ++i) { test_time += 1500; send(.01f, .2f, Bit(T::ScreenFit)); }
        s.comparable = false;
        for (unsigned i = 0; i < 4; ++i) send(.01f, .2f, Bit(T::ScreenFit));
        s.comparable = true;
        check(r.Kept() && r.ToolInUse() == T::ScreenFit, "a proved repair survives another view and pictures that cannot be compared");
        s.image = there;
        s.origin.stage = S::Reconstruction;
        for (unsigned i = 0; i < 6; ++i) send(.01f, .2f, Bit(T::ScreenFit));
        send(.01f, .2f);
        check(r.Kept(), "back at the first view it is still kept, also over a frame on which it could not run");
        s.image.fill(3.f);
        for (unsigned i = 0; i < 5 && r.Busy(); ++i) send(.3f, .2f, Bit(T::ScreenFit));
        check(!r.Busy() && !(r.Excluded() & Bit(T::ScreenFit)),
              "a flicker that keeps coming back elsewhere ends it with nothing held against it");
        s.image = there;
        StageRecovery dx12(true);
        dx12.SetScene(scene);
        check(dx12.Ticket(s.ordinal) != r.Ticket(s.ordinal), "DX11 and DX12 mailboxes are independent");

        std::vector<float> earlier(3 * kThumbFloats), later;
        for (unsigned q = 0; q < earlier.size(); ++q)
            earlier[q] = std::sin(float(q % kThumbW) * .31f) + std::cos(float(q / kThumbW) * .37f);
        later = earlier;
        constexpr unsigned location = 33;
        for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x) {
            if (y * FlickerTransition::rows / kThumbH * FlickerTransition::columns +
                x * FlickerTransition::columns / kThumbW == location)
                later[2 * kThumbFloats + y * kThumbW + x] += .06f;
        }
        const auto residual = LocateTransition(earlier.data(), later.data(), nullptr, location, .025f);
        check(LocateTransition(earlier.data(), later.data()).stage == S::Unknown &&
              residual.stage == S::Composition && residual.region == location && residual.recovery_floor == .025f,
              "existing lighting proof can target a smaller repeated residual without lowering the ordinary detector");
        later = earlier;
        for (unsigned y = 0; y < kThumbH; ++y) for (unsigned x = 0; x < kThumbW; ++x) {
            if (y * FlickerTransition::rows / kThumbH * FlickerTransition::columns +
                x * FlickerTransition::columns / kThumbW != location) continue;
            const unsigned pixel = y * kThumbW + x;
            const float local = x % (kThumbW / FlickerTransition::columns) < kThumbW / FlickerTransition::columns / 2 ?
                .06f : -.06f;
            later[pixel] += .16f;
            later[2 * kThumbFloats + pixel] += local;
        }
        const auto split = LocateTransition(earlier.data(), later.data(), nullptr, location, .025f);
        check(split.region == location && split.stage == S::Composition &&
              std::fabs(std::fabs(split.stops[2]) - .06f) < .001f && std::fabs(split.stops[0]) < .001f,
              "opposite changes inside a proved footprint stay visible and unrelated upstream brightness is excluded");
        for (unsigned pixel = 0; pixel < kThumbFloats; ++pixel)
            later[kThumbFloats + pixel] += .8f * (later[2 * kThumbFloats + pixel] - earlier[2 * kThumbFloats + pixel]);
        check(LocateTransition(earlier.data(), later.data(), nullptr, location, .025f).stage == S::Reconstruction,
              "matching subregion evidence attributes the change to reconstruction when it exists there");
        s = {};
        s.comparable = s.delivered = true;
        s.width = 1920; s.height = 1080; s.tools = Bit(T::Sharpen);
        s.origin = residual;
        const auto residual_pair = [&](float change, uint8_t applied = 0) {
            s.ordinal += RouteTrial::warmup_frames + 1;
            test_time += 100;
            s.origin.stops[2] *= -1;
            s.change[location].fill(std::copysign(change, s.origin.stops[2]));
            s.applied = applied;
            dx12.Tick(test_time);
            dx12.Add(dx12.Ticket(s.ordinal), s, s.ordinal + 1, test_time);
        };
        residual_pair(.06f); residual_pair(.06f);
        for (unsigned i = 0; i < RouteTrial::samples; ++i) residual_pair(.06f);
        check(dx12.ToolInUse() == T::Sharpen, "the next tool runs against the residual on the kept route");
        for (unsigned i = 0; i < RouteTrial::samples; ++i) residual_pair(.01f, Bit(T::Sharpen));
        for (unsigned i = 0; i < RouteTrial::samples; ++i) residual_pair(.06f);
        check(dx12.Comparison().Current() == RouteTrial::Phase::Kept &&
              .25f * .10f > dx12.Comparison().CandidateAffectedRegion(),
              "residual trial preserves delivery and improves more than ninety percent of the original fault");
    }
}

// Audit item 9: what stage recovery learned in an earlier launch reorders the
// live attempts and never replaces the proof on the screen. The record and the
// chooser are shared, so the DX11 and DX12 tables are exercised side by side.
// the finding on PR 190: a duplicate, unknown or refused present result
// must not time a frame, and must not replace the time of another frame that
// shares its slot.
void TestPresentTimes()
{
    using na::referee::PresentTimes;
    int chain_a = 0, chain_b = 0;
    PresentTimes times;
    check(times.Presented(&chain_a, 10, false, 1000) && times.At(&chain_a, 10) == 1000,
          "present times: a frame that needs no result is timed when it is presented");
    check(!times.Presented(&chain_a, 11, true, 2000) && times.At(&chain_a, 11) == 0,
          "present times: a frame that waits for its result is not timed provisionally");
    check(!times.Acknowledged(&chain_a, 11, true, false, 2100) && times.At(&chain_a, 11) == 0,
          "present times: a refused present stays without a time");
    check(times.Acknowledged(&chain_a, 12, true, true, 3000) && times.At(&chain_a, 12) == 3000,
          "present times: an accepted, expected result times its frame");
    check(!times.Acknowledged(&chain_a, 12, false, true, 9000) && times.At(&chain_a, 12) == 3000,
          "present times: a late duplicate result leaves the first time in place");
    // 12 + 64 lands in the same slot as 12.
    check(!times.Acknowledged(&chain_a, 76, false, true, 9100) && times.At(&chain_a, 12) == 3000,
          "present times: an unknown result with a colliding ordinal leaves the valid time in place");
    check(!times.Acknowledged(&chain_b, 12, false, true, 9200) && times.At(&chain_a, 12) == 3000 &&
          times.At(&chain_b, 12) == 0,
          "present times: a result for another swap chain with the same ordinal times nothing");
    times.Stamp(&chain_b, 76, 9300);
    check(times.At(&chain_a, 12) == 0 && times.At(&chain_b, 76) == 9300,
          "present times: an overwritten slot reads as missing, never as another frame's time");

    // A receipt whose time is missing takes no part in pacing.
    na::referee::TrialSample untimed;
    untimed.presented_us = times.At(&chain_a, 12);
    check(untimed.presented_us == 0, "present times: the missing time reaches the trial as 'not timed'");
}

// Gap audit 2026-11-21 item 12: a 32-bit game's frame is judged only when the
// companion's result names the very frame that was sent.
void TestCompanionBinding()
{
    using namespace na::referee;
    CompanionHandoff h{40, 7, 7, 1, 1, true, true};
    check(Judge(h) == CompanionBinding::Bound, "companion: a result that names the sent frame and slot is bound");
    h.answered = 6;
    check(Judge(h) == CompanionBinding::Stale, "companion: a result for the frame before is stale, even if DLSS ran");
    h.answered = 7; h.answered_slot = 2;
    check(Judge(h) == CompanionBinding::Stale, "companion: a result for another slot is stale");
    h.answered_slot = 1; h.ran = false;
    check(Judge(h) == CompanionBinding::Refused, "companion: DLSS not run for the right frame is refused, not stale");
    h.ran = true; h.replied = false;
    check(Judge(h) == CompanionBinding::NoReply, "companion: no reply is never bound");
    check(Judge(CompanionHandoff{}) == CompanionBinding::NoReply, "companion: nothing sent is never bound");
}

void TestLaunchMemory()
{
    using T = RecoveryTool;
    using S = FlickerStage;
    const std::string game = "game-1a2b", runtime = "runtime-3c4d";
    {
        Memory m;
        check(m.Empty() && !m.Preferred(true, S::Input) && !m.Avoided(false, S::Input), "memory: a new record holds no hints");
        check(m.Note(true, S::Input, T::AmbientHistory, TrialOutcome::Improved, .93f) &&
              m.Note(true, S::Input, T::RetiredInput, TrialOutcome::Harm) &&
              m.Note(false, S::Reconstruction, T::ScreenFit, TrialOutcome::Improved, .5f) &&
              m.Note(false, S::Reconstruction, T::CameraResidual, TrialOutcome::Slower),
              "memory: outcomes are recorded per API, stage and control");
        check(!m.Note(true, S::Unknown, T::RetiredInput, TrialOutcome::Harm) && !m.Note(true, S::Input, T::None, TrialOutcome::Harm) &&
              !m.Note(true, S::Input, T::RetiredInput, TrialOutcome::Pending), "memory: unknown stage, no control or no outcome records nothing");
        check(m.Preferred(true, S::Input) == Bit(T::AmbientHistory) && m.Avoided(true, S::Input) == Bit(T::RetiredInput) &&
              m.Preferred(false, S::Reconstruction) == Bit(T::ScreenFit) && !m.Avoided(false, S::Reconstruction) &&
              !m.Preferred(false, S::Input) && !m.Preferred(true, S::Reconstruction),
              "memory: DX11 and DX12 keep separate tables; no verdict is not harm");
        const auto text = m.Encode(game, runtime);
        Memory again;
        check(again.Decode(text, game, runtime) == Memory::Load::Loaded &&
              again.Preferred(true, S::Input) == Bit(T::AmbientHistory) && again.Avoided(true, S::Input) == Bit(T::RetiredInput) &&
              again.Get(true, S::Input, T::AmbientHistory)->kept == 1 &&
              std::fabs(again.Get(true, S::Input, T::AmbientHistory)->reduction - .93f) < .001f &&
              again.Get(false, S::Reconstruction, T::CameraResidual)->inconclusive == 1,
              "memory: a second launch reads back what the first one saved");
        check(again.Decode(text, "game-updated", runtime) == Memory::Load::Stale && again.Empty(),
              "memory: a changed game executable discards the record");
        {
            Memory written_recipe, read_recipe;
            check(written_recipe.Keep(Control::WorldRoute, 1, 2, 14, "build-a") &&
                  written_recipe.Keep(Control::WorldRoute, 1, 3, 21, "build-a"),
                  "memory: the last kept recipe replaces the earlier recipe");
            const auto encoded_recipe = written_recipe.Encode(game, runtime);
            check(read_recipe.Decode(encoded_recipe, game, runtime) == Memory::Load::Loaded,
                  "memory: a kept recipe round-trips");
            const auto* recipe = read_recipe.Remembered(Control::WorldRoute, 1);
            check(recipe && recipe->value == 3 && recipe->decision == 21 && recipe->keeps == 2,
                  "memory: the recipe includes its decision and keep count");
            check(read_recipe.Decode(encoded_recipe, game, "runtime-new", true) == Memory::Load::Stale &&
                  read_recipe.Remembered(Control::WorldRoute, 1),
                  "memory: a compatible old-build recipe survives only as a hint");
            check(read_recipe.Decode(encoded_recipe, "other-game", runtime, true) == Memory::Load::Stale &&
                  !read_recipe.Remembered(Control::WorldRoute, 1),
                  "memory: a recipe does not cross game identity");
        }
        check(again.Decode(text, game, "runtime-new") == Memory::Load::Stale && again.Empty(),
              "memory: a changed runtime discards the record");
        auto newer = text;
        newer.replace(newer.find(" 3\n"), 3, " 2\n");
        check(again.Decode(newer, game, runtime) == Memory::Load::Stale && again.Empty(), "memory: another schema is not read");
        const std::string header = "NA_REFEREE_MEMORY 3\n" + game + "\n" + runtime + "\n";
        check(again.Decode(header + "k 0 world.inputs.corner -1 0\n", game, runtime) == Memory::Load::Invalid && again.Empty(),
              "memory: a negative vote cannot become a preferred choice");
        check(again.Decode(header + "c 0 0 1000001 0\n", game, runtime) == Memory::Load::Invalid,
              "memory: coverage rejects votes beyond the writer's bound");
        std::string boundary = text;
        boundary.resize(Memory::max_encoded_bytes, '\n');
        check(again.Decode(boundary, game, runtime) == Memory::Load::Loaded &&
              again.Decode(boundary + "\n", game, runtime) == Memory::Load::Invalid && again.Empty(),
              "memory: accept the decoder boundary and reject an oversized valid prefix");
        check(again.Decode("", game, runtime) == Memory::Load::Missing &&
              again.Decode(text + "9 9 9 1 1 1 0\n", game, runtime) == Memory::Load::Invalid && again.Empty() &&
              again.Decode(text + text.substr(text.rfind('\n', text.size() - 2) + 1), game, runtime) == Memory::Load::Invalid &&
              again.Decode(text.substr(0, text.size() - 8), game, runtime) == Memory::Load::Invalid &&
              again.Decode(std::string(17000, 'x'), game, runtime) == Memory::Load::Invalid && again.Empty(),
              "memory: missing, out-of-range, repeated, truncated or oversized records leave no hints");
        check(m.Encode("has space", runtime).empty() && m.Encode(game, "").empty(), "memory: identities must be plain tokens");
        {   // VARIANT: referee/coverage-trial rows ("c"): read back; a class put back and never kept is tried after the others.
            Memory c = m;
            check(c.NoteCoverage(false, unsigned(LeftClass::OtherTarget), false) && c.NoteCoverage(false, unsigned(LeftClass::OwnViewport), true) &&
                  c.NoteCoverage(true, unsigned(LeftClass::StationarySource), false) && !c.NoteCoverage(true, kLeftClasses, true),
                  "memory: coverage classes are noted per API");
            Memory back;
            check(back.Decode(c.Encode(game, runtime), game, runtime) == Memory::Load::Loaded &&
                  back.CoverageAvoided(false) == (1u << unsigned(LeftClass::OtherTarget)) &&
                  back.CoverageAvoided(true) == (1u << unsigned(LeftClass::StationarySource)) &&
                  back.Preferred(true, S::Input) == Bit(T::AmbientHistory),
                  "memory: coverage rows are read back beside the stage rows");
        }
        {   // Schema 3, named choices ("k" rows): any part remembers whether a choice of its own held up.
            Memory k = m;
            check(k.ChoiceHint(false, "world.inputs.corner") == Memory::Hint::Unknown, "memory: a choice never noted gives no hint");
            check(k.NoteChoice(false, "world.inputs.corner", true) && k.NoteChoice(false, "world.inputs.by-shader", false) &&
                  k.NoteChoice(true, "world.inputs.as-drawn", true) && k.NoteChoice(false, "kind.dark", true) &&
                  k.NoteChoice(false, "kind.rush", true) && k.NoteChoice(false, "kind.rush", false) && k.NoteChoice(false, "kind.rush", false),
                  "memory: named choices are noted per API");
            check(!k.NoteChoice(false, "has space", true) && !k.NoteChoice(false, "", true) && !k.NoteChoice(false, std::string(49, 'a'), true),
                  "memory: a choice's name must be a short plain token");
            Memory back;
            check(back.Decode(k.Encode(game, runtime), game, runtime) == Memory::Load::Loaded &&
                  back.ChoiceHint(false, "world.inputs.corner") == Memory::Hint::Preferred &&
                  back.ChoiceHint(false, "world.inputs.by-shader") == Memory::Hint::Avoided &&
                  back.ChoiceHint(true, "world.inputs.corner") == Memory::Hint::Unknown &&
                  back.ChoiceHint(true, "world.inputs.as-drawn") == Memory::Hint::Preferred &&
                  back.ChoiceHint(false, "kind.dark") == Memory::Hint::Preferred &&
                  back.ChoiceHint(false, "kind.rush") == Memory::Hint::Unknown &&
                  back.Preferred(true, S::Input) == Bit(T::AmbientHistory),
                  "memory: named choices are read back beside the other rows; held up less often than not is no hint");
            check(back.Decode(k.Encode(game, runtime) + "k 0 kind.dark 1 0\n", game, runtime) == Memory::Load::Invalid && back.Empty() &&
                  back.Decode(k.Encode(game, runtime) + "k 5 kind.bars 1 0\n", game, runtime) == Memory::Load::Invalid,
                  "memory: a repeated or out-of-range named choice leaves no hints");
            Memory full;
            for (unsigned i = 0; i < Memory::choices; ++i) check(full.NoteChoice(true, "n" + std::to_string(i), true), "memory: room for named choices");
            check(!full.NoteChoice(true, "one-too-many", true) && full.NoteChoice(true, "n3", false) &&
                  back.Decode(full.Encode(game, runtime), game, runtime) == Memory::Load::Loaded, "memory: the list of named choices is bounded");
        }
    }
    // The chooser. Flicker first measured at the input stage with both input
    // controls available; only the hints differ.
    const auto first_choice = [](bool dx12, uint8_t prefer, uint8_t avoid, uint8_t available) {
        StageRecovery r(dx12);
        r.SetScene({1, 2, 1920, 1080});
        r.SetHints(S::Input, prefer, avoid);
        TrialSample s;
        s.width = 1920; s.height = 1080; s.configuration = 8;
        s.comparable = s.delivered = true; s.tools = available;
        s.origin = {S::Input, 33, {.3f, .3f, .3f}}; // an input change carries through to the screen
        uint64_t now = 101;
        for (int i = 0; i < 2; ++i) {
            s.ordinal += RouteTrial::warmup_frames + 1;
            now += 100;
            for (auto& stop : s.origin.stops) stop *= -1;
            s.change[33].fill(s.origin.stops[0] > 0 ? .3f : -.3f);
            s.contrast[33] = .2f;
            r.Tick(now);
            r.Add(r.Ticket(s.ordinal), s, s.ordinal + 1, now);
        }
        return r;
    };
    const uint8_t both = Bit(T::RetiredInput) | Bit(T::AmbientHistory);
    for (bool dx12 : {false, true}) {
        check(first_choice(dx12, 0, 0, both).Selected() == T::RetiredInput && !first_choice(dx12, 0, 0, both).Hinted(),
              "memory: without hints the usual order applies");
        const auto preferred = first_choice(dx12, Bit(T::AmbientHistory), 0, both);
        check(preferred.Selected() == T::AmbientHistory && preferred.Hinted() && preferred.ToolInUse() == T::None,
              "memory: a control kept before is tried first, and still starts with the ordinary-route measurement");
        check(first_choice(dx12, 0, Bit(T::RetiredInput), both).Selected() == T::AmbientHistory,
              "memory: a control that only did harm before goes last");
        check(first_choice(dx12, 0, Bit(T::RetiredInput), Bit(T::RetiredInput)).Selected() == T::RetiredInput,
              "memory: a control that did harm before is still tried when it is the only one");
        check(first_choice(dx12, Bit(T::Sharpen), 0, both).Selected() == T::RetiredInput,
              "memory: a hint for a control of another stage changes nothing");
        check(first_choice(dx12, Bit(T::AmbientHistory), 0, Bit(T::RetiredInput)).Selected() == T::RetiredInput,
              "memory: a preferred control that this frame did not use is not chosen");
    }
    {
        // A finished attempt is reported once, with what the screen established.
        StageRecovery r;
        r.SetScene({1, 2, 1920, 1080});
        TrialSample s;
        s.width = 1920; s.height = 1080; s.configuration = 8;
        s.comparable = s.delivered = true; s.tools = Bit(T::Sharpen);
        s.origin = {S::Composition, 33, {0, 0, .3f}};
        uint64_t now = 101;
        const auto send = [&](float amplitude, float contrast, uint8_t applied = 0) {
            s.ordinal += RouteTrial::warmup_frames + 1;
            now += 100;
            s.origin.stops[2] *= -1;
            s.change[33].fill(s.origin.stops[2] > 0 ? amplitude : -amplitude);
            s.contrast[33] = contrast;
            s.applied = applied;
            r.Tick(now);
            r.Add(r.Ticket(s.ordinal), s, s.ordinal + 1, now);
        };
        StageRecovery::Result result;
        for (int i = 0; i < 6; ++i) send(.3f, .2f);
        check(r.ToolInUse() == T::Sharpen && !r.TakeResult(result), "memory: nothing is reported while an attempt runs");
        for (int i = 0; i < 4; ++i) send(.01f, .01f, Bit(T::Sharpen));
        check(r.TakeResult(result) && result.tool == T::Sharpen && result.stage == S::Composition &&
              result.outcome == TrialOutcome::Harm && !result.hinted && !r.TakeResult(result),
              "memory: lost detail is reported once as harm for that control and stage");
        Memory m;
        m.Note(r.Dx12(), result.stage, result.tool, result.outcome, result.reduction);
        check(!r.Dx12() && m.Avoided(false, S::Composition) == Bit(T::Sharpen) && !m.Avoided(true, S::Composition),
              "memory: the reported harm lands in the reporting API's table only");
    }
}

void TestRotatingRoles()
{
    {
        // referee/parity-role-swap: stops as traced in Shadow of War 18dea9e
        // (results 231420-994): odd frames brighter on screen, DLAA input
        // the other way. Recognized after six agreeing adjacent pairs.
        ParityRoleSwap swap;
        bool recognized = false;
        unsigned recognized_at = 0;
        for (unsigned i = 0; i < 10; ++i) {
            const uint64_t first = 115400 + i;
            const float sign = ((first + 1) & 1u) ? 1.f : -1.f;
            if (swap.Observe(first, first + 1, {-.30f * sign, -.14f * sign, .62f * sign}) && !recognized) {
                recognized = true;
                recognized_at = i;
            }
        }
        check(recognized && recognized_at == ParityRoleSwap::needed - 1 && swap.Phase() > 0,
              "parity flicker opposite to the DLAA input is recognized after six agreeing pairs");
        for (unsigned i = 0; i < ParityRoleSwap::needed; ++i) {
            const uint64_t first = 115410 + i;
            swap.Observe(first, first + 1, {.30f, .15f, .40f});
        }
        check(!swap.Recognized(), "contradictory evidence expires a previously recognized signature");
        ParityRoleSwap same_way;
        bool wrongly = false;
        for (unsigned i = 0; i < 10; ++i) {
            const uint64_t first = 2000 + i;
            const float sign = ((first + 1) & 1u) ? 1.f : -1.f;
            wrongly |= same_way.Observe(first, first + 1, {.30f * sign, .15f * sign, .40f * sign});
        }
        check(!wrongly, "a flicker already in the game's input (same direction on screen) is not a role swap");
        ParityRoleSwap unlocked;
        for (unsigned i = 0; i < 12; ++i) {
            const uint64_t first = 3000 + 2 * i; // same parity every time, sign changes
            const float sign = i % 2 ? 1.f : -1.f;
            wrongly |= unlocked.Observe(first, first + 1, {-.30f * sign, 0.f, .62f * sign});
        }
        check(!wrongly, "a flicker not locked to frame parity is not a role swap");
        ParityRoleSwap one_side;
        for (unsigned i = 0; i < 12; ++i) {
            const uint64_t first = 5000 + 2 * i;
            one_side.Observe(first, first + 1, {-.30f, 0.f, .62f});
        }
        check(!one_side.Recognized(), "repeated brightening observed on odd frames alone cannot establish alternation");
        one_side.Observe(5025, 5026, {.30f, 0.f, -.62f});
        one_side.Observe(5027, 5028, {.30f, 0.f, -.62f});
        check(one_side.Recognized(), "the opposite transition independently confirms the sampled lighting cycle");
        for (unsigned i = 0; i < ParityRoleSwap::needed; ++i) {
            const uint64_t first = 5030 + 2 * i;
            one_side.Observe(first, first + 1, {.30f, 0.f, -.62f});
        }
        check(!one_side.Recognized(), "one-sided observations of a new phase cannot inherit the old phase's proof");
        for (unsigned i = 0; i < 6; ++i) one_side.Observe(5043, 5044, {-.30f, 0.f, .62f});
        check(!one_side.Recognized(), "one repeated receipt counts once");
        one_side.Observe(5045, 5046, {-.30f, 0.f, .62f});
        check(one_side.Recognized() && one_side.Phase() < 0, "a reversed cycle can earn its own proof");
        ParityRoleSwap gaps;
        for (unsigned i = 0; i < 12; ++i) wrongly |= gaps.Observe(4000 + 3 * i, 4002 + 3 * i, {-.3f, 0.f, .6f});
        check(!wrongly, "only adjacent frame pairs can show the parity signature");
        check(!swap.RingOfThree() && !same_way.RingOfThree() && !unlocked.RingOfThree() && !one_side.RingOfThree() && !gaps.RingOfThree(),
              "none of the two-picture cases is taken for a ring of three");

        // Part 6: three pictures taking turns (a stand-in: no game seen with it yet). The followed picture is the
        // lit one on one frame in three: the screen falls into frames 1, 4, 7... and rises into frames 3, 6, 9...
        {
            ParityRoleSwap ring;
            bool pair_recognized = false, news = false;
            unsigned news_at = 0, visible_pairs = 0;
            for (uint64_t second = 9001; second < 9031; ++second) {
                const unsigned place = unsigned(second % 3u);
                const float screen = place == 1 ? -.62f : place == 0 ? .62f : .02f; // into place 2 nothing changes
                if (std::fabs(screen) >= ParityRoleSwap::visible) ++visible_pairs;
                pair_recognized |= ring.Observe(second - 1, second, {-.5f * screen, 0.f, screen});
                if (ring.TakeRingNews() && !news) { news = true; news_at = visible_pairs; }
            }
            check(!pair_recognized && !ring.Recognized(), "three pictures taking turns are not taken for a swapping pair (no role route is admitted)");
            check(news && ring.RingOfThree() && news_at == ParityRoleSwap::needed, "a ring of three is reported after six agreeing pairs");
            check(!ring.TakeRingNews() && ring.RingRecognitions() == 1, "a ring of three is reported once");
            for (unsigned i = 0; i < ParityRoleSwap::needed; ++i) ring.Observe(9040 + i, 9041 + i, {.30f, .15f, .40f});
            check(!ring.RingOfThree(), "contradictory evidence ends the report");

            ParityRoleSwap dense_pair; // a swapping pair seen on every frame: its parity explains it, never a ring
            bool ring_wrongly = false;
            for (unsigned i = 0; i < 40; ++i) {
                const uint64_t first = 7000 + i;
                const float sign = ((first + 1) & 1u) ? 1.f : -1.f;
                dense_pair.Observe(first, first + 1, {-.30f * sign, 0.f, .62f * sign});
                ring_wrongly |= dense_pair.RingOfThree();
            }
            check(dense_pair.Recognized() && !ring_wrongly, "a swapping pair is never reported as a ring of three");

            ParityRoleSwap game_flicker; // a three-frame flicker already in the game's input: same direction on screen
            for (uint64_t second = 8001; second < 8031; ++second) {
                const unsigned place = unsigned(second % 3u);
                const float screen = place == 1 ? -.62f : place == 0 ? .62f : .02f;
                game_flicker.Observe(second - 1, second, {.5f * screen, 0.f, screen});
            }
            check(!game_flicker.RingOfThree() && !game_flicker.Recognized(), "a three-frame flicker in the game's own picture is not a ring of roles");
        }

        // referee/proved-roles-kept, after the review of c5197c8d.
        const PlacementTrial::Scope scope{31, 41, 3, 12};
        const auto picture = [&](uint64_t ordinal, uint64_t now) {
            TrialSample t;
            t.context = {{shadow::Path::Inline, 9}, scope.color, scope.depth, scope.generation};
            t.ordinal = ordinal;
            t.observed_at = now;
            t.width = 960; t.height = 540; t.layout = 1; t.configuration = 1;
            t.delivered = t.comparable = true;
            for (unsigned r = 0; r < FlickerTransition::count; ++r) { t.image[r] = .3f; t.contrast[r] = .10f; }
            return t;
        };
        // Incumbent: region 13 flickers with frame parity, every other area quiet.
        const auto incumbent_seen = [&](PlacementTrial& trial) {
            for (unsigned i = 0; i < RouteTrial::incumbent_samples; ++i) {
                auto t = picture(1 + i, 1000 + i);
                t.change[13].fill(i % 2 ? .30f : -.30f);
                trial.ObserveIncumbent(t);
            }
        };
        uint64_t ordinal = 0;
        const auto kept_window = [&](PlacementTrial& trial, uint64_t now, auto&& shape) {
            for (unsigned i = 0; i < RouteTrial::samples; ++i, ++ordinal) {
                auto t = picture(ordinal, now + i);
                shape(t, i);
                trial.Tick(now + i, true);
                trial.Add(scope, trial.Ticket(ordinal), t, ordinal, now + i);
            }
        };
        {
            PlacementTrial roles;
            incumbent_seen(roles);
            check(!roles.KeepProvedRoles({}, true, 1, 1100), "no proved pair, no keep");
            check(!roles.KeepProvedRoles(scope, false, 1, 1100) && !roles.OwnsComparison(),
                  "without the recognized parity signature the timed trial decides, not the structural keep");
            check(roles.KeepProvedRoles(scope, true, 1, 1100) && roles.UsesCandidate() && roles.KeptByStructure() &&
                  roles.IncumbentSamples() == RouteTrial::incumbent_samples,
                  "proved roles plus the parity signature: kept at once, with the incumbent's regional evidence");
            roles.Tick(1100 + 10 * RouteTrial::maximum_ms, true);
            check(roles.UsesCandidate(), "no timeout restores the flickering ordinary route");
            roles.Tick(200000, false);
            roles.Tick(200001, true);
            check(roles.UsesCandidate(), "one missed submission does not end the keep");
            for (unsigned i = 0; i + 1 < RouteTrial::missed_limit; ++i) roles.Tick(200002 + i, false);
            roles.Tick(200100, true);
            check(roles.UsesCandidate(), "missed then resumed delivery keeps the role route");
            ordinal = 2 + RouteTrial::warmup_frames;
            kept_window(roles, 210000, [](TrialSample& t, unsigned i) { t.change[13].fill(i % 2 ? .14f : -.14f); });
            check(roles.UsesCandidate() && roles.AllowsStageRecovery() && roles.RecoveryRegion() == 13,
                  "a recurring residual where the incumbent flickered goes to stage recovery");
            kept_window(roles, 220000, [](TrialSample&, unsigned) {});
            kept_window(roles, 230000, [](TrialSample&, unsigned) {});
            check(roles.UsesCandidate() && !roles.AllowsStageRecovery(),
                  "the residual target expires once that area is quiet on comparable samples");
            for (unsigned i = 0; i < RouteTrial::missed_limit; ++i) roles.Tick(240000 + i, false);
            check(!roles.UsesCandidate() && !roles.KeepProvedRoles(scope, true, ordinal, 240100),
                  "sustained loss of delivery ends the keep until its retry");
            check(roles.KeepProvedRoles(scope, true, ordinal, 240100 + 8000),
                  "after the retry delay the re-proved pair is kept again");
        }
        {
            // Adverse pair: both roles reach the screen, but the role route
            // makes a previously quiet area flicker in the same view.
            PlacementTrial adverse;
            incumbent_seen(adverse);
            check(adverse.KeepProvedRoles(scope, true, 1, 1100), "adverse pair admitted");
            ordinal = 2 + RouteTrial::warmup_frames;
            kept_window(adverse, 2000, [](TrialSample& t, unsigned i) { t.change[40].fill(i % 2 ? .25f : -.25f); });
            check(!adverse.UsesCandidate() && adverse.Comparison().RuledOut() &&
                  !adverse.KeepProvedRoles(scope, true, ordinal, 2000 + 600000),
                  "a new flash in an area the ordinary route showed quiet rolls the keep back for this scope");
            check(adverse.KeepProvedRoles({31, 41, 4, 12}, true, ordinal, 2000 + 600000),
                  "a new scene generation can be judged again");
            check(adverse.IncumbentSamples() == 0, "new generation cannot borrow comparison pictures from the old one");
            adverse.Invalidate(602001);
            check(!adverse.KeepProvedRoles(scope, true, ordinal + 2, 620000) &&
                  !adverse.BeginVerified(scope, ordinal + 2, 620000),
                  "returning to a previously damaging placement cannot rearm it through either admission path");
            adverse.ClearPresentation();
            check(adverse.KeepProvedRoles(scope, true, ordinal + 3, 620001) && !adverse.IncumbentSamples(),
                  "a new presentation starts a new damage history even if resource numbers repeat");
        }
        {
            auto unrelated = std::make_unique<PlacementTrial>();
            for (unsigned i = 0; i < RouteTrial::incumbent_samples; ++i) {
                auto t = picture(i + 1, 1000 + i);
                t.context.depth = 987;
                unrelated->ObserveIncumbent(t);
            }
            check(unrelated->KeepProvedRoles(scope, true, 6, 1100) && !unrelated->IncumbentSamples(),
                  "a different depth owner at identical size and settings cannot supply the damage baseline");
            unrelated->ClearPresentation();
            const PlacementTrial::Scope native{31, 41, 12, 0, 0, 32};
            for (uint64_t color : {31u, 32u, 33u}) {
                auto t = picture(color, 1000 + color);
                t.context = {{shadow::Path::Native11, 9}, color, native.depth, 890};
                unrelated->ObserveIncumbent(t);
            }
            check(unrelated->KeepProvedRoles(native, true, 40, 1100) && unrelated->IncumbentSamples() == 2,
                  "either verified DX11 texture can supply the ordinary picture and a third texture cannot");
            unrelated->ClearPresentation();
            for (unsigned i = 0; i < 4; ++i) {
                auto t = picture(i + 1, 1000 + i);
                if (i % 2) { t.image.fill(.8f); t.contrast.fill(.20f); }
                unrelated->ObserveIncumbent(t);
            }
            check(unrelated->KeepProvedRoles(scope, true, 5, 1100), "two ordinary views retained within one route");
            ordinal = 6 + RouteTrial::warmup_frames;
            kept_window(*unrelated, 2000, [](TrialSample&, unsigned) {});
            check(unrelated->UsesCandidate(), "a clearer but unrelated view cannot manufacture a detail loss");
            kept_window(*unrelated, 2100, [](TrialSample& t, unsigned) { t.contrast.fill(.03f); });
            check(unrelated->Comparison().RuledOut(), "real detail loss in the returning view rolls the replacement back");
        }
        {
            PlacementTrial blurred;
            incumbent_seen(blurred);
            check(blurred.KeepProvedRoles(scope, true, 1, 1100), "blurring pair admitted");
            ordinal = 2 + RouteTrial::warmup_frames;
            kept_window(blurred, 2000, [](TrialSample& t, unsigned) { for (unsigned r = 20; r < 30; ++r) t.contrast[r] = .03f; });
            check(!blurred.UsesCandidate() && blurred.Comparison().RuledOut(),
                  "lost detail against the incumbent's picture rolls the keep back");
        }
        {
            PlacementTrial moved;
            incumbent_seen(moved);
            check(moved.KeepProvedRoles(scope, true, 1, 1100), "view-change pair admitted");
            ordinal = 2 + RouteTrial::warmup_frames;
            kept_window(moved, 2000, [](TrialSample& t, unsigned i) {
                for (auto& v : t.image) v = .8f;
                for (unsigned r = 20; r < 30; ++r) t.contrast[r] = .03f;
                t.change[40].fill(i % 2 ? .25f : -.25f);
            });
            check(moved.UsesCandidate(), "a different view is not evidence of damage");
            kept_window(moved, 3000, [](TrialSample& t, unsigned i) { t.change[40].fill(i % 2 ? .25f : -.25f); });
            kept_window(moved, 3100, [](TrialSample& t, unsigned i) { t.change[40].fill(i % 2 ? .25f : -.25f); });
            check(moved.Comparison().RuledOut(),
                  "once the other view leaves the sliding window, new damage in the original view is judged again");
        }
        {
            // A timed trial already measuring the same scope is upgraded
            // once the signature is recognized.
            PlacementTrial timed;
            check(timed.BeginVerified(scope, 1, 100) && timed.OwnsComparison() && !timed.UsesCandidate(),
                  "timed trial on the ordinary route");
            check(timed.KeepProvedRoles(scope, true, 5, 200) && timed.KeptByStructure(),
                  "the recognized signature upgrades it to the structural keep");
            PlacementTrial other;
            check(other.BeginVerified(scope, 1, 100) && !other.KeepProvedRoles({32, 41, 3, 12}, true, 5, 200),
                  "a different scope cannot take over a running comparison");
        }
    }
}
} // namespace

int main()
{
    TestPictureScoring();
    TestRouteTrials();
    TestRetryAndReasons();
    TestPresentTimes();
    TestCompanionBinding();
    TestLaunchMemory();
    TestShakingEdges();
    TestStageRecovery();
    TestRotatingRoles();
    {
        // VARIANT: referee/no-strength-reduction: repeated vibration never weakens the jitter. With scene meshes
        // left off the jitter, those meshes take the sample; otherwise the coverage trial is asked for.
        JitterTrial jitter;
        JitterTrial::Measurement edge;
        edge.at = {64, 32};
        edge.detail = .2f;
        edge.shift = .29f;
        edge.reconstructed = .02f;
        jitter.Observe(edge, normal_jitter, 100);
        check(jitter.Amount() == normal_jitter && jitter.Current() == JitterTrial::Phase::Observe,
              "a camera pan without phase-locked displacement starts nothing");
        edge.locked = true;
        jitter.Observe(edge, normal_jitter, 200);
        check(jitter.Current() == JitterTrial::Phase::Confirm && jitter.Amount() == normal_jitter,
              "a single window at a displayed edge only asks for confirmation");
        jitter.Observe(edge, normal_jitter, 250);
        check(jitter.Amount() == normal_jitter && jitter.ClassTrialWanted() && !jitter.MoveUnjittered(),
              "the repeated displayed edge asks for the coverage trial and leaves the jitter at full strength");
        check(jitter.ClassTrialFresh(5250, 15000) && !jitter.ClassTrialFresh(15251, 15000), "old wobble cannot authorize a new experiment");
        jitter.ClassTrialTaken();
        check(!jitter.ClassTrialWanted(), "the request is taken once");
        JitterTrial meshes;
        meshes.NoteUnjittered(4);
        meshes.Observe(edge, normal_jitter, 100);
        meshes.Observe(edge, normal_jitter, 150);
        check(meshes.MoveUnjittered() && !meshes.ClassTrialWanted() && meshes.Amount() == normal_jitter,
              "with scene meshes left off the jitter, those meshes take the sample (strength unchanged)");
        {   // The move is taken back when black comes and stays after it, and is not made again here.
            JitterTrial harmed;
            for (int i = 0; i < 20; ++i) harmed.NoteBlack(0, true, false, 50);
            harmed.NoteUnjittered(4);
            harmed.Observe(edge, normal_jitter, 100);
            harmed.Observe(edge, normal_jitter, 150);
            check(harmed.MoveUnjittered(), "the move is made");
            bool put_back = false;
            for (int i = 0; i < 6 && !put_back; ++i) put_back = harmed.NoteBlack(0, true, false, 200);
            check(!put_back && harmed.MoveUnjittered(), "a picture that stays clean keeps the move");
            JitterTrial dark = harmed;
            for (int i = 0; i < 40 && !put_back; ++i) put_back = harmed.NoteBlack(9, true, false, 300 + i);
            check(put_back && !harmed.MoveUnjittered() && harmed.MoveRuledOut(), "lasting black after the move puts it back");
            harmed.Tick(300 + 40 + 30001);
            harmed.Observe(edge, normal_jitter, 40000);
            harmed.Observe(edge, normal_jitter, 40050);
            check(!harmed.MoveUnjittered() && harmed.ClassTrialWanted(), "a move that was put back is not made again; the coverage trial is asked");
            bool dark_back = false;
            for (int i = 0; i < 40; ++i) dark_back |= dark.NoteBlack(9, true, true, 300 + i);
            check(!dark_back && dark.MoveUnjittered(), "where black is the picture, lasting black does not undo the move");
            JitterTrial other = dark;
            bool other_back = false;
            for (int i = 0; i < 40; ++i) other_back |= other.NoteBlack(9, false, false, 300 + i);
            check(!other_back, "pairs of a different picture are not judged");
        }
        {   // VARIANT: referee/a-look-is-not-a-trial
            JitterTrial look;
            std::array<float, FlickerTransition::count> here{}, there{};
            for (unsigned i = 0; i < there.size(); ++i) there[i] = i % 2 ? 1.f : -1.f;
            check(!look.NotePair(here, true), "nothing to end before a look began");
            look.Observe(edge, normal_jitter, 100);
            check(look.Current() == JitterTrial::Phase::Observe, "no look begins while another judge's experiment changes the picture");
            look.NotePair(here, false);
            look.Observe(edge, normal_jitter, 200);
            check(look.Current() == JitterTrial::Phase::Confirm, "it begins once that is over, without asking for the floor");
            check(look.NotePair(here, true) && look.Current() == JitterTrial::Phase::Observe, "an experiment that begins meanwhile ends the look");
            look.NotePair(here, false);
            look.Observe(edge, normal_jitter, 300);
            check(!look.NotePair(there, false) && !look.NotePair(there, false) && !look.NotePair(here, false) &&
                  !look.NotePair(there, false) && !look.NotePair(there, false) && look.Current() == JitterTrial::Phase::Confirm,
                  "a glance elsewhere does not end the look");
            check(look.NotePair(there, false) && look.Current() == JitterTrial::Phase::Observe, "a view that is gone for three pairs does");
            look.Observe(edge, normal_jitter, 400);
            look.Tick(400 + 17999);
            check(look.Current() == JitterTrial::Phase::Confirm, "the same edges have their time to come again");
            look.Tick(400 + 18000);
            check(look.Current() == JitterTrial::Phase::Observe, "a look that comes to nothing is over, with no rest after it");
            look.Observe(edge, normal_jitter, 18500);
            look.Observe(edge, normal_jitter, 23000);
            check(look.ClassTrialWanted() && look.Current() == JitterTrial::Phase::Cooldown, "the next one can confirm at once");
        }
        check(VerifiedJitterAmount(50, .11f, .13f, .11f, .13f) == 50 &&
              VerifiedJitterAmount(50, .11f, .13f, 0.f, 0.f) == 0,
              "only the actual raster offset can qualify an amount");
    }
    std::printf("referee_test: %s (%d failures)\n", failures ? "FAILED" : "ok", failures);
    return failures ? 1 : 0;
}
