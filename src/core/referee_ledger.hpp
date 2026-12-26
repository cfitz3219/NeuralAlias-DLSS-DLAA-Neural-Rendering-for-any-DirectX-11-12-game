#pragma once
// The Referee's ledger: one clock and one record of every automatic change to the picture.
//
// Every decider that changes what is drawn by itself (the judges inside the Referee and the ones
// outside it) tells this one place two things about its control, as states and not as events:
// the value in force now, and whether it is in the middle of an experiment. The ledger turns those
// states into counts on one clock: how often each control changed, how often it changed again
// within the calm time, how many experiments ran at once and which pairs, and how often a control
// changed while another decider's experiment was running (the stretch that decider then misreads).
//
// It watches only. Nothing asks it for leave and it changes nothing; the counts are the evidence the
// later rule "one experiment at a time" is built on and measured against.
//
// Units: milliseconds for time, accepted real presentations for frames. Not thread-safe; the host
// wraps it in one lock.
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace na::referee {

enum class Control : uint8_t {
    JitterAmount,   // how far the scene is jittered (jitter trial)
    StillMeshMove,  // still meshes moved with the jitter or left (dropout watch, jitter move)
    Overlays,       // overlays jittered or left
    CoverageMove,   // which classes of draw are moved
    WorldRoute,     // world drawn small, held, or the Fold
    DepthCopy,      // the un-jittered copy of depth for the game's own reads
    HudSplit,       // where the interface is separated
    ObjectReplay,   // object motion by replay on or off
    GameMotion,     // which motion source is used
    FrameGen,       // generated frames shown or held back
    StageRecovery,  // which repair tool the placement's stage recovery is trying
    StartRetry,     // DLSS start: running, or down and waiting for the next try
    Anisotropic,    // automatic anisotropic filtering reports
    RecoveryInputRecipe, RecoveryReconstructionRecipe, RecoveryCompositionRecipe,
    SceneTraits, FlowJitterConvention, FinalJitterConvention,
    GameTaa,        // DLAA in or over the place of the game's own temporal anti-aliasing (core/temporal_aa_referee.hpp)
    Count
};
constexpr unsigned kControls = unsigned(Control::Count);
constexpr unsigned kLanes = 3; // 0 = DirectX 11, 1 = DirectX 12, 2 = code both share that does not know which
constexpr unsigned kLaneShared = 2;
inline const char* LaneName(unsigned lane) { return lane == 0 ? ".dx11" : lane == 1 ? ".dx12" : ".shared"; }
constexpr unsigned kSlots = kControls * kLanes;

inline const char* ControlName(Control c)
{
    static const char* const names[kControls] = {"jitter_amount", "still_mesh_move", "overlays", "coverage_move", "world_route",
                                                 "depth_copy", "hud_split", "object_replay", "game_motion", "frame_gen",
                                                 "stage_recovery", "start_retry", "anisotropic", "recovery_input_recipe",
                                                 "recovery_reconstruction_recipe", "recovery_composition_recipe",
                                                 "scene_traits", "flow_jitter_convention", "final_jitter_convention",
                                                 "game_taa"};
    return unsigned(c) < kControls ? names[unsigned(c)] : "?";
}

constexpr unsigned Urgency(Control control)
{
    switch (control) {
    case Control::Overlays:
    case Control::StillMeshMove:
    case Control::GameTaa:
    case Control::StageRecovery: return 3;
    case Control::WorldRoute:
    case Control::DepthCopy:
    case Control::HudSplit:
    case Control::FrameGen:
    case Control::StartRetry: return 2;
    case Control::Anisotropic: return 0;
    default: return 1;
    }
}

struct TrialPermission {
    bool (*claim)(Control, unsigned) = nullptr;
    Control control = Control::Count;
    unsigned lane = 0;
    uint64_t (*retained)(Control, unsigned, uint64_t) = nullptr;

    bool Begin() const { return !claim || claim(control, lane); }
    uint64_t Restore(uint64_t fallback) const { return retained ? retained(control, lane, fallback) : fallback; }
};

class Ledger {
public:
    static constexpr uint64_t kCalmMs = 10000;    // two changes of one control closer than this count as "rapid"
    static constexpr uint64_t kSummaryMs = 10000; // a summary line at most this often, and only when something happened

    struct Counts {
        uint32_t changes = 0;      // the value in force changed
        uint32_t rapid = 0;        // ... less than kCalmMs after its previous change
        uint32_t during_other = 0; // ... while another control's experiment was running
        uint32_t trials = 0;       // experiments begun
        uint32_t refused = 0;      // requests its decider turned down (reported, nothing changed)
        uint64_t trial_ms = 0;     // time spent in experiments
    };

    // One accepted real presentation.
    void Tick(uint64_t now_ms)
    {
        ++frames_;
        now_ = now_ms;
    }

    // The state of one control now. `value` is whatever is in force (compared for change only),
    // `experimenting` whether its decider is in the middle of a trial of it.
    void State(Control c, unsigned lane, uint64_t value, bool experimenting, uint64_t now_ms, bool take_back = false)
    {
        if (unsigned(c) >= kControls || lane >= kLanes) return;
        const unsigned i = unsigned(c) * kLanes + lane;
        Slot& s = slots_[i];
        if (!s.seen) {
            s.seen = true;
            s.value = value;
        } else if (s.value != value) {
            s.value = value;
            ++s.n.changes;
            if (!take_back && s.changed_at && now_ms - s.changed_at < kCalmMs) ++s.n.rapid;
            if (OtherLive(i)) ++s.n.during_other;
            s.changed_at = now_ms ? now_ms : 1;
            dirty_ = true;
        }
        if (experimenting != s.live) {
            if (experimenting) {
                for (unsigned j = 0; j < kSlots; ++j)
                    if (j != i && slots_[j].live) {
                        ++overlaps_;
                        ++pair_[i < j ? i : j][i < j ? j : i];
                    }
                s.live = true;
                s.began_at = now_ms;
                ++s.n.trials;
                unsigned live = 0;
                for (const Slot& t : slots_) live += t.live ? 1u : 0u;
                if (live > most_live_) most_live_ = live;
            } else {
                s.live = false;
                s.n.trial_ms += now_ms - s.began_at;
            }
            dirty_ = true;
        }
    }

    void NewUserSetting(Control control, unsigned lane)
    {
        if (unsigned(control) < kControls && lane < kLanes)
            slots_[unsigned(control) * kLanes + lane].changed_at = 0;
    }

    // A request the decider itself turned down: nothing changed, but it wanted to.
    void Refused(Control c, unsigned lane)
    {
        if (unsigned(c) >= kControls || lane >= kLanes) return;
        ++slots_[unsigned(c) * kLanes + lane].n.refused;
        dirty_ = true;
    }

    // True at most once per kSummaryMs, and only when something was recorded since the last one.
    bool SummaryDue(uint64_t now_ms)
    {
        if (!dirty_ || (summary_at_ && now_ms - summary_at_ < kSummaryMs)) return false;
        summary_at_ = now_ms ? now_ms : 1;
        dirty_ = false;
        return true;
    }

    // Totals since the start, one block per control that did anything.
    size_t Format(char* out, size_t size) const
    {
        if (!out || !size) return 0;
        size_t at = 0;
        out[0] = 0;
        auto add = [&](const char* fmt, auto... a) {
            char part[256];
            const int n = std::snprintf(part, sizeof part, fmt, a...);
            if (n <= 0) return;
            size_t len = size_t(n) < sizeof part ? size_t(n) : sizeof part - 1;
            if (len > size - 1 - at) len = size - 1 - at;
            for (size_t k = 0; k < len; ++k) out[at + k] = part[k];
            at += len;
            out[at] = 0;
        };
        add("frames=%llu experiments_at_once_most=%u overlaps=%u", static_cast<unsigned long long>(frames_), most_live_, overlaps_);
        for (unsigned i = 0; i < kSlots; ++i)
            for (unsigned j = i + 1; j < kSlots; ++j)
                if (pair_[i][j])
                    add(" overlap{%s%s+%s%s=%u}", ControlName(Control(i / kLanes)), LaneName(i % kLanes),
                        ControlName(Control(j / kLanes)), LaneName(j % kLanes), pair_[i][j]);
        for (unsigned i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[i];
            if (!s.seen && !s.n.refused) continue;
            add(" %s%s{changes=%u rapid=%u during_other=%u trials=%u trial_ms=%llu refused=%u live=%d}", ControlName(Control(i / kLanes)),
                LaneName(i % kLanes), s.n.changes, s.n.rapid, s.n.during_other, s.n.trials,
                static_cast<unsigned long long>(s.n.trial_ms + (s.live && now_ > s.began_at ? now_ - s.began_at : 0)), s.n.refused,
                s.live ? 1 : 0);
        }
        return at;
    }

    const Counts& Of(Control c, unsigned lane) const { return slots_[unsigned(c) * kLanes + lane].n; }
    uint32_t Overlaps() const { return overlaps_; }
    uint32_t Overlap(Control a, unsigned la, Control b, unsigned lb) const
    {
        const unsigned i = unsigned(a) * kLanes + la, j = unsigned(b) * kLanes + lb;
        return pair_[i < j ? i : j][i < j ? j : i];
    }
    uint32_t MostAtOnce() const { return most_live_; }
    uint64_t Frames() const { return frames_; }

private:
    struct Slot {
        bool seen = false, live = false;
        uint64_t value = 0, changed_at = 0, began_at = 0;
        Counts n;
    };
    bool OtherLive(unsigned i) const
    {
        for (unsigned j = 0; j < kSlots; ++j)
            if (j != i && slots_[j].live) return true;
        return false;
    }
    Slot slots_[kSlots];
    uint32_t pair_[kSlots][kSlots] = {};
    uint32_t overlaps_ = 0, most_live_ = 0;
    uint64_t frames_ = 0, now_ = 0, summary_at_ = 0;
    bool dirty_ = false;
};

} // namespace na::referee
