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
    static constexpr float kPauseLeast = .03f; // on the chosen thread, where our own wait takes most of the pause away
    static constexpr unsigned kPatience = 3;   // windows in which another length of the pause is tried before it is lost
    struct Reader { uint32_t thread = 0; unsigned turns[kCalls]{}; float silent[kCalls]{}; }; // silent: ms without any call before those turns
    struct Choice {
        uint32_t thread = 0;                   // 0: the wait stays after Present
        InputCall call = InputCall::Messages;
        bool operator==(const Choice& o) const { return thread == o.thread && (!thread || call == o.call); }
    };
    std::array<Reader, kThreads> readers{};
    std::array<Reader, 2> passed_over{};       // the busiest others of the last window, for the log
    uint32_t left_out = 0;                     // its wait did nothing for the delay
    Choice choice, seen;
    unsigned pictures = 0, agreed = 0, losses = 0, doubts = 0;
    float pause_part = kPausePart;             // on the chosen thread
    float rate = 0;                            // turns per picture of the chosen thread, over the last window

    // waited_ms: our own wait on that thread. It is taken out of the thread's idle time, so the pauses get shorter.
    static uint32_t PauseUs(float frame_ms, float waited_ms, float part = kPausePart) { return uint32_t((std::clamp)((frame_ms - waited_ms) * part, .1f, 15.f) * 1000.f); }
    void Turn(uint32_t thread, InputCall call, float silent_ms = 0)
    {
        for (auto& r : readers) {
            if (!r.thread) r.thread = thread;
            if (r.thread == thread) { ++r.turns[unsigned(call)]; r.silent[unsigned(call)] += (std::min)(silent_ms, 100.f); return; }
        }
    }
    // Once per picture, from the thread that presents. False: this stretch says nothing (menu open, no focus, a
    // pause); the answer stays as it was. Returns whether the place of the wait changed.
    bool Picture(uint32_t presenting, bool playing)
    {
        if (!playing) { Clear(); return false; }
        if (++pictures < kWindow) return false;
        const Choice now = Judge(presenting);
        passed_over = {};
        for (const auto& r : readers) if (r.thread && r.thread != now.thread) {
            if (!passed_over[0].thread) passed_over[0] = r;
            else if (!passed_over[1].thread) passed_over[1] = r;
        }
        const bool doubted = choice.thread && Doubted();
        Clear();
        if (doubted) return false;
        if (now == choice) { agreed = 0; return false; }
        // Losing the thread counts at once. Taking one up needs two windows in a row, and more after each loss, so
        // that a game on the border does not go back and forth.
        if (choice.thread) { choice = {}; agreed = 0; losses = (std::min)(losses + 1, 5u); pause_part = kPausePart; doubts = 0; return true; }
        agreed = now == seen ? agreed + 1 : 1;
        seen = now;
        if (agreed < (2u << losses)) return false;
        choice = now; agreed = 0;
        return true;
    }
    // The wait on the chosen thread changes nothing: it only keeps step with the pictures.
    void LeaveOut() { left_out = choice.thread; choice = {}; agreed = 0; pause_part = kPausePart; doubts = 0; Clear(); }
    void Reset() { *this = {}; }

private:
    void Clear() { readers = {}; pictures = 0; }
    // Turns missed or counted twice on the chosen thread: the pause that tells them apart is too long or too short.
    // It is changed first; only if that does not help is the thread lost.
    bool Doubted()
    {
        float part = 0;
        for (const auto& r : readers) if (r.thread == choice.thread) part = float(r.turns[unsigned(choice.call)]) / float(kWindow);
        const float before = pause_part;
        if (part < .96f && part > .25f) pause_part = (std::max)(kPauseLeast, pause_part * .5f);
        else if (part > 1.06f && part < 3.f) pause_part = (std::min)(kPausePart, pause_part * 1.5f);
        const bool lost = part < .8f || part > 1.2f;
        doubts = lost && pause_part != before ? doubts + 1 : 0;
        return doubts && doubts <= kPatience;
    }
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
                if (r.thread == left_out) continue;
                if (found.thread && found.thread != r.thread) { alone = false; break; }
                // Both ways once per picture: the one after the longer silence starts the frame.
                if (!found.thread || kept || (!(choice.thread == r.thread) && r.silent[c] > r.silent[0])) { found = {r.thread, InputCall(c)}; rate = part; }
            }
        }
        return alone ? found : Choice{};
    }
};

// A picture the card finished. idle_ms: how long the card had stood still when it was handed over; below zero, how
// long it still had to stand in line. card_ms: the card's time for it, known when it stood in line.
struct CardPicture { float idle_ms = 0, card_ms = 0; };

// What the reading thread knows when a turn begins: the pictures finished since the last turn, oldest first, and the
// times between the input reads from the newest finished picture's up to now (the last one ends at this moment).
struct Underway {
    static constexpr unsigned kMost = 12;
    std::array<CardPicture, kMost> finished{};
    std::array<float, kMost> between{};
    unsigned pictures = 0, reads = 0;
    void Finished(CardPicture p) { if (pictures < kMost) finished[pictures++] = p; }
    void Read(float after_ms) { if (reads < kMost) between[reads++] = after_ms; }
};

// The usual time of something that varies. Slow, so that the noise of single pictures does not move the wait, until
// several in a row are off to the same side: then the load has changed.
struct Usual {
    static constexpr float kFar = .15f;
    static constexpr int kInARow = 5;
    float ms = 0;
    int side = 0;
    void See(float now)
    {
        if (ms <= 0) { ms = now; return; }
        const float x = (std::min)(now, 2.f * ms);
        if (x > ms * (1.f + kFar)) side = side > 0 ? side + 1 : 1;
        else if (x < ms * (1.f - kFar)) side = side < 0 ? side - 1 : -1;
        else side = 0;
        ms += (x - ms) / (side >= kInARow || -side >= kInARow ? 8.f : 32.f);
    }
};

// The wait on the reading thread. The same rule as after Present, with everything between two turns as the work;
// what stands in front of the card or in Present is measured as before.
struct InputPacer {
    // When the drawing thread is the limit nothing stands in front of the card, and no clock shows how long the
    // input was ready too early. So it is tried: some frames with a little more wait, compared with frames just
    // before and after them. If the frame rate does not notice, a part of it is kept.
    static constexpr float kTryPart = .08f, kTryLeastMs = .4f, kTryMostMs = 2.f; // the little more: a part of the frame
    static constexpr float kKeep = .5f, kBack = .75f; // of it: kept, or taken back
    static constexpr float kScreenLine = .1f, kLate = .1f, kScreenMiss = .2f, kGiveBack = .75f; // the first two of a refresh: the line kept in
        // Present, and what counts as late. The others of the lateness: more line from then on, and wait given back at once
    static constexpr float kUnnoticed = .15f, kNoticed = .35f; // growth of the frame per ms of wait
    static constexpr unsigned kPart = 20, kSettle = 4;         // frames in each of the four parts; the first ones not counted
    static constexpr unsigned kRest = 240, kRestKeeping = 480, kRestLongest = 3840;
    static constexpr unsigned kScreenFrames = 60; // without a moment stuck in Present: something else keeps this pace
    static constexpr float kHeavier = 1.1f;
    static constexpr float kRise = .05f; // of a frame per frame: a game that reads its clock before its input sees the change
    static constexpr float kRiseLine = .2f; // with more than a whole frame in front of the card the delay is what is seen
    // The card is the limit. The newest finished picture is a few turns old: the line is worked out up to the moment
    // this turn's picture will reach it, from every wait already given. The threads between are not seen, so this
    // counts for a part only.
    static constexpr float kForeseen = .4f;
    // A longer line costs delay, a shorter one lets the card stand still. The line kept is the one with which it
    // stands still for this part of the time. Counting the time and not the pictures, a long gap weighs more.
    static constexpr float kIdlePart = .01f, kReserveStep = .01f, kReserveMost = .5f; // the last: of the card's time
    static constexpr unsigned kUseless = 180; // frames of a long wait with the line in front of the card as long as ever

    PacerRule rule;
    float applied = 0;  // the wait before this turn's input, as it really was
    float extra = 0;    // kept from the tries
    float reserve = PacerRule::kTargetMs; // the line kept in front of the card
    Usual card, work;
    uint64_t tries = 0;
    bool useless = false; // this thread does not lead the pictures: wait somewhere else

    void Reset() { const uint64_t t = tries; rule.Reset(); const PacerRule r = rule; *this = {}; rule = r; tries = t; }

    // Once per turn. f.interval_ms is the time since the last turn began; f.work_ms is worked out here.
    // handed_ms: the longest time between two pictures handed over since the last turn (0: none was).
    float Next(PacerInput f, float handed_ms, const Underway& now = {})
    {
        f.work_ms = (std::max)(.01f, f.interval_ms - applied);
        // After a hitch the wait goes on where it was: starting from nothing lets a line grow after every hitch.
        given[turns++ % given.size()] = applied;
        const float before = *std::max_element(given.begin(), given.end());
        const uint32_t since_card = rule.since_card;
        float wait = rule.Next(f);
        if (!now.pictures) rule.since_card = since_card; // no news from the card is not an empty line
        if (f.interval_ms > PacerRule::kHitchMs) { StopTrying(); return 0; }
        See(f.work_ms, now);
        const float most = before + (std::max)(.1f, (f.queue_ms > rule.interval ? kRiseLine : kRise) * rule.interval);
        if (rule.n < PacerRule::kWarmFrames) return 0;
        const bool by_card = rule.since_card <= PacerRule::kLineFrames;
        const bool by_screen = !by_card && f.screen_ms > 0 && rule.since_screen <= kScreenFrames && rule.interval > .97f * f.screen_ms &&
                               (rule.interval < 1.03f * f.screen_ms || (f.stuck_ms > .5f && rule.interval < 1.5f * f.screen_ms));
        useless_for = by_card && f.queue_ms > PacerRule::kTargetMaxMs + .25f * rule.card && applied > .5f * rule.interval ? useless_for + 1 : 0;
        useless = useless || useless_for >= kUseless;
        if (by_card) { StopTrying(); extra = (std::max)(0.f, extra - .05f); wait = CardWait(now); }
        else if (by_screen) {
            // The pictures stand in Present until the screen takes them. The same rule as for the card, with the
            // refresh as the slowest part. A missed refresh is a hitch the player can see, so the line kept here is
            // longer, grows when a picture came late, and a turn that took long is made up for in the next one.
            StopTrying();
            const float least = (std::max)(kScreenLine * f.screen_ms, PacerRule::kTargetMs + .1f); // still seen as a line on a fast screen
            const float late = handed_ms - f.screen_ms;
            if (late > kLate * f.screen_ms && f.stuck_ms < least) {
                screen_line += kScreenMiss * late;
                give_back = (std::max)(give_back, kGiveBack * late);
            } else { screen_line -= .0005f * f.screen_ms; give_back *= .9f; }
            screen_line = (std::clamp)(screen_line, least, .5f * f.screen_ms);
            wait = f.screen_ms - (std::max)(rule.work, f.work_ms) + PacerRule::kGain * (f.stuck_ms - screen_line) - give_back;
            wait = (std::clamp)(wait, 0.f, 1.2f * f.screen_ms);
            extra = 0; // was found for another limit
        } else wait = (std::max)(wait, Try(f.interval_ms, .5f * rule.interval));
        return (std::min)(wait, most);
    }

private:
    unsigned part = 0, count = 0, rest = 0, rest_length = 0, useless_for = 0;
    float sum[2]{}, growth = 0, screen_line = 0, give_back = 0, tried_at = 0, slow = 0, step = kTryLeastMs;
    unsigned have[2]{};
    CardPicture newest;
    std::array<float, 4> given{};
    unsigned turns = 0;
    void See(float work_ms, const Underway& now)
    {
        work.See(work_ms);
        for (unsigned i = 0; i < now.pictures; ++i) {
            newest = now.finished[i];
            if (newest.idle_ms < 0 && newest.card_ms > 0) card.See(newest.card_ms);
            const float idle = (std::clamp)(newest.idle_ms, 0.f, 2.f * rule.interval);
            const float most = (std::max)(PacerRule::kTargetMaxMs, kReserveMost * card.ms);
            reserve = (std::clamp)(reserve + kReserveStep * (idle - kIdlePart * rule.interval), PacerRule::kTargetMs, most);
        }
    }
    float CardWait(const Underway& now) const
    {
        if (card.ms <= 0) return rule.wait;
        const float usual = card.ms - work.ms;
        float line = (std::max)(0.f, -newest.idle_ms);
        for (unsigned i = 0; i < now.reads; ++i)
            line = (std::max)(0.f, line) + (i == 0 && newest.idle_ms < 0 ? newest.card_ms : card.ms) - now.between[i];
        const float wait = now.reads ? usual + kForeseen * (line - reserve - usual) : usual + PacerRule::kGain * (line - reserve);
        return (std::clamp)(wait, 0.f, (std::min)(PacerRule::kCapMs, 1.2f * (std::max)(card.ms, work.ms)));
    }
    void StopTrying() { part = count = 0; sum[0] = sum[1] = 0; have[0] = have[1] = 0; }
    static bool More(unsigned part) { return part == 1 || part == 2; } // without, with, with, without: a slow drift cancels out
    float Try(float interval, float limit)
    {
        if (!part && !count) step = (std::clamp)(kTryPart * rule.interval, kTryLeastMs, kTryMostMs); // the same through all four parts
        // What was kept belongs to the load it was tried with.
        slow += ((std::min)(interval, 2.f * rule.interval) - slow) * (slow > 0 ? .03f : 1.f);
        if (extra <= 0) tried_at = slow;
        else if (slow > kHeavier * tried_at) { extra *= .5f; tried_at = slow; rest = rest_length = 0; StopTrying(); }
        if (rest) { --rest; return extra; }
        if (count >= kSettle) { sum[More(part)] += (std::min)(interval, 2.f * rule.interval); ++have[More(part)]; }
        if (++count >= kPart) {
            count = 0;
            if (++part == 4) {
                const float grew = (sum[1] / float(have[1]) - sum[0] / float(have[0])) / step;
                StopTrying();
                ++tries;
                growth += ((std::clamp)(grew, -1.f, 2.f) - growth) * .5f;
                const float old = extra;
                extra = (std::clamp)(extra + (growth < kUnnoticed ? kKeep * step : growth > kNoticed ? -kBack * step : 0.f), 0.f, limit);
                rest_length = extra > old ? 0 : (std::min)(rest_length ? rest_length * 2 : kRest, extra > 0 ? kRestKeeping : kRestLongest);
                rest = rest_length;
                tried_at = slow;
            }
        }
        return extra + (!rest && More(part) ? step : 0.f);
    }
};

} // namespace na::latency
