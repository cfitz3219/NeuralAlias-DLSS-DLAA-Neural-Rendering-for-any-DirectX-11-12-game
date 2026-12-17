#pragma once
// Graphics memory pressure, judged once a second from two numbers Windows gives every program: how much
// video memory this process uses on the card and the budget Windows grants it (DXGI QueryVideoMemoryInfo).
// Past the budget Windows starts moving the process's pictures out of the card's own memory, which shows
// as stutter. Nothing here names a game: any game near its card's limit is treated the same way.
// Rules:
//   - memory is short once the use stays at or over `short_at` of the budget for `short_seconds` (7) in a row;
//   - it is enough again once the use stays at or under `ok_below` of the budget for the hold time;
//   - the hold starts at `first_hold` seconds; when memory runs short again within `return_window`
//     seconds of being called enough, the next hold doubles (up to `longest_hold`), so optional work is not
//     taken back and released again over and over in a game that sits at its limit.
// While memory is short the program's optional parts (the ones that only refine the picture and that the
// player never switched on) are released by their owners; nothing the player chose is switched off.
#include <cstdint>

namespace na::memory_pressure {

struct Params {
    double short_at = 0.95;        // of the budget
    double ok_below = 0.85;        // of the budget
    uint32_t short_seconds = 7;   // shorter windows catch the normal swings in use (level loads, scene changes)
    uint32_t first_hold = 10;      // seconds at or under ok_below before optional parts come back
    uint32_t longest_hold = 300;
    uint32_t return_window = 60;   // seconds
};

class Watch {
public:
    explicit Watch(const Params& p = {}) : p_(p) {}
    // One second. `budget_mb` <= 0: nothing known this second (no change). Returns true when Short() changed.
    bool Step(double usage_mb, double budget_mb)
    {
        ++now_;
        if (!(budget_mb > 0.0) || usage_mb < 0.0) return false;
        const double share = usage_mb / budget_mb;
        if (!short_) {
            over_run_ = share >= p_.short_at ? over_run_ + 1 : 0;
            if (over_run_ < p_.short_seconds) return false;
            short_ = true;
            over_run_ = under_run_ = 0;
            hold_ = (ended_at_ && now_ - ended_at_ <= p_.return_window && hold_) ? (hold_ * 2 > p_.longest_hold ? p_.longest_hold : hold_ * 2)
                                                                                : p_.first_hold;
            ++times_short_;
            return true;
        }
        under_run_ = share <= p_.ok_below ? under_run_ + 1 : 0;
        if (under_run_ < hold_) return false;
        short_ = false;
        under_run_ = over_run_ = 0;
        ended_at_ = now_;
        return true;
    }
    bool Short() const { return short_; }
    uint32_t Hold() const { return hold_ ? hold_ : p_.first_hold; } // seconds the current (or next) recovery needs
    uint32_t TimesShort() const { return times_short_; }

private:
    Params p_;
    bool short_ = false;
    uint64_t now_ = 0, ended_at_ = 0;
    uint32_t over_run_ = 0, under_run_ = 0, hold_ = 0, times_short_ = 0;
};

} // namespace na::memory_pressure
