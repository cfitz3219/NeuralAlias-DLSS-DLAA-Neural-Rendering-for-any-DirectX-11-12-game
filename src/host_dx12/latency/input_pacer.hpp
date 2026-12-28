#pragma once
// Where the pacer waits when the game reads its input on another thread than the one that presents.
//
// Many games have two or three threads in a row: one reads the input and works out the next frame while another
// still draws the last one. A wait after Present then only holds the drawing thread. The reading thread has its
// input already and stands behind it, so the delay moves from in front of the card to between the threads. The
// wait belongs on the reading thread, before the first read of its frame. When one thread does it all, the place
// makes no difference to the delay, and the wait stays after Present.
//
// Only WHEN a game reads its input is known here, never what was read.
// Plain logic only (no Windows or Direct3D), so it can be run against a simulated game and card.
#include <algorithm>
#include <array>
#include <cstdint>
#include "host_dx12/latency/frame_pacer.hpp"

namespace na::latency {

// Ways a game asks for input, told apart because one thread may use both at different moments of its frame.
enum class InputCall : uint8_t { Messages, State }; // the message loop; keys, cursor, controller and raw input asked for directly

// Which thread reads the input once per frame. A thread's turn begins with the first call after a pause. A thread
// that asks on a clock of its own (a mouse thread, a window that only passes messages on) does not keep step with
// the pictures and is left alone; so is a game in which two threads do.
struct InputFinder {
    static constexpr unsigned kWindow = 60;    // pictures counted before an answer
    static constexpr unsigned kThreads = 8, kCalls = 2;
    static constexpr float kPausePart = .3f;   // of a frame without a call: the next one starts a turn
    struct Reader { uint32_t thread = 0; unsigned turns[kCalls]{}; };
    struct Choice {
        uint32_t thread = 0;                   // 0: the wait stays after Present
        InputCall call = InputCall::Messages;
        bool operator==(const Choice& o) const { return thread == o.thread && (!thread || call == o.call); }
    };
    std::array<Reader, kThreads> readers{};
    Choice choice, seen;
    unsigned pictures = 0, agreed = 0, losses = 0;
    float rate = 0;                            // turns per picture of the chosen thread, over the last window

    // waited_ms: our own wait on that thread. It is taken out of the thread's idle time, so the pauses get shorter.
    static uint32_t PauseUs(float frame_ms, float waited_ms) { return uint32_t((std::clamp)((frame_ms - waited_ms) * kPausePart, .2f, 15.f) * 1000.f); }
    void Turn(uint32_t thread, InputCall call)
    {
        for (auto& r : readers) {
            if (!r.thread) r.thread = thread;
            if (r.thread == thread) { ++r.turns[unsigned(call)]; return; }
        }
    }
    // Once per picture, from the thread that presents. False: this stretch says nothing (menu open, no focus, a
    // pause); the answer stays as it was. Returns whether the place of the wait changed.
    bool Picture(uint32_t presenting, bool playing)
    {
        if (!playing) { Clear(); return false; }
        if (++pictures < kWindow) return false;
        const Choice now = Judge(presenting);
        Clear();
        if (now == choice) { agreed = 0; return false; }
        // Losing the thread counts at once. Taking one up needs two windows in a row, and more after each loss, so
        // that a game on the border does not go back and forth.
        if (choice.thread) { choice = {}; agreed = 0; losses = (std::min)(losses + 1, 5u); return true; }
        agreed = now == seen ? agreed + 1 : 1;
        seen = now;
        if (agreed < (2u << losses)) return false;
        choice = now; agreed = 0;
        return true;
    }
    void Reset() { *this = {}; }

private:
    void Clear() { readers = {}; pictures = 0; }
    Choice Judge(uint32_t presenting)
    {
        Choice found;
        bool alone = true;
        for (const auto& r : readers) {
            for (unsigned c = 0; r.thread && c < kCalls; ++c) {
                const float part = float(r.turns[c]) / float(kWindow);
                const bool kept = choice.thread == r.thread && unsigned(choice.call) == c;
                const float off = kept ? .2f : .06f; // a hitch or a skipped picture does not lose a thread already found
                if (part < 1.f - off || part > 1.f + off) continue;
                if (r.thread == presenting) return {};
                if (found.thread && found.thread != r.thread) { alone = false; break; }
                if (!found.thread || kept) { found = {r.thread, InputCall(c)}; rate = part; }
            }
        }
        return alone ? found : Choice{};
    }
};

// The wait on the reading thread. The same rule as after Present, with everything between two turns as the work;
// what stands in front of the card or in Present is measured as before.
struct InputPacer {
    // When the drawing thread is the limit nothing stands in front of the card, and no clock shows how long the
    // input was ready too early. So it is tried: some frames with a little more wait, compared with frames just
    // before and after them. If the frame rate does not notice, a part of it is kept.
    static constexpr float kTryMs = 1.f, kKeepMs = .5f, kBackMs = .75f;
    static constexpr float kBackScreenMs = 1.5f, kBackPart = .1f; // after a missed refresh
    static constexpr float kUnnoticed = .15f, kNoticed = .35f; // growth of the frame per ms of wait
    static constexpr unsigned kPart = 20, kSettle = 4;         // frames in each of the four parts; the first ones not counted
    static constexpr unsigned kRest = 240, kRestKeeping = 480, kRestLongest = 3840;
    static constexpr float kRise = .02f; // of a frame per frame: a game that reads its clock before its input sees the change

    PacerRule rule;
    float applied = 0;  // the wait before this turn's input, as it really was
    float extra = 0;    // kept from the tries
    uint64_t tries = 0;

    void Reset() { const uint64_t t = tries; rule.Reset(); const PacerRule r = rule; *this = {}; rule = r; tries = t; }

    // Once per turn. f.interval_ms is the time since the last turn began; f.work_ms is worked out here.
    float Next(PacerInput f)
    {
        f.work_ms = (std::max)(.01f, f.interval_ms - applied);
        const float before = applied;
        float wait = rule.Next(f);
        if (f.interval_ms > PacerRule::kHitchMs) { StopTrying(); return 0; }
        const float most = before + (std::max)(.1f, kRise * rule.interval);
        if (rule.n < PacerRule::kWarmFrames) return 0;
        const bool by_card = rule.since_card <= PacerRule::kLineFrames;
        const bool by_screen = !by_card && f.screen_ms > 0 && rule.interval > .97f * f.screen_ms &&
                               (rule.interval < 1.03f * f.screen_ms || extra > 0);
        if (by_card) { StopTrying(); extra = (std::max)(0.f, extra - .05f); }
        else if (by_screen) {
            // The threads stand behind the screen's own beat. Time stuck in Present is seen and moved here; what is
            // left between the threads is not, and tried for. A missed refresh is a hitch the player can see: well
            // away from it at once, and a long rest.
            const float limit = .9f * f.screen_ms;
            if (f.interval_ms > 1.4f * f.screen_ms || rule.interval > 1.03f * f.screen_ms) {
                StopTrying();
                if (since_miss > 8) { extra = (std::max)(0.f, extra - (std::max)(kBackScreenMs, kBackPart * f.screen_ms)); since_miss = 0; }
                rest = rest_length = kRestLongest;
            } else if (f.stuck_ms > PacerRule::kTargetMaxMs) {
                StopTrying();
                extra += PacerRule::kGain * (f.stuck_ms - PacerRule::kTargetMaxMs);
            }
            ++since_miss;
            extra = (std::min)(extra, limit);
            wait = (std::min)(Try(f.interval_ms, limit), limit);
        } else wait = (std::max)(wait, Try(f.interval_ms, .5f * rule.interval));
        return (std::min)(wait, most);
    }

private:
    unsigned part = 0, count = 0, rest = 0, rest_length = 0, since_miss = 0;
    float sum[2]{}, growth = 0;
    unsigned have[2]{};
    void StopTrying() { part = count = 0; sum[0] = sum[1] = 0; have[0] = have[1] = 0; }
    static bool More(unsigned part) { return part == 1 || part == 2; } // without, with, with, without: a slow drift cancels out
    float Try(float interval, float limit)
    {
        if (rest) { --rest; return extra; }
        if (count >= kSettle) { sum[More(part)] += (std::min)(interval, 2.f * rule.interval); ++have[More(part)]; }
        if (++count >= kPart) {
            count = 0;
            if (++part == 4) {
                const float grew = (sum[1] / float(have[1]) - sum[0] / float(have[0])) / kTryMs;
                StopTrying();
                ++tries;
                growth += ((std::clamp)(grew, -1.f, 2.f) - growth) * .5f;
                const float old = extra;
                extra = (std::clamp)(extra + (growth < kUnnoticed ? kKeepMs : growth > kNoticed ? -kBackMs : 0.f), 0.f, limit);
                rest_length = extra > old ? 0 : (std::min)(rest_length ? rest_length * 2 : kRest, extra > 0 ? kRestKeeping : kRestLongest);
                rest = rest_length;
            }
        }
        return extra + (!rest && More(part) ? kTryMs : 0.f);
    }
};

} // namespace na::latency
