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
// and keeps up, or it does not): NvidiaCannot() settles AMD for the rest of the launch, and
// for the next ones too when the card can never have it or the engine keeps stopping (KeepsStopping). Steps 3 and 4 are this ladder's:
// one window of pairs measured by NVIDIA gives its cost and how often its motion fails the check against
// the pictures; an extraordinary cost asks for one window of AMD to compare. At most two changes of engine
// for one picture (to AMD for the trial and back), each logged with its reason; after that none for that
// picture. The marks are first numbers, written to the log with every verdict.
//
// A verdict belongs to the picture it was measured on (DLAA, or one level). The same run that gave the
// marks their values showed why: AMD's search won on the opening screens at DLAA and then cost two to four
// milliseconds at a level. So the ladder keeps one verdict for each picture, a picture with none starts
// from NVIDIA's engine again, and the two-changes limit is per picture. What an earlier launch settled is
// handed in with the picture (Play), and it stays.
//
// The trial is a picture question before it is a cost question. The same frames through both engines
// (replay of 2026-12-24, three captures of a shooter beside its camera, DLSS behind each): NVIDIA's motion
// failed the check against the pictures on 17, 17 and 59% of the judged picture, AMD's search on 28, 27
// and 65%, and a fine pattern on the held weapon came out smeared with AMD's search only. So:
//   - AMD's search stays for cost only when it is clearly cheaper AND its motion fails the check no more
//     often than NVIDIA's did (fail_worse). A cheaper engine that measures the picture worse is not kept.
//   - Step 4 no longer hands the game to AMD's search unseen. A fast turn fails most of the picture with
//     either engine (59 against 65% above), so "NVIDIA's motion fails too often" is a reason to TRY AMD's
//     search, and it stays only when its motion fails clearly less often than NVIDIA's did.
// The two windows hold different play, so the comparison is a guard against a clearly worse engine, not
// a measurement of a small difference.
//
// Portable (no API, no game named): the hosts feed it per-pair numbers and apply its answer.
#include <cstdint>

namespace na::referee {

class FlowLadder {
public:
    enum class Engine : uint8_t { Nvidia, Amd };
    enum class Phase : uint8_t { Watching, AmdTrial, Settled };
    // How a picture's verdict was reached; also what an earlier launch hands in for a picture.
    // NvidiaOrdinary: no trial was needed, its cost was ordinary and its motion agreed with the pictures.
    // NvidiaTried: kept after a trial against AMD's search. Amd: AMD's search won a trial.
    enum class Verdict : uint8_t { None, NvidiaOrdinary, NvidiaTried, Amd };
    static constexpr uint32_t kPictures = 8; // DLAA and the levels (the host's 1 + level); 0 = not told
    struct Marks {
        // The tester's WWII run of 2026-12-10 (build 154ab8da): with 0.10 and 1 ms the ladder called 2.35 ms on the
        // opening screens extraordinary and settled AMD, which then cost 2.1 to 4.1 ms at a level. A fifth of
        // the frame and two milliseconds: an ordinary engine cost at 60 to 80 fps is not extraordinary.
        double cost_share = 0.20;   // NVIDIA's cost is extraordinary above this share of the frame ...
        double cost_floor_ms = 2.0; // ... and above this many ms: under that nothing is extraordinary
        double amd_cheaper = 0.15;  // after the trial AMD stays when it costs at least this much less
        double fail_share = 0.25;   // a pair is distorted when more than this share of its judged picture fails
        double fail_pairs = 0.5;    // NVIDIA distorts the picture when more than this share of moving pairs is distorted
        // A first number, both ways: after a trial for cost AMD's search stays only when the share of the
        // judged picture whose motion fails the check, averaged over its window, is at most this much above
        // NVIDIA's; after a trial for a distorted picture only when it is at least this much below.
        double fail_worse = 0.05;
        double same_speed = 1.5;    // the frame times of the two windows may differ by this factor at most
        // A "pair" here is one reading of the flow's counters (the host reads every tenth of a second): about 4 s
        // of moving play per window, at any frame rate.
        uint32_t warm_pairs = 10;   // moving readings left out at the start of each window (set-up, first frames)
        uint32_t window_pairs = 40;
    };
    // One completed pair: the motion's GPU cost with the engine that measured it (for NVIDIA: its encode
    // and engine plus the rest of the motion stage), the frame's time, the share of the judged picture
    // whose motion failed the check against the pictures, and whether anything moved.
    // `picture`: which picture was measured (its level; 0 = not told). A window holds one picture only, and
    // only pairs of the picture being played (Play) count: the two costs are compared like for like.
    // `camera`: the check was the one made behind a camera (residuals the picture refused) and not the one made without
    // (vectors the picture contradicted). The two shares are different measures: a window holds one kind only.
    // `plain_share`: how much of the judged picture was too plain to tell (told in the log, decides nothing).
    struct Pair { double motion_ms = 0, frame_ms = 0, fail_share = 0; bool moving = false; uint32_t picture = 0; bool camera = false; double plain_share = 0; };
    // nvidia_fail / amd_fail: the mean share of the judged picture whose motion failed the check, per window; _plain: too plain to tell.
    struct Told { double nvidia_ms = 0, nvidia_share = 0, amd_ms = 0, distorted = 0; uint32_t changes = 0; double nvidia_fail = 0, amd_fail = 0, nvidia_plain = 0, amd_plain = 0; };

    // VARIANT: referee/plain-is-not-failing (2027-01-02)
    // One reading behind a camera, from the acceptance check's pixel counts (compute_flow.hpp Stats::sum: accepted, invalid,
    // small, cost, offscreen, image, flicker) and how many of `image` were plain spots: there the pictures spoke neither
    // for the measured motion nor against it. Those used to count as failures, and as movement: 8 to 20 % of four saved
    // recordings with either engine, and on a black picture all that NVIDIA's engine hands on, where AMD's search hands on
    // nothing. So a black loading screen (a shooter, 2026-12-31: every pixel "failed" for 1.9 s) settled AMD's search.
    // Now a plain spot is no failure and no movement: a picture with nothing in it says nothing about an engine.
    // kMoved, in the same replay (2027-01-02): a black or grey picture 0 %, the two nearly still recordings 5.8 and 6.0 %.
    static constexpr double kMoved = 0.02;
    static Pair BehindCamera(const double (&c)[7], double plain)
    {
        Pair p;
        p.camera = true;
        const double judged = c[0] + c[1] + c[2] + c[3] + c[5] + c[6];
        if (!(judged > 0)) return p;
        const double against = c[3] + c[5] - plain;
        p.fail_share = (c[1] + against) / judged;
        p.moving = (c[0] + against) / judged > kMoved;
        p.plain_share = plain / judged;
        return p;
    }

    FlowLadder() = default;
    explicit FlowLadder(const Marks& m) : m_(m) {}

    const Marks& Rules() const { return m_; }
    Phase Now() const { return phase_; }
    bool Settled() const { return phase_ == Phase::Settled; }
    // The engine that measures now (while watching or settled on NVIDIA: NVIDIA).
    Engine Running() const { return running_; }
    const char* Reason() const { return reason_; }
    const Told& Numbers() const { return told_; }
    // The picture being played, and how a picture's verdict was reached in this launch (None: not yet).
    uint32_t Picture() const { return picture_; }
    Verdict VerdictFor(uint32_t picture) const { return picture < kPictures ? verdict_[picture] : Verdict::None; }
    bool Cannot() const { return cannot_; }

    // What earlier launches say about an engine that can run here but stopped: `stopped` launches in which it gave up
    // (stopped answering, could not keep up, a part of it could not be made), `worked` launches in which it measured for
    // a good while. One bad launch says nothing about this game: the next one starts on NVIDIA's engine again. An
    // engine that keeps stopping here is not tried for ever: AMD from the start, and it stays.
    static bool KeepsStopping(uint32_t stopped, uint32_t worked) { return stopped >= 3 && uint64_t(stopped) * 2 > worked; }
    // Steps 1 and 2: NVIDIA's engine cannot run on this card, cannot take this game's pictures, or could not
    // keep up once it ran. AMD, for the rest of this launch. Returns true when the engine changes.
    bool NvidiaCannot(const char* why)
    {
        const bool change = running_ != Engine::Amd;
        cannot_ = true; // on every picture
        if (change) ++told_.changes;
        running_ = Engine::Amd; phase_ = Phase::Settled; reason_ = why ? why : "NVIDIA's engine cannot run here";
        return change;
    }
    // The picture played now, and what an earlier launch of this install settled for it (None: nothing).
    // A picture judged in this launch keeps its verdict; an earlier launch's verdict is taken as it is;
    // any other picture is watched on NVIDIA's engine from the start. An unfinished window or trial of
    // the picture left is dropped (it starts again when that picture comes back).
    // Returns true when the picture changed: the caller applies Running() and logs Reason().
    bool Play(uint32_t picture, Verdict earlier = Verdict::None)
    {
        if (picture >= kPictures) picture = 0;
        if (cannot_ || (playing_ && picture == picture_)) return false;
        const Engine before = running_;
        playing_ = true; picture_ = picture; restart();
        const bool here = verdict_[picture] != Verdict::None;
        if (!here) verdict_[picture] = earlier;
        if (verdict_[picture] != Verdict::None) {
            const bool amd = verdict_[picture] == Verdict::Amd;
            running_ = amd ? Engine::Amd : Engine::Nvidia; phase_ = Phase::Settled;
            reason_ = here ? (amd ? "this picture's verdict in this launch: AMD's search" : "this picture's verdict in this launch: NVIDIA's engine")
                           : (amd ? "remembered from an earlier launch for this picture: AMD's search"
                                  : "remembered from an earlier launch for this picture: NVIDIA's engine");
        } else {
            running_ = Engine::Nvidia; phase_ = Phase::Watching;
            reason_ = "no verdict for this picture yet: watching NVIDIA's engine, cost and agreement with the pictures";
        }
        if (running_ != before) ++told_.changes;
        return true;
    }

    // Steps 3 and 4: one completed pair measured by the running engine. Returns true when the engine to run
    // changes (the caller switches it and logs Reason()).
    bool Observe(const Pair& p)
    {
        if (cannot_ || !playing_ || p.picture != picture_) return false; // Play() names the picture first
        if (phase_ == Phase::Settled || !p.moving || !(p.frame_ms > 0) || !(p.motion_ms >= 0)) return false;
        // VARIANT: referee/one-kind-of-check (2026-12-27)
        // The camera was found or lost between NVIDIA's window and AMD's: the two shares compared then were different
        // measures, and the outcome was remembered for this game for good. NVIDIA's window starts again with the other
        // kind; AMD's waits for its own kind to come back, and when it does not, the trial says nothing: NVIDIA's engine
        // goes on, for this launch only.
        if (p.camera != camera_) {
            if (phase_ == Phase::Watching) { restart(); camera_ = p.camera; }
            else {
                if (++foreign_ < m_.window_pairs) return false;
                running_ = Engine::Nvidia; phase_ = Phase::Settled; ++told_.changes;
                reason_ = "the camera came or went during AMD's window: nothing to compare, NVIDIA's engine goes on and nothing is remembered";
                return true;
            }
        }
        if (warm_ < m_.warm_pairs) { ++warm_; return false; }
        ms_ += p.motion_ms; frame_ += p.frame_ms; fail_ += p.fail_share; plain_ += p.plain_share; ++n_;
        if (p.fail_share > m_.fail_share) ++bad_;
        if (n_ < m_.window_pairs) return false;
        const double ms = ms_ / n_, frame = frame_ / n_, fail = fail_ / n_;
        if (phase_ == Phase::Watching) {
            nvidia_frame_ = frame;
            told_.nvidia_ms = ms; told_.nvidia_share = ms / frame; told_.nvidia_fail = fail; told_.nvidia_plain = plain_ / n_;
            told_.amd_ms = 0; told_.amd_fail = 0; told_.amd_plain = 0;
            told_.distorted = double(bad_) / double(n_);
            const bool extraordinary = told_.nvidia_share > m_.cost_share && ms > m_.cost_floor_ms;
            const bool distorted = told_.distorted > m_.fail_pairs;
            if (extraordinary || distorted) { // steps 3 and 4: one window of AMD to compare, on the same picture
                phase_ = Phase::AmdTrial; running_ = Engine::Amd; ++told_.changes;
                reason_ = extraordinary ? "NVIDIA's engine costs an extraordinary share of the frame: AMD's search is tried for one window"
                                        : "NVIDIA's motion failed the check against the pictures on too many moving pairs: AMD's search is tried for one window";
                restart();
                return true;
            }
            settle(Engine::Nvidia, Verdict::NvidiaOrdinary, "NVIDIA's engine: its cost is ordinary and its motion agrees with the pictures; it stays");
            return false;
        }
        told_.amd_ms = ms; told_.amd_fail = fail; told_.amd_plain = plain_ / n_; // the trial
        // VARIANT: referee/one-speed-of-card (2026-12-28)
        // A card that crawls (its memory just filled, another program drawing) makes every step two to three times as long.
        // Windows from a fast and a crawling stretch say nothing about the engines, and the verdict is remembered for good.
        if (frame > nvidia_frame_ * m_.same_speed || nvidia_frame_ > frame * m_.same_speed) {
            running_ = Engine::Nvidia; phase_ = Phase::Settled; ++told_.changes;
            reason_ = "the game ran at another speed during AMD's window: nothing to compare, NVIDIA's engine goes on and nothing is remembered";
            return true;
        }
        const bool cheaper = ms <= told_.nvidia_ms * (1.0 - m_.amd_cheaper);
        const bool distorted = told_.distorted > m_.fail_pairs; // on what NVIDIA's window showed
        if (fail <= told_.nvidia_fail - m_.fail_worse && (distorted || cheaper)) {
            settle(Engine::Amd, Verdict::Amd, distorted
                ? "NVIDIA's motion failed the picture check too often and AMD's search failed it clearly less: AMD stays"
                : "AMD's search costs clearly less than NVIDIA's engine and its motion agrees with the pictures better: AMD stays");
            return false;
        }
        if (cheaper && !distorted && fail <= told_.nvidia_fail + m_.fail_worse) {
            settle(Engine::Amd, Verdict::Amd, "AMD's search costs clearly less than NVIDIA's engine and its motion agrees with the pictures as often: AMD stays");
            return false;
        }
        // Back to NVIDIA: AMD's search measures the picture no better (or worse), or it is no cheaper.
        settle(Engine::Nvidia, Verdict::NvidiaTried,
            distorted ? "AMD's search failed the check against the pictures about as often as NVIDIA's engine or more: NVIDIA's engine, and it stays"
            : cheaper ? "AMD's search costs less, but its motion failed the check against the pictures more often than NVIDIA's: NVIDIA's engine, and it stays"
                      : "AMD's search costs about as much or more: NVIDIA's engine, and it stays");
        return true;
    }

private:
    void settle(Engine e, Verdict how, const char* why)
    {
        if (running_ != e) ++told_.changes;
        running_ = e; phase_ = Phase::Settled; reason_ = why;
        verdict_[picture_] = how; // picture_ < kPictures (Play)
    }
    void restart() { warm_ = 0; n_ = 0; bad_ = 0; foreign_ = 0; ms_ = frame_ = fail_ = plain_ = 0; }

    Marks m_{};
    Phase phase_ = Phase::Watching;
    Engine running_ = Engine::Nvidia;
    const char* reason_ = "watching NVIDIA's engine: cost and agreement with the pictures";
    uint32_t warm_ = 0, n_ = 0, bad_ = 0, foreign_ = 0, picture_ = 0;
    double ms_ = 0, frame_ = 0, fail_ = 0, plain_ = 0, nvidia_frame_ = 0;
    bool playing_ = false, cannot_ = false, camera_ = false; // camera_: the kind of check this window holds
    Verdict verdict_[kPictures]{};
    Told told_{};
};

} // namespace na::referee
