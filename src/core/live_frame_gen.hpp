// Live Frame Generation on the route where NeuralAlias adds DLSS itself (Route B): the pure
// decisions, kept apart from D3D12 so the host tests can check them.
//
//  - The menu choice: how many pictures are generated per rendered frame, remembered per game.
//    It is a count, not an on/off switch (this build offers Off, x2 and x3).
//  - Who presents: the game's own thread (Frame Generation Off, exactly one picture per Present)
//    or the presenter's thread (pictures paced across the frame interval).
//  - The pacing plan: when each picture of one rendered frame is shown.
//  - The HUD sheet, learned by its shape from one traced frame: the output-size target whose run
//    of blended, depth-less draws ends right before the one draw into the shown buffer.
#pragma once

#include <array>
#include <cstdio>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace na::fglive {

// ---- The menu choice -------------------------------------------------------------------------
// Generated pictures per rendered frame this build offers at most (x3: two generated pictures). The
// count stays a value so x4 and Dynamic can be added without changing what is stored. What a card
// can really do is NVIDIA's answer (its maximum count); the menu greys a choice above it.
constexpr uint32_t kMaxGeneratedThisBuild = 2;
// The menu's choices: Off, x2 ... up to the build's limit.
constexpr uint32_t kChoices = kMaxGeneratedThisBuild + 1;
// A choice can be picked when the build offers it and the card's own maximum (0 = not known yet,
// before NVIDIA's feature was first made) does not rule it out.
inline bool ChoiceOffered(uint32_t generated, uint32_t card_max_generated)
{
    if (generated > kMaxGeneratedThisBuild) return false;
    return generated == 0 || card_max_generated == 0 || generated <= card_max_generated;
}
// A smaller count uses the first output(s) already allocated. Release spare capacity with the
// rest of the textures on Off or resize. Growing beyond capacity still needs a fenced rebuild.
inline bool TexturesNeedRemake(uint32_t wanted, uint32_t held) { return held != 0 && wanted > held; }

// Stored per game as the shown multiplier: 0 = Off, 2 = x2, 3 = x3 ... (1 is read as Off).
inline uint32_t GeneratedFromStored(uint32_t stored, uint32_t max_generated = kMaxGeneratedThisBuild)
{
    if (stored < 2) return 0;
    const uint32_t generated = stored - 1;
    return generated > max_generated ? max_generated : generated;
}
inline uint32_t StoredFromGenerated(uint32_t generated) { return generated ? generated + 1 : 0; }
// The menu's items: index 0 = Off, index n = (n + 1)x.
inline const char* ChoiceLabel(uint32_t generated)
{
    switch (generated) {
    case 0: return "Off";
    case 1: return "x2";
    case 2: return "x3";
    case 3: return "x4";
    default: return "x?";
    }
}

// ---- The model choice ("Frame Gen Models: Fast | Quality") -------------------------------------
// NVIDIA's Frame Generation has lettered models. The tester's mapping (2026-12-01): Quality = model B,
// Fast = model C. The stored value is NVIDIA's own number for the letter (B = 2, C = 3), 0 = not
// chosen: NVIDIA's default model is used and nothing is asked of it.
constexpr uint32_t kModelNotChosen = 0, kModelQuality = 2, kModelFast = 3;
inline uint32_t ModelFromStored(uint32_t stored) { return stored == kModelQuality || stored == kModelFast ? stored : kModelNotChosen; }
inline const char* ModelLabel(uint32_t model) { return model == kModelFast ? "Fast" : model == kModelQuality ? "Quality" : "NVIDIA default"; }
inline char ModelLetter(uint32_t model) { return model == kModelFast ? 'C' : model == kModelQuality ? 'B' : '-'; }
// The tester's rule (2026-12-01): turning x2 or x3 on selects Fast by itself when no model was chosen yet for
// this game. A model the player chose stays. Returns the model to ask for, or kModelNotChosen = ask nothing.
inline uint32_t ModelToAskWhenTurnedOn(uint32_t generated, uint32_t stored_model, bool nvidia_family)
{
    return generated > 0 && nvidia_family && ModelFromStored(stored_model) == kModelNotChosen ? kModelFast : kModelNotChosen;
}
// A model change is applied with no restart: once the request is stored, NVIDIA's feature is made
// again while real frames only are shown. Nothing is remade when the store failed (the old model
// keeps running and the menu says why) or while the store is still being written.
enum class ModelStep { Wait, Remake, Drop };
inline ModelStep NextModelStep(bool store_pending, bool store_ok) { return store_pending ? ModelStep::Wait : store_ok ? ModelStep::Remake : ModelStep::Drop; }
// What the menu and the log may say about a model change (the audit 2026-12-03: "applied" was said the moment the
// request was stored and the old feature released, before the replacement had made one picture). A stored request
// is its own state; "applied" is said only once the replacement has generated a picture, or when Frame Generation
// is off and nothing is waiting to be made (the next start uses the request).
constexpr uint32_t kModelStateNone = 0, kModelStateChanging = 1, kModelStateApplied = 2, kModelStateRefused = 3, kModelStateStored = 4;
inline uint32_t ModelStateOnceStored(bool fg_enabled) { return fg_enabled ? kModelStateStored : kModelStateApplied; }
// Each frame while a request is stored. generated_now / generated_then: pictures generated in total, now and when
// the request was stored.
inline uint32_t NextModelState(uint32_t state, bool fg_enabled, uint64_t generated_now, uint64_t generated_then)
{
    if (state != kModelStateStored) return state;
    return generated_now > generated_then || !fg_enabled ? kModelStateApplied : kModelStateStored;
}

// ---- Who presents ----------------------------------------------------------------------------
// With Frame Generation off the game's own thread presents each frame, one Present per game
// Present, as before Frame Generation existed. Once it is on, the presenter's thread shows the
// pictures. Turning it off hands presentation back only when the thread has shown everything
// queued, so two threads never present the same chain at once.
enum class Owner { GameThread, PresenterThread };

inline bool MayPresentGenerated(uint64_t job_generation, uint64_t current_generation, bool held,
                                uint64_t job_trial, uint64_t current_trial)
{
    return job_generation && job_generation == current_generation &&
        (!held || (job_trial && job_trial == current_trial));
}
inline Owner NextOwner(bool fg_on, Owner current, uint32_t queued)
{
    if (fg_on) return Owner::PresenterThread;
    if (current == Owner::PresenterThread && queued) return Owner::PresenterThread;
    return Owner::GameThread;
}

// ---- Pacing ----------------------------------------------------------------------------------
// One rendered frame becomes `generated + 1` pictures spread evenly over the frame interval:
// picture i is shown i * interval / (generated + 1) after the anchor (the moment the generated
// pictures exist). For x2 the generated picture is shown at the anchor and the real frame half an
// interval later, so real and generated pictures alternate at an even rate.
struct Plan {
    uint32_t pictures = 1;
    double offset_ms[8]{};
};
inline Plan PlanPictures(double frame_ms, uint32_t generated)
{
    Plan p;
    if (generated > 7) generated = 7;
    if (!(frame_ms > 0.0)) frame_ms = 0.0;
    p.pictures = generated + 1;
    for (uint32_t i = 0; i < p.pictures; ++i) p.offset_ms[i] = frame_ms * static_cast<double>(i) / static_cast<double>(p.pictures);
    return p;
}
// A generated picture already a whole step late is not shown (it would only push the real frame
// later still). The step is never taken as less than 4 ms (scheduler jitter alone must not drop
// pictures when steps are tiny).
inline bool GeneratedTooLate(double late_by_ms, double step_ms) { return late_by_ms > (step_ms > 4.0 ? step_ms : 4.0); }

// ---- The HUD sheet ---------------------------------------------------------------------------
// Op: any type with bool compute, transfer, blend, depth and a container `out` of outputs with
// uint64_t id and uint32_t w, h (the first output is the render target of a draw).
enum class SheetVerdict {
    Found,           // sheet and final draw are known
    NoShownWrite,    // nothing in the traced frame wrote the shown buffer
    ShownNotDrawn,   // the shown buffer is written by a copy or a compute pass, not a draw
    NoRun,           // the write to the shown buffer is not preceded by blended, depth-less draws into another output-size target
    ShortRun,        // fewer than `min_run` draws in that run
    OtherWrites,     // something other than the blended run also writes the sheet in the frame
};
struct Sheet {
    SheetVerdict verdict = SheetVerdict::NoShownWrite;
    uint64_t sheet = 0;
    uint32_t run = 0, other = 0;
    size_t final_op = 0; // index of the draw into the shown buffer
    // For hudfree/sheet-after-scene (the sheet also carries the scene):
    size_t run_start = 0;        // index of the first interface draw of the run that ends at the final draw
    uint32_t other_after = 0;    // non-interface writes to the sheet after run_start (a copy or compute pass inside the run)
    bool edge_visible = false;   // the run's start can be seen from draws alone in its recording (see LearnSheet)
};
inline const char* SheetWhy(SheetVerdict v)
{
    switch (v) {
    case SheetVerdict::Found: return "HUD sheet found: its blended draws end right before the one draw into the shown picture";
    case SheetVerdict::NoShownWrite: return "nothing in the traced frame wrote the shown picture";
    case SheetVerdict::ShownNotDrawn: return "the shown picture is written by a copy or compute pass, not by a draw that could be run again";
    case SheetVerdict::NoRun: return "the draw into the shown picture is not preceded by blended, depth-less draws into another screen-size picture";
    case SheetVerdict::ShortRun: return "fewer than 4 HUD draws in the run before the shown picture";
    case SheetVerdict::OtherWrites: return "the HUD sheet is also written by draws that are not HUD-like (blended, depth-less)";
    }
    return "unknown";
}
template <class Ops>
Sheet LearnSheet(const Ops& ops, uint64_t shown, uint32_t shown_w, uint32_t shown_h, uint32_t min_run = 4)
{
    Sheet r;
    const size_t n = ops.size();
    size_t last = n;
    for (size_t i = n; i-- > 0;) {
        bool hit = false;
        for (const auto& o : ops[i].out) if (o.id == shown) hit = true;
        if (hit) { last = i; break; }
    }
    if (last == n) { r.verdict = SheetVerdict::NoShownWrite; return r; }
    r.final_op = last;
    {
        const auto& f = ops[last];
        if (f.compute || f.transfer || f.out.empty() || f.out[0].id != shown) { r.verdict = SheetVerdict::ShownNotDrawn; return r; }
    }
    for (size_t i = last; i-- > 0;) {
        const auto& op = ops[i];
        if (op.compute || op.transfer || op.out.empty()) continue;
        const auto& o = op.out[0];
        if (!r.sheet) {
            if (!op.blend || op.depth || o.id == shown || o.w != shown_w || o.h != shown_h) break;
            r.sheet = o.id; r.run = 1; r.run_start = i; continue;
        }
        if (o.id == r.sheet && op.blend && !op.depth) { ++r.run; r.run_start = i; continue; }
        break;
    }
    if (!r.sheet) { r.verdict = SheetVerdict::NoRun; return r; }
    for (size_t i = 0; i < n; ++i) {
        const auto& op = ops[i];
        for (const auto& o : op.out)
            if (o.id == r.sheet && !(op.blend && !op.depth)) { ++r.other; if (i > r.run_start) ++r.other_after; }
    }
    {   // The run's start as the live hooks see it: they see draws, not copies or compute passes, and take
        // the copy when an interface-like draw follows a draw that was not one (or is the first in its
        // recording). A copy or compute pass into the sheet right before the run is only missed when the
        // last DRAW into the sheet before it, in the run's own recording, was interface-like too.
        r.edge_visible = true;
        bool unseen_write = false;
        const auto& first = ops[r.run_start];
        for (size_t i = r.run_start; i-- > 0;) {
            const auto& op = ops[i];
            bool writes = false;
            for (const auto& o : op.out) if (o.id == r.sheet) writes = true;
            if (!writes) continue;
            const bool is_draw = !op.compute && !op.transfer && !op.out.empty() && op.out[0].id == r.sheet;
            if (!is_draw) { unseen_write = true; continue; }
            if (op.list != first.list || op.recording != first.recording) break;
            if (unseen_write && op.blend && !op.depth) r.edge_visible = false;
            break;
        }
    }
    if (r.run < min_run) { r.verdict = SheetVerdict::ShortRun; return r; }
    if (r.other) { r.verdict = SheetVerdict::OtherWrites; return r; }
    r.verdict = SheetVerdict::Found;
    return r;
}

// ---- The interface drawn straight onto the shown picture (snapshot variant) ------------------
// Many games draw the scene (or its tone-mapped composite) into the shown picture and then the
// interface on top of it, with no separate sheet. The HUD-free picture is then the shown picture
// itself just before the first interface draw: a copy of it taken right there. Learned from one
// traced frame by shape: walking back from the last write to the shown picture, a run of blended,
// depth-less draws into it (other ops in between that do not write it are passed over), preceded
// by a write to it that is not interface-like (the scene or its composite). The copy point is "the
// k-th draw into the shown picture in that recording" (k = draws into it before the run there), so
// the composite and the first interface draw must be in the same recording of the same list.
// Op: as for LearnSheet, plus uint64_t list, recording.
enum class SnapshotVerdict {
    Found,           // copy point known
    NoShownWrite,    // nothing in the traced frame wrote the shown picture
    ShownNotDrawn,   // the last write to the shown picture is a copy or a compute pass
    NoRun,           // the last write to the shown picture is not an interface-like (blended, depth-less) draw
    ShortRun,        // fewer than `min_run` interface draws
    NoScene,         // no non-interface write to the shown picture before the run: nothing HUD-free to copy
    SplitRecording,  // the scene's write and the first interface draw are in different recordings
};
struct Snapshot {
    SnapshotVerdict verdict = SnapshotVerdict::NoShownWrite;
    uint32_t run = 0;
    size_t first_hud_op = 0;   // index of the first interface draw
    uint32_t draws_before = 0; // draws into the shown picture in that recording before it (the copy point)
    uint64_t list = 0, recording = 0;
    uint32_t run_here = 0;     // of the run, the draws in that recording: the copy can be taken before any of them
};
inline const char* SnapshotWhy(SnapshotVerdict v)
{
    switch (v) {
    case SnapshotVerdict::Found: return "interface drawn on the shown picture: it is copied just before the first interface draw";
    case SnapshotVerdict::NoShownWrite: return "nothing in the traced frame wrote the shown picture";
    case SnapshotVerdict::ShownNotDrawn: return "the shown picture is finished by a copy or compute pass, not by interface draws";
    case SnapshotVerdict::NoRun: return "the shown picture's last write is not an interface-like draw (blended, without depth)";
    case SnapshotVerdict::ShortRun: return "fewer than 4 interface draws on the shown picture";
    case SnapshotVerdict::NoScene: return "nothing but interface-like draws writes the shown picture, so there is no HUD-free point to copy";
    case SnapshotVerdict::SplitRecording: return "the scene and the interface are drawn into the shown picture from different command lists";
    }
    return "unknown";
}
template <class Ops>
Snapshot LearnSnapshot(const Ops& ops, uint64_t shown, uint32_t min_run = 4)
{
    Snapshot r;
    const size_t n = ops.size();
    auto writes_shown = [&](size_t i) { for (const auto& o : ops[i].out) if (o.id == shown) return true; return false; };
    auto hud_like = [&](size_t i) { const auto& op = ops[i]; return !op.compute && !op.transfer && op.blend && !op.depth && !op.out.empty() && op.out[0].id == shown; };
    size_t last = n;
    for (size_t i = n; i-- > 0;) if (writes_shown(i)) { last = i; break; }
    if (last == n) { r.verdict = SnapshotVerdict::NoShownWrite; return r; }
    if (ops[last].compute || ops[last].transfer) { r.verdict = SnapshotVerdict::ShownNotDrawn; return r; }
    if (!hud_like(last)) { r.verdict = SnapshotVerdict::NoRun; return r; }
    size_t first = last, scene = n;
    for (size_t i = last + 1; i-- > 0;) {
        if (!writes_shown(i)) continue;
        if (hud_like(i)) { ++r.run; first = i; continue; }
        scene = i;
        break;
    }
    r.first_hud_op = first;
    if (r.run < min_run) { r.verdict = SnapshotVerdict::ShortRun; return r; }
    if (scene == n) { r.verdict = SnapshotVerdict::NoScene; return r; }
    r.list = ops[first].list;
    r.recording = ops[first].recording;
    if (ops[scene].list != r.list || ops[scene].recording != r.recording) { r.verdict = SnapshotVerdict::SplitRecording; return r; }
    for (size_t i = 0; i < first; ++i) {
        const auto& op = ops[i];
        if (op.list == r.list && op.recording == r.recording && !op.compute && !op.transfer && !op.out.empty() && op.out[0].id == shown) ++r.draws_before;
    }
    for (size_t i = first; i <= last; ++i) if (hud_like(i) && ops[i].list == r.list && ops[i].recording == r.recording) ++r.run_here;
    r.verdict = SnapshotVerdict::Found;
    return r;
}

// Which HUD-free variant a traced frame supports: the separate sheet re-drawn first, else the
// snapshot before the first interface draw, else none (x2 waits with both reasons).
enum class HudVariant { None, SheetRedraw, Snapshot, SheetAfterScene, BeforePass };
inline const char* HudVariantName(HudVariant v)
{
    return v == HudVariant::SheetRedraw ? "hudfree/sheet-redraw: the HUD-free picture by running the game's final draw again (separate HUD sheet)"
         : v == HudVariant::Snapshot    ? "hudfree/snapshot-before-interface: the HUD-free picture copied just before the first interface draw (interface on the shown picture)"
         : v == HudVariant::SheetAfterScene ? "hudfree/sheet-after-scene: the final draw run again without the interface (interface drawn over the scene in one picture)"
         : v == HudVariant::BeforePass ? "hudfree/before-compute-interface: the HUD-free picture copied just before the compute step that lays the interface over the scene"
                                        : "none: HUD not separable, real frames only";
}
// VARIANT: hudfree/sheet-redraw
// VARIANT: hudfree/snapshot-before-interface
// VARIANT: hudfree/sheet-after-scene
// The third shape: the game finishes its scene INTO a screen-size picture, draws the interface over it there, and
// one draw then carries that picture to the shown one. LearnSheet names that picture and refuses it (OtherWrites)
// because the scene is in it too. It still separates: the picture is copied at the START of the interface run
// (whenever an interface-like draw follows a write that is not one, the copy is taken again, so the last copy
// before the final draw is the scene alone), and the final draw is run again with that copy, as sheet-redraw does.
// Refused when something that is not an interface draw writes the picture inside the run (the copy would miss it).
// Whether the run really was an interface is then judged on the picture (CoverJudge below).
inline bool SheetAfterSceneFits(const Sheet& s, uint32_t min_run = 4)
{
    return s.verdict == SheetVerdict::OtherWrites && s.sheet && s.run >= min_run && s.other_after == 0;
}
inline const char* SheetAfterSceneWhy(const Sheet& s, uint32_t min_run = 4)
{
    if (SheetAfterSceneFits(s, min_run)) return "interface drawn over the scene in one picture: it is copied where the interface starts, and the final draw is run again with that copy";
    if (s.verdict != SheetVerdict::OtherWrites) return "no picture that holds both the scene and a closing run of interface draws";
    return "a copy or compute pass writes the picture in the middle of its interface draws";
}
inline bool UsesSheet(HudVariant variant)
{
    return variant == HudVariant::SheetRedraw || variant == HudVariant::SheetAfterScene;
}

template <class Ops>
HudVariant ChooseHudVariant(const Ops& ops, uint64_t shown, uint32_t shown_w, uint32_t shown_h, Sheet* sheet, Snapshot* snap,
                            bool allow_sheet = true)
{
    const Sheet a = LearnSheet(ops, shown, shown_w, shown_h);
    if (sheet) *sheet = a;
    if (allow_sheet && a.verdict == SheetVerdict::Found) return HudVariant::SheetRedraw;
    const Snapshot b = LearnSnapshot(ops, shown);
    if (snap) *snap = b;
    if (b.verdict == SnapshotVerdict::Found) return HudVariant::Snapshot;
    return allow_sheet && SheetAfterSceneFits(a) ? HudVariant::SheetAfterScene : HudVariant::None;
}

// VARIANT: hudfree/carried-by-a-copy
// The picture whose contents are shown: the shown one, or the one a whole copy at the end of the frame brings to it. Games
// that finish their picture elsewhere draw the interface there too, so everything above is asked of that picture.
// Op: as for LearnSheet, plus a container `in` of what it read (uint64_t id, uint32_t w, h, fmt), and uint64_t pso.
template <class Ops>
uint64_t ShownThrough(const Ops& ops, uint64_t shown, uint32_t w, uint32_t h)
{
    for (size_t i = ops.size(); i-- > 0;) {
        bool hit = false;
        for (const auto& o : ops[i].out) if (o.id == shown) hit = true;
        if (!hit) continue;
        if (!ops[i].transfer || ops[i].in.empty()) return shown;
        const auto& from = *ops[i].in.begin();
        return from.id && ((!from.w && !from.h) || (from.w == w && from.h == h)) ? from.id : shown;
    }
    return shown;
}

// VARIANT: hudfree/before-compute-interface
// The shown picture is finished by a compute step. It holds an interface when the step mixes an interface layer (a
// picture only blended, depth-less draws wrote this frame) over another picture of the same size and kind, which is then
// the HUD-free one; or when it writes over a picture that already had contents and reads no other picture of its size (an
// anti-aliasing or sharpening step reads one). The picture judges the rest, before anything is shown with it.
struct ComputePass {
    size_t op = 0;
    uint64_t pso = 0, list = 0, recording = 0;
    uint32_t ordinal = 0;               // dispatches with that pipeline before it in its recording
    std::array<uint64_t, 6> sources{};  // where the HUD-free picture may be; 0: in the written picture itself, just before
    uint32_t count = 0;
};
template <class Ops>
ComputePass LearnComputePass(const Ops& ops, uint64_t target)
{
    ComputePass r;
    size_t last = ops.size();
    for (size_t i = ops.size(); i-- > 0 && last == ops.size();)
        for (const auto& o : ops[i].out) if (o.id == target) last = i;
    if (last == ops.size() || !ops[last].compute || !ops[last].pso) return r;
    const auto& pass = ops[last];
    uint32_t w = 0, h = 0, fmt = 0;
    for (const auto& o : pass.out) if (o.id == target) { w = o.w; h = o.h; fmt = o.fmt; }
    r.op = last; r.pso = pass.pso; r.list = pass.list; r.recording = pass.recording;
    for (size_t i = 0; i < last; ++i) if (ops[i].compute && ops[i].pso == r.pso && ops[i].list == r.list && ops[i].recording == r.recording) ++r.ordinal;
    const auto written = [&](uint64_t id, bool& layer) { // this frame, before the pass; `layer`: by interface-like draws alone
        bool any = false;
        layer = true;
        for (size_t i = 0; i < last; ++i)
            for (const auto& o : ops[i].out) {
                if (o.id != id) continue;
                const bool clear = !ops[i].compute && !ops[i].transfer && !ops[i].pso && !ops[i].blend && !ops[i].depth && ops[i].in.empty();
                if (clear) continue;
                any = true;
                if (ops[i].compute || ops[i].transfer || !ops[i].blend || ops[i].depth) layer = false;
            }
        layer = layer && any;
        return any;
    };
    bool has_layer = false, reads_picture = false;
    for (const auto& i : pass.in) {
        bool layer = false;
        if (!i.id || i.id == target || i.w != w || i.h != h || !written(i.id, layer)) continue;
        reads_picture = true;
        if (layer) { has_layer = true; continue; }
        bool known = false;
        for (uint32_t k = 0; k < r.count; ++k) known = known || r.sources[k] == i.id;
        if (!known && i.fmt == fmt && r.count < r.sources.size()) r.sources[r.count++] = i.id;
    }
    bool layer = false;
    const bool had = written(target, layer);
    if (has_layer) { if (had && !r.count) r.sources[r.count++] = 0; }
    else { r.count = 0; if (!reads_picture && had) r.sources[r.count++] = 0; }
    return r;
}

// VARIANT: hudfree/small-interface
// Everything a traced frame can be asked, in order: the shapes above with a run long enough to be an interface by itself;
// then the same shapes with one to three draws (a crosshair, a line of text), and the compute step. Those are `unsure`:
// the picture is judged first, and nothing is generated with them before (SplitSearch). `allow_unsure` false: the
// picture has refused what was found here not long ago.
struct Interface {
    HudVariant variant = HudVariant::None;
    uint64_t target = 0;
    Sheet sheet;
    Snapshot snap;
    ComputePass pass;
    bool unsure = false;
};
template <class Ops>
Interface FindInterface(const Ops& ops, uint64_t shown, uint32_t shown_w, uint32_t shown_h, bool allow_unsure)
{
    Interface r;
    r.target = ShownThrough(ops, shown, shown_w, shown_h);
    r.variant = ChooseHudVariant(ops, r.target, shown_w, shown_h, &r.sheet, &r.snap, allow_unsure);
    if (r.variant != HudVariant::None || !allow_unsure) return r;
    const Sheet a = LearnSheet(ops, r.target, shown_w, shown_h, 1);
    const Snapshot b = LearnSnapshot(ops, r.target, 1);
    r.unsure = true;
    if (a.verdict == SheetVerdict::Found) { r.variant = HudVariant::SheetRedraw; r.sheet = a; return r; }
    if (b.verdict == SnapshotVerdict::Found) { r.variant = HudVariant::Snapshot; r.snap = b; return r; }
    if (SheetAfterSceneFits(a, 1)) { r.variant = HudVariant::SheetAfterScene; r.sheet = a; return r; }
    r.pass = LearnComputePass(ops, r.target);
    if (r.pass.count) { r.variant = HudVariant::BeforePass; return r; }
    r.unsure = false;
    return r;
}

// The start of an interface run, as the live hooks follow it draw by draw (both APIs): true when this
// interface-like draw into the sheet follows a write that was not one (or is the first seen).
struct RunEdge {
    bool other = true;
    bool Draw(bool interface_like) { const bool edge = interface_like && other; other = !interface_like; return edge; }
    void Other() { other = true; }
    void Reset() { other = true; }
};
constexpr uint32_t kMaxRunCopies = 8; // copies of the sheet in one frame (one recording on DX12); more is not an interface layout

// The judgement on a HUD split. The shape alone cannot tell an interface from a
// closing run of full-screen passes (grain, a fade, a colour pass). The picture can: what is separated as
// "interface" is every pixel where the HUD-free picture differs from the real one, and an interface leaves most of
// the screen alone. When the separated layer covers more than half the screen for `need` judged frames in a row,
// the generated pictures would only repeat the real ones, so the variant is dropped for this game (looked for
// again later: a full-screen map or pause screen ends).
//
// How much of the screen an interface may cover is not the same for every game (2026-12-03, games not seen yet:
// cards, management and map games keep panels over half the screen all the time, and a fixed "half the screen"
// would drop the variant there for good). The Referee measures how much of the screen stays exactly as it was
// while the picture under it changes (core/referee_kind.hpp, the interface number; read from
// core/referee_belief.hpp). That share is real interface by what it does on the screen, so the limit is raised
// to it plus a margin. It is never lowered: without the Referee's number the fixed limit stands. A layer that
// is not an interface (grain, a tint, a colour pass) changes with the picture under it, is not counted by the
// Referee, and is still refused.
inline float CoverLimit(float fixed_limit, float screen_static, float margin = .15f, float most = .90f)
{
    if (!(screen_static >= 0.f)) return fixed_limit; // not measured
    const float explained = screen_static + margin;
    return explained <= fixed_limit ? fixed_limit : explained < most ? explained : most;
}
struct CoverJudge {
    uint32_t over = 0, need = 90;
    uint32_t clean_needed = 0, clean_run = 0;
    // How many leaking measurements in a row a settled copy point is given before another one is looked for. One that has
    // stayed clean for a while is the right one: a leak there is an effect over the whole screen (a hit, a flash, a fade),
    // which no other point separates either, and it passes. Searching at once cost the interface its place for 10 to 30 s.
    static constexpr uint32_t kUnproven = 6, kProven = 360, kNothingBetter = 3600;
    uint32_t patience = kUnproven;
    bool proven = false;
    uint64_t judged = 0, dropped = 0;
    float last_share = 0.f;
    float limit = 0.5f; // CoverLimit(0.5, the Referee's interface share)
    // `interface_px` of `total_px` over the frames judged since the last call. True: drop the variant now.
    bool Feed(uint64_t interface_px, uint64_t total_px, uint32_t frames)
    {
        if (!total_px || !frames) return false;
        last_share = float(double(interface_px) / double(total_px));
        judged += frames;
        if (last_share <= limit) { over = 0; return false; }
        over += frames;
        if (over < need) return false;
        over = 0; ++dropped;
        return true;
    }
    // For a split that is actively used to generate pictures, stop on the first measured leak.
    // No new GPU result leaves the decision intact. Two clean observations clear a transient.
    // `world_remade`: what leaks is a layer that drew the world anew (a blur behind a pause menu, core/see_through.hpp
    // RemakesTheWorld). That is no effect that passes, but a layer drawn before the interface at this copy point: another
    // point is looked for at once, whatever this one has proven. Waiting out a proven point's patience kept the blurred
    // background out of DLSS, shaking with the game's shift, for six to nine seconds (Call of Duty: WWII, 2026-12-29).
    bool RecheckSplit(uint64_t interface_px, uint64_t total_px, uint32_t frames, bool world_remade = false)
    {
        if (!total_px || !frames) return false;
        need = world_remade ? 1 : patience;
        const bool restart = Feed(interface_px, total_px, frames);
        if (last_share > limit) { clean_needed = 2; clean_run = 0; }
        else {
            clean_needed = frames >= clean_needed ? 0 : clean_needed - frames;
            if (clean_run < 24) clean_run += frames;
            if (clean_run >= 24) { proven = true; patience = kProven; }
        }
        return restart;
    }
    void Reset() { over = clean_needed = clean_run = 0; patience = kUnproven; proven = false; }
    // A point that had proven itself in this shape of frame, used again at once: clean observations first, and doubted as
    // early as a new one.
    void StartAgain() { Reset(); clean_needed = 2; }
    // The search found no better point than the proven one (SplitSearch::ReturnToProven): wait there for the effect to pass.
    // `sure`: that point had proven itself; one that was right only once is doubted again sooner.
    void KeepWatching(bool sure = true) { over = clean_run = 0; clean_needed = 2; patience = sure ? kNothingBetter : kProven; proven = sure; }
};

// What the judgement on the picture answers for a frame's generated pictures.
// Leak: the copy point is settled, but more than its limit is separated at the moment; no generated pictures, as with Hold.
constexpr uint32_t kCoverShow = 0, kCoverDropped = 1, kCoverHold = 2, kCoverLeak = 3;

// A pause that was counted in presents alone lasted longer the slower the game ran: 1,800 presents are
// 30 seconds at 60 pictures a second but 45 at 40. The pause now also ends when its time is up, so it is
// never longer than it is at 60 a second. (It can still be shorter at very high rates: the count ends it.)
struct PresentPause {
    uint64_t until_present = 0, until_ms = 0;
    void Set(uint64_t present, uint64_t presents, uint64_t now_ms)
    {
        until_present = present + presents;
        until_ms = now_ms + presents * 1000 / 60;
    }
    void Clear(uint64_t present = 0) { until_present = present; until_ms = 0; }
    bool Over(uint64_t present, uint64_t now_ms) const { return present >= until_present || (until_ms && now_ms >= until_ms); }
};

// A first trace can be only the end of the frame in which FG was enabled.
// Retry the next full frame, then back off on menus or unsupported layouts.
// Never shorten a refusal based on measured leakage. A layout whose lists cannot be used
// is only a missed trace: loading screens often have one, and the play after them does not.
struct HudTraceRetry {
    unsigned misses = 0;
    bool playing = false;
    // An unrecognizable menu should never spend the next scene's retry budget.
    // A barred trace has misses == 0 and must keep its own timer.
    void Observe(bool active, PresentPause& pause) {
        if (active && !playing && misses) { misses = 0; pause.Clear(); }
        playing = active;
    }
    uint32_t Next()
    {
        constexpr uint32_t pauses[] = {1, 3, 8, 20, 60, 180};
        if (misses >= sizeof(pauses) / sizeof(*pauses)) return 600;
        return pauses[misses++];
    }
    void Reset() { misses = 0; }
};

// The game may have made its pictures anew: the shown picture has another size, or the learned interface was not looked at
// for a while. What was learned may name pictures that are gone; then it is learned again after a few pictures without it,
// not after the long wait that is right for a menu or a loading screen (WWII, 2026-12-29: 120 pictures after most level
// switches, the interface softened by DLSS all that time). As long as the old answer still fits, nothing is learned anew.
struct RemadeWatch {
    static constexpr uint32_t kMissing = 3, kTries = 4, kFound = 8;
    static constexpr uint64_t kAwayMs = 250;
    uint32_t w = 0, h = 0, missing = 0, tries = 0, found_run = 0;
    void Unwatched() { tries = kTries; found_run = 0; } // the count goes on: it may be looked at only every other picture just now
    uint64_t seen_ms = 0;
    void Size(uint32_t width, uint32_t height, uint64_t now_ms)
    {
        // Not looked at for a while (DLAA, when nothing asks for the interface): back at the same size, but made anew.
        if (seen_ms && now_ms - seen_ms > kAwayMs) Unwatched();
        seen_ms = now_ms;
        if (width == w && height == h) return;
        if (w) Unwatched();
        w = width; h = height;
    }
    // Once per picture of a learned interface. True: learn it again now.
    bool Missed(bool found)
    {
        // One picture found right after a change can still be the last one of the size before: a few in a row end it.
        if (found) {
            missing = 0;
            if (++found_run >= kFound) tries = 0;
            return false;
        }
        found_run = 0;
        if (!tries || ++missing < kMissing) return false;
        missing = 0; --tries;
        return true;
    }
};

// Frame Generation was switched on and never makes a picture: when to stop waiting and say so. Only play counts
// (menu closed), and only while DLAA delivers the scene, so boot screens, loading and main menus never do. A
// legitimate wait (the game alone is faster than the display, the copy point is being tried out) does not count.
constexpr uint32_t kFailNone = 0;
constexpr uint32_t kFailInterface = 1; // FG-01 the interface is not told apart from the scene
constexpr uint32_t kFailMemory = 2;    // FG-02 its textures could not be made (graphics memory)
constexpr uint32_t kFailRuntime = 3;   // FG-03 the NVIDIA or FSR runtime refused or stopped
constexpr uint32_t kFailUnavailable = 4; // FG-04 not possible here: a missing file, the graphics card, the picture format
constexpr uint32_t kFailOther = 5;     // FG-05 anything else; the log has the reason
struct FailureWatch {
    static constexpr double kLimitMs = 10000.; // the interface search has made about six tries by then
    double waited_ms = 0;
    // Once per present. True: this start has failed.
    bool Observe(bool on, bool play, bool scene, bool generated, bool waiting, double frame_ms)
    {
        if (!on || generated) { waited_ms = 0; return false; }
        if (!play || !scene || waiting || !(frame_ms > 0.)) return false;
        waited_ms += frame_ms < 100. ? frame_ms : 100.; // one long stall is not ten seconds of play
        return waited_ms >= kLimitMs;
    }
};
inline uint32_t FailureCode(bool format_ok, bool available, bool latched, bool textures_ready, bool interface_missing)
{
    if (!format_ok || !available) return kFailUnavailable;
    if (latched) return kFailRuntime;
    if (!textures_ready) return kFailMemory;
    return interface_missing ? kFailInterface : kFailOther;
}

// Only Dynamic adapts to the display. Fixed and the fixed-only backend always
// reset this history, even when switching directly out of a Dynamic pause.
// Only actual real-frame arrivals can establish that the game alone exceeds the
// display ceiling. A time estimate with queue waits subtracted can be much shorter.
// Every pause resets interpolation history, so reject isolated spikes and leave a
// small gap between entering and exiting the pause.
struct DisplayCeiling {
    unsigned above = 0;
    bool Pause(bool generating, bool dynamic, float real_ms, float maximum_hz)
    {
        constexpr unsigned sustained = 8;
        if (!generating || !dynamic || !(real_ms > 0.f && maximum_hz > 0.f) ||
            !(real_ms * maximum_hz < 1000.f)) {
            above = 0;
        } else if (above < sustained) {
            above = real_ms * maximum_hz * 1.02f < 1000.f ? above + 1 : 0;
        }
        return above == sustained;
    }
};

// Where inside the interface run the copy belongs. Games draw more than the HUD in
// that run: full-screen layers first (a vignette, screen dirt, a damage tint), the real interface after them.
// Copying at the run's very start then separates most of the screen as "interface", which Frame Generation must
// hold still: the picture shakes (Call of Duty WWII 0bd0894b, 2026-12-02: 30 draws, 59-61% of the screen).
// The copy may instead be taken after the first `skip` draws of the run, and the picture says which skip is
// right. Check the first few layers, bisect as if coverage falls monotonically, then probe missed points
// if that finds no split. During search, show the game's real picture only.
struct SplitSearch {
    enum class State : uint8_t { Trying, Settled, Failed };
    enum class Step : uint8_t { Hold, Show, Fail };
    State state = State::Trying;
    uint32_t run = 0, lo = 0, hi = 0, skip = 0;
    uint32_t settle = 12, sample = 24;   // judged frames passed over after a change (the counts arrive a few frames late), then averaged
    float limit = 0.25f;
    uint32_t waited = 0, frames = 0, trials = 0;
    double px = 0, total = 0;
    float last_share = 0.f, lowest = 1.f; // of the trials that ended
    // Allow for two near-start probes in addition to bisection, rejection and a remembered point.
    std::array<uint32_t, 37> tested{};
    uint32_t tested_count = 0, scan = 0, extra = 0;
    bool scanning = false;
    static constexpr uint32_t no_copy = UINT32_MAX;
    uint32_t last_verified = no_copy;
    bool retrying_verified = false;
    uint32_t proven = no_copy; // the point left for this search, when it had been clean for a while
    uint32_t remembered = no_copy; // a point that was right once in this shape of frame, however shortly
    uint32_t nearby = 0;
    uint64_t last_measured = 0;
    bool tracking_measurements = false, measurement_gap = false;
    bool holds_permit = false;

    enum class Measurement { Current, Missing, Lost, Resumed };
    Measurement ObserveMeasurement(uint64_t present, bool measured)
    {
        constexpr uint64_t gap_presents = 120;
        if (!tracking_measurements || measured) {
            tracking_measurements = true;
            last_measured = present;
        }
        if (measured && measurement_gap) {
            measurement_gap = false;
            return Measurement::Resumed;
        }
        if (present >= last_measured && present - last_measured >= gap_presents && !measurement_gap) {
            measurement_gap = true;
            waited = frames = 0;
            px = total = 0;
            return Measurement::Lost;
        }
        return measurement_gap ? Measurement::Missing : Measurement::Current;
    }

    // `share_limit`: CoverLimit(0.25, the Referee's interface share). Fixed for the whole search (the halving
    // needs one mark).
    // `right_before`: first_skip was clean for a while in this shape of frame (SplitMemory); a search that finds nothing
    // goes back to it (ReturnToProven).
    void Start(uint32_t run_draws, uint32_t first_skip = 0, float share_limit = 0.25f, bool right_before = false, bool known = false)
    {
        *this = SplitSearch{};
        run = run_draws; hi = run_draws;
        skip = first_skip < run_draws ? first_skip : 0;
        limit = share_limit;
        if (right_before && first_skip < run_draws) proven = first_skip;
        if (known && first_skip < run_draws) remembered = first_skip;
    }
    // The same shape of frame is back (after a level switch: the pictures are new, the frame is not) and its point had
    // proven itself: used from the first picture on, not tried out again. The judgement goes on as at any settled point.
    bool SettleAtProven()
    {
        if (proven >= run || skip != proven) return false;
        state = State::Settled;
        return true;
    }
    // `past_only`: the leak is a layer drawn before the interface at this point (a pause menu's blur), so no point before
    // it can be right: the point verified before is not tried first when it lies there (it cost a pause 0.44 s of a
    // rough menu, test game 2026-12-29). A blur is told from its picture, not from an average, and every measurement is
    // known to be of the point it was taken at, so two of them decide a point; the one before them may still be of a
    // picture recorded ahead (DX12). The draws right behind the blur are tried in turn before the halving: a point behind
    // the menu's own draws would leave those in the picture.
    void RestartAfterLeak(float share_limit, bool was_proven = false, bool past_only = false)
    {
        const uint32_t rejected = skip;
        const bool was_right = state == State::Settled;
        const uint32_t alternative = last_verified;
        Start(run, 0, share_limit);
        last_verified = rejected;
        if (was_proven) proven = rejected;
        if (was_right && rejected < run) remembered = rejected;
        lo = rejected < run ? rejected + 1 : run;
        if (rejected < run) NoteTested(rejected);
        nearby = 2; // extra scene-wide layers often move the boundary by one or two draws
        if (past_only) { settle = 1; sample = 2; nearby = 4; }
        if (alternative < run && alternative != rejected && !(past_only && alternative < rejected)) {
            skip = alternative;
            retrying_verified = true;
        } else if (lo >= run) TryUntested();
        else { skip = lo; --nearby; }
    }
    // A failed search goes back to the point that had been right before it. False when there was none. A search that
    // failed because something covers the whole screen refuted nothing, so there any point that was right once will do.
    bool ReturnToProven()
    {
        const uint32_t back = proven < run ? proven : ScreenCovered() ? remembered : no_copy;
        if (back >= run) return false;
        skip = back;
        state = State::Settled;
        scanning = retrying_verified = false;
        waited = frames = 0; px = total = 0;
        return true;
    }
    bool HasOtherCopy() const { return run > 1; }
    // The search failed with nearly the whole screen separated at every point: something lies over the screen just now
    // (a tint, a fade). That says nothing about the interface, so it is worth looking again soon.
    bool ScreenCovered() const { return state == State::Failed && trials && lowest > .9f; }
    // Remember every probe before the fallback scan so it spends its budget on untested copies.
    // The count is kept inside the list whatever a later change to the search does.
    void NoteTested(uint32_t point)
    {
        if (tested_count < tested.size()) tested[tested_count++] = point;
    }

    Step TryUntested()
    {
        scanning = true;
        constexpr uint32_t max_extra = 12;
        while (scan < run && extra < max_extra) {
            const uint32_t candidate = scan++;
            bool seen = false;
            for (uint32_t i = 0; i < tested_count; ++i) seen |= tested[i] == candidate;
            if (seen) continue;
            skip = candidate;
            ++extra;
            return Step::Hold;
        }
        skip = run;
        state = State::Failed;
        return Step::Fail;
    }
    // One or more judged frames at the current skip. `decided` is set when a trial ended (for the log).
    Step Feed(uint64_t interface_px, uint64_t total_px, uint32_t judged, bool* decided = nullptr, bool fixed_grid = false)
    {
        if (decided) *decided = false;
        if (state == State::Settled) return Step::Show;
        if (state == State::Failed) return Step::Fail;
        if (!scanning && !retrying_verified && lo >= run) return TryUntested();
        if (!total_px || !judged) return Step::Hold;
        if (waited < settle) { waited += judged; return Step::Hold; }
        px += double(interface_px); total += double(total_px); frames += judged;
        // Every live observation tests the same pixel grid. Reject early only if
        // even zero hits in every remaining frame could not save this point.
        // A passing trial still needs all observations, after the full settling period.
        if (frames < sample && !(fixed_grid && judged == 1 && total == double(frames) * double(total_px) &&
            float(px / (double(sample) * double(total_px))) > limit)) return Step::Hold;
        last_share = float(px / total);
        if (last_share < lowest) lowest = last_share;
        ++trials;
        if (decided) *decided = true;
        waited = frames = 0; px = total = 0;
        if (retrying_verified) {
            retrying_verified = false;
            if (last_share <= limit) {
                state = State::Settled;
                return Step::Show;
            }
            // The alternate's previous win does not justify a monotonic bound in this layout.
            NoteTested(skip);
            return TryUntested();
        }
        if (scanning) {
            if (last_share > limit) return TryUntested();
            state = State::Settled;
            return Step::Show;
        }
        NoteTested(skip);
        if (last_share > limit) lo = skip + 1; else hi = skip;
        if (lo >= hi) {
            skip = lo;
            if (skip >= run) return TryUntested();
            state = State::Settled;
            return Step::Show;
        }
        // A single full-screen pass often precedes the HUD. Try its far side immediately.
        // On a miss, preserve the original midpoint path so isolated splits well into a
        // long run are still visited. Only probe near the start again if that midpoint passed.
        const bool from_start = tested[0] == 0 && last_verified == no_copy;
        if (nearby && last_share > limit && lo < hi) { skip = lo; --nearby; }
        else if (from_start && trials == 1) skip = 1;
        else if (from_start && trials == 2) skip = 1 + (hi - 1) / 2;
        else if (from_start && trials == 3 && lo == 2 && hi > 3) skip = 3;
        else skip = lo + (hi - lo) / 2;
        return Step::Hold;
    }
};
// The copy points found so far, by the length of the interface run: play, a pause menu and a map have runs of their own,
// and coming back to one starts at its own point, whatever was found in between.
struct SplitMemory {
    struct Point { uint32_t run = 0, skip = 0; bool proven = false; };
    std::array<Point, 4> points{}; // newest first
    const Point* Find(uint32_t run) const
    {
        const Point* best = nullptr;
        uint32_t off = 5; // a few draws come and go with what the interface shows
        for (const Point& p : points) {
            const uint32_t d = p.run > run ? p.run - run : run - p.run;
            if (p.run && p.skip < run && d < off) { best = &p; off = d; }
        }
        return best;
    }
    // `proven`: it has been clean for a while (CoverJudge::proven), which stays with the point.
    void Note(uint32_t run, uint32_t skip, bool proven)
    {
        if (!run || skip >= run) return;
        if (points[0].run == run && points[0].skip == skip) { points[0].proven |= proven; return; }
        size_t at = points.size() - 1; // the oldest makes room
        for (size_t i = 0; i < points.size(); ++i) if (points[i].run == run) {
            proven |= points[i].skip == skip && points[i].proven;
            at = i; break;
        }
        for (; at; --at) points[at] = points[at - 1];
        points[0] = {run, skip, proven};
    }
};
// VARIANT: hud/point-after-a-blur. A layer that drew the world anew (a pause menu's blur) moves the copy point past it, so
// that DLSS gets the blurred scene and the menu over it stays sharp. That point is the pause's, not play's: in play it can
// leave an interface draw that comes before it in DLSS's picture. While at it, the interface it separates is watched; when
// that falls to under half of what it was once settled (the menu over the blur has gone), the point used in play is taken
// again. If the blur is still there, the next measurement finds it at once and the search comes back here.
struct PointAfterBlur {
    bool active = false;
    uint32_t play = 0, after = 0, low = 0;
    float settled_share = -1.f;
    // A search because of such a layer starts from `from`: the first one keeps the point of play.
    void Searching(uint32_t from) { if (!active) play = from; active = true; after = UINT32_MAX; settled_share = -1.f; low = 0; }
    // The search ended at `point`.
    void Settled(uint32_t point) { if (!active) return; if (point <= play) { active = false; return; } after = point; settled_share = -1.f; low = 0; }
    // The point the last pause settled on, to be used again at once when the blur is back at play's point `from` (and
    // checked while in use, as any settled point): only the first pause then waits for a search.
    uint32_t known = UINT32_MAX;
    uint32_t Again(uint32_t from) const { return !active && known != UINT32_MAX && known > from ? known : UINT32_MAX; }
    // A clean measurement at `point` with `share` of the screen separated, measured at that point (never a share kept from
    // before the search: with it the menu's share was never noted and play's point never came back). True: go back now.
    bool Back(uint32_t point, float share)
    {
        if (!active || point != after) return false;
        if (settled_share < 0.f) { settled_share = share; return false; }
        if (!(share < .5f * settled_share)) { low = 0; return false; }
        if (++low < 2) return false;
        active = false;
        known = after;
        return true;
    }
    void Reset() { *this = PointAfterBlur{}; }
};

// The copy inside a streak of interface-like draws: before the draw whose index in the streak equals `skip`.
struct StreakCopy {
    uint32_t seen = 0;
    void Begin() { seen = 0; }
    bool Draw(uint32_t skip) { return seen++ == skip; }
};

// ---- The end of the frame in words (log) -----------------------------------------------------
// When no variant fits, the log must show the shape that did not fit, or the next variant is a
// guess. ShapeSheet: every write to the candidate sheet, sorted by kind and by where it falls
// against the run of interface-like draws that ends before the final draw. ShapeTail: the last
// `count` operations that write a picture, oldest first, one token each:
//   D draw, C copy, K compute; target S = the shown picture, T = the sheet, else its size;
//   b1 blended, z1 depth test on.   e.g.  "D T b1 z0"
template <class Ops>
int ShapeSheet(const Ops& ops, const Sheet& s, uint64_t shown, char* out, size_t cap)
{
    if (!s.sheet) return std::snprintf(out, cap, "no candidate sheet (final_op=%zu of %zu)", s.final_op, ops.size());
    size_t run_start = s.final_op;
    {
        uint32_t left = s.run;
        for (size_t i = s.final_op; i-- > 0 && left;) {
            const auto& op = ops[i];
            if (op.compute || op.transfer || op.out.empty() || op.out[0].id != s.sheet) continue;
            run_start = i; --left;
        }
    }
    uint32_t hud = 0, opaque = 0, depth = 0, copies = 0, computes = 0, extra = 0, switches = 0, after = 0, w = 0, h = 0;
    size_t first = ops.size(), last_other = ops.size();
    bool previous_other = true;
    for (size_t i = 0; i < ops.size(); ++i) {
        const auto& op = ops[i];
        bool writes = false, first_out = false;
        for (size_t k = 0; k < op.out.size(); ++k) if (op.out[k].id == s.sheet) { writes = true; first_out = k == 0; if (op.out[k].w) { w = op.out[k].w; h = op.out[k].h; } }
        if (!writes) continue;
        if (first == ops.size()) first = i;
        const bool interface_like = !op.compute && !op.transfer && first_out && op.blend && !op.depth;
        if (interface_like) { ++hud; if (previous_other) ++switches; }
        else {
            if (op.transfer) ++copies; else if (op.compute) ++computes; else if (!first_out) ++extra; else if (op.depth) ++depth; else ++opaque;
            last_other = i;
            if (i > run_start) ++after;
        }
        previous_other = !interface_like;
    }
    bool final_reads_only = true; // the final draw's first output is the shown picture
    if (s.final_op < ops.size() && (ops[s.final_op].out.empty() || ops[s.final_op].out[0].id != shown)) final_reads_only = false;
    return std::snprintf(out, cap,
        "sheet=%ux%u writes{interface_like=%u opaque_draws=%u depth_draws=%u copies=%u computes=%u as_second_target=%u} order{first=%zu last_other=%zu run_start=%zu run=%u final=%zu ops=%zu} "
        "other_after_run_start=%u interface_runs=%u final{blend=%d depth=%d to_shown=%d}",
        w, h, hud, opaque, depth, copies, computes, extra, first, last_other == ops.size() ? size_t(0) : last_other, run_start, s.run, s.final_op, ops.size(),
        after, switches, s.final_op < ops.size() ? int(ops[s.final_op].blend) : -1, s.final_op < ops.size() ? int(ops[s.final_op].depth) : -1, int(final_reads_only));
}
template <class Ops>
int ShapeTail(const Ops& ops, uint64_t shown, uint64_t sheet, size_t count, char* out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    size_t start = ops.size(), seen = 0;
    for (size_t i = ops.size(); i-- > 0 && seen < count;) if (!ops[i].out.empty()) { start = i; ++seen; }
    int n = 0;
    for (size_t i = start; i < ops.size() && n >= 0 && size_t(n) + 24 < cap; ++i) {
        const auto& op = ops[i];
        if (op.out.empty()) continue;
        const auto& o = op.out[0];
        const char kind = op.transfer ? 'C' : op.compute ? 'K' : 'D';
        if (o.id == shown) n += std::snprintf(out + n, cap - size_t(n), "%c S b%d z%d | ", kind, int(op.blend), int(op.depth));
        else if (sheet && o.id == sheet) n += std::snprintf(out + n, cap - size_t(n), "%c T b%d z%d | ", kind, int(op.blend), int(op.depth));
        else n += std::snprintf(out + n, cap - size_t(n), "%c %ux%u b%d z%d | ", kind, o.w, o.h, int(op.blend), int(op.depth));
    }
    return n;
}

// ---- The sheet's state at the final draw -----------------------------------------------------
// To swap the sheet's contents just before the game's final draw, the exact state the game left
// it in is needed (a wrong barrier state is a device removal, never a guess). The proof used:
// the sheet was the bound render target at its first HUD draw (the copy is taken there) and is
// read by the final draw. When both happen in the SAME recording of the same command list, the
// game must have changed its state inside that recording between the two, and with legacy
// barriers the state after the last change inside a list is the state the GPU sees at that point,
// whatever other lists do or in which order they were recorded. So only states recorded in this
// recording count: the last whole-resource transition, the last transition naming subresource 0,
// and the independent per-list barrier tracker. Every source that knows must agree.
enum class Lookup : uint8_t { Known, Absent, Unavailable };
struct StateSource {
    Lookup lookup = Lookup::Unavailable;
    uint32_t state = 0;
};
struct SheetStateInputs {
    bool same_recording_as_copy = false; // the pre-HUD copy (sheet as render target) was taken in this recording
    StateSource whole, sub0, tracker;
};
struct SheetState {
    bool known = false;
    uint32_t state = 0;
    const char* source = "";
    const char* why = "";
};
constexpr uint32_t kRenderTarget = 0x4; // D3D12_RESOURCE_STATE_RENDER_TARGET
inline SheetState ResolveSheetState(const SheetStateInputs& in)
{
    SheetState r;
    if (!in.same_recording_as_copy) {
        r.why = "the HUD is drawn in another command list (or recording) than the final draw, so the sheet's state there cannot be proven";
        return r;
    }
    const StateSource* sources[3] = {&in.whole, &in.sub0, &in.tracker};
    const char* names[3] = {"whole-resource transition", "subresource-0 transition", "barrier tracker"};
    int first = -1;
    for (int i = 0; i < 3; ++i) {
        if (sources[i]->lookup != Lookup::Known) continue;
        if (first < 0) { first = i; continue; }
        if (sources[i]->state != sources[first]->state) {
            r.why = "two records of the game's barriers disagree about the HUD sheet's state";
            return r;
        }
    }
    if (first < 0) {
        const bool all_absent = in.whole.lookup == Lookup::Absent && in.sub0.lookup == Lookup::Absent && in.tracker.lookup == Lookup::Absent;
        r.why = all_absent ? "no change of the HUD sheet's state was seen in this list although it was drawn into and is now read (a barrier method that is not observed)"
                           : "this list's record of barriers is incomplete, so the HUD sheet's state is not known";
        return r;
    }
    const uint32_t s = sources[first]->state;
    if (s == 0) { r.why = "the HUD sheet was put in the COMMON state, whose real state after use cannot be known"; return r; }
    if (s & kRenderTarget) { r.why = "the HUD sheet is still a render target at the final draw (not a state it can be read in)"; return r; }
    r.known = true;
    r.state = s;
    r.source = names[first];
    return r;
}

// ---- The HUD mask (CPU reference of the GPU paste) -------------------------------------------
// A pixel belongs to the newer real frame's HUD when, in display terms, any channel of the real
// frame differs from its HUD-free picture by more than 4/255. The mask is grown by one pixel (3x3).
// Exactly the offline T2 rule. "Display terms" depend on how the picture stores its values (the
// mode numbers are na::color::ShaderMode's):
//   2 linear (FP16, scRGB scale): clipped at 0, to the power 1/2.2, clipped at 1 (as proven);
//   0 SDR (8-bit or 10-bit, already display-encoded): the stored value, clipped to 0..1;
//   1 PQ (HDR10): decoded to linear on the same scale as mode 2 (1.0 = 80 nits), then as mode 2.
constexpr uint32_t kPictureSdr = 0, kPicturePq = 1, kPictureLinear = 2;
// PQ (SMPTE ST 2084) code value 0..1 to linear light with 1.0 = 80 nits (the scRGB scale).
inline float PqToLinear80(float e)
{
    constexpr float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    e = e < 0.f ? 0.f : (e > 1.f ? 1.f : e);
    const float p = std::pow(e, 1.f / m2);
    const float num = p - c1 > 0.f ? p - c1 : 0.f;
    return std::pow(num / (c2 - c3 * p), 1.f / m1) * 125.f; // 10000 / 80
}
inline float DisplayValue(float linear)
{
    if (!(linear > 0.f)) return 0.f;
    const float v = std::pow(linear, 1.f / 2.2f);
    return v > 1.f ? 1.f : v;
}
inline float DisplayValue(float stored, uint32_t mode)
{
    if (mode == kPictureSdr) return !(stored > 0.f) ? 0.f : (stored > 1.f ? 1.f : stored);
    if (mode == kPicturePq) return DisplayValue(PqToLinear80(stored));
    return DisplayValue(stored);
}
constexpr float kHudThreshold = 4.f / 255.f;
// rgb: three floats a pixel, rows of w. True where the real frame's HUD is (before growing).
inline bool HudPixel(const float* real_rgb, const float* hudfree_rgb, uint32_t mode = kPictureLinear)
{
    for (int c = 0; c < 3; ++c)
        if (std::fabs(DisplayValue(real_rgb[c], mode) - DisplayValue(hudfree_rgb[c], mode)) > kHudThreshold) return true;
    return false;
}
// out = generated, with every pixel within one pixel (3x3) of a HUD pixel replaced by the real frame.
inline void PasteHud(const float* real, const float* hudfree, float* generated, uint32_t w, uint32_t h,
                     uint32_t mode = kPictureLinear)
{
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            bool hud = false;
            for (int dy = -1; dy <= 1 && !hud; ++dy)
                for (int dx = -1; dx <= 1 && !hud; ++dx) {
                    const int64_t sx = int64_t(x) + dx, sy = int64_t(y) + dy;
                    if (sx < 0 || sy < 0 || sx >= int64_t(w) || sy >= int64_t(h)) continue;
                    const size_t i = (size_t(sy) * w + size_t(sx)) * 3;
                    hud = HudPixel(real + i, hudfree + i, mode);
                }
            if (hud) {
                const size_t i = (size_t(y) * w + x) * 3;
                for (int c = 0; c < 3; ++c) generated[i + c] = real[i + c];
            }
        }
}
// Variant fg/real-picture-keeps-its-slot. With generated pictures the real picture of a frame is shown late on
// purpose: after the generation time and after its generated pictures (delay = avail + frame * count/(count+1)).
// A frame whose generated pictures are skipped (runtime veto, a held resume, HUD search, a missing picture)
// used to show its real picture at once: about half a frame early, and the next frame's generated picture
// then came a whole frame plus the generation time later (at 30 real fps: 16.7, 16.7, 11.6, 38, 16.7 ms).
// The real picture now keeps the slot it had: one skipped frame leaves real pictures evenly spaced. Over a
// longer stop (menu, Frame Generation paused or switched off) the delay eases away so no latency is kept:
// held whole for the first 120 ms without generated pictures, then it falls to a fifth in about a quarter of
// a second, in steps too small to see, and ends.
struct RealSlot {
    float delay_ms = 0.f;   // how late the last real picture was shown after its arrival
    float stopped_ms = 0.f; // how long frames have come without generated pictures
    // count: generated pictures this frame will show. avail_ms: smoothed generation time. Returns the delay
    // from the frame's arrival to the first picture of this frame (generated when count > 0, else the real one).
    float Anchor(uint32_t count, float frame_ms, float avail_ms, bool hold) {
        if (!(frame_ms > 0.f)) frame_ms = 16.7f;
        if (count) {
            delay_ms = avail_ms + frame_ms * float(count) / float(count + 1);
            stopped_ms = 0.f;
            return avail_ms;
        }
        if (!hold) { delay_ms = 0.f; return 0.f; }
        stopped_ms += frame_ms;
        if (stopped_ms > 120.f) delay_ms *= std::exp(-frame_ms / 150.f);
        if (delay_ms > frame_ms * 1.5f) delay_ms = frame_ms * 1.5f; // the frame rate rose since the delay was set
        if (delay_ms < 0.25f) delay_ms = 0.f;
        return delay_ms;
    }
};
// Frame Generation's pictures can lie outside the card although Windows says there is room (Sniper Elite Resistance,
// 2027-01-02): a whole-picture copy then took 4 to 7 ms instead of 0.1 and the game fell to 13 real pictures a second until
// Frame Generation was switched off and on. Making them again is what helped. Asked for seldom: a copy must crawl for
// kInARow pictures, the next time is a minute later at the earliest, one that did not help is the last, and never more
// than kMost in a run.
struct OffCard {
    static constexpr uint32_t kInARow = 30, kMost = 3;
    static constexpr uint64_t kApartMs = 60000;
    static constexpr float kLeastMs = 1.f, kCrawlBytesPerMs = 16e6f; // 16 GB a second; a card's own memory is ten times as fast
    uint32_t slow = 0, asked = 0;
    uint64_t asked_at = 0;
    bool helped = true;
    static bool Crawls(float copy_ms, uint64_t bytes) { return copy_ms >= kLeastMs && float(bytes) < kCrawlBytesPerMs * copy_ms; }
    // One measured copy. True: make the pictures again now.
    bool See(float copy_ms, uint64_t bytes, uint64_t now_ms)
    {
        if (!Crawls(copy_ms, bytes)) { slow = 0; helped = true; return false; }
        if (++slow < kInARow || !helped || asked >= kMost || (asked && now_ms - asked_at < kApartMs)) return false;
        slow = 0;
        ++asked;
        asked_at = now_ms;
        helped = false; // until a copy is quick again
        return true;
    }
};
} // namespace na::fglive
