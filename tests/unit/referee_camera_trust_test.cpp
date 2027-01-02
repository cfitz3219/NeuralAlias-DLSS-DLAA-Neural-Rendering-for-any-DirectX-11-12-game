// The Referee's judgement of a found camera against the pictures (core/referee_camera_trust.hpp), and its vote on a
// camera it has dropped (core/camera_shadow_vote.hpp).
#include "test_support.hpp"
#include "core/camera_shadow_vote.hpp"
#include "core/motion_arbiter.hpp" // the arbiter's own reprojection makes the pictures: it checks the vote's copy of it
#include "core/referee_camera_trust.hpp"
#include <cmath>
#include <vector>

using namespace na::referee;

namespace {
constexpr uint64_t kPixels = 3440ull * 1440ull;
uint64_t Share(double s) { return uint64_t(double(kPixels) * s); }
constexpr uint64_t kFrame = 16; // ms, about 60 frames a second

// One pair a frame from `now`, each a vote of the given shares; stops at the first drop. Returns frames fed.
unsigned Feed(CameraTrust& t, uint64_t& now, unsigned frames, double corrected, double agreed, bool* dropped = nullptr)
{
    unsigned i = 0;
    for (; i < frames; ++i, now += kFrame)
        if (t.Pair(Share(corrected), Share(agreed), kPixels, now)) { if (dropped) *dropped = true; ++i; now += kFrame; break; }
    return i;
}
CameraTrust::Config OldRule() { CameraTrust::Config c; c.in_time = false; return c; }

// A perspective camera in row-vector DirectX form (p * View * Proj), and the composed current clip -> previous
// clip matrix the camera route is given.
using M4 = std::vector<double>;
M4 Mul(const M4& a, const M4& b) { M4 r(16, 0.0); for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) for (int k = 0; k < 4; ++k) r[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j]; return r; }
M4 Inverse(M4 a)
{
    M4 r(16, 0.0);
    for (int i = 0; i < 4; ++i) r[i * 5] = 1;
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int i = c + 1; i < 4; ++i) if (std::fabs(a[i * 4 + c]) > std::fabs(a[p * 4 + c])) p = i;
        for (int j = 0; j < 4; ++j) { std::swap(a[c * 4 + j], a[p * 4 + j]); std::swap(r[c * 4 + j], r[p * 4 + j]); }
        const double d = a[c * 4 + c];
        for (int j = 0; j < 4; ++j) { a[c * 4 + j] /= d; r[c * 4 + j] /= d; }
        for (int i = 0; i < 4; ++i) if (i != c) { const double f = a[i * 4 + c]; for (int j = 0; j < 4; ++j) { a[i * 4 + j] -= f * a[c * 4 + j]; r[i * 4 + j] -= f * r[c * 4 + j]; } }
    }
    return r;
}
// View of a camera at (x, 1.7, z) turned `yaw` radians about the vertical.
M4 View(double yaw, double x, double z)
{
    const double c = std::cos(yaw), s = std::sin(yaw);
    // world = local * R + T; view = inverse
    M4 w = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, x, 1.7, z, 1};
    return Inverse(w);
}
M4 Proj(bool reversed, double aspect = 16.0 / 9.0)
{
    const double n = 0.1, f = 1000.0, ys = 1.0 / std::tan(0.5 * 1.0), xs = ys / aspect;
    if (reversed) return {xs, 0, 0, 0, 0, ys, 0, 0, 0, 0, n / (n - f), 1, 0, 0, -f * n / (n - f), 0};
    return {xs, 0, 0, 0, 0, ys, 0, 0, 0, 0, f / (f - n), 1, 0, 0, -n * f / (f - n), 0};
}
ShadowCamera Camera(const M4& vp_cur, const M4& vp_prev, bool reversed)
{
    ShadowCamera cam;
    const M4 composed = Mul(Inverse(vp_cur), vp_prev);
    for (int i = 0; i < 16; ++i) cam.clip_to_previous[i] = float(composed[i]);
    cam.depth_clear = reversed ? 0.0f : 1.0f;
    cam.valid = true;
    return cam;
}
// The pictures' own fit of a scene seen by `truth`: samples at 8x8 block centres over ground and sky, each
// moving as that camera says, fitted with no lens and no matrix (core/screen_motion.hpp).
na::motion::screen::Model PicturesFit(const ShadowCamera& truth, uint32_t w, uint32_t h, bool reversed)
{
    std::vector<na::motion::screen::Sample> samples;
    for (uint32_t y = 4; y < h; y += 8)
        for (uint32_t x = 4; x < w; x += 8) {
            // Ground below the horizon (nearer lower down), sky above it.
            const double row = (double(y) / double(h) - 0.5) * 2.0;
            const float nearness = row > 0.05 ? float(0.002 + 0.02 * row) : 0.0f; // reversed-z values: 1/distance-like
            const float depth = nearness <= 0 ? truth.depth_clear : reversed ? nearness : 1.0f - nearness;
            na::motion::Tier2Input t2;
            t2.valid = true; t2.depth_clear = truth.depth_clear;
            for (int i = 0; i < 16; ++i) { t2.inv_view_proj_current.m[i] = truth.clip_to_previous[i]; t2.view_proj_previous.m[i] = i % 5 == 0 ? 1.0f : 0.0f; }
            float vx, vy;
            if (!na::motion::ReprojectPixel(t2, w, h, x, y, depth, &vx, &vy, nullptr)) continue;
            na::motion::screen::Sample s;
            s.px = float(x) + 0.5f; s.py = float(y) + 0.5f; s.nearness = nearness; s.vx = vx; s.vy = vy; s.confirmed = true;
            samples.push_back(s);
        }
    return na::motion::screen::Fit(samples.data(), samples.size(), w, h);
}
}

int main() { return test::run({
    {"CK3: a camera between two translation jumps cannot supply a frame's motion", [] {
        CameraCutRecovery recovery;
        CHECK(!recovery.Pending());
        recovery.Hold(15506);
        CHECK(!recovery.Observe(15505, true) && recovery.Pending());
        CHECK(!recovery.Observe(15507, false) && recovery.Pending());
        recovery.Hold(15508);
        CHECK(!recovery.Observe(15507, true) && recovery.Pending());
        CHECK(!recovery.Observe(15508, true) && recovery.Pending());
        CHECK(!recovery.Observe(15509, true) && recovery.Pending());
        CHECK(!recovery.Observe(15509, true) && recovery.Pending());
        CHECK(recovery.Observe(15510, true) && !recovery.Pending());
    }},
    {"a new jump, missing pair or disagreeing pair breaks recovery evidence", [] {
        CameraCutRecovery recovery;
        recovery.Hold(100);
        CHECK(!recovery.Observe(101, true));
        recovery.Hold(102);
        CHECK(!recovery.Observe(101, true));
        CHECK(!recovery.Observe(103, true));
        CHECK(!recovery.Observe(105, true));
        CHECK(!recovery.Observe(106, false));
        CHECK(!recovery.Observe(107, true) && recovery.Pending());
        CHECK(recovery.Observe(108, true) && !recovery.Pending());
    }},
    {"pictures that never agree do not hold the camera back for long, and a new jump starts anew", [] {
        CameraCutRecovery recovery;
        recovery.Hold(100);
        for (uint64_t f = 101; f < 100 + CameraCutRecovery::kLongest; ++f) CHECK(!recovery.Observe(f, false) && recovery.Pending());
        CHECK(recovery.Observe(100 + CameraCutRecovery::kLongest, false) && !recovery.Pending() && !recovery.Agreed());
        recovery.Hold(200);
        CHECK(!recovery.Observe(201, true) && recovery.Observe(202, true) && recovery.Agreed());
    }},
    {"an independently measured moving picture can qualify the camera after a jump", [] {
        constexpr uint32_t w = 480, h = 270;
        const auto proj = Proj(true);
        const auto a = Mul(View(0.03, 0.0, 0.0), proj);
        const auto b = Mul(View(0.06, 0.04, 0.02), proj);
        const auto c = Mul(View(0.09, 0.08, 0.04), proj);
        CameraCutRecovery recovery;
        recovery.Hold(100);
        const auto agree = [&](const ShadowCamera& camera) {
            bool speaks = false, against = false;
            const auto fit = PicturesFit(camera, w, h, true);
            const auto movement = ShadowVote(camera, fit, false, false, w, h, 0.5f, speaks, against);
            CHECK(speaks && !against);
            return movement.places >= ShadowRules{}.min_places && movement.disagree <= CameraTrust::Config{}.readmit_share;
        };
        CHECK(!recovery.Observe(101, agree(Camera(b, a, true))) && recovery.Pending());
        CHECK(recovery.Observe(102, agree(Camera(c, b, true))) && !recovery.Pending());
    }},
    {"a camera that is right keeps its trust: corrections stay the smaller share", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 1000, 0.08, 0.60, &dropped); // a few things move by themselves
        CHECK(!dropped && t.Trusted() && t.Told().drops == 0 && t.Told().against == 0);
    }},
    // VARIANT camera/disagreement-lasts-in-time (the tester's WWII run of efa62198, pid 35836, 2026-12-10 11:29:44 PM PT).
    {"the measured case: 858 pairs agree, then 12 against in a fifth of a second do not drop the camera", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 858, 0.05, 0.60, &dropped);
        Feed(t, now, 12, 0.60, 0.40, &dropped); // 0.19 s against, corrected share 60 % and more
        Feed(t, now, 600, 0.05, 0.60, &dropped);
        CHECK(!dropped && t.Trusted() && t.Told().against == 12);
    }},
    {"the same burst dropped the camera under the rule before (its variant)", [] {
        CameraTrust t(OldRule());
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 858, 0.05, 0.60, &dropped);
        CHECK(!dropped);
        CHECK(Feed(t, now, 12, 0.60, 0.40, &dropped) == 12 && dropped && !t.Trusted());
    }},
    {"a camera the pictures really contradict is still dropped, once the contradiction has lasted a second", [] {
        CameraTrust t;
        uint64_t now = 1000;
        const uint64_t began = now;
        bool dropped = false;
        Feed(t, now, 400, 0.66, 0.04, &dropped);
        CHECK(dropped && !t.Trusted() && t.Told().drops == 1);
        const uint64_t took = now - began;
        CHECK(took >= t.Rules().drop_ms && took <= t.Rules().drop_ms + t.Rules().window_ms); // one to two seconds
    }},
    {"a quick turn the camera lags, a few times a second, does not drop it: the contradiction never lasts", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        for (int round = 0; round < 60 && !dropped; ++round) {
            Feed(t, now, 20, 0.70, 0.10, &dropped); // a third of a second wrong
            Feed(t, now, 20, 0.05, 0.60, &dropped); // then right again
        }
        CHECK(!dropped && t.Trusted());
    }},
    {"pairs in which nothing moved do not speak either way, and gaps break a contradiction", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 500, 0.01, 0.05, &dropped); // a still view: too little judged
        CHECK(!dropped && t.Told().speaking == 0);
        // Against, but with a still second between short stretches: never contradicted for a full second.
        for (int round = 0; round < 10 && !dropped; ++round) { Feed(t, now, 40, 0.70, 0.05, &dropped); Feed(t, now, 70, 0.0, 0.02, &dropped); }
        CHECK(!dropped);
    }},
    {"high-coverage contradictions cannot cast votes for the pairs that agreed", [] {
        CameraTrust t;
        uint64_t now = 1000;
        for (unsigned i = 0; i < 16; ++i, now += kFrame) {
            if (i % 2 == 0) CHECK(!t.Pair(Share(0.95), 0, kPixels, now));
            else CHECK(!t.Pair(0, Share(0.25), kPixels, now));
        }
        CHECK(t.Trusted() && t.Told().against == 8 && t.Told().speaking == 16);
    }},
    // VARIANT camera/kept-scoring-when-dropped
    {"a dropped camera that agrees again is taken back, after its holding time", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 400, 0.66, 0.04, &dropped);
        CHECK(dropped);
        const uint64_t at = now;
        bool back = false;
        for (int i = 0; i < 1000 && !back; ++i, now += kFrame) back = t.Shadow(true, false, now);
        CHECK(back && t.Trusted() && t.Told().readmitted == 1 && t.Told().rehearings == 1);
        CHECK(now - at >= t.Rules().hold_ms); // not before the holding time
        CHECK(now - at <= t.Rules().hold_ms + 2 * kFrame);
    }},
    {"a dropped camera that keeps disagreeing stays dropped", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 400, 0.66, 0.04, &dropped);
        for (int i = 0; i < 3000; ++i, now += kFrame) CHECK(!t.Shadow(true, i % 3 == 0, now)); // a third against
        CHECK(!t.Trusted() && t.Told().shadow_speaking == 3000);
    }},
    {"agreement must last without a break: one bad stretch starts the count again", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 400, 0.66, 0.04, &dropped);
        for (int i = 0; i < 300; ++i, now += kFrame) t.Shadow(true, false, now); // past the holding time, agreeing
        CHECK(t.Trusted()); // taken back
        Feed(t, now, 400, 0.66, 0.04, &dropped);
        CHECK(!t.Trusted() && t.Told().drops == 2);
        const uint64_t at = now;
        bool back = false;
        for (int i = 0; i < 2000 && !back; ++i, now += kFrame) {
            const bool burst = now - at > 4000 && now - at < 4300; // against for 0.3 s, late in the agreement
            back = t.Shadow(true, burst, now);
        }
        CHECK(back);
        CHECK(now - at >= 4300 + t.Rules().readmit_ms); // the count started again after the burst
    }},
    {"the holding time doubles with each drop, so the camera cannot flip back and forth", [] {
        CameraTrust t;
        uint64_t now = 1000;
        uint64_t last_hold = 0;
        for (unsigned drop = 1; drop <= 6; ++drop) {
            bool dropped = false;
            Feed(t, now, 400, 0.66, 0.04, &dropped);
            CHECK(dropped && t.Told().drops == drop);
            const uint64_t hold = t.Told().hold_ms;
            CHECK(hold >= last_hold && hold <= t.Rules().hold_max_ms);
            if (drop > 1 && last_hold < t.Rules().hold_max_ms) CHECK(hold == (std::min)(2 * last_hold, t.Rules().hold_max_ms));
            last_hold = hold;
            const uint64_t at = now;
            bool back = false;
            for (int i = 0; i < 5000 && !back; ++i, now += kFrame) back = t.Shadow(true, false, now);
            CHECK(back && now - at >= hold);
        }
        CHECK(last_hold == t.Rules().hold_max_ms);
    }},
    {"under the rule before, a dropped camera is not taken back by agreeing", [] {
        CameraTrust t(OldRule());
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 40, 0.70, 0.05, &dropped);
        CHECK(dropped);
        for (int i = 0; i < 3000; ++i, now += kFrame) CHECK(!t.Shadow(true, false, now));
        CHECK(!t.Trusted());
    }},
    {"a dropped camera is heard again at a new scene, a limited number of times", [] {
        CameraTrust t(OldRule());
        uint64_t now = 1000;
        for (unsigned round = 0; round < t.Rules().hearings; ++round) {
            bool dropped = false;
            Feed(t, now, 40, 0.7, 0.05, &dropped);
            CHECK(dropped);
            CHECK(!t.Trusted());
            const bool back = t.NewScene();
            CHECK(back == (round + 1 < t.Rules().hearings));
        }
        CHECK(t.Final() && !t.Trusted());
        CHECK(!t.NewScene());
    }},
    // VARIANT camera/own-trials-not-evidence (the tester's WWII runs 28752 and 45236, 2026-12-10).
    {"the measured case: a right camera is not dropped by pairs measured during our own experiment", [] {
        CameraTrust t;
        uint64_t now = 1000;
        for (int i = 0; i < 1800; ++i, now += kFrame) CHECK(!t.PairDuring(Share(0.08), Share(0.60), kPixels, false, 0, 0, now)); // 98% agreement
        const uint64_t trial = now;
        for (int i = 0; i < 200; ++i, now += kFrame) CHECK(!t.PairDuring(Share(0.70), Share(0.05), kPixels, true, trial, 0, now)); // our trial scrambles the picture
        CHECK(t.Trusted() && t.Told().set_aside == 200 && t.Told().against == 0);
        const uint64_t ended = now;
        for (int i = 0; i < 20; ++i, now += kFrame) // still in flight just after the take-back: set aside too
            if (now - ended < t.Rules().settle_ms) CHECK(!t.PairDuring(Share(0.70), Share(0.05), kPixels, false, 0, ended, now));
        for (int i = 0; i < 500; ++i, now += kFrame) CHECK(!t.PairDuring(Share(0.08), Share(0.60), kPixels, false, 0, ended, now));
        CHECK(t.Trusted() && t.Told().drops == 0);
    }},
    {"an experiment stuck live too long no longer shields the camera", [] {
        CameraTrust t;
        const uint64_t since = 1000;
        uint64_t now = since;
        bool dropped = false;
        for (int i = 0; i < 10000 && !dropped; ++i, now += kFrame) dropped = t.PairDuring(Share(0.70), Share(0.05), kPixels, true, since, 0, now);
        CHECK(dropped);
        CHECK(now - since >= t.Rules().longest_aside_ms);
        // It was dropped while that experiment was live: its end gives one new hearing, counted with the scenes'.
        CHECK(t.TrialEnded() && t.Trusted() && t.Told().after_trial == 1 && t.Told().rehearings == 1);
        CHECK(!t.TrialEnded()); // once
    }},
    {"votes on a dropped camera during our own experiment are set aside too", [] {
        CameraTrust t;
        uint64_t now = 1000;
        bool dropped = false;
        Feed(t, now, 400, 0.66, 0.04, &dropped);
        const uint64_t trial = now;
        for (int i = 0; i < 1000; ++i, now += kFrame) CHECK(!t.ShadowDuring(true, false, true, trial, 0, now));
        CHECK(!t.Trusted() && t.Told().shadow_speaking == 0);
    }},
    // core/camera_shadow_vote.hpp: the camera against the pictures' own whole-picture fit.
    {"a dropped camera that is right agrees with the pictures' own fit (turning and walking, both depth directions)", [] {
        const uint32_t w = 1280, h = 720;
        for (int reversed = 0; reversed < 2; ++reversed) {
            const M4 prev = Mul(View(0.00, 0.0, 0.0), Proj(reversed));
            const M4 cur = Mul(View(0.02, 0.0, 0.15), Proj(reversed)); // turned and stepped forward
            const ShadowCamera cam = Camera(cur, prev, reversed);
            const auto fit = PicturesFit(cam, w, h, reversed);
            CHECK(fit.valid);
            bool speaks = false, against = true;
            const Movement m = ShadowVote(cam, fit, false, false, w, h, 0.5f, speaks, against);
            CHECK(speaks && !against);
            CHECK(m.picture_known && m.camera_px > 5.0f && m.differ_px < 0.2f && m.disagree < 0.05f);
        }
    }},
    {"a camera that says half the turn the pictures show is voted against", [] {
        const uint32_t w = 1280, h = 720;
        const M4 prev = Mul(View(0.00, 0.0, 0.0), Proj(true));
        const ShadowCamera truth = Camera(Mul(View(0.04, 0.0, 0.0), Proj(true)), prev, true);
        const ShadowCamera lagging = Camera(Mul(View(0.02, 0.0, 0.0), Proj(true)), prev, true); // the camera says half the turn
        const auto fit = PicturesFit(truth, w, h, true);
        CHECK(fit.valid);
        bool speaks = false, against = false;
        const Movement m = ShadowVote(lagging, fit, false, false, w, h, 0.5f, speaks, against);
        CHECK(speaks && against && m.disagree > 0.9f);
        CHECK(std::fabs(m.picture_px - 2.0f * m.camera_px) < 0.1f * m.picture_px);
    }},
    {"a fit that is not one camera's movement, or a still view, does not vote", [] {
        const uint32_t w = 1280, h = 720;
        const M4 vp = Mul(View(0.0, 0.0, 0.0), Proj(true));
        const ShadowCamera still = Camera(vp, vp, true);
        const auto fit = PicturesFit(still, w, h, true);
        bool speaks = true, against = true;
        ShadowVote(still, fit, false, false, w, h, 0.5f, speaks, against);
        CHECK(!speaks && !against); // nothing moved
        const ShadowCamera turning = Camera(Mul(View(0.03, 0.0, 0.0), Proj(true)), vp, true);
        const auto turn_fit = PicturesFit(turning, w, h, true);
        ShadowVote(turning, turn_fit, true, false, w, h, 0.5f, speaks, against);
        CHECK(!speaks); // the pictures' regions say the fit is not one movement
    }},
}); }
