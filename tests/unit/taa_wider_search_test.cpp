// Games' own TAA passes that are not one operation reading its own earlier output: split over two steps, with a history
// that is drawn or copied on, with a history moved to this frame's place first, or recorded on another thread. And what is
// built the same way without being one (core/temporal_aa.hpp Candidate::history_role).
#include "test_support.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_aa_pictures.hpp"
#include <functional>
using namespace na::taa;
namespace {

constexpr uint32_t W = 1600, H = 900, kColour = 10, kDepth = 40, kMotion = 34;
constexpr uint64_t kScene = 10, kSceneDepth = 11, kMotionId = 12, kScreen = 99;
Surface Pic(uint64_t id, char how = 's', uint32_t w = W, uint32_t h = H) { return {id, w, h, kColour, how}; }
void Pass(FrameRecord& r, uint64_t shader, std::initializer_list<Surface> reads, std::initializer_list<Surface> writes)
{
    r.Begin(shader ? OpKind::Draw : OpKind::Copy, shader, false);
    for (const auto& s : reads) r.Read(s);
    for (const auto& s : writes) r.Write(s);
}
using Build = std::function<void(FrameRecord&, uint64_t)>;
struct Found { TemporalPasses passes; RouteOne route; Verdict verdict; };
// `before`: what is known of the pictures of each candidate; the scene is written first, then the game's passes.
Found Play(const Build& build, bool shifting = true, std::function<PictureAnswer(const TemporalPasses::Candidate&)> pictures = {})
{
    Found f;
    for (uint64_t fr = 1; fr <= 8; ++fr) {
        FrameRecord rec;
        rec.TargetWritten(Pic(kScene, 'r'));
        build(rec, fr);
        f.passes.Frame({fr, kScene, kSceneDepth, kScreen, W, H}, rec);
    }
    PictureBook book;
    if (pictures) for (const auto& c : f.passes.Candidates()) book.Set(PictureKey(c), pictures(c), 1);
    ShiftTracker::Report shift;
    if (shifting) shift.state = ShiftTracker::State::Proven;
    f.route = RouteOneOf(f.passes, shift, book);
    f.verdict = Judge(f.passes, shift, f.route);
    return f;
}
PictureAnswer Same(const TemporalPasses::Candidate&) { return {PictureAnswer::Kind::Same, 1, ""}; }
const Surface kMove{kMotionId, W, H, kMotion, 's'};

// Blend (70) into a picture that is thrown away; the second step (71) sharpens it into the history, which is shown.
void TwoSteps(FrameRecord& r, uint64_t f)
{
    Pass(r, 70, {Pic(kScene), Pic(20 + (f & 1)), kMove}, {Pic(30, 'r')});
    Pass(r, 71, {Pic(30)}, {Pic(20 + (f + 1) % 2, 'r')});
    Pass(r, 90, {Pic(20 + (f + 1) % 2)}, {Pic(kScreen, 'r')});
}
// The blend's own output is shown; a drawn copy (72) keeps it.
void DrawnCopy(FrameRecord& r, uint64_t)
{
    Pass(r, 70, {Pic(kScene), Pic(20)}, {Pic(30, 'r')});
    Pass(r, 72, {Pic(30)}, {Pic(20, 'r')});
    Pass(r, 90, {Pic(30)}, {Pic(kScreen, 'r')});
}
// The history is copied from the last frame's output right before the pass.
void CopyFirst(FrameRecord& r, uint64_t)
{
    Pass(r, 0, {Pic(30, 'c')}, {Pic(20, 'c')});
    Pass(r, 70, {Pic(kScene), Pic(20)}, {Pic(30, 'r')});
    Pass(r, 90, {Pic(30)}, {Pic(kScreen, 'r')});
}
// Step one (73) moves the last output to this frame's place, step two (70) blends it with the scene.
void MovedFirst(FrameRecord& r, uint64_t f)
{
    Pass(r, 73, {Pic(20 + (f & 1)), kMove}, {Pic(30, 'r')});
    Pass(r, 70, {Pic(kScene), Pic(30)}, {Pic(20 + (f + 1) % 2, 'r')});
    Pass(r, 90, {Pic(20 + (f + 1) % 2)}, {Pic(kScreen, 'r')});
}
// Screen-space reflections: traced (80) in the last shown picture, drawn over the scene (81). Built like MovedFirst.
void Reflections(FrameRecord& r, uint64_t f)
{
    Pass(r, 80, {Pic(20 + (f & 1)), {kSceneDepth, W, H, kDepth, 's'}}, {Pic(30, 'r')});
    Pass(r, 81, {Pic(kScene), Pic(30)}, {Pic(20 + (f + 1) % 2, 'r')});
    Pass(r, 90, {Pic(20 + (f + 1) % 2)}, {Pic(kScreen, 'r')});
}
// ... followed by a TAA of the ordinary kind.
void ReflectionsThenTaa(FrameRecord& r, uint64_t f)
{
    Pass(r, 80, {Pic(20 + (f & 1)), {kSceneDepth, W, H, kDepth, 's'}}, {Pic(30, 'r')});
    Pass(r, 81, {Pic(kScene), Pic(30)}, {Pic(31, 'r')});
    Pass(r, 70, {Pic(31), Pic(20 + (f & 1)), kMove}, {Pic(20 + (f + 1) % 2, 'r')});
    Pass(r, 90, {Pic(20 + (f + 1) % 2)}, {Pic(kScreen, 'r')});
}

Boxes Painted(const std::function<double(double, double)>& f, uint32_t w = W, uint32_t h = H)
{
    Boxes b;
    b.w = w; b.h = h;
    b.rgb.resize(size_t(kAtlasW) * kAtlasH * 3);
    for (uint32_t i = 0; i < kBoxes; ++i) {
        const auto p = PlaceOf(i, w, h);
        for (uint32_t y = 0; y < kBoxSize; ++y)
            for (uint32_t x = 0; x < kBoxSize; ++x)
                for (int k = 0; k < 3; ++k) b.rgb[((p.ay + y) * size_t(kAtlasW) + p.ax + x) * 3 + size_t(k)] = float(f(p.x + x, p.y + y));
    }
    return b;
}
double World(double x, double y) { return 0.5 + 0.3 * std::sin(x * 0.013) * std::cos(y * 0.017) + 0.1 * std::sin(x * 0.21 + y * 0.17); }
PictureAnswer LookAt(const Boxes& in, const Boxes& out, const Boxes* carried)
{
    PictureCheck check;
    PictureAnswer a;
    const Boxes* outs[PictureCheck::kMaxSlots] = {&out};
    for (uint64_t f = 1; f < 200; f += 4) {
        check.Sent(5, f);
        if (check.Add(5, in, outs, PictureCheck::kMaxSlots, nullptr, a, carried)) break;
    }
    return a;
}
} // namespace

int main()
{
    return test::run({
        {"a TAA in two steps is found, and DLAA goes over its blend", [] {
            const auto f = Play(TwoSteps, true, Same);
            CHECK(f.route.shader == 70 && f.route.role == 3 && f.route.most == Way::Cover && f.route.Writes(30) && f.route.input == kScene);
        }},
        {"a history kept by a drawn copy", [] {
            const auto f = Play(DrawnCopy, true, Same);
            CHECK(f.route.shader == 70 && f.route.role == 3 && f.route.most == Way::Cover && f.route.Writes(30));
        }},
        {"a history copied before the pass is as good as one copied after it", [] {
            const auto f = Play(CopyFirst, true, Same);
            CHECK(f.route.shader == 70 && f.route.role == 2 && f.route.most == Way::StandIn && f.route.input == kScene);
        }},
        {"a history moved first: the moved picture is known, and is not taken for the picture blended", [] {
            const auto f = Play(MovedFirst, true, Same);
            CHECK(f.route.shader == 70 && f.route.role == 4 && f.route.most == Way::Cover);
            CHECK(f.route.input == kScene && f.route.carrier_count == 1 && f.route.Carries(30) && !f.route.Blends(30));
        }},
        {"none of these before their pictures were looked at", [] {
            for (const auto& b : {TwoSteps, DrawnCopy, MovedFirst}) {
                const auto f = Play(b);
                CHECK(f.route.shader == 70 && f.route.check && f.route.most == Way::Under);
            }
        }},
        {"nor in a game that is not known to shift its samples", [] {
            for (const auto& b : {TwoSteps, DrawnCopy, MovedFirst, Reflections}) CHECK(!Play(b, false, Same).route.shader);
        }},
        {"a TAA that reads its own history itself comes first", [] {
            const auto f = Play(ReflectionsThenTaa);
            CHECK(f.route.shader == 70 && f.route.role == 1);
        }},
        {"reflections brought along are told from a moved history by their pixels", [] {
            const Boxes scene = Painted(World);
            const Boxes moved = Painted([](double x, double y) { return World(x + 0.4, y - 0.3); });
            const Boxes mirror = Painted([](double x, double y) { return y > H * 0.6 ? 0.4 * World(x, 2 * H * 0.6 - y) : 0.0; });
            const Boxes shown = Painted([](double x, double y) { return World(x, y) + (y > H * 0.6 ? 0.02 : 0.0); });
            CHECK(LookAt(scene, shown, nullptr).kind == PictureAnswer::Kind::Same); // the pass alone does not tell
            CHECK(LookAt(scene, shown, &moved).kind == PictureAnswer::Kind::Same);
            const auto a = LookAt(scene, shown, &mirror);
            CHECK(a.kind == PictureAnswer::Kind::Different && std::strstr(a.why, "frame before"));
            const auto f = Play(Reflections, true, [&](const auto&) { return a; });
            CHECK(!f.route.shader && f.route.most == Way::Under); // DLAA goes before it, told the game's shift
        }},
        {"a pass recorded on another thread is found; DLAA goes over it after the recording", [] {
            const auto f = Play([](FrameRecord& r, uint64_t n) {
                FrameRecord list;
                Pass(list, 70, {Pic(kScene), Pic(20 + (n & 1)), kMove}, {Pic(20 + (n + 1) % 2, 'r')});
                r.Append(list, false);
                Pass(r, 90, {Pic(20 + (n + 1) % 2)}, {Pic(kScreen, 'r')});
            }, true, Same);
            CHECK(f.route.shader == 70 && f.route.in_list && f.route.most == Way::Cover && f.route.role == 1);
        }},
        {"... unless the recording goes on to use its picture", [] {
            const auto f = Play([](FrameRecord& r, uint64_t n) {
                FrameRecord list;
                Pass(list, 70, {Pic(kScene), Pic(20 + (n & 1)), kMove}, {Pic(20 + (n + 1) % 2, 'r')});
                Pass(list, 90, {Pic(20 + (n + 1) % 2)}, {Pic(kScreen, 'r')});
                r.Append(list, false);
            }, true, Same);
            CHECK(f.route.shader == 70 && f.route.in_list && f.route.most == Way::Under && !f.route.check && std::strstr(f.route.why, "another thread"));
        }},
        {"recordings keep their places in the frame, also inside one another", [] {
            FrameRecord inner, outer, frame;
            Pass(inner, 1, {Pic(1)}, {Pic(2, 'r')});
            Pass(outer, 2, {Pic(2)}, {Pic(3, 'r')});
            outer.Append(inner, false);
            Pass(frame, 3, {Pic(3)}, {Pic(4, 'r')});
            frame.Append(outer, true);
            frame.Append(inner, true);
            const auto& o = frame.Ops();
            CHECK(o.size() == 4 && o[0].list == 0 && o[1].list != 0 && o[2].list != o[1].list && o[3].list != o[2].list && o[3].list != o[1].list);
            CHECK(frame.Io(o[1])[0].id == 2 && frame.Io(o[2])[1].id == 2 && o[2].after_handover);
        }},
        {"a TAA that also brings the picture down to the screen's size is worked with", [] {
            constexpr uint32_t w = 1066, h = 600; // the scene is drawn at 150 %
            const auto f = Play([&](FrameRecord& r, uint64_t n) {
                Pass(r, 70, {Pic(kScene), Pic(20 + (n & 1), 's', w, h), kMove}, {Pic(20 + (n + 1) % 2, 'r', w, h)});
                Pass(r, 90, {Pic(20 + (n + 1) % 2, 's', w, h)}, {Pic(kScreen, 'r', w, h)});
            }, true, Same);
            CHECK(f.route.shader == 70 && f.route.shrinks && !f.route.enlarges && f.route.most == Way::StandIn && f.route.w == w);
            CHECK(std::strcmp(f.verdict.kind, "taa_downscaling") == 0);
        }},
        {"... a half-size effect with a history is not one", [] {
            const auto f = Play([](FrameRecord& r, uint64_t n) {
                Pass(r, 75, {Pic(kScene), Pic(20 + (n & 1), 's', W / 2, H / 2)}, {Pic(20 + (n + 1) % 2, 'r', W / 2, H / 2)});
                Pass(r, 90, {Pic(kScene), Pic(20 + (n + 1) % 2, 's', W / 2, H / 2)}, {Pic(kScreen, 'r')});
            }, true, Same);
            CHECK(!f.route.shader && std::strstr(f.route.why, "smaller picture")); // the log names this pass's own reason
        }},
        {"sizes: down to half with the same proportions, no further", [] {
            CHECK(Shrinks(5160, 2160, 3440, 1440) && Shrinks(3840, 2160, 1920, 1080) && Shrinks(2561, 1441, 1280, 720));
            CHECK(!Shrinks(1920, 1080, 1920, 1080) && !Shrinks(1920, 1080, 960, 1080) && !Shrinks(1920, 1080, 640, 360) && !Shrinks(1920, 1080, 1500, 600) && !Shrinks(0, 0, 0, 0));
        }},
        {"a picture brought down is the same picture, another one is not", [] {
            constexpr double k = 1.5;
            const auto wave = [](double x, double y) { return 0.5 + 0.3 * std::sin(x * 0.013) * std::cos(y * 0.017) + 0.05 * std::sin(x * 0.11 + y * 0.09); };
            const Boxes big = Painted([&](double x, double y) { return wave(x + 0.5, y + 0.5); }, 2400, 1350);
            const Boxes low = Painted([&](double x, double y) { return wave((x + 0.5) * k, (y + 0.5) * k); });
            const Boxes other = Painted([&](double x, double y) { return 0.4 * wave((x + 0.5) * k + 300, y * k + 200); });
            CHECK(Compare(big, low).likeness == Likeness::Same && Compare(big, other).likeness == Likeness::Different);
        }},
        {"a TAA with tone mapping inside is known for one, and DLAA goes before it", [] {
            const Boxes scene = Painted([](double x, double y) { return 6.0 * World(x, y); });
            const Boxes mapped = Painted([](double x, double y) { const double v = 6.0 * World(x, y); return std::pow(v / (1 + v), 1 / 2.2); });
            const auto a = LookAt(scene, mapped, nullptr);
            CHECK(a.kind == PictureAnswer::Kind::Different && a.recoloured && std::strstr(a.why, "tone mapping"));
            const auto build = [](FrameRecord& r, uint64_t n) {
                Pass(r, 70, {Pic(kScene), Pic(20 + (n & 1)), kMove}, {Pic(20 + (n + 1) % 2, 'r')});
                Pass(r, 90, {Pic(20 + (n + 1) % 2)}, {Pic(kScreen, 'r')});
            };
            for (const bool shifting : {false, true}) {
                const auto f = Play(build, shifting, [&](const auto&) { return a; });
                CHECK(!f.route.shader && f.route.recolours && f.route.allowed == shifting && std::strcmp(f.verdict.kind, "taa_recolouring") == 0);
                CHECK(f.route.most == (shifting ? Way::Under : Way::None));
            }
        }},
        {"... reflections, fog and light with a history are not one", [] {
            const Boxes scene = Painted(World);
            const Boxes mirror = Painted([](double x, double y) { return 0.4 * World(900 - x, 700 - 0.6 * y); });
            const auto a = LookAt(scene, mirror, nullptr);
            CHECK(a.kind == PictureAnswer::Kind::Different && !a.recoloured);
        }},
        {"... and it stays known for one while its pictures are looked at again", [] {
            PictureBook book;
            PictureAnswer a{PictureAnswer::Kind::Different, 0, "x", false, true};
            CHECK(book.Set(5, a, 1) && book.Recolours(5));
            book.Refresh(5000, false);
            CHECK(book.For(5).kind == PictureAnswer::Kind::Unknown && book.Recolours(5));
            CHECK(book.Set(5, {PictureAnswer::Kind::Same, 1, ""}, 5001) && !book.Recolours(5));
        }},
        {"the shift such a game gives as plain numbers is looked for, for want of one no longer than two looks", [] {
            GameShift shift;
            uint32_t quiet = 0;
            const auto detail = [](double x, double y) { return World(x, y) + 0.1 * std::sin(x * 0.7) * std::sin(y * 0.6); };
            for (uint64_t f = 1; f <= 1500; ++f) { // it never shifts: our own sample is out only while the pictures are measured
                quiet += shift.numbers.Measuring(f);
                if (shift.numbers.Measuring(f)) shift.numbers.Picture(f, Painted(detail), 0, 0);
                shift.EndFrame(f, true, true);
            }
            CHECK(shift.numbers.Still() && quiet <= 2 * GameNumbers::kWindow);
        }},
        {"the log names the kind, and why another pass is not worked with", [] {
            const auto f = Play(ReflectionsThenTaa, true, Same);
            ShiftTracker::Report s;
            s.state = ShiftTracker::State::Proven;
            char line[1600];
            CHECK(Describe(line, sizeof line, "dx11", 8, f.verdict, f.passes, s, PictureBook{}) > 0);
            CHECK(std::strstr(line, "role=turns") && std::strstr(line, "list=no"));
            const auto two = Play(TwoSteps);
            CHECK(Describe(line, sizeof line, "dx12", 8, two.verdict, two.passes, ShiftTracker::Report{}, PictureBook{}) > 0);
            CHECK(std::strstr(line, "role=drawn_on") && std::strstr(line, "others=\""));
        }},
    });
}
