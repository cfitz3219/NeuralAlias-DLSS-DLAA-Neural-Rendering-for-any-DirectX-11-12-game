// The ways of telling a game a smaller size take turns by themselves: first the display change with the messages Windows
// sends after it, then the staged answers, then none (the Fold carries the level). A way that failed is not tried again at the
// same place - window, monitor, fullscreen state - and all ways together have one budget of the game's rebuilds, so a game
// that insists on its own size rebuilds a handful of times once, never for as long as it runs.
// Pure rules, no Windows calls.
#pragma once
#include <cstdint>

namespace na::native_present::ladder {
enum class Way : uint32_t { None, Display, Staged };
enum class Next : uint32_t { Go, Staged, End }; // go on with this way; the staged answers now; no way is left
struct Place {
    uint64_t window = 0;
    int64_t monitor = 0;   // the real one, position and size
    bool fullscreen = false;
    bool operator==(const Place& o) const { return window == o.window && monitor == o.monitor && fullscreen == o.fullscreen; }
};
// The game's own size asked for this often: the next way. At the first already, and that very resize is served as asked. A game
// that names its own size draws and copies at that size: buffers of the smaller one under it are a picture cut off at the
// corner or, on DirectX 12, a copy between two sizes, which takes the device away.
constexpr uint32_t kDisplayAsks = 1;
constexpr uint32_t kBudget = 8;      // in all ways together
inline const char* Name(Way w) { return w == Way::Display ? "display_change" : w == Way::Staged ? "staged_answers" : "none"; }

class Ladder {
public:
    void SetDisplayAsks(uint32_t n) { display_asks_ = n ? n : kDisplayAsks; } // for comparisons in the test game
    // A smaller size is about to be told: by which way? None: every way has failed at this place.
    Way Begin(const Place& at)
    {
        if (!(at == at_)) { at_ = at; failed_ = 0; }
        asks_ = way_asks_ = 0;
        followed_ = false;
        return way_ = !failed(Way::Display) ? Way::Display : !failed(Way::Staged) ? Way::Staged : Way::None;
    }
    // The game asked for buffers of its own size instead.
    Next Refused()
    {
        if (way_ == Way::None || followed_) return Next::Go;
        ++asks_; ++way_asks_;
        if (asks_ >= kBudget) return fail(true);
        return way_ == Way::Display && way_asks_ >= display_asks_ ? fail(false) : Next::Go;
    }
    // Everything of this way was told and nothing came of it, or it ended by its own rule.
    Next Failed() { return way_ == Way::None || followed_ ? Next::Go : fail(false); }
    void Followed() { followed_ = way_ != Way::None; }
    // Ended by something else (another level, another monitor): no verdict.
    void Stop() { way_ = Way::None; }
    Way Now() const { return way_; }
    bool Running() const { return way_ != Way::None && !followed_; }
    uint32_t Asks() const { return asks_; }
private:
    static uint32_t bit(Way w) { return 1u << static_cast<uint32_t>(w); }
    bool failed(Way w) const { return (failed_ & bit(w)) != 0; }
    Next fail(bool all)
    {
        failed_ |= bit(way_);
        way_asks_ = 0;
        if (!all && way_ == Way::Display && !failed(Way::Staged)) { way_ = Way::Staged; return Next::Staged; }
        way_ = Way::None;
        return Next::End;
    }
    Place at_{};
    Way way_ = Way::None;
    uint32_t failed_ = 0, asks_ = 0, way_asks_ = 0, display_asks_ = kDisplayAsks;
    bool followed_ = false;
};
} // namespace na::native_present::ladder