#pragma once
// A part that failed once used to switch itself off until the game was restarted. A failure is
// often passing (video memory short for a moment during a size change, one list that would not
// close). This is the one shared rule for trying again, with no game and no API in it:
//   - after a failure the part stays down for a wait, then is tried again;
//   - each failure in a row makes the wait longer (5 s, 15 s, 60 s, then 5 and 15 minutes: two sessions were spent without
//     DLSS because NVIDIA's runtime refused for the first 80 seconds, and nothing asked it again);
//   - after `kTries` failures in a row it stays down (the reason is kept and shown), so a part that
//     cannot work is not tried for ever;
//   - a good stretch of frames forgives the earlier failures;
//   - the player's own action (the power switch, a resize) may clear it at once: Reset().
#include <cstdint>

namespace na::retry {

struct Ladder {
    static constexpr uint32_t kTries = 5;
    static constexpr uint32_t kGoodFrames = 600;
    uint32_t failures = 0, good = 0, retries = 0;
    uint64_t failed_at_ms = 0;
    bool down = false;

    static constexpr uint64_t WaitMs(uint32_t failures_in_a_row)
    {
        constexpr uint64_t kWait[kTries] = {5000, 15000, 60000, 300000, 900000};
        return failures_in_a_row && failures_in_a_row <= kTries ? kWait[failures_in_a_row - 1] : 0;
    }
    void Fail(uint64_t now_ms)
    {
        down = true;
        failed_at_ms = now_ms;
        good = 0;
        if (failures <= kTries) ++failures;
    }
    // True when the part may run. When the wait has just ended it is up again and `*retried` is set
    // (the caller logs it).
    bool MayRun(uint64_t now_ms, bool* retried = nullptr)
    {
        if (retried) *retried = false;
        if (!down) return true;
        const uint64_t wait = WaitMs(failures);
        if (!wait || now_ms - failed_at_ms < wait) return false;
        down = false;
        ++retries;
        if (retried) *retried = true;
        return true;
    }
    bool GaveUp() const { return down && !WaitMs(failures); }
    uint64_t WaitLeftMs(uint64_t now_ms) const
    {
        const uint64_t wait = down ? WaitMs(failures) : 0;
        return wait && now_ms - failed_at_ms < wait ? wait - (now_ms - failed_at_ms) : 0;
    }
    void Good()
    {
        if (failures && !down && ++good >= kGoodFrames) { failures = 0; good = 0; }
    }
    void Reset() { *this = Ladder{}; }
};

} // namespace na::retry
