#pragma once
// Object motion (draw replay) decides for itself when it runs (the tester 2026-11-28: no menu entry; "shut
// it off when either optical flow is enough, or framerate drops to 51").
// One step a second, from three numbers with no game in them:
//   - the frames the game drew in that second;
//   - the share of the picture where optical flow could not say how things move (in percent);
//   - the draws replay currently knows as moving by themselves (core/replay_movers.hpp).
// Rules:
//   - replay starts only when flow leaves enough of the picture unmeasured for a few seconds in a row
//     and the frame rate has room;
//   - it stops when flow measures nearly all of the picture for a few seconds (flow is enough);
//   - it stops when the frame rate is at or under the floor for two seconds. After that it rests, and
//     each such stop makes the rest longer, so a scene replay cannot afford is not tried over and over;
//   - it stops when replay itself has found nothing moving by itself for ten seconds (a still scene under
//     a moving camera is already described by the screen's motion), and looks again after a minute.
//     Each such stop in a row doubles that wait (up to the longest rest), so a scene whose flow is short
//     but where nothing moves by itself (fog, water) is not switched on and off once a minute for ever.
//     The wait returns to a minute as soon as replay finds something moving by itself;
//   - a second without a flow measurement counts as "flow is not enough" (there is nothing else to
//     describe things that move by themselves);
//   - while the card's memory is short (core/memory_pressure.hpp) replay stops and does not start: its
//     buffers are released by the routes a few seconds after it stops. When memory is enough again the
//     picture is looked at afresh;
//   - while DLAA is not running on a scene (menus, loading) replay has nothing to feed: it is off and nothing
//     is decided, so such a time is not taken for a scene without movement and followed by a long rest.
#include <cstdint>

namespace na::replay_governor {

enum class Why : uint32_t {
    Starting,   // nothing decided yet, or looking again after a rest
    FlowShort,  // on: optical flow leaves too much of the picture unmeasured
    FlowEnough, // off: optical flow measures nearly all of the picture
    FpsLow,     // off: the frame rate fell to the floor while replay ran (stays the reason through the rest)
    NothingMoves, // off: replay found nothing moving by itself
    NoRoom,     // off: flow is short, but the frame rate is too near the floor to start
    SparseInterface, // off: this mostly flat interface has no fresh motion measurement
    ScoutInconclusive, // off: the interface scout got neither a flow nor a mover measurement
    MemoryShort, // off: the graphics card's memory is short; replay's buffers are released
    NothingCompared, // off: not one of the game's draws could be replayed and compared (the gates in its log line say why)
    NoScene,    // off: DLAA is not running on a scene replay could feed
};

inline const char* Name(Why w)
{
    switch (w) {
    case Why::FlowShort: return "optical flow leaves too much of the picture unmeasured";
    case Why::FlowEnough: return "optical flow is enough";
    case Why::FpsLow: return "frame rate at or under the floor";
    case Why::NothingMoves: return "nothing on screen moves by itself";
    case Why::NoRoom: return "frame rate too near the floor to start";
    case Why::SparseInterface: return "waiting for motion evidence on a mostly flat interface";
    case Why::ScoutInconclusive: return "flat-interface scout received no motion evidence";
    case Why::MemoryShort: return "graphics memory is short: replay's buffers are released";
    case Why::NothingCompared: return "none of the game's draws could be compared, so nothing is known about movement";
    case Why::NoScene: return "DLAA is not running on a scene it can follow";
    default: return "starting";
    }
}

struct Params {
    uint32_t fps_floor = 51;      // at or under this for `fps_seconds` while on: stop
    uint32_t fps_room = 56;       // at least this to start
    uint32_t fps_seconds = 2;
    uint32_t short_pct = 8;       // unmeasured share that calls for replay
    uint32_t enough_pct = 4;      // unmeasured share at or under which flow is enough
    uint32_t short_seconds = 3;
    uint32_t enough_seconds = 5;
    uint32_t first_rest = 30;     // seconds off after a frame-rate stop
    uint32_t longest_rest = 480;
    uint32_t still_seconds = 10;  // on with no mover for this long: stop
    uint32_t still_rest = 60;     // and look again after this
};

// For `movers`: replay ran, but nothing it replayed was seen and compared in that second.
constexpr int64_t kNothingCompared = -2;

class Governor {
public:
    explicit Governor(const Params& p = {}) : p_(p) {}
    // One second. `unmeasured_pct` < 0: no flow measurement in that second. `movers` < 0: not known.
    // `able`: DLAA is running where replay could feed it.
    // Returns true when the
    // decision or its reason changed (the caller logs it).
    bool Step(uint32_t fps, int32_t unmeasured_pct, int64_t movers = -1, bool sparse_interface = false, bool memory_short = false, bool able = true)
    {
        const bool was_on = on_;
        const Why was = why_;
        if (memory_short || !able) {
            on_ = false; why_ = memory_short ? Why::MemoryShort : Why::NoScene;
            if (rest_left_) --rest_left_;
            short_run_ = enough_run_ = low_run_ = still_run_ = quiet_run_ = 0;
            return on_ != was_on || why_ != was;
        }
        if (why_ == Why::MemoryShort || why_ == Why::NoScene) why_ = Why::Starting; // memory is enough or the scene is back: looked at afresh
        const uint32_t share = unmeasured_pct < 0 ? 100u : uint32_t(unmeasured_pct);
        // A blank panel often produces no flow receipts at all. Allow a
        // bounded scout for moving sprites even if the panel never changes.
        const bool quiet = sparse_interface && unmeasured_pct < 0;
        quiet_run_ = quiet ? (quiet_run_ < 15 ? quiet_run_ + 1 : 15) : 0;
        short_run_ = share >= p_.short_pct ? short_run_ + 1 : 0;
        enough_run_ = share <= p_.enough_pct ? enough_run_ + 1 : 0;
        if (on_) {
            low_run_ = fps <= p_.fps_floor ? low_run_ + 1 : 0;
            const bool unmeasured_scout = quiet && movers < 0;
            still_run_ = movers == 0 || movers == kNothingCompared || unmeasured_scout ? still_run_ + 1 : 0;
            compared_ = compared_ || movers >= 0;
            if (movers > 0) still_rest_ = 0; // something moves by itself here: the next still stop waits the first wait again
            if (low_run_ >= p_.fps_seconds) {
                on_ = false; why_ = Why::FpsLow;
                rest_left_ = rest_ ? rest_ : p_.first_rest;
                rest_ = rest_left_ * 2 > p_.longest_rest ? p_.longest_rest : rest_left_ * 2;
                low_run_ = 0; short_run_ = 0; ++fps_stops_;
            } else if (enough_run_ >= p_.enough_seconds) {
                on_ = false; why_ = Why::FlowEnough; low_run_ = 0;
                rest_ = 0; // replay ran without costing the floor: the next frame-rate stop rests the first rest again
            } else if (still_run_ >= p_.still_seconds) {
                on_ = false; why_ = unmeasured_scout ? Why::ScoutInconclusive : compared_ ? Why::NothingMoves : Why::NothingCompared;
                low_run_ = 0;
                rest_left_ = still_rest_ ? still_rest_ : p_.still_rest;
                still_rest_ = rest_left_ * 2 > p_.longest_rest ? p_.longest_rest : rest_left_ * 2;
                ++still_stops_;
            }
            if (!on_) still_run_ = 0;
        } else if (rest_left_) {
            if (!--rest_left_) { short_run_ = quiet_run_ = 0; why_ = Why::Starting; } // the picture is looked at afresh after the rest
        } else if (short_run_ >= p_.short_seconds) {
            if (quiet && quiet_run_ < 15) why_ = Why::SparseInterface;
            else if (fps >= p_.fps_room) { on_ = true; why_ = Why::FlowShort; low_run_ = 0; enough_run_ = 0; compared_ = false; }
            else why_ = Why::NoRoom;
        } else if (enough_run_ >= p_.enough_seconds) {
            why_ = Why::FlowEnough;
        }
        return on_ != was_on || why_ != was;
    }
    bool On() const { return on_; }
    void BreakSequence() { short_run_ = enough_run_ = low_run_ = still_run_ = quiet_run_ = 0; }
    Why Reason() const { return why_; }
    uint32_t RestLeft() const { return rest_left_; }
    uint32_t NextRest() const { return rest_ ? rest_ : p_.first_rest; }
    uint32_t FpsStops() const { return fps_stops_; }
    uint32_t StillStops() const { return still_stops_; }
    uint32_t NextStillRest() const { return still_rest_ ? still_rest_ : p_.still_rest; }

private:
    Params p_;
    uint32_t quiet_run_ = 0;
    bool on_ = false, compared_ = false; // compared_: since it was switched on
    Why why_ = Why::Starting;
    uint32_t short_run_ = 0, enough_run_ = 0, low_run_ = 0, still_run_ = 0, rest_left_ = 0, rest_ = 0, fps_stops_ = 0;
    uint32_t still_rest_ = 0, still_stops_ = 0;
};

// DX11 may present through DX12. Count time on the active game presenter.
class FrameClock {
public:
    enum class Sample { Skip, Baseline, Second };
    Sample Frame(bool native, uint64_t now, uint32_t& fps) {
        if (!native && native_ && now - last_native_ < 2000) return Sample::Skip;
        if (native) last_native_ = now;
        if (!started_ || native != native_ || now - last_ > 3000) {
            started_ = true;
            native_ = native;
            frames_ = 0;
            start_ = last_ = now;
            return Sample::Baseline;
        }
        last_ = now;
        ++frames_;
        const uint64_t elapsed = now - start_;
        if (elapsed < 1000) return Sample::Skip;
        fps = uint32_t((uint64_t(frames_) * 1000 + elapsed / 2) / elapsed);
        start_ = now;
        frames_ = 0;
        return Sample::Second;
    }
private:
    uint64_t last_native_ = 0, start_ = 0, last_ = 0;
    uint32_t frames_ = 0;
    bool native_ = false, started_ = false;
};

} // namespace na::replay_governor
