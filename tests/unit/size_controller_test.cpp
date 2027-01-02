// Render-small changeover controller: pure state, no Windows.
// Fake renderers: (a) follows the request, (b) ignores it, (c) rebuilds buffers but keeps a native
// scene, plus supersede / late events / UNKNOWN samples / contradiction resets / native DLAA.
#include "test_support.hpp"
#include "host_dx12/native_present/size_controller.hpp"
using namespace na::native_present::ctl;
namespace {
const Extent kNative{3440, 1440}, kQuality{2293, 960}, kBalanced{2000, 837};
// One present: the scene sample, then the tick.
Action present(Extent scene, uint64_t& t, uint64_t step = 16) { Observe(scene); t += step; return Tick(t); }
}
int main() {
    return test::run({
        {"same-size display mode change re-asks once and requires new scene confirmation", [] {
            uint64_t t=1000;
            Reset(kNative,kQuality,.667f);
            CHECK(Choose(kQuality,.667f,t).kind==ActionKind::None);
            CHECK(Choose(kQuality,.667f,t,true).kind==ActionKind::Ask);
            Asked(80,t);
            CHECK(Same(Get().buffers,kQuality) && Same(Get().applied,kQuality));
            CHECK(Get().matches==0 && Get().phase==Phase::Allocated);
            CHECK(present({},t).kind==ActionKind::None);
            CHECK(present(kQuality,t).kind==ActionKind::None);
            CHECK(present(kNative,t).kind==ActionKind::None); // contradiction clears partial confirmation
            CHECK(present(kQuality,t).kind==ActionKind::None);
            CHECK(present(kQuality,t).kind==ActionKind::None);
            CHECK(present(kQuality,t).kind==ActionKind::Commit);
            CHECK(Choose(kQuality,.667f,t).kind==ActionKind::None); // no request storm
        }},
        {"native boot: the game follows Quality, the mode applies only after 3 fresh scene samples", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            const Action a = Choose(kQuality, 0.667f, t);
            CHECK(a.kind == ActionKind::Ask && Same(a.size, kQuality));
            Asked(7, t);
            CHECK(Same(AllocationSize(), kQuality));
            CHECK(present(kNative, t).kind == ActionKind::None); // before the rebuild: native samples do not count
            Allocated(kQuality, t);
            CHECK(Same(Get().buffers, kQuality) && Same(Get().applied, kNative)); // real buffers immediately; mode not yet
            CHECK(present(kQuality, t).kind == ActionKind::None);
            CHECK(present({}, t).kind == ActionKind::None);       // UNKNOWN neither counts nor resets
            CHECK(present(kQuality, t).kind == ActionKind::None);
            const Action c = present(kQuality, t);
            CHECK(c.kind == ActionKind::Commit && Same(c.size, kQuality));
            CHECK(Same(Get().applied, kQuality) && Get().phase == Phase::Idle);
            CHECK(Choose(kQuality, 0.667f, t).kind == ActionKind::None); // nothing more to ask
        }},
        {"a game that followed and names its own size again: full size stands, with nothing scaled, and the level can be asked anew", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            CHECK(!TakesBack(kNative)); // at full size there is nothing to take back
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(!TakesBack(kNative)); // asked for, not taken: a refusal, counted elsewhere
            Allocated(kQuality, t);
            for (int i = 0; i < 3; ++i) present(kQuality, t);
            CHECK(Get().phase == Phase::Idle && Get().applied_scale < 1.f);
            CHECK(TakesBack(kNative) && TakesBack({1920, 1080}));
            CHECK(!TakesBack(kQuality) && !TakesBack({2300, 960}) && !TakesBack({})); // the size told, rounded, or the window's
            Allocated(kNative, t);
            present(kNative, t); present(kNative, t);
            const Action c = present(kNative, t);
            CHECK(c.kind == ActionKind::Commit && c.scale == 1.f && Same(c.size, kNative));
            CHECK(AtOwnSize(Get()) && !TakesBack(kNative));
            CHECK(Choose(kQuality, 0.667f, t).kind == ActionKind::Ask);
        }},
        {"a game that takes the smaller size and names its own again within the first pictures gets it, and the level can be asked anew", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(!GameAsked(kQuality)); Allocated(kQuality, t);
            CHECK(Get().phase == Phase::Allocated);
            CHECK(TakesBack(kNative) && !TakesBack(kQuality) && !TakesBack({}));
            present(kNative, t); // its scene has not followed yet
            GivenBack(); Allocated(kNative, t);
            CHECK(Get().phase == Phase::Idle && AtOwnSize(Get()) && !Insisting(Get()) && !LeftSmall(Get()));
            CHECK(Same(Get().buffers, kNative) && Same(AllocationSize(), kNative) && !TakesBack(kNative));
            for (int i = 0; i < 40; ++i) { t += 200; CHECK(present(kNative, t).kind == ActionKind::None); } // nothing left that ends it
            CHECK(Choose(kQuality, 0.667f, t).kind == ActionKind::Ask);
        }},
        {"the same between two levels: full size stands", [] {
            uint64_t t = 1000;
            const Extent half{1720, 720};
            Reset(kNative, kNative, 1.f);
            Choose(half, 0.5f, t); Asked(1, t); Allocated(half, t);
            for (int i = 0; i < 3; ++i) present(half, t);
            CHECK(Get().applied_scale < 1.f);
            Choose(kQuality, 0.667f, t); Asked(2, t); Allocated(kQuality, t);
            CHECK(TakesBack(kNative) && !TakesBack(half)); // the level from before is a late answer
            GivenBack(); Allocated(kNative, t);
            present(kNative, t); present(kNative, t);
            const Action c = present(kNative, t);
            CHECK(c.kind == ActionKind::Commit && c.scale == 1.f && Same(c.size, kNative) && AtOwnSize(Get()));
        }},
        {"a game that asks for its own size has not followed, although its buffers are the size told", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(GameAsked(kNative));
            Allocated(kQuality, t);
            CHECK(Get().phase == Phase::Asked && Insisting(Get())); // so the position and resize messages still go out
            for (int i = 0; i < 10; ++i) CHECK(present(kNative, t).kind == ActionKind::None);
            CHECK(!GameAsked(kQuality)); // they were followed
            Allocated(kQuality, t);
            CHECK(Get().phase == Phase::Allocated && !Insisting(Get()));
            present(kQuality, t); present(kQuality, t);
            CHECK(present(kQuality, t).kind == ActionKind::Commit);
        }},
        {"a game that asks for its own size and draws at the size it was given has followed", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); GameAsked(kNative); Allocated(kQuality, t);
            present(kQuality, t); present(kNative, t); present(kQuality, t);
            CHECK(present(kQuality, t).kind == ActionKind::None);
            CHECK(present(kQuality, t).kind == ActionKind::Commit);
            CHECK(!Insisting(Get()));
        }},
        {"a size within the pixels a game rounds by, and the window's own size, are no refusal", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(!GameAsked({2288, 960}));
            CHECK(!GameAsked({0, 0}));
            CHECK(GameAsked({1920, 1080}));
        }},
        {"a game that never follows is given up after the timeout, and a new choice of full size is not held back", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); GameAsked(kNative); Allocated(kQuality, t);
            CHECK(Choose(kNative, 1.f, t).kind == ActionKind::Ask);
            Asked(2, t);
            CHECK(!Insisting(Get()));
            CHECK(!GameAsked(kNative));
            Allocated(kNative, t);
            present(kNative, t); present(kNative, t);
            CHECK(present(kNative, t).kind == ActionKind::Commit);
        }},
        {"on the way back a game that goes on asking for the smaller size still hears the messages; full size stands after the timeout", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            present(kQuality, t); present(kQuality, t); present(kQuality, t);
            Choose(kNative, 1.f, t); Asked(2, t);
            CHECK(GameAsked(kQuality));
            Allocated(kNative, t);
            CHECK(Get().phase == Phase::Asked);
            CHECK(present(kQuality, t).kind == ActionKind::None);
            t += kTimeoutMs;
            const Action a = present(kQuality, t);
            CHECK(a.kind == ActionKind::Commit && a.scale == 1.f && Same(a.size, kNative));
        }},
        {"on the way back a late ask for the smaller size gets buffers of that size, and full size is asked again until it comes", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(!LateAnswer().w); // on the way there the size told counts
            Allocated(kQuality, t);
            present(kQuality, t); present(kQuality, t); present(kQuality, t);
            Choose(kNative, 1.f, t); Asked(2, t);
            CHECK(!LateAnswer().w);
            CHECK(GameAsked(kQuality) && Same(LateAnswer(), kQuality));
            Allocated(LateAnswer(), t);
            CHECK(present(kQuality, t).kind == ActionKind::None && Get().phase == Phase::Asked);
            for (int stays = 0; stays < 2; ++stays) {
                if (stays) { // it never asks for full size: not taken for done
                    t += kTimeoutMs;
                    CHECK(present(kQuality, t).kind == ActionKind::Ignored && LeftSmall(Get()) && !LateAnswer().w);
                    CHECK(Choose(kNative, 1.f, t, true).kind == ActionKind::Ask); Asked(3, t);
                }
                CHECK(!GameAsked(kNative) && !LateAnswer().w);
                if (!stays) { CHECK(GameAsked(kQuality)); continue; }
                Allocated(kNative, t);
                present(kNative, t); present(kNative, t);
                CHECK(present(kNative, t).kind == ActionKind::Commit && AtOwnSize(Get()));
            }
        }},
        {"a known different sample between matches resets the count (match, other, match, match does not commit)", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            present(kQuality, t); present(kNative, t); present(kQuality, t);
            CHECK(present(kQuality, t).kind == ActionKind::None);
            CHECK(present(kQuality, t).kind == ActionKind::Commit);
        }},
        {"one sample per present: several Observe calls in one present count once", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            Observe(kQuality); Observe(kQuality); Observe(kQuality);
            t += 16; CHECK(Tick(t).kind == ActionKind::None);
            CHECK(Get().matches == 1);
        }},
        {"a game that ignores the request: after the timeout the advertisement rolls back, native DLAA stays", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(2, t);
            Action a{};
            for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present(kNative, t);
            CHECK(a.kind == ActionKind::Ignored && Same(a.size, kNative));
            CHECK(Get().phase == Phase::Idle && Same(Get().applied, kNative) && Get().last == Outcome::Ignored);
            CHECK(Same(AllocationSize(), kNative));
        }},
        {"buffers rebuilt but the scene stayed native: the previous layout is asked back, then confirmed", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(3, t); Allocated(kQuality, t);
            Action a{};
            const uint64_t allocated = t;
            for (int i = 0; i < 200 && a.kind == ActionKind::None; ++i) a = present(kNative, t);
            CHECK(t - allocated >= kContradictMs); // since 18a79d11 the smaller window's own judge decides first
            CHECK(a.kind == ActionKind::Restore && Same(a.size, kNative));
            CHECK(Get().last == Outcome::Contradicted && Same(Get().applied, kNative));
            Asked(4, t); Allocated(kNative, t);
            present(kNative, t); present(kNative, t);
            const Action c = present(kNative, t);
            CHECK(c.kind == ActionKind::Commit && Same(c.size, kNative) && c.scale == 1.f);
        }},
        {"rebuilt then silent (no scene samples): the timeout after the allocation also restores", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(5, t); Allocated(kQuality, t);
            Action a{};
            for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present({}, t);
            CHECK(a.kind == ActionKind::Restore && Same(a.size, kNative) && Get().last == Outcome::Restored);
        }},
        {"Quality -> Balanced -> native DLAA: each supersedes, the last one wins, no stale commit", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(10, t); Allocated(kQuality, t);
            present(kQuality, t);
            const Action b = Choose(kBalanced, 0.58f, t);
            CHECK(b.kind == ActionKind::Ask && Same(b.size, kBalanced) && Get().superseded >= 1);
            Asked(11, t);
            present(kQuality, t); present(kQuality, t); present(kQuality, t); // the abandoned size never commits
            CHECK(Same(Get().applied, kNative));
            const Action n = Choose(kNative, 1.f, t); // DLAA (upscaling Off): back to native
            CHECK(n.kind == ActionKind::Ask && Same(n.size, kNative));
            Asked(12, t);
            Allocated(kBalanced, t);                 // a late rebuild for the superseded request
            CHECK(Get().phase == Phase::Asked);      // does not satisfy the native target
            Allocated(kNative, t);
            present(kNative, t); present(kNative, t);
            const Action c = present(kNative, t);
            CHECK(c.kind == ActionKind::Commit && Same(c.size, kNative) && c.scale == 1.f);
        }},
        {"the player picks another resolution at full size: it stays, with or without a scene to see", [] {
            const Extent own{1920, 1200};
            for (int scene = 0; scene < 2; ++scene) { // a menu without a scene; a scene drawn at another size
                uint64_t t = 1000;
                Reset(kNative, kNative, 1.f);
                CHECK(AtOwnSize(Get()));
                Allocated(own, t);
                CHECK(AtOwnSize(Get()));
                Action a{};
                for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present(scene ? Extent{1536, 960} : Extent{}, t);
                CHECK(a.kind == ActionKind::Commit && Same(a.size, own) && a.scale == 1.f);
                CHECK(Get().phase == Phase::Idle && Same(Get().applied, own) && Same(AllocationSize(), own));
                CHECK(present({}, t).kind == ActionKind::None);
            }
        }},
        {"a level under way, or one to come back from, is ours and not the game's own size", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(!AtOwnSize(Get()));
            Allocated(kQuality, t);
            present(kQuality, t); present(kQuality, t); present(kQuality, t);
            CHECK(!AtOwnSize(Get()));
            Choose(kNative, 1.f, t); Asked(2, t);
            CHECK(!AtOwnSize(Get()));
            Allocated(kNative, t);
            present(kNative, t); present(kNative, t); present(kNative, t);
            CHECK(AtOwnSize(Get()));
        }},
        {"a game that does not come back from a smaller size is still ours to bring back", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            Choose(kNative, 1.f, t); Asked(2, t); // the scene stayed full: given up after two seconds
            Action a{};
            for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present(kNative, t);
            CHECK(a.kind == ActionKind::Ignored);
            CHECK(Same(Get().buffers, kQuality) && !AtOwnSize(Get()) && LeftSmall(Get()));
            CHECK(Choose(kNative, 1.f, t, true).kind == ActionKind::Ask);
            Asked(3, t); CHECK(!LeftSmall(Get()));
            Allocated(kNative, t);
            present(kNative, t); present(kNative, t); present(kNative, t);
            CHECK(AtOwnSize(Get()) && !LeftSmall(Get()));
            Allocated(kQuality, t); // the player's own choice from here on, even at that very size
            CHECK(AtOwnSize(Get()));
        }},
        {"full size asked for and reached, but no scene to prove it: it stays, the smaller size never comes back", [] {
            for (int scene = 0; scene < 2; ++scene) {
                uint64_t t = 1000;
                Reset(kNative, kNative, 1.f);
                Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
                present(kQuality, t); present(kQuality, t); present(kQuality, t);
                CHECK(Get().applied_scale < 1.f);
                Choose(kNative, 1.f, t); Asked(2, t); Allocated(kNative, t);
                Action a{};
                for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present(scene ? kQuality : Extent{}, t);
                CHECK(a.kind == ActionKind::Commit && Same(a.size, kNative) && a.scale == 1.f);
                CHECK(AtOwnSize(Get()) && !LeftSmall(Get()));
            }
        }},
        {"full size asked for from a level in use and not answered: asked again, not left small", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            present(kQuality, t); present(kQuality, t); present(kQuality, t);
            Choose(kNative, 1.f, t); Asked(2, t);
            Action a{};
            for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present(kQuality, t);
            CHECK(a.kind == ActionKind::Ignored && LeftSmall(Get()));
            CHECK(Choose(kNative, 1.f, t, true).kind == ActionKind::Ask);
        }},
        {"posting the ask failed: nothing stays pending", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            Choose(kQuality, 0.667f, t); Asked(0, t);
            CHECK(Get().phase == Phase::Idle && Same(AllocationSize(), kNative));
        }},
        {"a world drawn at 1.5 times the picture follows in proportion, there and back", [] {
            const Extent big{kNative.w * 3 / 2, kNative.h * 3 / 2}, small{kQuality.w * 3 / 2, kQuality.h * 3 / 2};
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            for (int i = 0; i < 3; ++i) present(big, t);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            CHECK(present(big, t).kind == ActionKind::None && Get().contradictions == 1); // not changed yet
            CHECK(Same(PictureOf(small), kQuality) && Same(PictureOf(big), big));
            CHECK(present(small, t).kind == ActionKind::None);
            CHECK(present({small.w + 8, small.h}, t).kind == ActionKind::None && Get().matches == 1); // another size: counted anew
            CHECK(present(small, t).kind == ActionKind::None && present(small, t).kind == ActionKind::None);
            const Action a = present(small, t);
            CHECK(a.kind == ActionKind::Commit && Same(a.size, kQuality) && Get().by_proportion);
            for (int i = 0; i < 3; ++i) present(small, t);
            Choose(kNative, 1.f, t); Asked(2, t); Allocated(kNative, t);
            present(big, t); present(big, t);
            CHECK(present(big, t).kind == ActionKind::Commit && AtOwnSize(Get()));
        }},
        {"a world that keeps its size, or whose proportion was never steady, has not followed", [] {
            const Extent big{kNative.w * 3 / 2, kNative.h * 3 / 2}, small{kQuality.w * 3 / 2, kQuality.h * 3 / 2};
            for (int unsteady = 0; unsteady < 2; ++unsteady) {
                uint64_t t = 1000;
                Reset(kNative, kNative, 1.f);
                for (uint32_t i = 0; i < 6; ++i) present(unsteady ? Extent{big.w - i * 40, big.h} : big, t);
                Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
                Action a{};
                for (int i = 0; i < 400 && a.kind == ActionKind::None; ++i) a = present(unsteady ? small : big, t);
                CHECK(a.kind == ActionKind::Restore);
            }
        }},
        {"a world as large as the picture must still match exactly", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            for (int i = 0; i < 3; ++i) present(kNative, t);
            Choose(kQuality, 0.667f, t); Asked(1, t); Allocated(kQuality, t);
            present({kQuality.w + 2, kQuality.h}, t);
            CHECK(Get().matches == 0 && Get().contradictions == 1);
        }},
        {"a game that rounds the size told gets the size it asks for, and settles there", [] {
            const Extent rounded{2304, 960}; // 2293 up to the next 16
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            CHECK(!Rounded({kNative.w - 8, kNative.h - 8})); // nothing asked: nothing rounded
            Choose(kQuality, 0.667f, t); Asked(1, t);
            CHECK(!GameAsked(rounded));
            CHECK(!Rounded(kNative) && !Rounded(kQuality) && !Rounded({}) && !Rounded({2320, 960}));
            CHECK(Rounded(rounded) && Same(AllocationSize(), rounded));
            CHECK(AskedSmall(rounded) && AskedSmall(kQuality)); // both are sizes of ours from now on
            CHECK(Choose(rounded, 0.667f, t).kind == ActionKind::None); // on its way already: not asked again
            Allocated(rounded, t);
            present(rounded, t); present(rounded, t);
            const Action a = present(rounded, t);
            CHECK(a.kind == ActionKind::Commit && Same(a.size, rounded));
            CHECK(!TakesBack(rounded) && !TakesBack(kQuality) && TakesBack(kNative));
            CHECK(!Rounded(kQuality)); // settled
        }},
        {"full size asked back is never rounded", [] {
            uint64_t t = 1000;
            Reset(kNative, kQuality, 0.667f);
            Choose(kNative, 1.f, t); Asked(1, t);
            CHECK(!Rounded({kNative.w - 8, kNative.h - 8}));
        }},
        {"native DLAA when already native needs no ask", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            CHECK(Choose(kNative, 1.f, t).kind == ActionKind::None);
        }},
    });
}
