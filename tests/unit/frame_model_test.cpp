// DX11 frame model + camera pick (portable, CPU only): synthetic frames in the
// shape of a real DX11 game (shadow pass, scene, mid-scene read, tonemap read,
// HUD), immediate and deferred, plus a camera block with VP + inverse.
#include "host_dx12/native11/camera_pick.hpp"
#include "host_dx12/native11/frame_model.hpp"
#include "providers/camera/camera_tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace na::native11;

static int g_failed = 0;
static void expect(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

enum : Id { kShadowDepth = 1, kShadowRt = 2, kDepth = 3, kColor = 4, kHalfColor = 5, kBackBuffer = 6, kCamCb = 7, kObjCb = 8, kBloom = 9 };

static Event Draw(Id rt, Id depth, uint64_t verts, Id cam = kCamCb, Id obj = kObjCb)
{
    Event e;
    e.kind = Kind::Draw;
    e.rt0 = rt;
    e.depth = depth;
    e.depth_test = depth != 0;
    e.vertices = verts;
    e.cb[0] = cam;
    e.cb[1] = obj;
    return e;
}
static Event Read(Id r) { Event e; e.kind = Kind::Read; e.resource = r; return e; }
static Event Upd(Id r) { Event e; e.kind = Kind::CbUpdate; e.resource = r; return e; }

// One frame as a list of events. The DLSS point should be right before the
// tonemap's read of kColor (the 2nd read: the 1st is a mid-scene refraction copy).
static std::vector<Event> Frame(int scene_draws = 40)
{
    std::vector<Event> f;
    f.push_back(Upd(kCamCb)); // shadow camera
    for (int i = 0; i < 30; ++i) f.push_back(Draw(kShadowRt, kShadowDepth, 300, kCamCb, kObjCb));
    f.push_back(Upd(kCamCb)); // main camera
    for (int i = 0; i < scene_draws / 2; ++i) { f.push_back(Upd(kObjCb)); f.push_back(Draw(kColor, kDepth, 900)); }
    f.push_back(Read(kColor)); // refraction copy mid-scene
    for (int i = 0; i < scene_draws / 2; ++i) { f.push_back(Upd(kObjCb)); f.push_back(Draw(kColor, kDepth, 900)); }
    f.push_back(Read(kColor)); // tonemap: <- DLSS point
    f.push_back(Draw(kBackBuffer, 0, 3, 0, 0));
    f.push_back(Read(kColor)); // bloom reads it again
    f.push_back(Draw(kBloom, 0, 3, 0, 0));
    for (int i = 0; i < 20; ++i) f.push_back(Draw(kBackBuffer, 0, 6, 0, 0)); // HUD
    return f;
}

// Runs one frame through the model the way the hooks do (immediate context).
// Returns the index of the event we fired before, or -1.
static int RunImmediate(FrameModel& m, const std::vector<Event>& f)
{
    int fired = -1;
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i].kind == Kind::Read && m.ShouldFireBeforeRead(f[i].resource)) { m.MarkFired(); fired = int(i); }
        m.Feed(f[i]);
    }
    m.EndFrame();
    return fired;
}

static void Setup(FrameModel& m)
{
    m.SetSwapChainSize(1920, 1080);
    m.SetInfo(kShadowDepth, {2048, 2048, 0, 1, true});
    m.SetInfo(kShadowRt, {2048, 2048, 0, 1, false});
    m.SetInfo(kDepth, {1920, 1080, 0, 1, true});
    m.SetInfo(kColor, {1920, 1080, 0, 1, false});
    m.SetInfo(kBackBuffer, {1920, 1080, 0, 1, false});
    m.SetInfo(kBloom, {960, 540, 0, 1, false});
}

static std::vector<uint8_t> CameraBlock(float cx, float cz, bool column_major)
{
    // Column-vector VP = P * V for a camera at (cx, 1, cz) looking down +Z, D3D style.
    const double fy = 1.0 / std::tan(0.5 * 1.0), fx = fy / (16.0 / 9.0), n = 0.1, fa = 1000.0;
    na::camera::Matrix P{fx, 0, 0, 0, 0, fy, 0, 0, 0, 0, fa / (fa - n), -n * fa / (fa - n), 0, 0, 1, 0};
    na::camera::Matrix V{1, 0, 0, -cx, 0, 1, 0, -1, 0, 0, 1, -cz, 0, 0, 0, 1};
    na::camera::Matrix VP{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k) VP[r * 4 + c] += P[r * 4 + k] * V[k * 4 + c];
    na::camera::Matrix inv{};
    na::camera::Invert(VP, inv);
    std::vector<uint8_t> b(512, 0);
    const float junk[4] = {0.5f, 0.25f, 3.f, 1.f};
    std::memcpy(b.data(), junk, 16);
    StoreMatrix(b.data(), b.size(), 64, column_major ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor, VP);
    StoreMatrix(b.data(), b.size(), 192, column_major ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor, inv);
    return b;
}

int main()
{
    {
        constexpr Id inset_depth = 10, inset_color = 11;
        const auto check = [&](bool world, bool known_viewport, bool reverse, Id expected) {
            FrameModel m;
            Setup(m);
            m.SetInfo(inset_depth, {1920, 1080, 0, 1, true});
            m.SetInfo(inset_color, {1920, 1080, 0, 1, false});
            Event scene = Draw(kColor, kDepth, 1000);
            scene.viewport_w = 1920.f;
            scene.viewport_h = 1080.f;
            Event inset = Draw(inset_color, inset_depth, 1000);
            if (known_viewport) {
                inset.viewport_w = 480.f;
                inset.viewport_h = 270.f;
            }
            std::vector<Event> frame;
            if (world && !reverse) frame.insert(frame.end(), 40, scene);
            frame.insert(frame.end(), 60, inset);
            if (world && reverse) frame.insert(frame.end(), 40, scene);
            for (int i = 0; i < 5; ++i) RunImmediate(m, frame);
            return m.Current().depth == expected &&
                   m.Current().color == (expected == kDepth ? kColor : inset_color);
        };
        expect(check(true, true, false, kDepth) && check(true, true, true, kDepth),
               "the world wins against a busier inset in either draw order");
        expect(check(false, true, false, inset_depth), "a lone compact scene remains eligible");
        expect(check(true, false, false, inset_depth), "unknown viewport preserves the original geometry ranking");
    }
    // Scene/depth/boundary selection already works without a discovered camera.
    // Keep that property while the provider's separate camera gate is removed.
    {
        FrameModel with_camera, without_camera;
        Setup(with_camera); Setup(without_camera);
        const auto ordinary = Frame();
        auto no_camera = ordinary;
        for (auto& e : no_camera) {
            std::fill(std::begin(e.cb), std::end(e.cb), Id{0});
            std::fill(std::begin(e.cb_first), std::end(e.cb_first), uint16_t{0});
            std::fill(std::begin(e.cb_count), std::end(e.cb_count), uint16_t{0});
        }
        int expected = -1, reads = 0;
        for (size_t i=0;i<ordinary.size();++i)
            if (ordinary[i].kind==Kind::Read && ordinary[i].resource==kColor && ++reads==2) expected=int(i);
        for (int frame=0;frame<8;++frame) {
            if (frame>=2) with_camera.SetCamera(kCamCb,0);
            const int a=RunImmediate(with_camera,ordinary), b=RunImmediate(without_camera,no_camera);
            expect(a==b,"camera absence does not change scene-boundary selection or warmup");
            if (frame>=2) expect(b==expected,"camera-free scene model fires at the actual tonemap input");
        }
        const auto picked=without_camera.Current();
        expect(picked.valid() && picked.color==kColor && picked.depth==kDepth && picked.camera_cb==0,
               "scene colour and depth remain usable with no camera binding");
        expect(without_camera.CameraCandidates(4).empty(),"camera-free case has no bound camera candidates");
    }
    // ---- selection and the DLSS point, immediate context ----
    {
        FrameModel m;
        Setup(m);
        expect(RunImmediate(m, Frame()) == -1, "frame 1: nothing selected yet, nothing fired");
        const Selection& s = m.Current();
        expect(s.depth == kDepth && s.color == kColor, "scene depth and colour are found (shadow map skipped by aspect)");
        expect(RunImmediate(m, Frame()) == -1, "frame 2: learns the point with the selection, does not guess");
        const auto f = Frame();
        const int at = RunImmediate(m, f);
        int tonemap = -1, reads = 0;
        for (size_t i = 0; i < f.size(); ++i)
            if (f[i].kind == Kind::Read && f[i].resource == kColor && ++reads == 2) tonemap = int(i);
        expect(at == tonemap, "frame 3: DLSS fires right before the tonemap read (not the mid-scene refraction copy)");
        expect(m.GetStats().learned_read == 2, "the learned point is the 2nd read of the scene colour");
        expect(m.GetStats().contradictions == 0, "no scene draws after the point");
        const auto cands = m.CameraCandidates(4);
        expect(!cands.empty() && cands[0].first == kCamCb && cands[0].second == 0, "the camera block (bound for every scene draw) ranks first");
        m.SetCamera(kCamCb, 0);
        RunImmediate(m, Frame());
        expect(m.GetStats().camera_share > 0.99, "the camera block covers all scene draws");
        expect(m.GetStats().fired == 2, "fires every frame once learned");
    }
    {
        FrameModel m;
        Setup(m);
        std::vector<Event> direct(40, Draw(kBackBuffer, kDepth, 900));
        direct.push_back(Draw(kBackBuffer, 0, 6, 0, 0));
        RunImmediate(m, direct);
        RunImmediate(m, direct);
        const auto& stats = m.GetStats();
        expect(stats.last_scene_draws == 40 && stats.last_reads == 0 &&
               stats.last_read_after_scene == 0 && stats.last_draw_after_scene == 1,
               "report the draw after the scene even when the host has not enabled the HUD rule");
        expect(stats.learned_read == 0 && stats.learned_overlay == 0 && stats.fired == 0,
               "reporting a possible draw boundary does not enable insertion");
    }
    // ---- VARIANT point/before-hud-on-screen: the scene is drawn straight onto the screen ----
    {
        const auto run = [](FrameModel& m, const std::vector<Event>& f) {
            int fired = -1;
            for (size_t i = 0; i < f.size(); ++i) {
                if (f[i].kind == Kind::Read && m.ShouldFireBeforeRead(f[i].resource)) { m.MarkFired(); fired = int(i); }
                else if (f[i].kind == Kind::Draw && m.ShouldFireBeforeDraw(f[i])) { m.MarkFired(); fired = int(i); }
                m.Feed(f[i]);
            }
            m.EndFrame();
            return fired;
        };
        const auto flat = [](Id rt, Id depth) { Event e = Draw(rt, depth, 6, 0, 0); e.depth_test = false; return e; };
        // HUD drawn with no depth bound: the first such draw after the scene is the point.
        std::vector<Event> direct(40, Draw(kBackBuffer, kDepth, 900));
        for (int i = 0; i < 12; ++i) direct.push_back(Draw(kBackBuffer, 0, 6, 0, 0));
        {
            FrameModel m;
            Setup(m);
            m.SetScreenTarget(kBackBuffer);
            expect(run(m, direct) == -1 && run(m, direct) == -1, "on screen: selects, then learns, without guessing");
            expect(m.LearnedPointKind() == 2 && m.GetStats().on_screen, "on screen: the HUD rule turns on by itself");
            expect(run(m, direct) == 40 && run(m, direct) == 40, "on screen: fires before the first HUD draw, every frame");
            expect(m.GetStats().fired_overlay == 2 && m.GetStats().contradictions == 0 && m.GetStats().missed == 0,
                   "on screen: counted under the HUD rule, no contradiction, no miss");
        }
        {
            // The same frames with a picture that is NOT the screen target: nothing changes.
            FrameModel m;
            Setup(m);
            m.SetScreenTarget(kBloom);
            for (int i = 0; i < 4; ++i) run(m, direct);
            expect(m.GetStats().fired == 0 && m.LearnedPointKind() == 0, "not on screen: the HUD rule stays off, as before");
        }
        {
            // A picture on screen that IS read keeps the read point.
            FrameModel m;
            Setup(m);
            m.SetScreenTarget(kBackBuffer);
            std::vector<Event> read = direct;
            read.insert(read.begin() + 40, Read(kBackBuffer));
            run(m, read); run(m, read);
            expect(m.LearnedPointKind() == 1 && run(m, read) == 40, "on screen and read: the read point wins");
            expect(m.GetStats().fired_overlay == 0 && m.GetStats().fired_flat == 0, "on screen and read: no HUD rule used");
        }
        // ---- VARIANT point/before-untested-hud: the HUD keeps the scene depth bound, test off ----
        std::vector<Event> bound;
        for (int i = 0; i < 10; ++i) bound.push_back(Draw(kBackBuffer, kDepth, 900));
        bound.push_back(flat(kBackBuffer, kDepth)); // an untested draw inside the scene (a sky, a border layer)
        bound.push_back(flat(kBackBuffer, kDepth));
        for (int i = 0; i < 30; ++i) bound.push_back(Draw(kBackBuffer, kDepth, 900));
        for (int i = 0; i < 12; ++i) bound.push_back(flat(kBackBuffer, kDepth)); // HUD, at index 42
        {
            FrameModel m;
            Setup(m);
            m.SetScreenTarget(kBackBuffer);
            expect(run(m, bound) == -1 && run(m, bound) == -1, "untested HUD: selects, then learns");
            expect(m.LearnedPointKind() == 3 && m.GetStats().learned_flat == 3 && m.GetStats().last_tested_draws == 40,
                   "untested HUD: the point is the first untested draw after the last depth-tested draw");
            expect(run(m, bound) == 42 && run(m, bound) == 42, "untested HUD: fires before the HUD, not inside the scene");
            expect(m.GetStats().fired_flat == 2 && m.GetStats().contradictions == 0 && m.GetStats().missed == 0,
                   "untested HUD: the HUD draws after the point are not counted as scene drawn too late");
            // A depth-tested draw after the point says the point was too early.
            std::vector<Event> late = bound;
            late.push_back(Draw(kBackBuffer, kDepth, 900));
            run(m, late);
            expect(m.GetStats().contradictions == 1, "untested HUD: a depth-tested draw after the point is reported");
        }
        {
            // A frame that also has a HUD draw without the scene depth uses the older rule.
            FrameModel m;
            Setup(m);
            m.SetScreenTarget(kBackBuffer);
            std::vector<Event> both = bound;
            both.push_back(Draw(kBackBuffer, 0, 6, 0, 0));
            run(m, both); run(m, both);
            expect(m.LearnedPointKind() == 2 && run(m, both) == int(both.size()) - 1, "both HUD kinds: the older HUD rule is chosen first");
        }
        {
            FrameModel m;
            Setup(m);
            for (int i = 0; i < 4; ++i) run(m, bound);
            expect(m.GetStats().fired == 0 && m.LearnedPointKind() == 0 && m.GetStats().last_untested_after_tested == 3,
                   "untested HUD, picture not on screen: reported, never used");
        }
    }
    // ---- loading screen does not change the choice ----
    {
        FrameModel m;
        Setup(m);
        RunImmediate(m, Frame());
        RunImmediate(m, Frame());
        std::vector<Event> loading = {Draw(kBackBuffer, kDepth, 6, 0, 0), Draw(kBackBuffer, kDepth, 6, 0, 0)};
        RunImmediate(m, loading);
        RunImmediate(m, loading);
        RunImmediate(m, loading);
        RunImmediate(m, loading);
        expect(m.Current().color == kColor && m.GetStats().loading_frames >= 4, "a loading screen keeps the selection");
        expect(m.GetStats().missed >= 1, "a frame without the point is counted as missed, not forced");
    }
    // ---- a selection change needs 3 frames ----
    {
        FrameModel m;
        Setup(m);
        m.SetInfo(kHalfColor, {1920, 1080, 0, 1, false});
        RunImmediate(m, Frame());
        std::vector<Event> other;
        for (int i = 0; i < 100; ++i) other.push_back(Draw(kHalfColor, kDepth, 900));
        RunImmediate(m, other);
        expect(m.Current().color == kColor, "one odd frame does not flip the colour");
        RunImmediate(m, other);
        RunImmediate(m, other);
        expect(m.Current().color == kHalfColor && m.GetStats().selection_changes == 1, "three frames in a row do");
    }
    // ---- deferred: tonemap read in its own command list -> fire before that list ----
    {
        FrameModel m;
        Setup(m);
        RunImmediate(m, Frame());
        RunImmediate(m, Frame());
        const auto f = Frame();
        // Split: scene list = everything up to the tonemap read; post list = the rest.
        int reads = 0;
        size_t split = 0;
        for (size_t i = 0; i < f.size(); ++i)
            if (f[i].kind == Kind::Read && f[i].resource == kColor && ++reads == 2) { split = i; break; }
        const std::vector<Event> scene(f.begin(), f.begin() + long(split)), post(f.begin() + long(split), f.end());
        bool fired_scene = m.ShouldFireBeforeList(m.Summarize(scene));
        for (const auto& e : scene) m.Feed(e);
        const bool fired_post = m.ShouldFireBeforeList(m.Summarize(post));
        if (fired_post) m.MarkFired();
        for (const auto& e : post) m.Feed(e);
        m.EndFrame();
        expect(!fired_scene && fired_post, "deferred: fires before the post-processing command list");
        // Now one list holding scene AND tonemap: unplaceable, counted, never forced.
        const bool fired_all = m.ShouldFireBeforeList(m.Summarize(f));
        for (const auto& e : f) m.Feed(e);
        m.EndFrame();
        expect(!fired_all && m.GetStats().unplaceable == 1, "deferred: scene and tonemap in one list is refused with a reason");
        // A list whose first colour read follows a non-scene draw into the colour (e.g. a decal or
        // sky pass with no depth test): inputs copied before it would be stale, so also refused.
        std::vector<Event> scene2(f.begin(), f.begin() + long(split)), post2(f.begin() + long(split), f.end());
        Event late = Draw(kColor, 0, 6);
        late.depth_test = false;
        post2.insert(post2.begin(), late);
        for (const auto& e : scene2) m.Feed(e);
        const bool fired_written = m.ShouldFireBeforeList(m.Summarize(post2));
        for (const auto& e : post2) m.Feed(e);
        m.EndFrame();
        expect(!fired_written && m.GetStats().unplaceable == 2, "deferred: a colour write before the first read in the list is refused");
    }
    // ---- too-early point is detected ----
    {
        FrameModel m;
        Setup(m);
        RunImmediate(m, Frame());
        RunImmediate(m, Frame());
        auto f = Frame();
        // An extra scene draw after the tonemap read this frame (transparents drawn late),
        // before the bloom read.
        int reads = 0;
        for (size_t i = 0; i < f.size(); ++i)
            if (f[i].kind == Kind::Read && f[i].resource == kColor && ++reads == 2) {
                f.insert(f.begin() + long(i) + 1, Draw(kColor, kDepth, 900));
                break;
            }
        RunImmediate(m, f);
        expect(m.GetStats().contradictions == 1, "a scene draw after the point is counted as a contradiction");
        RunImmediate(m, f);
        expect(m.GetStats().learned_read == 3, "and the point is re-learned as the first read after the late scene draw");
    }
    // ---- camera versions: the main camera, not the shadow camera ----
    {
        FrameModel m;
        Setup(m);
        RunImmediate(m, Frame());
        RunImmediate(m, Frame());
        m.SetCamera(kCamCb, 0);
        std::vector<Event> f = Frame();
        uint32_t main_version = 0;
        int updates = 0;
        for (const auto& e : f) {
            if (e.kind == Kind::Read && m.ShouldFireBeforeRead(e.resource)) {
                expect(m.CameraVersionThisFrame() == main_version, "at the point, the camera version is the main camera's upload");
                m.MarkFired();
            }
            const uint32_t v = m.Feed(e);
            if (e.kind == Kind::CbUpdate && e.resource == kCamCb && ++updates == 2) main_version = v;
        }
        m.EndFrame();
    }
    // ---- camera pick ----
    for (bool cm : {false, true}) {
        const auto b = CameraBlock(2.f, -5.f, cm);
        const CameraPick p = FindCamera(b, 1);
        expect(p.found && p.offset == 64 && p.inverse_delta == 128, cm ? "column-major VP + inverse found at offset 64" : "row-major VP + inverse found at offset 64");
        CameraPick again;
        const auto b2 = CameraBlock(2.5f, -4.f, cm);
        expect(CheckLearned(b2, p, &again) && std::fabs(again.vp[3] - p.vp[3]) > 1e-3, "the learned offset is re-read next frame (camera moved)");
        na::camera::CameraTracker t;
        const auto f1 = t.Update(p.vp, 1, 1920, 1080);
        const auto f2 = t.Update(again.vp, 2, 1920, 1080);
        expect(f1.valid && f2.valid && !f2.camera_cut, "the existing camera tracker accepts the DX11 camera");
    }
    {
        std::vector<uint8_t> noise(512);
        for (size_t i = 0; i < noise.size(); ++i) noise[i] = uint8_t(i * 37 + 11);
        expect(!FindCamera(noise, 1).found, "random bytes give no camera");
    }

    // ---- pixel-stage camera block, re-uploaded per draw (WWII shape): still a candidate ----
    {
        enum : Id { kPassCb = 20 };
        FrameModel m;
        Setup(m);
        auto frame = [&] {
            std::vector<Event> f;
            for (int i = 0; i < 40; ++i) {
                f.push_back(Upd(kObjCb));
                f.push_back(Upd(kPassCb)); // rewritten per shader variant, pose repeated in it
                Event d = Draw(kColor, kDepth, 900, 0, kObjCb);
                d.cb[kPsCbBase + 0] = kPassCb;
                d.cb[kPsCbBase + 1] = kObjCb; // the same buffer on both stages: searched once
                f.push_back(d);
            }
            f.push_back(Read(kColor));
            f.push_back(Draw(kBackBuffer, 0, 3, 0, 0));
            return f;
        };
        for (int i = 0; i < 3; ++i) RunImmediate(m, frame());
        const auto cands = m.CameraCandidates(8);
        bool pass = false;
        int obj = 0;
        for (const auto& c : cands) {
            if (c.first == kPassCb && c.second == kPsCbBase) pass = true;
            if (c.first == kObjCb) ++obj;
        }
        expect(pass, "a pixel-shader block rewritten every draw is still searched for the camera (PS slot kept)");
        expect(obj == 1, "a buffer bound on both stages is listed once");
    }
    // ---- tags (Vulkan): the point is learned as the tag of the first read after the scene ----
    {
        FrameModel m;
        Setup(m);
        auto tagged = [](uint64_t refraction_tag, uint64_t tonemap_tag, uint64_t bloom_tag) {
            std::vector<Event> f = Frame();
            int n = 0;
            for (Event& e : f)
                if (e.kind == Kind::Read) e.tag = n == 0 ? refraction_tag : n == 1 ? tonemap_tag : bloom_tag, ++n;
            return f;
        };
        for (int i = 0; i < 2; ++i) {
            for (const Event& e : tagged(11, 22, 33)) m.Feed(e);
            m.EndFrame();
        }
        expect(m.LearnedTag() == 22, "the tonemap read's tag is learned (not the mid-scene copy, not bloom)");
        for (const Event& e : tagged(11, 22, 22)) m.Feed(e);
        m.EndFrame();
        expect(m.LearnedTag() == 0 && m.GetStats().tag_not_unique == 1, "a tag that names two reads is not learned");
        for (const Event& e : tagged(11, 22, 33)) m.Feed(e);
        m.EndFrame();
        expect(m.LearnedTag() == 22, "and is learned again once it is unique");
    }

    // ---- scene/after-layers: a layered (deferred) renderer ----
    // Shape recorded from a real game (run p15540): the most-drawn target with the scene depth is
    // an 8-bit material layer (format 28) written with other targets; lighting reads it; the rest
    // of the scene (sky, glass, smoke) is then drawn with the same depth into a floating-point
    // target (format 10), which the tonemap reads. The picture is that later target.
    {
        enum : Id { kNormals = 20, kLit = 21, kGlow = 22, kOther = 30 };
        const auto targets = [](Event e, uint8_t n) { e.rt_count = n; return e; };
        struct Shape {
            int layer_draws = 200, later_draws = 12;
            uint8_t layer_targets = 4;
            bool lit_read = true, late_world_marks = false;
            int early_lit_draws = 0; // draws into the picture with the scene depth before the layers are read
            int glow_draws = 0;      // a second floating-point target drawn with the scene depth before the layers are read
            int other_targets = 0;   // more 8-bit targets of the same size, each drawn more than the picture
        };
        const auto frame = [&](const Shape& k) {
            std::vector<Event> f;
            f.push_back(Upd(kCamCb));
            for (int i = 0; i < 30; ++i) f.push_back(Draw(kShadowRt, kShadowDepth, 300));
            f.push_back(Upd(kCamCb));
            for (int i = 0; i < k.layer_draws; ++i) f.push_back(targets(Draw(kNormals, kDepth, 900), k.layer_targets));
            for (int t = 0; t < k.other_targets; ++t)
                for (int i = 0; i < 20; ++i) f.push_back(targets(Draw(Id(kOther + t), kDepth, 90), 1));
            for (int i = 0; i < k.early_lit_draws; ++i) f.push_back(targets(Draw(kLit, kDepth, 600), 1));
            for (int i = 0; i < k.glow_draws; ++i) f.push_back(targets(Draw(kGlow, kDepth, 60), 1));
            f.push_back(Read(kNormals));                       // lighting reads the layers
            f.push_back(targets(Draw(kLit, 0, 3, 0, 0), 1));   // a full-screen pass into the picture, no depth
            for (int i = 0; i < k.later_draws; ++i) f.push_back(targets(Draw(kLit, kDepth, 600), 1));
            if (k.lit_read) f.push_back(Read(kLit));           // tonemap: <- DLSS point
            f.push_back(Draw(kBackBuffer, 0, 3, 0, 0));
            if (k.lit_read) f.push_back(Read(kLit));           // bloom reads it again
            if (k.glow_draws) f.push_back(Read(kGlow));        // and adds the glow
            if (k.late_world_marks)
                for (int i = 0; i < 5; ++i) f.push_back(targets(Draw(kBackBuffer, kDepth, 30), 1)); // depth-tested marks after post
            for (int i = 0; i < 20; ++i) f.push_back(Draw(kBackBuffer, 0, 6, 0, 0));
            return f;
        };
        // As the DX11 hooks do: only reads of the scene colour and of the watched targets are reported.
        const auto run = [](FrameModel& m, const std::vector<Event>& f) {
            const Id color = m.Current().color;
            const std::vector<Id> watch = m.Watch();
            int fired = -1;
            for (size_t i = 0; i < f.size(); ++i) {
                if (f[i].kind == Kind::Read) {
                    bool seen = f[i].resource == color;
                    for (Id w : watch) seen = seen || w == f[i].resource;
                    if (!seen) continue;
                    if (m.ShouldFireBeforeRead(f[i].resource)) { m.MarkFired(); fired = int(i); }
                }
                m.Feed(f[i]);
            }
            m.EndFrame();
            return fired;
        };
        const auto setup = [&](FrameModel& m, bool lit_float = true, bool layer_float = false) {
            Setup(m);
            m.SetInfo(kNormals, {1920, 1080, 28, 1, false, layer_float});
            m.SetInfo(kLit, {1920, 1080, 10, 1, false, lit_float});
            m.SetInfo(kGlow, {1920, 1080, 10, 1, false, true});
            for (Id t = 0; t < 12; ++t) m.SetInfo(kOther + t, {1920, 1080, 28, 1, false, false});
        };
        const auto tonemap_index = [](const std::vector<Event>& f) {
            int last_scene = -1;
            for (size_t i = 0; i < f.size(); ++i)
                if (f[i].kind == Kind::Draw && f[i].depth == kDepth && (f[i].rt0 == kNormals || f[i].rt0 == kLit)) last_scene = int(i);
            for (size_t i = size_t(last_scene + 1); i < f.size(); ++i)
                if (f[i].kind == Kind::Read && f[i].resource == kLit) return int(i);
            return -1;
        };
        {
            FrameModel m;
            setup(m);
            const Shape shape;
            run(m, frame(shape));
            expect(m.Current().color == kNormals && !m.Layered(), "layered game, frame 1: the most-drawn target is taken first, as before");
            int fired = -1, frames = 1;
            for (; frames < 12 && m.Current().color != kLit; ++frames) run(m, frame(shape));
            expect(m.Current().color == kLit && m.Current().depth == kDepth && frames <= 5,
                   "the picture becomes the floating-point target the scene goes on in after the layers are read");
            expect(m.Layered() && m.Layer() == kNormals && m.LastChoice().rule == FrameModel::PictureRule::AfterLayers &&
                   m.LastChoice().most_drawn == kNormals && m.LastChoice().picture == kLit,
                   "and the choice says why: material layers, then the picture");
            run(m, frame(shape)); // learns the point with the new selection
            const auto f = frame(shape);
            m.SetCamera(kCamCb, 0);
            fired = run(m, f);
            expect(fired == tonemap_index(f) && fired > 0, "DLSS runs right before the tonemap's read of the picture, not at the layers' read");
            expect(m.GetStats().last_scene_draws == 212 && m.GetStats().camera_scene_draws == 212 && m.GetStats().contradictions == 0,
                   "the scene is the layers' draws and the picture's draws: the camera is ranked over all of them");
            // An indoor view: nothing more is drawn into the picture after lighting.
            Shape indoor;
            indoor.later_draws = 0;
            bool kept = true, fired_all = true;
            for (int i = 0; i < 6; ++i) {
                const auto g = frame(indoor);
                const int at = run(m, g);
                kept = kept && m.Current().color == kLit && m.Layered();
                fired_all = fired_all && at == tonemap_index(g);
            }
            expect(kept, "a frame with no draw of its own into the picture keeps the picture (it is still read after the layers)");
            expect(fired_all && m.GetStats().selection_changes == 1, "and DLSS still runs before the tonemap on those frames");
            // Depth-tested marks drawn into the back buffer after post do not move the point.
            Shape marks;
            marks.late_world_marks = true;
            bool steady = true;
            for (int i = 0; i < 4; ++i) {
                const auto g = frame(marks);
                steady = steady && run(m, g) == tonemap_index(g);
            }
            expect(steady && m.GetStats().contradictions == 0, "depth-tested draws into another target after post are not scene draws");
            // The picture in use is drawn with the scene depth only before the lighting on some frames.
            Shape early;
            early.later_draws = 0;
            early.early_lit_draws = 6;
            bool held = true;
            for (int i = 0; i < 6; ++i) {
                const auto g = frame(early);
                const int at = run(m, g);
                held = held && m.Current().color == kLit && m.Layered() && at == tonemap_index(g);
            }
            expect(held && m.GetStats().selection_changes == 1,
                   "the picture in use stays while it is still read after the layers, wherever its own draws fall");
        }
        {
            // Ten more 8-bit targets of the same size, each drawn more than the picture: the picture
            // is still watched and found, and an indoor frame keeps it.
            FrameModel m;
            setup(m);
            Shape busy;
            busy.other_targets = 10;
            int frames = 0;
            for (; frames < 12 && m.Current().color != kLit; ++frames) run(m, frame(busy));
            bool listed = false;
            for (const auto& n : m.LastChoice().candidates) listed = listed || n.id == kLit;
            expect(m.Current().color == kLit && m.Layered() && frames <= 5 && listed,
                   "a picture drawn less than many other targets is still followed, and the note lists it");
            run(m, frame(busy)); // learns the point with the new selection
            busy.later_draws = 0;
            bool kept = true, fired_all = true;
            for (int i = 0; i < 6; ++i) {
                const auto g = frame(busy);
                const int at = run(m, g);
                kept = kept && m.Current().color == kLit && m.Layered();
                fired_all = fired_all && at == tonemap_index(g);
            }
            expect(kept, "and it is kept on frames that draw nothing more into it");
            expect(fired_all, "with DLSS still before the tonemap");
        }
        const auto settles_on = [&](const Shape& shape, bool lit_float, bool layer_float, const char** why) {
            FrameModel m;
            setup(m, lit_float, layer_float);
            for (int i = 0; i < 8; ++i) run(m, frame(shape));
            if (why) *why = m.LastChoice().why;
            return m.Layered() ? Id(0) : m.Current().color;
        };
        const char* why = "";
        Shape alone;
        alone.layer_targets = 1;
        expect(settles_on(alone, true, false, &why) == kNormals && std::strstr(why, "drawn alone"),
               "a most-drawn target drawn alone is not a layer: the old rule stands (and says why)");
        expect(settles_on(Shape{}, true, true, &why) == kNormals && std::strstr(why, "floating point"),
               "a floating-point most-drawn target can be the picture: the old rule stands");
        expect(settles_on(Shape{}, false, false, &why) == kNormals && std::strstr(why, "no floating-point target"),
               "no floating-point target after the layers: the old rule stands");
        Shape glow; // an 8-bit picture written with a second target, and a floating-point glow target drawn before the picture is read
        glow.glow_draws = 8;
        expect(settles_on(glow, false, false, &why) == kNormals && std::strstr(why, "only before"),
               "a floating-point target drawn only before the most-drawn target is read is not the picture: the old rule stands");
        Shape early_only; // from a fresh start, draws only before the lighting do not make a picture
        early_only.later_draws = 0;
        early_only.early_lit_draws = 6;
        expect(settles_on(early_only, true, false, &why) == kNormals && std::strstr(why, "only before"),
               "a target not yet in use must be drawn after the layers are read to become the picture");
        Shape unread;
        unread.lit_read = false;
        expect(settles_on(unread, true, false, &why) == kNormals && std::strstr(why, "never read"),
               "a later target that is never read gives no place to run: the old rule stands");
    }
    // ---- scene/after-layers-second-depth: the scene goes on with a second depth buffer ----
    // Shape recorded from a real game (run p3624): two sets of 8-bit layers (format 87) written
    // with the scene depth and read by the lighting; the scene then goes on with a second depth
    // buffer of the same size in a floating-point target (format 26), which the tonemap reads;
    // the HUD is drawn on the screen target, a few marks of it with the first depth.
    {
        enum : Id { kSetA = 40, kSetB = 41, kHdr = 42, kDepth2 = 43 };
        const auto targets = [](Event e, uint8_t n, bool tested = true) { e.rt_count = n; e.depth_test = tested; return e; };
        const auto frame = [&](int transparents, bool hdr_read = true) {
            std::vector<Event> f;
            f.push_back(Upd(kCamCb));
            for (int i = 0; i < 120; ++i) f.push_back(targets(Draw(kSetB, kDepth, 900), 3));
            for (int i = 0; i < 200; ++i) f.push_back(targets(Draw(kSetA, kDepth, 900), 3, false));
            f.push_back(Read(kSetB));
            f.push_back(Read(kSetA));
            for (int i = 0; i < 2; ++i) f.push_back(targets(Draw(kHdr, kDepth2, 3), 1, false));
            f.push_back(targets(Draw(kHdr, 0, 3, 0, 0), 1, false)); // lighting, no depth
            for (int i = 0; i < transparents; ++i) f.push_back(targets(Draw(kHdr, kDepth2, 300), 1));
            if (hdr_read) f.push_back(Read(kHdr));              // tonemap: <- DLSS point
            f.push_back(Draw(kBackBuffer, 0, 3, 0, 0));
            for (int i = 0; i < 7; ++i) f.push_back(targets(Draw(kBackBuffer, kDepth, 30), 1)); // marks on the map
            for (int i = 0; i < 20; ++i) f.push_back(targets(Draw(kBackBuffer, kDepth, 6), 1, false)); // HUD
            return f;
        };
        const auto run = [](FrameModel& m, const std::vector<Event>& f) {
            const std::vector<Id> watch = m.Watch();
            const Id color = m.Current().color;
            int fired = -1;
            for (size_t i = 0; i < f.size(); ++i) {
                if (f[i].kind == Kind::Read) {
                    bool seen = f[i].resource == color;
                    for (Id w : watch) seen = seen || w == f[i].resource;
                    if (!seen) continue;
                    if (m.ShouldFireBeforeRead(f[i].resource)) { m.MarkFired(); fired = int(i); }
                }
                m.Feed(f[i]);
            }
            m.EndFrame();
            return fired;
        };
        const auto setup = [&](FrameModel& m) {
            Setup(m);
            m.SetInfo(kSetA, {1920, 1080, 87, 1, false, false});
            m.SetInfo(kSetB, {1920, 1080, 87, 1, false, false});
            m.SetInfo(kHdr, {1920, 1080, 26, 1, false, true});
            m.SetInfo(kDepth2, {1920, 1080, 45, 1, true});
            m.SetInfo(kBackBuffer, {1920, 1080, 28, 1, false, false});
            m.SetScreenTarget(kBackBuffer);
        };
        const auto read_index = [](const std::vector<Event>& f) {
            for (size_t i = 0; i < f.size(); ++i)
                if (f[i].kind == Kind::Read && f[i].resource == kHdr) return int(i);
            return -1;
        };
        {
            FrameModel m;
            setup(m);
            int frames = 0;
            for (; frames < 12 && m.Current().color != kHdr; ++frames) run(m, frame(40));
            expect(m.Current().color == kHdr && m.Current().depth == kDepth && m.Layered() && m.SecondDepth() == kDepth2 && frames <= 6 &&
                   m.LastChoice().rule == FrameModel::PictureRule::AfterLayers && m.LastChoice().second_depth == kDepth2,
                   "layers, then a floating-point target with a second depth: that target is the picture");
            run(m, frame(40));
            m.SetCamera(kCamCb, 0);
            const auto f = frame(40);
            const int fired = run(m, f);
            expect(fired == read_index(f) && fired > 0 && m.GetStats().contradictions == 0,
                   "DLSS runs right before the tonemap reads the picture, not on the screen target");

            expect(m.GetStats().last_scene_draws == 120 + 2 + 40,
                   "the scene is the picture's draws with either depth plus the depth-tested draws into every set of layers");
            Event second = targets(Draw(kSetB, kDepth2, 300), 1);
            Event hud = targets(Draw(kBackBuffer, kDepth, 30), 1);
            expect(m.IsSceneDraw(targets(Draw(kHdr, kDepth2, 300), 1)) && !m.IsSceneDraw(second) && !m.IsSceneDraw(hud),
                   "only the picture counts with the second depth; marks on the screen target are not scene");
            // A view with nothing transparent: the picture is still found and the point still holds.
            bool kept = true;
            for (int i = 0; i < 5; ++i) {
                const auto g = frame(0);
                const int at = run(m, g);
                kept = kept && m.Current().color == kHdr && (i == 0 || at == read_index(g));
            }
            expect(kept, "a frame with no transparent draws keeps the picture and the point");
            expect(!m.LastFlow().empty() && !m.LastFlow()[0].read && m.LastFlow()[0].target == kSetB && m.LastFlow()[0].draws == 120 &&
                   m.LastFlow()[0].depth == kDepth,
                   "the frame's order is kept as runs of draws and reads for the log");
        }
        {
            FrameModel m;
            setup(m);
            for (int i = 0; i < 8; ++i) run(m, frame(40, false));
            expect(m.Current().color == kSetA && !m.Layered() && std::strstr(m.LastChoice().why, "never read"),
                   "a later target with a second depth that is never read gives no place to run: the old rule stands");
        }
    }
    {
        // Recorded order: material targets, two rotating HDR owners, a
        // reduction, the full-size reader, then downstream depth reuse.
        FrameModel m;
        Setup(m);
        constexpr Id early = 40, late = 41, compositor = 42;
        m.SetInfo(kColor, {1920, 1080, 23, 1, false, false});
        for (Id hdr : {early, late, compositor})
            m.SetInfo(hdr, {1920, 1080, 10, 1, false, true});
        Event clear;
        clear.kind = Kind::ClearDepth;
        clear.resource = kDepth;
        const auto write_hdr = [&](Id a, Id b) {
            auto layers = Draw(kColor, kDepth, 300);
            layers.rt_count = 2;
            for (int draw = 0; draw < 32; ++draw) m.Feed(layers);
            m.Feed(Read(kColor));
            for (int draw = 0; draw < 5; ++draw) m.Feed(Draw(a, kDepth, 24));
            m.Feed(Read(a));
            for (int draw = 0; draw < 8; ++draw) m.Feed(Draw(b, kDepth, 24));
            m.Feed(Read(b));
            m.Feed(Draw(kBloom, 0, 3));
            m.Feed(Read(b));
        };
        for (int frame = 0; frame < 6; ++frame) {
            write_hdr(early, late);
            m.Feed(Draw(compositor, 0, 3));
            m.Feed(clear);
            m.EndFrame(true);
        }
        write_hdr(late, early);
        expect(m.LitWrite(late, early) != 0, "eligible lighting reader sees intact depth before the post draw");
        m.Feed(Draw(compositor, 0, 3));
        m.Feed(clear);
        expect(m.LitWrite(late, early) == 0, "another live reader cannot evaluate with cleared depth");
        m.EndFrame(true);
        const auto order = m.CompletedLitOrder();
        expect(order.early == late && order.late == early && order.depth == kDepth,
               "downstream depth reuse preserves the completed HDR role reversal");
    }
    // The first shape in this file (one colour target, drawn alone) never becomes layered.
    {
        FrameModel m;
        Setup(m);
        for (int i = 0; i < 6; ++i) RunImmediate(m, Frame());
        expect(m.Current().color == kColor && !m.Layered() && m.Layer() == 0 && m.GetStats().layered_frames == 0 &&
               m.LastChoice().rule == FrameModel::PictureRule::MostDrawn,
               "a game that draws its scene into one target keeps the most-drawn rule");
    }

    // A scene that is not the screen's shape: taken as a picture placed inside the screen when it can
    // be, and otherwise the model says what stood in the way (WHY log, no behaviour).
    {
        const auto run = [](uint32_t w, uint32_t h, uint32_t samples, bool detect, FrameModel& m) {
            m.SetSwapChainSize(3440, 1440);
            m.SetInfo(kDepth, {w, h, 0, samples, true});
            m.SetInfo(kColor, {w, h, 0, samples, false});
            m.SetInfo(kBackBuffer, {3440, 1440, 0, 1, false});
            for (int frame = 0; frame < 4; ++frame) {
                for (int i = 0; i < 40; ++i) m.Feed(Draw(kColor, kDepth, 3000));
                m.Feed(Read(kColor));
                m.Feed(Draw(kBackBuffer, 0, 3));
                m.EndFrame(false, 0, detect);
            }
        };
        FrameModel placed, msaa, small, off;
        run(2560, 1440, 1, true, placed);
        expect(placed.Current().valid() && placed.Current().screen_region &&
               placed.RefusedScene().why == FrameModel::NoScene::None,
               "a picture as tall as the screen is taken as placed inside it, pending screen proof");
        placed.DeferScreenRegion();
        for (int i = 0; i < 40; ++i) placed.Feed(Draw(kColor, kDepth, 3000));
        placed.EndFrame(false, 0, true);
        expect(!placed.Current().valid() && placed.RefusedScene().why == FrameModel::NoScene::AwaitingScreenProof &&
               placed.RefusedScene().width == 2560, "after a failed screen proof the model says it is waiting to try again");
        run(2560, 1440, 4, true, msaa);
        expect(!msaa.Current().valid() && msaa.RefusedScene().why == FrameModel::NoScene::Multisampled &&
               msaa.RefusedScene().samples == 4 && msaa.RefusedScene().width == 2560 && msaa.RefusedScene().height == 1440,
               "a multisampled placed picture is not chosen, and the model says it is the game's anti-aliasing");
        run(1920, 1080, 1, true, small);
        expect(small.Current().valid() && small.Current().screen_region && small.RefusedScene().why == FrameModel::NoScene::None,
               "a picture smaller than the screen both ways is taken too, pending screen proof");
        // No proof comes (the game stretches it): DLAA is pushed on it and the pair stays chosen.
        expect(small.PushScreenRegion() && small.Current().valid() && !small.Current().screen_region &&
               small.GetStats().pushed_pictures == 1, "without screen proof the picture is pushed, not dropped");
        bool fires = false;
        for (int frame = 0; frame < 4; ++frame) {
            for (int i = 0; i < 40; ++i) small.Feed(Draw(kColor, kDepth, 3000));
            fires = small.ShouldFireBeforeRead(kColor);
            small.Feed(Read(kColor));
            small.Feed(Draw(kBackBuffer, 0, 3));
            small.EndFrame(false, 0, true);
        }
        expect(small.Current().color == kColor && !small.Current().screen_region && fires,
               "a pushed picture keeps its place and delivers at the ordinary point, before its first read");
        FrameModel unchecked;
        run(1920, 1080, 1, false, unchecked);
        expect(unchecked.Current().valid() && !unchecked.Current().screen_region,
               "with the screen challenge unavailable the picture is chosen directly");
        run(2560, 1440, 4, false, off);
        expect(!off.Current().valid() && off.RefusedScene().why == FrameModel::NoScene::Multisampled,
               "the reason is known whether or not the screen challenge is available");
    }

    {   // A picture the consumer cannot take is passed over, but only for as long as it is that picture: its id is an
        // address, and the game may put another picture there.
        FrameModel m;
        m.SetSwapChainSize(1920, 1080);
        const auto info = [&](Id id, uint32_t format, bool depth) {
            ResourceInfo i;
            i.width = 1920; i.height = 1080; i.format = format; i.depth = depth;
            m.SetInfo(id, i);
        };
        const auto frames = [&](int n) {
            for (int f = 0; f < n; ++f) {
                for (int i = 0; i < 60; ++i) m.Feed(Draw(kColor, kDepth, 3000));
                for (int i = 0; i < 30; ++i) m.Feed(Draw(kHalfColor, kDepth, 3000));
                m.EndFrame();
            }
        };
        info(kDepth, 40, true); info(kColor, 2, false); info(kHalfColor, 28, false);
        frames(6);
        expect(m.Current().color == kColor, "the most drawn picture is chosen");
        m.DeferUndeliverable(kDepth, kColor);
        frames(6);
        expect(m.Current().color == kHalfColor, "a picture that cannot be taken is passed over for another one");
        info(kColor, 2, false);
        frames(6);
        expect(m.Current().color == kHalfColor, "the same picture stays passed over");
        info(kColor, 10, false);
        frames(6);
        expect(m.Current().color == kColor, "another picture made at its place is chosen again");
    }

    {   // A layered renderer: material layers first, the light into a floating-point target, the sky and the glass after it.
        // Only the reads the model asked for reach it, as in the game.
        constexpr Id layer = 30, lit = 100;
        const auto find = [&](int others, bool layer_floating, int frames) {
            FrameModel m;
            m.SetSwapChainSize(1920, 1080);
            const auto info = [&](Id id, bool depth, bool floating) {
                ResourceInfo i;
                i.width = 1920; i.height = 1080; i.depth = depth; i.float_colour = floating;
                m.SetInfo(id, i);
            };
            info(kDepth, true, false); info(layer, false, layer_floating); info(lit, false, true);
            for (int k = 0; k < others; ++k) info(40 + k, false, true);
            const auto read = [&](Id id) {
                const auto& w = m.Watch();
                if (id == m.Current().color || std::find(w.begin(), w.end(), id) != w.end()) m.Feed(Read(id));
            };
            for (int f = 0; f < frames; ++f) {
                // Other floating-point targets drawn with the scene depth before the light, more often than the lit one.
                for (int k = 0; k < others; ++k)
                    for (int i = 0; i < 20; ++i) m.Feed(Draw(40 + k, kDepth, 300));
                for (int i = 0; i < 200; ++i) { Event e = Draw(layer, kDepth, 900); e.rt_count = 4; m.Feed(e); }
                read(layer);
                m.Feed(Draw(lit, 0, 3, 0, 0));
                for (int i = 0; i < 10; ++i) m.Feed(Draw(lit, kDepth, 300));
                read(lit);
                m.Feed(Draw(kBackBuffer, 0, 3, 0, 0));
                m.EndFrame();
            }
            return m.Current().color;
        };
        expect(find(0, false, 12) == lit, "the picture is the target the scene goes on in after its layers are read");
        expect(find(2, false, 12) == lit, "two other floating-point targets do not hide it");
        expect(find(3, false, 80) == lit && find(7, false, 80) == lit, "with more of them than are watched each gets its turn");
        // Many renderers draw the scene into a floating-point picture together with their layers, and glass into another
        // floating-point target later: the first is the picture.
        expect(find(0, true, 40) == layer, "a floating-point first target of the layers stays the picture");
    }

    {   // Counted for the log (core/works_ahead.hpp): the scene started again behind the point, before the picture was shown.
        FrameModel m;
        Setup(m);
        for (int i = 0; i < 6; ++i) RunImmediate(m, Frame());
        expect(m.GetStats().last_restarted_draws == 0, "an ordinary picture is not started again");
        auto twice = Frame();
        Event clear;
        clear.kind = Kind::ClearDepth;
        clear.resource = kDepth;
        twice.push_back(clear);
        for (int i = 0; i < 12; ++i) twice.push_back(Draw(kColor, kDepth, 900));
        const int fired = RunImmediate(m, twice);
        expect(fired >= 0 && m.GetStats().last_restarted_draws == 12, "scene draws behind a new depth clear are the next picture's");
        RunImmediate(m, Frame());
        expect(m.GetStats().last_restarted_draws == 0, "the count starts again with every picture");
    }

    {
        // One camera block for both shader stages, three buffers in turns, one per picture. Their addresses lie below, between
        // and above those of the many per-object blocks, more than std::sort keeps in place by itself.
        const auto first_place = [](Id camera) {
            FrameModel m;
            std::pair<int, Id> first{-1, 0};
            for (int f = 0; f < 4; ++f) {
                m.Feed(Upd(camera));
                for (int i = 0; i < 320; ++i) {
                    Event e = Draw(kColor, kDepth, 900, camera, 1000 + Id(i % 16));
                    e.cb[kPsCbBase] = camera;
                    e.cb[kPsCbBase + 1] = e.cb[1];
                    m.Feed(e);
                }
                const auto places = m.SceneCameraBindings();
                if (!places.empty()) first = {places.front().slot, places.front().buffer};
                m.Feed(Read(kColor));
                m.Feed(Draw(kBackBuffer, 0, 3, 0, 0));
                m.EndFrame();
            }
            return first;
        };
        bool same = true;
        for (const Id camera : {Id(500), Id(1000 + 100), Id(2000)}) same = same && first_place(camera) == std::pair<int, Id>{0, camera};
        expect(same, "a camera block bound to both stages keeps its place in front whatever buffer it is in");
    }

    std::printf(g_failed ? "FAIL: %d check(s) failed\n" : "PASS: DX11 frame model\n", g_failed);
    return g_failed ? 1 : 0;
}
