#pragma once
// Referee: is the 3D picture still right when the game draws it small?
//
// A game's own draws are sent to smaller pictures (native11/world_raster.hpp). Most draws do not care.
// Some read a full-size picture of the frame (water bending what is behind it, soft particle edges,
// screen-space shading) and find their place in it from the pixel they are drawing; drawn small, they
// can read the wrong place. Nothing in the draw calls says which kind a shader is with certainty, so
// the Referee LOOKS: it has the game draw two frames at full size and makes them small afterwards (the
// comparison pictures), then one frame drawn small, and compares coarse grids of the three. Two frames
// drawn the same way differ only by what moved; the frame drawn small may differ by no more than that.
// A picture that fails twice in a row moves to the next way of giving draws their full-size inputs,
// and when every way has failed the world keeps its full size (the caller falls back and says why).
// The caller ends the level for a world that failed (world/small-first, host_dx12/diag/world_verdict.hpp). A
// world that could not be compared (the view moved too fast) is looked at again after a rest that grows each time.
//
// Pure logic, no graphics calls.
#include "core/referee_inquiry.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>

namespace na::referee {

constexpr uint32_t kWorldGridW = 64, kWorldGridH = 32, kWorldCells = kWorldGridW * kWorldGridH;
using WorldGrid = std::array<uint8_t, kWorldCells>; // brightness of each cell, 0..255

// How a draw that reads a full-size picture of the frame is given that picture while the world is small.
enum class WorldInputs : uint8_t {
    ByShader, // a shader that uses its pixel position gets the corner copy, any other the picture as it is
    AsDrawn,  // every shader gets the picture as it is (right for shaders that address it 0..1)
    Corner,   // every shader gets a full-size copy with the picture made small in its top-left corner
              // (right for shaders that address it by pixel position)
    kCount
};
constexpr const char* Name(WorldInputs p)
{
    return p == WorldInputs::ByShader ? "by-shader" : p == WorldInputs::AsDrawn ? "as-drawn" : p == WorldInputs::Corner ? "corner" : "?";
}

struct WorldMismatch { float fraction = 0; float mean = 0; };
// Cells whose brightness differs by more than kWorldCellStep count as different.
constexpr int kWorldCellStep = 20;
inline WorldMismatch CompareWorld(const WorldGrid& a, const WorldGrid& b)
{
    uint32_t differ = 0, sum = 0;
    for (uint32_t i = 0; i < kWorldCells; ++i) {
        const int d = std::abs(int(a[i]) - int(b[i]));
        sum += uint32_t(d);
        if (d > kWorldCellStep) ++differ;
    }
    return {float(differ) / float(kWorldCells), float(sum) / float(kWorldCells) / 255.f};
}

// The same question asked coarsely, for a view that moves too fast for the cell-by-cell comparison (a racing
// or flying game moves like that all the time): the picture as 8 x 4 blocks of mean brightness. A fast camera
// moves things between cells but changes a block's mean little; a draw that read the wrong place of a
// full-size picture (the wrong half, a wrong scale, black) changes whole blocks.
constexpr uint32_t kWorldBlocksW = 8, kWorldBlocksH = 4;
constexpr int kWorldBlockStep = 12;
inline float CompareWorldCoarse(const WorldGrid& a, const WorldGrid& b)
{
    const uint32_t bw = kWorldGridW / kWorldBlocksW, bh = kWorldGridH / kWorldBlocksH;
    uint32_t differ = 0;
    for (uint32_t by = 0; by < kWorldBlocksH; ++by)
        for (uint32_t bx = 0; bx < kWorldBlocksW; ++bx) {
            int sa = 0, sb = 0;
            for (uint32_t y = by * bh; y < (by + 1) * bh; ++y)
                for (uint32_t x = bx * bw; x < (bx + 1) * bw; ++x) { sa += a[y * kWorldGridW + x]; sb += b[y * kWorldGridW + x]; }
            if (std::abs(sa - sb) > kWorldBlockStep * int(bw * bh)) ++differ;
        }
    return float(differ) / float(kWorldBlocksW * kWorldBlocksH);
}

// A wrong picture is not always brighter or darker by a little: a draw that read the wrong place of a full-size
// picture (or nothing) can leave black patches where the scene is lit. Cells that are near black in the small
// picture while both comparison pictures are clearly lit there count; more than kWorldBlackAllowed of all
// cells and the small picture is wrong, however little the mean brightness moved.
constexpr int kWorldBlackCell = 8, kWorldLitCell = 40;
constexpr float kWorldBlackAllowed = 0.005f;
inline float BlackPatches(const WorldGrid& ref0, const WorldGrid& ref1, const WorldGrid& candidate)
{
    uint32_t black = 0;
    for (uint32_t i = 0; i < kWorldCells; ++i)
        if (int(candidate[i]) <= kWorldBlackCell && int(ref0[i]) >= kWorldLitCell && int(ref1[i]) >= kWorldLitCell) ++black;
    return float(black) / float(kWorldCells);
}

class WorldCheck {
public:
    enum class Frame : uint8_t { Small, Reference, Private };
    enum class Verdict : uint8_t { None, Passed, Inconclusive, Retry, NextInputs, Failed };
    // More than this share of cells differing between the two comparison pictures: the view is moving too
    // fast to judge anything; look again.
    static constexpr float kTooMuchMotion = 0.20f;
    // The small frame may differ from the comparison picture in this share of cells plus twice what the
    // two comparison pictures differ in.
    static constexpr float kAllowed = 0.05f;
    static constexpr uint32_t kStrikes = 2;      // failures in a row before the inputs are judged wrong
    static constexpr uint32_t kFastLooks = 6;    // limit the trial when the fine comparison cannot see through motion
    static constexpr uint32_t kCoarsePasses = 3; // consecutive coarse comparisons that can actually judge the picture
    // The coarse comparison (CompareWorldCoarse): the two comparison pictures may differ in this share of
    // blocks for it to say anything, and the small frame in kCoarseAllowed plus twice what they differ in.
    static constexpr float kCoarseTooMuch = 0.25f, kCoarseAllowed = 0.10f;
    static constexpr uint32_t kAwaitFrames = 40; // frames a look may wait for its pictures to come back
    static constexpr uint32_t kTries = 8;        // frames the picture under test may come out unfinished (Missed)
    // Frames a failed world rests at full size before it is looked at again; four times longer after each failure.
    static constexpr uint32_t kFirstRest = 1800, kLongestRest = 108000;

    // Starts a look with the current way of giving inputs (a new launch of the route, or a shader that reads
    // a full-size picture and has not been looked at yet).
    void Begin()
    {
        if (phase_ == Phase::Failed) return;
        if (phase_ == Phase::Unseen) {
            inquiry_.Open(Unknown::WhereIsWorld, {{0, 1.f / 3.f, true}, {1, 1.f / 3.f, true}, {2, 1.f / 3.f, true}});
            inquiry_.Choose(unsigned(inputs_));
        }
        strikes_ = coarse_strikes_ = coarse_passes_ = fast_looks_ = 0;
        StartLook();
    }
    // A new reader in this scene needs fresh reference pictures, while the
    // operator's accumulated comparison count still describes this run.
    void Requalify()
    {
        phase_ = Phase::Unseen;
        ever_qualified_ = false;
        withdrew_ = false;
        tags_ = {};
        have_ = {};
    }
    // Another scene or another level: everything is to be looked at again, from the first way.
    void Reset()
    {
        const auto first = first_;
        const bool remembered = first_is_remembered_;
        *this = {};
        Prefer(first, remembered);
    }
    // The way that held up in an earlier launch of this game (launch memory) is looked at first. It is a
    // hint: the look still judges it, and when it fails the other ways are all tried before the world fails.
    void Prefer(WorldInputs first, bool remembered = false)
    {
        first_is_remembered_ = remembered && first < WorldInputs::kCount;
        first_ = first < WorldInputs::kCount ? first : WorldInputs::ByShader;
        if (phase_ == Phase::Unseen && !looks_) inputs_ = first_;
    }
    WorldInputs Preferred() const { return first_; }
    // One frame at full size after every way failed. True when the rest is over: everything is to be looked
    // at again from the first way, and the next rest (should it fail again) is four times longer.
    bool Rest()
    {
        if (phase_ != Phase::Failed || ++rested_ < rest_) return false;
        const uint32_t next = rest_ >= kLongestRest / 4 ? kLongestRest : rest_ * 4;
        Reset();
        rest_ = next;
        return true;
    }
    // TEMPORARY (world_method 1): drawn small by hand although no check passed. Marked coarse, so nothing is
    // learned from it as a finding of the Referee's.
    void Accept() { phase_ = Phase::Steady; coarse_ = true; inconclusive_ = false; strikes_ = 0; inputs_ = first_; }
    uint32_t RestFrames() const { return rest_; }
    uint32_t Rested() const { return rested_; }
    // Coming back to a level that was left (WorldLevels below): a fresh look, but what the earlier stay
    // learned about waiting is kept. A world that had failed every way goes on resting where it stopped
    // (the frames spent away count as rest), and the next rest keeps its length.
    void Resume(bool failed, uint32_t rest, uint32_t rested, bool inconclusive)
    {
        Reset();
        rest_ = rest < kFirstRest ? kFirstRest : rest > kLongestRest ? kLongestRest : rest;
        if (failed) {
            phase_ = Phase::Failed;
            rested_ = rested < rest_ ? rested : rest_ - 1;
            inconclusive_ = inconclusive;
        }
    }

    bool Looking() const { return phase_ != Phase::Unseen && phase_ != Phase::Steady && phase_ != Phase::Failed; }
    bool Steady() const { return phase_ == Phase::Steady; }
    // The host may render this recipe into owned storage. Only Steady
    // and OnScreenCandidate authorize changing the game's pictures.
    bool PrivateCandidate() const { return phase_ == Phase::Test && !on_screen_; }
    // The picture under test is the next frame itself, drawn small on screen: it could not be drawn beside the
    // game's own (Missed).
    bool OnScreenCandidate() const { return phase_ == Phase::Test && on_screen_; }
    bool Unable() const { return Failed() && unable_; } // no picture could be finished, so nothing was judged
    // world/look-on-screen. A frame ran the world and the picture under test was not finished. Drawing it beside the
    // game's own repeats each draw, which some games rule out in every frame (a visibility check open around the
    // world would count the repeated draws, a later pass writes the world's pictures). Before, the try was made
    // again every frame without end: the cost of a second world and never a verdict. After a few such frames one
    // frame drawn small on screen is judged instead, and if that cannot be finished either the world fails.
    // True when the way of looking changed.
    bool Missed()
    {
        if (phase_ != Phase::Test || ++missed_ < kTries) return false;
        missed_ = 0;
        if (on_screen_) { unable_ = true; phase_ = Phase::Failed; }
        on_screen_ = true;
        return true;
    }
    bool HasQualified() const { return ever_qualified_; }
    bool Failed() const { return phase_ == Phase::Failed; }
    bool Inconclusive() const { return Failed() && inconclusive_; }
    bool Unjudged() const { return unjudged_; } // only a coarse check passed: look again for the finer verdict
    bool Coarse() const { return coarse_; }     // the last pass or failure was decided by the coarse comparison
    WorldInputs Inputs() const { return inputs_; }
    const Inquiry& Questions() const { return inquiry_; }
    bool WithdrewChoice() const { return withdrew_; }
    uint32_t Looks() const { return looks_; }
    float LastFraction() const { return last_.fraction; }
    float LastMotion() const { return base_.fraction; }
    float LastBlack() const { return black_; } // share of cells black in the small picture and lit in both comparison pictures

    // How the coming frame's world is to be drawn. Only a frame drawn small can be wrong, so every frame of a
    // look other than the one being judged is drawn at full size and made small afterwards.
    Frame Next() const { return phase_ == Phase::Steady || phase_ == Phase::Test ? Frame::Small : Frame::Reference; }
    // Whether the coming frame's small picture is to be sampled (and its tag handed to Drawn).
    bool WantsSample() const { return phase_ == Phase::Ref0 || phase_ == Phase::Ref1 || phase_ == Phase::Test; }

    // Bind a tag only to the kind of picture that produced it. A presented reduced frame
    // qualifies a candidate only while looking on screen. policy_matters says whether
    // supplying the shader's inputs a different way could change the result.
    void Drawn(Frame as, uint64_t tag, bool policy_matters)
    {
        if (phase_ == Phase::Await && ++waited_ > kAwaitFrames) { Begin(); return; }
        if (!tag) return;
        if (phase_ == Phase::Ref0 && as == Frame::Reference) { tags_[0] = tag; phase_ = Phase::Ref1; }
        else if (phase_ == Phase::Ref1 && as == Frame::Reference) { tags_[1] = tag; phase_ = Phase::Test; }
        else if (phase_ == Phase::Test && as == (on_screen_ ? Frame::Small : Frame::Private)) { tags_[2] = tag; policy_matters_ = policy_matters; phase_ = Phase::Await; waited_ = 0; }
    }

    // A sampled picture came back.
    Verdict Sampled(uint64_t tag, const WorldGrid& cells, uint64_t now = 0)
    {
        if (!tag || !Looking()) return Verdict::None;
        for (int i = 0; i < 3; ++i)
            if (tags_[i] == tag) { grids_[i] = cells; have_[i] = true; }
        if (phase_ != Phase::Await || !have_[0] || !have_[1] || !have_[2]) return Verdict::None;
        ++looks_;
        withdrew_ = false;
        base_ = CompareWorld(grids_[0], grids_[1]);
        last_ = CompareWorld(grids_[1], grids_[2]);
        coarse_ = false;
        // Black patches where both comparison pictures are lit: wrong, whatever the brightness comparison says.
        black_ = BlackPatches(grids_[0], grids_[1], grids_[2]);
        const bool black = black_ > kWorldBlackAllowed;
        const bool remembered_candidate = first_is_remembered_ && inputs_ == first_ && !ever_qualified_;
        if (base_.fraction > kTooMuchMotion) {
            // The view moves too fast for the cells. Before: six such looks and the small picture went through
            // unjudged (DX11) or the route was put aside (DX12), for as long as the game kept moving, which a
            // racing game always does. Now the coarse comparison decides when it can.
            const float coarse_base = CompareWorldCoarse(grids_[0], grids_[1]);
            const float coarse_small = CompareWorldCoarse(grids_[1], grids_[2]);
            const bool can_tell = coarse_base <= kCoarseTooMuch;
            ++fast_looks_;
            if (!black && (!can_tell || coarse_small <= kCoarseAllowed + 2.f * coarse_base)) {
                coarse_strikes_ = 0;
                coarse_passes_ = can_tell ? coarse_passes_ + 1 : 0;
                if (coarse_passes_ >= kCoarsePasses) {
                    fast_looks_ = coarse_passes_ = 0;
                    unjudged_ = true;
                    coarse_ = true;
                    phase_ = Phase::Steady;
                    ever_qualified_ = true;
                    return Verdict::Passed;
                }
            } else {
                coarse_passes_ = 0;
                ++coarse_strikes_;
            }
            if (coarse_strikes_ < (remembered_candidate ? 1u : kStrikes)) {
                if (fast_looks_ >= kFastLooks) {
                    inconclusive_ = true;
                    phase_ = Phase::Failed;
                    return Verdict::Inconclusive;
                }
                StartLook();
                return Verdict::Retry;
            }
            fast_looks_ = coarse_passes_ = coarse_strikes_ = 0;
            coarse_ = true;
        } else {
            fast_looks_ = coarse_passes_ = coarse_strikes_ = 0;
            if (!black && last_.fraction <= kAllowed + 2.f * base_.fraction) {
                strikes_ = 0;
                unjudged_ = false;
                phase_ = Phase::Steady;
                ever_qualified_ = true;
                inquiry_.Choose(unsigned(inputs_));
                inquiry_.Result(int(inputs_), Inquiry::Bit(unsigned(inputs_)), 0, now);
                return Verdict::Passed;
            }
            if (++strikes_ < (remembered_candidate ? 1u : kStrikes)) { StartLook(); return Verdict::Retry; }
        }
        strikes_ = 0;
        // No draw read a full-size picture: the other ways would draw the very same frame.
        // Otherwise the next way not tried yet, in order after this one and round to the start (the first
        // way looked at may be one remembered from an earlier launch, not the first of the list).
        withdrew_ = inquiry_.Result(int(inputs_), 0, Inquiry::Bit(unsigned(inputs_)), now);
        constexpr unsigned count = unsigned(WorldInputs::kCount);
        constexpr uint8_t all_routes = (1u << count) - 1;
        const uint8_t alive = inquiry_.Alive(Unknown::WhereIsWorld);
        std::array<Check, count - 1> checks{};
        for (unsigned i = 0; i < checks.size(); ++i) {
            const auto way = (unsigned(inputs_) + i + 1) % count;
            // Each comparison runs the same probe. Equal cost keeps the existing
            // cyclic order after the first, possibly remembered, recipe.
            checks[i] = {uint8_t(i), 0.f, all_routes, (alive & Inquiry::Bit(way)) != 0, Control::WorldRoute};
        }
        const int check = inquiry_.Next(checks);
        const auto* remaining = inquiry_.Chosen(Unknown::WhereIsWorld);
        const auto next = check >= 0 ? WorldInputs((unsigned(inputs_) + unsigned(check) + 1) % count) :
                         remaining ? WorldInputs(remaining->id) : WorldInputs::kCount;
        if (!policy_matters_ || next == WorldInputs::kCount) {
            phase_ = Phase::Failed;
            return Verdict::Failed;
        }
        inputs_ = next;
        Begin();
        return Verdict::NextInputs;
    }

private:
    void StartLook()
    {
        phase_ = Phase::Ref0;
        tags_ = {};
        have_ = {};
        waited_ = missed_ = 0;
    }
    enum class Phase : uint8_t { Unseen, Ref0, Ref1, Test, Await, Steady, Failed };
    Phase phase_ = Phase::Unseen;
    WorldInputs inputs_ = WorldInputs::ByShader, first_ = WorldInputs::ByShader;
    Inquiry inquiry_;
    bool withdrew_ = false, ever_qualified_ = false, first_is_remembered_ = false;
    std::array<uint64_t, 3> tags_{};
    std::array<bool, 3> have_{};
    std::array<WorldGrid, 3> grids_{};
    WorldMismatch base_{}, last_{};
    float black_ = 0;
    uint32_t strikes_ = 0, coarse_strikes_ = 0, coarse_passes_ = 0, fast_looks_ = 0;
    uint32_t waited_ = 0, looks_ = 0, rested_ = 0, rest_ = kFirstRest, missed_ = 0;
    bool on_screen_ = false, unable_ = false;
    bool policy_matters_ = false, unjudged_ = false, coarse_ = false, inconclusive_ = false;
};

// When redirecting may start, and when it must stop: the world's draws are first only COUNTED for a few
// frames (a rehearsal: which of them could be drawn small, which could not and why). Drawing small starts
// after enough clean frames in a row and goes back to counting when a frame is not clean; each fall asks
// for a longer clean run, so a game that keeps slipping does not flip between two ways of drawing.
class WorldRehearsal {
public:
    static constexpr uint32_t kFirst = 8, kLongest = 3600, kStableLiveFrames = 240;
    void Frame(bool clean)
    {
        if (clean) { if (clean_ < kLongest + kStableLiveFrames) ++clean_; return; }
        // Count sustained delivery after rehearsal, even when returning from the longest wait.
        // A later isolated miss still holds this frame and requires fresh clean frames.
        if (clean_ >= need_ + kStableLiveFrames) need_ = kFirst;
        else if (Live()) need_ = need_ >= kLongest / 8 ? kLongest : need_ * 8;
        clean_ = 0;
    }
    bool Live() const { return clean_ >= need_; }
    uint32_t Clean() const { return clean_; }
    uint32_t Needed() const { return need_; }
    void Reset() { *this = {}; }
    // Coming back to a level that was left: counting starts again, the clean run asked for is kept.
    void Resume(uint32_t need) { clean_ = 0; need_ = need < kFirst ? kFirst : need > kLongest ? kLongest : need; }

private:
    uint32_t clean_ = 0, need_ = kFirst;
};

// What each level learned about waiting, kept while the player is on another level (or has the levels off).
// Before, a change of level started every count from nothing, so going Quality -> Balanced -> Quality tried a
// world that had just failed every way again at once, and a game that kept slipping out of the small picture
// got its short first clean run back each time. Only the waiting is kept: the picture check itself always
// looks afresh on the way back, so a level is never trusted on memory alone. `scope` names the world (the
// game's own pictures); what was learned about another world is not used.
class WorldLevels {
public:
    static constexpr uint32_t kLevels = 8;
    void Leave(uint32_t level, uint64_t scope, const WorldCheck& check, const WorldRehearsal& rehearsal, uint64_t frame,
               uint64_t hold_until = 0)
    {
        if (!level || level >= kLevels) return;
        auto& layouts = kept_[level];
        auto* slot = &layouts.front();
        for (auto& entry : layouts) {
            if (entry.known && entry.scope == scope) { slot = &entry; break; }
            if (!entry.known || (slot->known && entry.left < slot->left)) slot = &entry;
        }
        *slot = {true, check.Failed(), check.Inconclusive(), check.RestFrames(), check.Rested(), rehearsal.Needed(), scope, frame, hold_until};
    }
    // True when something was kept for this level and world. `hold_until`: the caller's own wait, if it has one.
    bool Enter(uint32_t level, uint64_t scope, WorldCheck& check, WorldRehearsal& rehearsal, uint64_t frame,
               uint64_t* hold_until = nullptr)
    {
        check.Reset();
        rehearsal.Reset();
        if (hold_until) *hold_until = 0;
        if (!level || level >= kLevels) return false;
        for (const auto& m : kept_[level]) {
            if (!m.known || m.scope != scope || frame < m.left) continue;
            const uint64_t away = frame - m.left;
            // Saturate before adding to avoid an overflow on a long absence.
            const uint32_t extra = away > WorldCheck::kLongestRest ? WorldCheck::kLongestRest : uint32_t(away);
            check.Resume(m.failed, m.rest, m.rested + extra, m.inconclusive);
            rehearsal.Resume(m.need);
            if (hold_until) *hold_until = m.hold_until;
            return true;
        }
        return false;
    }
    void Forget() { *this = {}; }

private:
    struct Kept {
        bool known = false, failed = false, inconclusive = false;
        uint32_t rest = WorldCheck::kFirstRest, rested = 0, need = WorldRehearsal::kFirst;
        uint64_t scope = 0, left = 0, hold_until = 0;
    };
    // A game can alternate between several scene targets at one level (views, menus, reflections).
    // Keep only recent waiting times. Every return still requires fresh picture evidence.
    std::array<std::array<Kept, 4>, kLevels> kept_{};
};

} // namespace na::referee
