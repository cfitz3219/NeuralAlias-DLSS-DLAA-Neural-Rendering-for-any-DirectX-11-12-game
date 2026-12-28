// independent sample values and projected displacement.
#include "test_support.hpp"
#include "core/temporal_jitter.hpp"
#include <cmath>
using namespace neural_alias;
int main() { return test::run({
    {"overlay jitter configurations wrap and reset both axes", [] {
        for (uint32_t i = 0; i < JitterDiagnostic::count; ++i) {
            JitterDiagnostic config{i};
            auto xy = config.Declared(.25f, -.125f);
            const auto& scale = JitterDiagnostic::scales[i];
            CHECK(xy.x == .25f * scale.x && xy.y == -.125f * scale.y);
            JitterDiagnostic swapped{config.ToggleAxes()};
            auto yx = swapped.Declared(.25f, -.125f);
            CHECK(yx.x == xy.y && yx.y == xy.x);
            CHECK(swapped.ToggleAxes() == i);
        }
        JitterDiagnostic last{JitterDiagnostic::count - 1};
        CHECK(last.WithConfig(last.Config() + 1) == 0);
        JitterDiagnostic normal{};
        CHECK(normal.Declared(.25f, -.125f).x == .25f && normal.Declared(.25f, -.125f).y == -.125f);
    }},
    {"a mesh that tests a sampled depth layer in its shader takes the scene's sample", [] {
        ShaderDepthReader r;
        r.active = r.scene_depth_bound = r.layer_took_sample = r.reads_layer = r.mesh = r.several_targets = r.scene_viewport = true;
        CHECK(ShaderDepthReaderTakesJitter(r));
        CHECK(ShaderDepthReaderRefusal(r) == ShaderDepthRefusal::None);
        // The hardware-tested draw is the ordinary rule's, not this one's.
        CHECK(SceneDrawTakesJitter(true, 7, 7, true, false));
        auto no = r; no.tests_depth = true; CHECK(!ShaderDepthReaderTakesJitter(no));
        // Each missing fact keeps the game's own viewport, and says which one.
        no = r; no.layer_took_sample = false; CHECK(!ShaderDepthReaderTakesJitter(no)); CHECK(ShaderDepthReaderRefusal(no) == ShaderDepthRefusal::NoLayer);
        no = r; no.reads_layer = false; CHECK(!ShaderDepthReaderTakesJitter(no)); CHECK(ShaderDepthReaderRefusal(no) == ShaderDepthRefusal::NotRead);
        no = r; no.writes_layer = true; CHECK(!ShaderDepthReaderTakesJitter(no)); CHECK(ShaderDepthReaderRefusal(no) == ShaderDepthRefusal::WritesLayer);
        no = r; no.several_targets = false; CHECK(!ShaderDepthReaderTakesJitter(no)); CHECK(ShaderDepthReaderRefusal(no) == ShaderDepthRefusal::OneTarget);
        no = r; no.scene_viewport = false; CHECK(!ShaderDepthReaderTakesJitter(no)); CHECK(ShaderDepthReaderRefusal(no) == ShaderDepthRefusal::Viewport);
        // A full-screen pass, another depth buffer, or no sample: never.
        no = r; no.mesh = false; CHECK(!ShaderDepthReaderTakesJitter(no));
        no = r; no.scene_depth_bound = false; CHECK(!ShaderDepthReaderTakesJitter(no));
        no = r; no.active = false; CHECK(!ShaderDepthReaderTakesJitter(no));
    }},
    {"a mesh the fixed rules left behind moves only while the Referee asks", [] {
        StillMesh m;
        m.asked = m.active = m.scene_depth_bound = m.mesh = m.scene_viewport = true;
        CHECK(StillMeshTakesJitter(m));
        auto no = m; no.asked = false; CHECK(!StillMeshTakesJitter(no));       // no ask: the game's own grid
        no = m; no.active = false; CHECK(!StillMeshTakesJitter(no));           // no sample, or the scene is handed over
        no = m; no.tests_depth = true; CHECK(!StillMeshTakesJitter(no));       // the ordinary rule's draw
        no = m; no.scene_depth_bound = false; CHECK(!StillMeshTakesJitter(no)); // another view
        no = m; no.mesh = false; CHECK(!StillMeshTakesJitter(no));             // a full-screen pass never moves
        no = m; no.scene_viewport = false; CHECK(!StillMeshTakesJitter(no));   // a partial view
    }},
    {"an overlay drawn into the scene colour without the depth test takes the sample", [] {
        SceneOverlay o;
        o.active = o.scene_depth_bound = o.scene_colour = o.mesh = o.scene_viewport = true;
        CHECK(SceneOverlayTakesJitter(o));                                        // rails, borders, labels on the map
        auto no = o; no.enabled = false; CHECK(!SceneOverlayTakesJitter(no));     // jitter/depth-tested-only
        no = o; no.active = false; CHECK(!SceneOverlayTakesJitter(no));           // no sample in force
        no = o; no.tests_depth = true; CHECK(!SceneOverlayTakesJitter(no));       // the ordinary rule's draw
        no = o; no.scene_depth_bound = false; CHECK(!SceneOverlayTakesJitter(no)); // another view
        no = o; no.scene_colour = false; CHECK(!SceneOverlayTakesJitter(no));     // another target (a mask, a shadow)
        no = o; no.mesh = false; CHECK(!SceneOverlayTakesJitter(no));             // a full-screen pass never moves
        no = o; no.scene_viewport = false; CHECK(!SceneOverlayTakesJitter(no));   // its own viewport (a minimap)
        no = o; no.after_handover = true; CHECK(!SceneOverlayTakesJitter(no));    // the interface after the hand-over
        no = o; no.reads_stationary_layer = true; CHECK(!SceneOverlayTakesJitter(no)); // reads a layer on the game's grid: stays on it
    }},
    {"only a pass that reads a picture of the frame is a full-screen pass; an arrow head of two triangles moves with the scene", [] {
        CHECK(IsFramePicture(true, 3440, 1440, 3440, 1440));  // the scene, its depth, a mask
        CHECK(IsFramePicture(true, 860, 360, 3440, 1440));    // a glow at a quarter
        CHECK(IsFramePicture(true, 215, 90, 3440, 1440));     // and at a sixteenth
        CHECK(IsFramePicture(true, 961, 541, 1921, 1081));    // halves rounded up
        CHECK(!IsFramePicture(false, 3440, 1440, 3440, 1440)); // art fixed when it was loaded
        CHECK(IsFramePicture(true, 3456, 1440, 3440, 1440));  // padded to a round width
        CHECK(!IsFramePicture(true, 5632, 2048, 3440, 1440)); // the map itself
        CHECK(!IsFramePicture(true, 2048, 2048, 3440, 1440)); // a shadow map, a map layer the game drew itself
        CHECK(!IsFramePicture(true, 1, 1, 3440, 1440));       // an exposure value
        CHECK(!IsFramePicture(true, 0, 0, 3440, 1440));
        CHECK(!IsFramePicture(true, 1, 1, 0, 0));
    }},
    {"known Halton samples and wrapping", [] {
        const double xs[] = {0, -.25, .25, -.375};
        const double ys[] = {-1./6, 1./6, -7./18, -1./18};
        for (uint32_t i = 0; i < 4; ++i) {
            auto a = temporal_jitter(i, 8), b = temporal_jitter(i + 8, 8);
            NEAR(a.x_pixels, xs[i], 1e-12); NEAR(a.y_pixels, ys[i], 1e-12);
            NEAR(a.x_pixels, b.x_pixels, 0); NEAR(a.y_pixels, b.y_pixels, 0);
        }
        for (uint32_t i = 0; i < 4096; ++i) {
            auto s = temporal_jitter(i, 4096);
            CHECK(s.x_pixels >= -.5 && s.x_pixels < .5 && s.y_pixels >= -.5 && s.y_pixels < .5);
        }
    }},
    {"R2 samples: known values, range, mean near zero, wrapping", [] {
        const auto a = temporal_jitter_r2(0, 16); // n = 1
        NEAR(a.x_pixels, -0.2451223337533073, 1e-12); NEAR(a.y_pixels, -0.4301597090019468, 1e-12);
        double mx = 0, my = 0;
        for (uint32_t i = 0; i < 16; ++i) {
            const auto s = temporal_jitter_r2(i, 16), w = temporal_jitter_r2(i + 16, 16);
            CHECK(s.x_pixels >= -.5 && s.x_pixels < .5 && s.y_pixels >= -.5 && s.y_pixels < .5);
            NEAR(s.x_pixels, w.x_pixels, 0); NEAR(s.y_pixels, w.y_pixels, 0);
            mx += s.x_pixels; my += s.y_pixels;
        }
        CHECK(std::fabs(mx / 16) < 0.1 && std::fabs(my / 16) < 0.1);
        for (uint32_t period : {0u, 1u, 4097u}) test::invalid_argument([=] { temporal_jitter_r2(0, period); });
    }},
    {"uneven steps go only to who needs them: FSR and DLAA keep R2's even step (98bf3e6a)", [] {
        // Uneven steps stopped a still roof from sliding under DLSS, and made stars flicker where nothing slid: under FSR.
        for (uint32_t period : {20u, 24u, 32u}) {
            bool uneven = false;
            for (uint32_t i = 0; i < period; ++i) {
                const auto even = temporal_jitter_r2(i, period);
                const auto fsr = scene_jitter(i, period, true, true), dlss = scene_jitter(i, period, true, false);
                NEAR(fsr.x_pixels, even.x_pixels, 0); NEAR(fsr.y_pixels, even.y_pixels, 0);
                uneven |= dlss.x_pixels != even.x_pixels;
            }
            CHECK(uneven);
        }
    }},
    {"at Performance no step is taken twice in a row, and every point still comes once a cycle (98bf3e6a)", [] {
        const auto wrap = [](double v) { return v - std::floor(v + .5); };
        const auto step = [&](uint32_t i) {
            const auto a = scene_jitter(i % 32, 32, true, false), b = scene_jitter((i + 1) % 32, 32, true, false);
            return JitterSample{wrap(b.x_pixels - a.x_pixels), wrap(b.y_pixels - a.y_pixels)};
        };
        for (uint32_t i = 0; i < 32; ++i) {
            const auto a = step(i), b = step(i + 1);
            CHECK(std::fabs(wrap(a.x_pixels - b.x_pixels)) > 1e-6 || std::fabs(wrap(a.y_pixels - b.y_pixels)) > 1e-6);
            unsigned met = 0;
            for (uint32_t k = 0; k < 32; ++k) met += scene_jitter(k, 32, true, false).x_pixels == temporal_jitter_r2(i, 32).x_pixels;
            CHECK(met == 1);
        }
    }},
    {"invalid period and dimensions", [] {
        for (uint32_t period : {0u, 1u, 4097u}) test::invalid_argument([=] { temporal_jitter(0, period); });
        std::array<double, 16> m{};
        test::invalid_argument([&] { jitter_projection(m, {}, 0, 1080); });
        test::invalid_argument([&] { jitter_projection(m, {}, 1920, 0); });
    }},
    {"pixel displacement preserves depth and perspective W", [] {
        const std::array<double, 16> m{2,0,0,0, 0,3,0,0, 0,0,.1,1, 0,0,1,0};
        const auto original = m;
        const auto j = jitter_projection(m, {.25, -.375}, 800, 600);
        const std::array<double, 4> p{1,2,8,1};
        auto mul = [&](const std::array<double, 16>& a, unsigned row) {
            double v = 0; for (unsigned col = 0; col < 4; ++col) v += a[row * 4 + col] * p[col]; return v;
        };
        NEAR((mul(j, 0) / mul(j, 3) - mul(m, 0) / mul(m, 3)) * 400, .25, 1e-12);
        NEAR((mul(j, 1) / mul(j, 3) - mul(m, 1) / mul(m, 3)) * -300, -.375, 1e-12);
        NEAR(mul(j, 2), mul(m, 2), 0); NEAR(mul(j, 3), mul(m, 3), 0); CHECK(m == original);
    }},
    {"jitter/ramp-after-restart: no offset on the first frame after a restart, then back in steps", [] {
        // jitter/full-after-restart (ramp 0): always the full sample.
        CHECK(RestartJitterScale(0, 0) == 1.f && RestartJitterScale(1, 0) == 1.f);
        // Ramp 8: the first frame accumulated on the new history has no offset, frame 9 on the full sample.
        CHECK(RestartJitterScale(1, 8) == 0.f);
        CHECK(RestartJitterScale(2, 8) == .125f && RestartJitterScale(5, 8) == .5f && RestartJitterScale(8, 8) == .875f);
        CHECK(RestartJitterScale(9, 8) == 1.f && RestartJitterScale(1000, 8) == 1.f);
        for (uint32_t k = 1; k < 9; ++k) CHECK(RestartJitterScale(k + 1, 8) > RestartJitterScale(k, 8));
    }},
}); }
