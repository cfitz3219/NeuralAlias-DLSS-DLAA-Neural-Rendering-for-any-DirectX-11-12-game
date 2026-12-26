// Referee: the look that decides whether a world drawn small is still the right picture
// (core/referee_world_check.hpp), and the rehearsal that decides when drawing small may start.
#include "test_support.hpp"
#include "core/referee_world_check.hpp"
#include <vector>
using namespace na::referee;
namespace {
WorldGrid Scene(int shift = 0)
{
    WorldGrid g{};
    for (uint32_t y = 0; y < kWorldGridH; ++y)
        for (uint32_t x = 0; x < kWorldGridW; ++x) g[y * kWorldGridW + x] = uint8_t(40 + ((x + uint32_t(shift)) * 3 + y * 5) % 160);
    return g;
}
// A fast-moving view: a bright upper half over a darker lower half (the coarse layout stays), with fine
// detail that slides by `shift` cells, so nearly every cell changes from frame to frame.
WorldGrid Fast(int shift)
{
    WorldGrid g{};
    for (uint32_t y = 0; y < kWorldGridH; ++y)
        for (uint32_t x = 0; x < kWorldGridW; ++x) g[y * kWorldGridW + x] = uint8_t(40 + (y < kWorldGridH / 2 ? 100 : 0) + ((x + uint32_t(shift) + y) % 4) * 25);
    return g;
}
// The lower half shows the wrong place (what a pixel-addressed read does when given the picture as it is).
WorldGrid Wrong(const WorldGrid& from)
{
    WorldGrid g = from;
    for (uint32_t i = kWorldCells / 2; i < kWorldCells; ++i) g[i] = uint8_t(255 - g[i]);
    return g;
}
// One look: two comparison frames and one small frame; returns the verdict of the small frame.
WorldCheck::Verdict Look(WorldCheck& c, uint64_t& tag, const WorldGrid& ref0, const WorldGrid& ref1, const WorldGrid& drawn_small, bool inputs = true)
{
    CHECK(c.Next() == WorldCheck::Frame::Reference && c.WantsSample());
    c.Drawn(WorldCheck::Frame::Reference, ++tag, inputs);
    CHECK(c.Next() == WorldCheck::Frame::Reference && c.WantsSample());
    c.Drawn(WorldCheck::Frame::Reference, ++tag, inputs);
    CHECK(c.Next() == WorldCheck::Frame::Small && c.WantsSample());
    c.Drawn(WorldCheck::Frame::Private, ++tag, inputs);
    // While the pictures are on their way back, nothing unjudged is drawn small.
    CHECK(c.Next() == WorldCheck::Frame::Reference && !c.WantsSample());
    CHECK(c.Sampled(tag - 2, ref0) == WorldCheck::Verdict::None);
    CHECK(c.Sampled(tag - 1, ref1) == WorldCheck::Verdict::None);
    return c.Sampled(tag, drawn_small);
}
} // namespace
int main() { return test::run({
    {"a displayed candidate cannot supply private proof", [] {
        WorldCheck c;
        c.Begin();
        c.Drawn(WorldCheck::Frame::Reference, 1, true);
        c.Drawn(WorldCheck::Frame::Reference, 2, true);
        c.Drawn(WorldCheck::Frame::Small, 3, true);
        CHECK(c.PrivateCandidate());
        CHECK(c.Sampled(3, Scene()) == WorldCheck::Verdict::None);
        c.Drawn(WorldCheck::Frame::Private, 4, true);
        CHECK(!c.PrivateCandidate() && !c.Steady());
        CHECK(c.Sampled(1, Scene()) == WorldCheck::Verdict::None);
        CHECK(c.Sampled(2, Scene()) == WorldCheck::Verdict::None);
        CHECK(c.Sampled(4, Scene()) == WorldCheck::Verdict::Passed);
    }},
    {"the same picture passes and the world stays small", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed);
        CHECK(c.Steady() && !c.Failed() && c.Next() == WorldCheck::Frame::Small && !c.WantsSample());
        CHECK(c.Inputs() == WorldInputs::ByShader);
    }},
    {"a wrong picture is looked at twice, then the next way of giving inputs is tried", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(Look(c, tag, Scene(), Scene(), Wrong(Scene())) == WorldCheck::Verdict::Retry);
        CHECK(c.Inputs() == WorldInputs::ByShader);
        CHECK(Look(c, tag, Scene(), Scene(), Wrong(Scene())) == WorldCheck::Verdict::NextInputs);
        CHECK(c.Inputs() == WorldInputs::AsDrawn && c.Looking());
        // The second way draws it right.
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed);
        CHECK(c.Steady() && c.Inputs() == WorldInputs::AsDrawn);
    }},
    {"when every way draws it wrong the world keeps its full size", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        WorldCheck::Verdict v = WorldCheck::Verdict::None;
        for (int i = 0; i < 6; ++i) v = Look(c, tag, Scene(), Scene(), Wrong(Scene()));
        CHECK(v == WorldCheck::Verdict::Failed && c.Failed() && c.Inputs() == WorldInputs::Corner);
        CHECK(c.Next() == WorldCheck::Frame::Reference);
        c.Begin(); // a failed check does not start again by itself
        CHECK(c.Failed());
        c.Reset(); // another scene: everything is looked at again
        CHECK(!c.Failed() && c.Inputs() == WorldInputs::ByShader);
    }},
    {"a failed world is looked at again after a rest, and each failure makes the rest longer", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(!c.Rest()); // nothing failed: no rest is counted
        for (int i = 0; i < 6; ++i) Look(c, tag, Scene(), Scene(), Wrong(Scene()));
        CHECK(c.Failed());
        for (uint32_t i = 0; i + 1 < WorldCheck::kFirstRest; ++i) CHECK(!c.Rest());
        CHECK(c.Rest() && !c.Failed() && !c.Looking() && c.Inputs() == WorldInputs::ByShader);
        CHECK(c.RestFrames() == WorldCheck::kFirstRest * 4);
        c.Begin();
        for (int i = 0; i < 6; ++i) Look(c, tag, Scene(), Scene(), Wrong(Scene()));
        CHECK(c.Failed());
        for (uint32_t i = 0; i + 1 < WorldCheck::kFirstRest * 4; ++i) CHECK(!c.Rest());
        CHECK(c.Rest());
        // The rest never grows past the longest one.
        for (int round = 0; round < 6; ++round) {
            c.Begin();
            for (int i = 0; i < 6; ++i) Look(c, tag, Scene(), Scene(), Wrong(Scene()));
            while (!c.Rest()) {}
        }
        CHECK(c.RestFrames() == WorldCheck::kLongestRest);
        c.Reset(); // another level or another world: the first rest again
        CHECK(c.RestFrames() == WorldCheck::kFirstRest);
    }},
    {"no draw read a full-size picture: the other ways are not tried", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(Look(c, tag, Scene(), Scene(), Wrong(Scene()), false) == WorldCheck::Verdict::Retry);
        CHECK(Look(c, tag, Scene(), Scene(), Wrong(Scene()), false) == WorldCheck::Verdict::Failed);
    }},
    {"a slow pan is not mistaken for a wrong picture", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        // Each frame the picture slides a little: frame to frame the same few cells change.
        WorldGrid a = Scene(0), b = Scene(0), s = Scene(0);
        for (uint32_t i = 0; i < 100; ++i) { b[i * 7] = uint8_t(b[i * 7] + 60); s[i * 7 + 3] = uint8_t(s[i * 7 + 3] + 60); }
        CHECK(CompareWorld(a, b).fraction > 0.04f);
        CHECK(Look(c, tag, a, b, s) == WorldCheck::Verdict::Passed);
    }},
    {"a view moving too fast for the cells is decided by the coarse comparison (racing, flying)", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(CompareWorld(Fast(0), Fast(1)).fraction > WorldCheck::kTooMuchMotion);
        for (uint32_t i = 0; i + 1 < WorldCheck::kCoarsePasses; ++i)
            CHECK(Look(c, tag, Fast(0), Fast(1), Fast(2)) == WorldCheck::Verdict::Retry);
        // A judged pass (so both APIs deliver the small picture), still marked for a closer look when the view calms.
        CHECK(Look(c, tag, Fast(0), Fast(1), Fast(2)) == WorldCheck::Verdict::Passed);
        CHECK(c.Steady() && c.Unjudged() && c.Coarse());
        c.Begin(); // the caller looks again later
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed && !c.Unjudged() && !c.Coarse());
    }},
    {"a fast view no longer hides a wrong small picture: it moves to the next way and then fails", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(CompareWorldCoarse(Fast(1), Wrong(Fast(2))) > WorldCheck::kCoarseAllowed);
        WorldCheck::Verdict v = WorldCheck::Verdict::None;
        uint32_t looks = 0, next = 0;
        for (; looks < 64 && v != WorldCheck::Verdict::Failed; ++looks) {
            v = Look(c, tag, Fast(0), Fast(1), Wrong(Fast(2)));
            CHECK(v != WorldCheck::Verdict::Passed && v != WorldCheck::Verdict::Inconclusive);
            if (v == WorldCheck::Verdict::NextInputs) ++next;
        }
        CHECK(v == WorldCheck::Verdict::Failed && c.Coarse() && next >= 1 && looks == (next + 1) * WorldCheck::kStrikes);
    }},
    {"a changed world span cannot borrow coarse results from before the change", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        CHECK(Look(c, tag, Fast(0), Fast(1), Fast(2)) == WorldCheck::Verdict::Retry);
        CHECK(Look(c, tag, Fast(0), Fast(1), Fast(2)) == WorldCheck::Verdict::Retry);
        c.Begin(); // adapter reports a changed draw span
        CHECK(Look(c, tag, Fast(0), Fast(1), Fast(2)) == WorldCheck::Verdict::Retry);
    }},
    {"one coarse success cannot qualify an otherwise unjudgeable trial", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        WorldGrid bright = Scene(0);
        for (auto& v : bright) v = uint8_t(v + 50);
        CHECK(CompareWorldCoarse(Scene(0), bright) > WorldCheck::kCoarseTooMuch);
        for (uint32_t i = 0; i + 1 < WorldCheck::kFastLooks; ++i)
            CHECK(Look(c, tag, Scene(0), bright, Scene(5)) == WorldCheck::Verdict::Retry);
        CHECK(Look(c, tag, Fast(0), Fast(1), Fast(2)) == WorldCheck::Verdict::Inconclusive);
        CHECK(c.Inconclusive() && c.Next() == WorldCheck::Frame::Reference);
        WorldLevels levels;
        WorldRehearsal rehearsal;
        levels.Leave(1, 50, c, rehearsal, 70);
        c.Reset();
        CHECK(levels.Enter(1, 50, c, rehearsal, 100));
        CHECK(c.Inconclusive() && c.Rested() == 30 && c.Next() == WorldCheck::Frame::Reference);
    }},
    {"a look whose pictures never come back starts again", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        c.Drawn(WorldCheck::Frame::Reference, ++tag, true);
        c.Drawn(WorldCheck::Frame::Reference, ++tag, true);
        c.Drawn(WorldCheck::Frame::Private, ++tag, true);
        for (uint32_t i = 0; i <= WorldCheck::kAwaitFrames; ++i) c.Drawn(WorldCheck::Frame::Reference, 0, true);
        CHECK(c.Looking() && c.WantsSample() && c.Next() == WorldCheck::Frame::Reference);
        // A frame not drawn as asked, or not sampled, does not move the look on.
        c.Drawn(WorldCheck::Frame::Private, ++tag, true);
        c.Drawn(WorldCheck::Frame::Reference, 0, true);
        CHECK(c.WantsSample() && c.Next() == WorldCheck::Frame::Reference);
    }},
    {"a new shader that reads a full-size picture is looked at without losing the way that works", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Begin();
        for (int i = 0; i < 2; ++i) Look(c, tag, Scene(), Scene(), Wrong(Scene()));
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed);
        c.Begin();
        CHECK(c.Looking() && c.Inputs() == WorldInputs::AsDrawn);
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed);
    }},
    {"rehearsal: drawing small starts after clean frames and each fall asks for a longer run", [] {
        WorldRehearsal r;
        for (uint32_t i = 0; i + 1 < WorldRehearsal::kFirst; ++i) { r.Frame(true); CHECK(!r.Live()); }
        r.Frame(true);
        CHECK(r.Live());
        r.Frame(false);
        CHECK(!r.Live() && r.Needed() == WorldRehearsal::kFirst * 8);
        for (uint32_t i = 0; i < WorldRehearsal::kFirst * 8; ++i) r.Frame(true);
        CHECK(r.Live());
        for (int i = 0; i < 8; ++i) { r.Frame(false); for (uint32_t k = 0; k < r.Needed(); ++k) r.Frame(true); }
        CHECK(r.Needed() == WorldRehearsal::kLongest && r.Live());
        for (uint32_t i = 0; i < WorldRehearsal::kStableLiveFrames; ++i) r.Frame(true);
        r.Frame(false);
        CHECK(!r.Live() && r.Needed() == WorldRehearsal::kFirst);
        for (uint32_t i = 1; i < WorldRehearsal::kFirst; ++i) { r.Frame(true); CHECK(!r.Live()); }
        r.Frame(true);
        CHECK(r.Live());
        r.Frame(false);
        CHECK(!r.Live() && r.Needed() == WorldRehearsal::kFirst * 8);
        // A frame that is not clean while still rehearsing does not lengthen the run.
        WorldRehearsal q;
        q.Frame(true); q.Frame(false);
        CHECK(q.Needed() == WorldRehearsal::kFirst);
    }},
    {"levels: a world that failed every way keeps resting when the player leaves the level and comes back", [] {
        WorldCheck c; WorldRehearsal r; WorldLevels levels; uint64_t tag = 0;
        c.Begin();
        WorldCheck::Verdict v = WorldCheck::Verdict::None;
        for (int i = 0; i < 64 && v != WorldCheck::Verdict::Failed; ++i) v = Look(c, tag, Scene(), Scene(), Wrong(Scene()));
        CHECK(v == WorldCheck::Verdict::Failed && c.Failed());
        for (uint32_t i = 0; i < 100; ++i) CHECK(!c.Rest());
        levels.Leave(1, 7, c, r, 1000);
        // On another level nothing of level 1 is used.
        CHECK(!levels.Enter(2, 7, c, r, 1000) && !c.Failed());
        levels.Leave(2, 7, c, r, 1200);
        // Back on level 1 after 200 frames: still failed, and the 200 frames away count as rest.
        CHECK(levels.Enter(1, 7, c, r, 1200) && c.Failed() && c.Rested() == 300 && c.RestFrames() == WorldCheck::kFirstRest);
        uint32_t more = 0;
        while (!c.Rest()) ++more;
        CHECK(more + 1 == WorldCheck::kFirstRest - 300 && !c.Failed() && c.RestFrames() == WorldCheck::kFirstRest * 4);
        // The longer next rest is kept across another round trip, and a fresh look is still needed.
        levels.Leave(1, 7, c, r, 5000);
        CHECK(levels.Enter(1, 7, c, r, 5001) && !c.Failed() && !c.Steady() && c.RestFrames() == WorldCheck::kFirstRest * 4);
        // A long time away never ends the rest by itself: Rest() does, on the level.
        c.Begin(); v = WorldCheck::Verdict::None;
        for (int i = 0; i < 64 && v != WorldCheck::Verdict::Failed; ++i) v = Look(c, tag, Scene(), Scene(), Wrong(Scene()));
        levels.Leave(1, 7, c, r, 6000);
        CHECK(levels.Enter(1, 7, c, r, 6000 + 10000000ull) && c.Failed());
        CHECK(c.Rest() && !c.Failed());
    }},
    {"levels: the clean run asked for is kept, another world starts from nothing", [] {
        WorldCheck c; WorldRehearsal r; WorldLevels levels;
        for (uint32_t i = 0; i < WorldRehearsal::kFirst; ++i) r.Frame(true);
        r.Frame(false);
        CHECK(r.Needed() == WorldRehearsal::kFirst * 8);
        uint64_t hold = 0;
        levels.Leave(3, 11, c, r, 50, 900);
        CHECK(levels.Enter(3, 11, c, r, 60, &hold) && r.Needed() == WorldRehearsal::kFirst * 8 && !r.Live() && hold == 900);
        // Another world (other pictures of the game) on the same level: nothing kept is used.
        levels.Leave(3, 11, c, r, 70, 900);
        CHECK(!levels.Enter(3, 12, c, r, 80, &hold) && r.Needed() == WorldRehearsal::kFirst && hold == 0);
        // Levels off (0) and out-of-range levels keep nothing.
        levels.Leave(0, 11, c, r, 90);
        CHECK(!levels.Enter(0, 11, c, r, 91) && !levels.Enter(WorldLevels::kLevels, 11, c, r, 91));
        levels.Leave(3, 11, c, r, 100);
        levels.Forget();
        CHECK(!levels.Enter(3, 11, c, r, 101));
    }},
    {"alternating layouts retain separate retry histories on the same quality level", [] {
        WorldCheck c; WorldRehearsal r; WorldLevels levels;
        for (uint32_t n = 0; n < WorldRehearsal::kFirst; ++n) r.Frame(true);
        r.Frame(false);
        levels.Leave(1, 11, c, r, 100, 250);
        uint64_t hold = 0;
        CHECK(!levels.Enter(1, 22, c, r, 101, &hold));
        CHECK(r.Needed() == WorldRehearsal::kFirst && hold == 0);
        levels.Leave(1, 22, c, r, 115);
        CHECK(levels.Enter(1, 11, c, r, 116, &hold));
        CHECK(r.Needed() == WorldRehearsal::kFirst * 8 && hold == 250 && !r.Live() && !c.Steady());
        for (uint32_t n = 0; n < r.Needed(); ++n) r.Frame(true);
        CHECK(r.Live());
        levels.Leave(1, 11, c, r, 185);
        CHECK(levels.Enter(1, 22, c, r, 186, &hold));
        CHECK(r.Needed() == WorldRehearsal::kFirst && !r.Live() && hold == 0);
        // Bounded cache: the least recently left layout goes first.
        for (uint64_t scope = 30; scope < 33; ++scope) levels.Leave(1, scope, c, r, 200 + scope);
        CHECK(!levels.Enter(1, 22, c, r, 240));
        CHECK(levels.Enter(1, 11, c, r, 240));
        CHECK(!levels.Enter(2, 11, c, r, 240));
    }},
    {"the first comparable contradiction withdraws a remembered recipe", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Prefer(WorldInputs::AsDrawn, true);
        c.Reset();
        c.Begin();
        CHECK(c.Inputs() == WorldInputs::AsDrawn);
        CHECK(Look(c, tag, Scene(), Scene(), Wrong(Scene())) == WorldCheck::Verdict::NextInputs);
        CHECK(c.WithdrewChoice() && c.Inputs() == WorldInputs::Corner && !c.HasQualified());
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed);
    }},
    {"launch memory: the way that held up before is looked at first, and when it fails every other way is still tried", [] {
        WorldCheck c; uint64_t tag = 0;
        c.Prefer(WorldInputs::AsDrawn);
        c.Begin();
        CHECK(c.Inputs() == WorldInputs::AsDrawn);
        CHECK(Look(c, tag, Scene(), Scene(), Scene()) == WorldCheck::Verdict::Passed && c.Inputs() == WorldInputs::AsDrawn);
        // A reset (another level, another world) keeps the hint.
        c.Reset();
        CHECK(c.Inputs() == WorldInputs::AsDrawn && c.Preferred() == WorldInputs::AsDrawn);
        // The remembered way is wrong this time: corner, then by-shader (round to the start), then failed.
        c.Begin();
        std::vector<WorldInputs> order{c.Inputs()};
        WorldCheck::Verdict v = WorldCheck::Verdict::None;
        for (int i = 0; i < 64 && v != WorldCheck::Verdict::Failed; ++i) {
            v = Look(c, tag, Scene(), Scene(), Wrong(Scene()));
            if (v == WorldCheck::Verdict::NextInputs) order.push_back(c.Inputs());
        }
        CHECK(v == WorldCheck::Verdict::Failed);
        CHECK(order.size() == 3 && order[0] == WorldInputs::AsDrawn && order[1] == WorldInputs::Corner && order[2] == WorldInputs::ByShader);
        // A hint that arrives while a look is under way does not change the way being looked at.
        WorldCheck d;
        d.Begin();
        Look(d, tag, Scene(), Scene(), Wrong(Scene()));
        d.Prefer(WorldInputs::Corner);
        CHECK(d.Inputs() == WorldInputs::ByShader);
    }},
}); }
