#pragma once
// Which optical flow engine measures a game: one decision, made once per game install and remembered.
//
// The tester, 2026-12-10 2:39 PM PT: "First, what GPU does the user use? Can NVIDIA's flow work on it? ...
// Second, does the game itself operate in a way that NVIDIA's flow can work with? ... When NVIDIA's flow
// runs does it use extraordinary amounts of compute? If no proceed to next question. If yes, perform
// trial of AMD's flow, if less compute than NVIDIA's- stay with AMD. If equal (within a reasonable level)
// or more fallback to NVIDIA and stay there. Does NVIDIA's flow show a distorted picture (error rate must
// be significantly high)? If no, stay with NVIDIA for this game. Remembered per game install."
// And 4:21 AM PT the same day: the two engines never run together or take turns.
//
// Steps 1 and 2 are answered by the engine itself (it starts on this card and takes this game's pictures,
// and keeps up, or it does not): NvidiaCannot() settles AMD for good. Steps 3 and 4 are this ladder's:
// one window of pairs measured by NVIDIA gives its cost and how often its motion fails the check against
// the pictures; an extraordinary cost asks for one window of AMD to compare. At most two changes of engine
// in a game's whole first session (to AMD for the trial and back), each logged with its reason; after
// that none. The marks are first numbers, written to the log with every verdict.
//
// Portable (no API, no game named): the hosts feed it per-pair numbers and apply its answer.
#include <cstdint>

namespace na::referee {

class FlowLadder {
public:
    enum class Engine : uint8_t { Nvidia, Amd };
    enum class Phase : uint8_t { Watching, AmdTrial, Settled };
    struct Marks {
        // The tester's WWII run of 2026-12-10 (build 154ab8da): with 0.10 and 1 ms the ladder called 2.35 ms on the
        // opening screens extraordinary and settled AMD, which then cost 2.1 to 4.1 ms at a level. A fifth of
        // the frame and two milliseconds: an ordinary engine cost at 60 to 80 fps is not extraordinary.
        double cost_share = 0.20;   // NVIDIA's cost is extraordinary above this share of the frame ...
        double cost_floor_ms = 2.0; // ... and above this many ms: under that nothing is extraordinary
        double amd_cheaper = 0.15;  // after the trial AMD stays when it costs at least this much less
        double fail_share = 0.25;   // a pair is distorted when more than this share of its judged picture fails
        double fail_pairs = 0.5;    // NVIDIA distorts the picture when more than this share of moving pairs is distorted
        // A "pair" here is one reading of the flow's counters (the host reads every sixth frame): about 4 s
        // of moving play at 60 fps per window.
        uint32_t warm_pairs = 10;   // moving readings left out at the start of each window (set-up, first frames)
        uint32_t window_pairs = 40;
    };
    // One completed pair: the motion's GPU cost with the engine that measured it (for NVIDIA: its encode
    // and engine plus the rest of the motion stage), the frame's time, the share of the judged picture
    // whose motion failed the check against the pictures, and whether anything moved.
    // `picture`: which picture was measured (its size and level; 0 = not told). A window holds one picture
    // only, and the AMD trial counts only pairs of the picture NVIDIA's window was measured on: the two costs
    // are compared like for like (the same run compared DLAA's opening screens with a level's play).
    struct Pair { double motion_ms = 0, frame_ms = 0, fail_share = 0; bool moving = false; uint32_t picture = 0; };
    struct Told { double nvidia_ms = 0, nvidia_share = 0, amd_ms = 0, distorted = 0; uint32_t changes = 0; };

    FlowLadder() = default;
    explicit FlowLadder(const Marks& m) : m_(m) {}

    const Marks& Rules() const { return m_; }
    Phase Now() const { return phase_; }
    bool Settled() const { return phase_ == Phase::Settled; }
    // The engine that measures now (while watching or settled on NVIDIA: NVIDIA).
    Engine Running() const { return running_; }
    const char* Reason() const { return reason_; }
    const Told& Numbers() const { return told_; }

    // Steps 1 and 2: NVIDIA's engine cannot run on this card, cannot take this game's pictures, or could not
    // keep up once it ran. AMD, for good. Returns true when the engine changes.
    bool NvidiaCannot(const char* why)
    {
        const bool change = running_ != Engine::Amd;
        settle(Engine::Amd, why ? why : "NVIDIA's engine cannot run here");
        return change;
    }
    // A verdict an earlier launch of this install settled on.
    void Remembered(Engine e)
    {
        settle(e, e == Engine::Nvidia ? "remembered from an earlier launch: NVIDIA's engine" : "remembered from an earlier launch: AMD's search");
        told_.changes = 0;
    }

    // Steps 3 and 4: one completed pair measured by the running engine. Returns true when the engine to run
    // changes (the caller switches it and logs Reason()).
    bool Observe(const Pair& p)
    {
        if (phase_ == Phase::Settled || !p.moving || !(p.frame_ms > 0) || !(p.motion_ms >= 0)) return false;
        if (phase_ == Phase::AmdTrial) { if (p.picture != nvidia_picture_) return false; } // another picture: not comparable
        else if (p.picture != picture_) { restart(); picture_ = p.picture; }               // a new picture: the window starts again
        if (warm_ < m_.warm_pairs) { ++warm_; return false; }
        ms_ += p.motion_ms; frame_ += p.frame_ms; ++n_;
        if (p.fail_share > m_.fail_share) ++bad_;
        if (n_ < m_.window_pairs) return false;
        const double ms = ms_ / n_, frame = frame_ / n_;
        if (phase_ == Phase::Watching) {
            told_.nvidia_ms = ms; told_.nvidia_share = ms / frame;
            told_.distorted = double(bad_) / double(n_);
            const bool extraordinary = told_.nvidia_share > m_.cost_share && ms > m_.cost_floor_ms;
            if (extraordinary) { // step 3: one window of AMD to compare, on the same picture
                nvidia_picture_ = picture_;
                phase_ = Phase::AmdTrial; running_ = Engine::Amd; ++told_.changes;
                reason_ = "NVIDIA's engine costs an extraordinary share of the frame: AMD's search is tried for one window";
                restart();
                return true;
            }
            return after_cost();
        }
        told_.amd_ms = ms; // the trial
        if (ms <= told_.nvidia_ms * (1.0 - m_.amd_cheaper)) {
            settle(Engine::Amd, "AMD's search costs clearly less than NVIDIA's engine: AMD stays");
            return false;
        }
        // About equal or more: back to NVIDIA, and step 4 on what NVIDIA's window showed.
        const bool distorted = told_.distorted > m_.fail_pairs;
        if (distorted) { settle(Engine::Amd, "AMD's search costs about as much, but NVIDIA's motion failed the picture check too often: AMD stays"); return false; }
        settle(Engine::Nvidia, "AMD's search costs about as much or more: NVIDIA's engine, and it stays");
        return true;
    }

private:
    bool after_cost()
    {
        if (told_.distorted > m_.fail_pairs) { // step 4
            settle(Engine::Amd, "NVIDIA's motion failed the check against the pictures on too many moving pairs: AMD's search, and it stays");
            return true;
        }
        settle(Engine::Nvidia, "NVIDIA's engine: its cost is ordinary and its motion agrees with the pictures; it stays");
        return false;
    }
    void settle(Engine e, const char* why)
    {
        if (running_ != e) ++told_.changes;
        running_ = e; phase_ = Phase::Settled; reason_ = why;
    }
    void restart() { warm_ = 0; n_ = 0; bad_ = 0; ms_ = frame_ = 0; }

    Marks m_{};
    Phase phase_ = Phase::Watching;
    Engine running_ = Engine::Nvidia;
    const char* reason_ = "watching NVIDIA's engine: cost and agreement with the pictures";
    uint32_t warm_ = 0, n_ = 0, bad_ = 0, picture_ = 0, nvidia_picture_ = 0;
    double ms_ = 0, frame_ = 0;
    Told told_{};
};

} // namespace na::referee
