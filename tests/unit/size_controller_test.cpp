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
        {"native DLAA when already native needs no ask", [] {
            uint64_t t = 1000;
            Reset(kNative, kNative, 1.f);
            CHECK(Choose(kNative, 1.f, t).kind == ActionKind::None);
        }},
    });
}
