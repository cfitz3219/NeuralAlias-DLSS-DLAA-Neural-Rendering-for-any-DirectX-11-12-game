#pragma once
// The world drawn small, decided once per level and kept (both APIs: native11/provider.cpp, scale/auto_scene.cpp).
//
// VARIANT: world/all-or-nothing
// A frame is either the world drawn small from its first world draw to its last, or not drawn small at all.
// Before, a few full-size draws between the small ones were tolerated (six breaks, eight returns to the
// full-size pictures a frame): what they drew was carried into the small pictures by a nearest-pixel shrink,
// and a frame whose full-size picture was the newer one at the end was shrunk whole into DLSS's input. Those
// frames were half one picture and half the other, and DLSS showed it as sway. Now a frame counts as clean
// only when nothing of the world was drawn at full size once its world run had started (WorldFrameMix below).
// While the route is live at a level, the first frame that mixes ends the route at that level for the rest
// of the run: the level stays on the shaders method (the Fold) and the reason is logged and remembered. A
// frame held at full size as a whole (the small pictures not ready, the reader not proven) is not a mix: it
// shows the Fold for that frame and nothing is shrunk.
//
// VARIANT: world/speed-trial
// The first time a level qualifies (clean rehearsal, Referee Steady) with nothing remembered about it, the two
// ways are timed against each other once: blocks of 120 frames, small, Fold, small, Fold, the first 10 frames
// of each block left out (the change of method settles in them). The world drawn small is kept only when the
// median frame interval of its blocks is at least 5 % lower than the Fold's; otherwise the level stays on the
// Fold. Either verdict is remembered for this game (diag/referee_recovery.hpp, memory::NoteWorldVerdict).
//
// Pure logic, no graphics calls.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace na::referee {

// What one frame of the world did that the all-or-nothing rule looks at. Filled by the caller from its own
// count of the frame's world draws.
struct WorldFrameMix {
    uint32_t mixing_holds = 0; // world draws held at full size for a mixing reason after the world run had started
    uint32_t breaks = 0;       // times a held draw followed a draw that went (or would go) small
    // Times the full-size pictures were brought up to date in the middle of the frame (a draw reading depth for soft
    // particles, deferred lighting reading its own depth, a copy for refraction). Logged only: a restore by itself
    // leaves the small pictures whole, and the draws after it still go small. It only spoils the picture when
    // full-size drawing follows it, and that is counted as a held draw or a late seed.
    uint32_t restores = 0;
    uint32_t late_seeds = 0;   // times full-size content was shrunk into the small pictures after the first small draw
    bool delivery_seed = false; // at hand-over the full-size picture was newer: it was shrunk whole into DLSS's input
    const char* hold_name = nullptr; // the mixing reason seen most, for the log
    uint32_t world_draws = 0;  // all world draws of the frame
    // Mixed when more than a few world draws, and more than 1 in 20, had to stay full size. The sway seen in a game
    // came from most of the world drawn full size and shrunk (WWII: 4,600 of 5,000). A handful of full-size draws,
    // late writes after the world (a mid-frame restore and a shrink at hand-over give back exactly the small
    // pixels; only what was drawn full size in between changes) or breaks between runs are logged, not mixing.
    static constexpr uint32_t kFewDraws = 8, kShareDivisor = 20;
    bool Mixed() const { return mixing_holds > kFewDraws && mixing_holds > world_draws / kShareDivisor; }
    // One line, plain words: why this frame was not all small.
    void Describe(char* out, size_t size) const
    {
        if (!size) return;
        if (mixing_holds)
            std::snprintf(out, size, "%u world draw(s) had to stay full size (%s) between the small ones", unsigned(mixing_holds), hold_name ? hold_name : "?");
        else if (late_seeds)
            std::snprintf(out, size, "full-size drawing was shrunk into the small pictures %u time(s) after the first small draw", unsigned(late_seeds));
        else if (delivery_seed)
            std::snprintf(out, size, "the full-size picture was newer than the small one at hand-over and was shrunk whole into DLSS's input");
        else if (breaks)
            std::snprintf(out, size, "the world's draws broke off %u time(s) for full-size draws", unsigned(breaks));
        else std::snprintf(out, size, "nothing mixed");
    }
};

// One level's timing trial: small and Fold blocks, A B A B.
class WorldSpeedTrial {
public:
    static constexpr uint32_t kBlocks = 4, kBlockFrames = 120, kSettleFrames = 10;
    // Drawn small is kept unless it is clearly SLOWER than the Fold (more than kTie): it runs whatever limits the
    // game (processor or graphics card); only a level where it costs more frame time than the Fold is left to the Fold
    // (Cort's rule: Quality never costs more than DLAA). kGain is only how much faster counts as a gain in the log.
    static constexpr float kGain = 0.05f;
    static constexpr uint32_t kSamples = (kBlocks / 2) * (kBlockFrames - kSettleFrames);

    void Start() { *this = {}; running_ = true; }
    // The route stopped being live for a while (a look at a new reader, a wait on the Fold): the block in progress
    // starts again from its first frame, with its settle frames, and the samples already taken are kept.
    void Pause() { in_block_ = 0; }
    void Stop() { running_ = false; }
    bool Running() const { return running_; }
    bool Done() const { return done_; }
    // How the coming frame is to be shown while the trial runs: true = the world drawn small, false = the Fold.
    bool SmallNow() const { return (block_ & 1u) == 0; }
    uint32_t Block() const { return block_; }
    uint32_t InBlock() const { return in_block_; }
    // One frame of the current block ended. `interval_ms`: present to present on the presenting thread
    // (0 or less: not measured, the frame still counts toward the block).
    void Frame(double interval_ms)
    {
        if (!running_) return;
        if (in_block_ >= kSettleFrames && interval_ms > 0.0) {
            auto& side = SmallNow() ? small_ : fold_;
            uint32_t& count = SmallNow() ? small_n_ : fold_n_;
            if (count < side.size()) side[count++] = float(interval_ms);
        }
        if (++in_block_ < kBlockFrames) return;
        in_block_ = 0;
        if (++block_ < kBlocks) return;
        running_ = false;
        done_ = true;
        small_median_ = Median(small_, small_n_);
        fold_median_ = Median(fold_, fold_n_);
    }
    double SmallMedian() const { return small_median_; }
    double FoldMedian() const { return fold_median_; }
    uint32_t SmallSamples() const { return small_n_; }
    uint32_t FoldSamples() const { return fold_n_; }
    // The two methods took the same time (within kTie): the game's pace is set by something else (the processor,
    // a frame cap, V-Sync). Drawn small is kept and remembered like any other keep.
    static constexpr float kTie = 0.02f;
    bool Tied() const
    {
        if (!done_ || small_median_ <= 0.0 || fold_median_ <= 0.0) return false;
        const double d = small_median_ - fold_median_;
        return (d < 0 ? -d : d) <= fold_median_ * double(kTie);
    }
    // The verdict once Done(): keep the world drawn small only when it is clearly faster.
    bool KeepSmall() const
    {
        return done_ && small_median_ > 0.0 && fold_median_ > 0.0 && small_median_ <= fold_median_ * (1.0 + double(kTie));
    }

private:
    static double Median(std::array<float, kSamples> v, uint32_t n)
    {
        if (!n) return 0.0;
        auto mid = v.begin() + n / 2;
        std::nth_element(v.begin(), mid, v.begin() + n);
        if (n & 1u) return double(*mid);
        const float upper = *mid;
        const float lower = *std::max_element(v.begin(), mid);
        return (double(lower) + double(upper)) / 2.0;
    }
    bool running_ = false, done_ = false;
    uint32_t block_ = 0, in_block_ = 0, small_n_ = 0, fold_n_ = 0;
    std::array<float, kSamples> small_{}, fold_{};
    double small_median_ = 0.0, fold_median_ = 0.0;
};

// What this run has decided about drawing the world small, per level. Open: not decided yet (rehearsal,
// Referee looks, the speed trial). Small: kept (the trial, or a remembered verdict). Fold: the level stays on
// the shaders method for the rest of the run.
enum class WorldVerdict : uint8_t { Open, Small, Fold };
constexpr const char* Name(WorldVerdict v) { return v == WorldVerdict::Small ? "small" : v == WorldVerdict::Fold ? "fold" : "open"; }

class WorldVerdicts {
public:
    static constexpr uint32_t kLevels = 8;
    struct Level {
        WorldVerdict verdict = WorldVerdict::Open;
        bool asked_memory = false; // the remembered verdict was looked up (once per run)
        bool remembered = false;   // the verdict came from an earlier launch
        bool went_live = false;    // the world was drawn small at this level in this run (after the Referee settled)
        char code[16] = "";        // short reason kept in the memory: mixed, slower, new-input
        char why[256] = "";
    };
    Level& At(uint32_t level) { return levels_[level < kLevels ? level : 0]; }
    const Level& At(uint32_t level) const { return levels_[level < kLevels ? level : 0]; }
    WorldVerdict Of(uint32_t level) const { return At(level).verdict; }
    bool Folded(uint32_t level) const { return Of(level) == WorldVerdict::Fold; }
    // Sets the verdict. False when the level already had one (a verdict is given once per run).
    bool Decide(uint32_t level, WorldVerdict v, const char* code, const char* why, bool remembered = false)
    {
        auto& l = At(level);
        if (!level || level >= kLevels || l.verdict == WorldVerdict::Fold || l.verdict == v) return false;
        l.verdict = v;
        l.remembered = remembered;
        std::snprintf(l.code, sizeof l.code, "%s", code ? code : "");
        std::snprintf(l.why, sizeof l.why, "%s", why ? why : "");
        return true;
    }
    // The speed trial: one at a time, for one level.
    WorldSpeedTrial trial;
    uint32_t trial_level = 0;
    bool Trialling(uint32_t level) const { return trial.Running() && trial_level == level; }

private:
    std::array<Level, kLevels> levels_{};
};

} // namespace na::referee
