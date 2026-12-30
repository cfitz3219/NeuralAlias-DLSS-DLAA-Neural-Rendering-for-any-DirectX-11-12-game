#pragma once
// When an effect with a memory of its own (Neural Rendering) must forget it, and why. Its look builds up over pictures: on
// a moving face, starting over at every picture costs about half of NVIDIA's change (measured 2026-12-29). So it forgets
// only when its memory really is of something else, and the log says how often and for which reason.
#include <array>
#include <cstdint>
#include <cstring>
#include <string>

namespace na::effect_history {

enum class Why : uint8_t {
    Start,     // its first picture, or a new working set
    Scene,     // DLSS started over (a cut, a new size drawn, ...)
    Gap,       // DLSS pictures it was not given: the next one's motion does not reach back to what it remembers
    Pause,     // no picture for a while
    Size,      // another size of the scene or the screen
    Settings,  // a setting that changes the picture it is given
    Interface, // the game's interface came into its picture, or left it
    Count
};
constexpr unsigned kWhys = unsigned(Why::Count);
constexpr const char* Name(Why w)
{
    constexpr const char* names[kWhys] = {"start", "scene", "gap", "pause", "size", "settings", "interface"};
    return unsigned(w) < kWhys ? names[unsigned(w)] : "start";
}

// Which picture of the scene: the program's number for it, and how many pictures DLSS had been given by then.
struct Picture { uint64_t number = 0, given = 0; };

// The motion of `now` starts at the picture before it that DLSS was given. Screens shown in between without a new scene
// (a game that shows each one twice, a menu for a moment) are no gap. Two views in one picture count DLSS twice: there the
// program's own number decides.
constexpr bool Follows(const Picture& last, const Picture& now)
{
    return last.number && (now.given == last.given + 1 || now.number == last.number + 1);
}

// The picture DLSS was given right after the last one the effect worked on. When it goes by without the effect, its motion is
// the missing step between that one and the next, so its copy must not be handed to a new picture yet.
constexpr bool Lost(const Picture& last, uint64_t given) { return last.number && given == last.given + 1; }

class Counts {
public:
    void Note(Why why) { ++by_[unsigned(why) < kWhys ? unsigned(why) : 0u]; }
    uint64_t Of(Why why) const { return by_[unsigned(why)]; }
    uint64_t Total() const { uint64_t n = 0; for (const auto v : by_) n += v; return n; }
    // "gap=3 scene=1": only the reasons there were, and only whole ones when the room runs out.
    void Text(char* out, size_t size) const
    {
        if (!out || !size) return;
        std::string text;
        for (unsigned i = 0; i < kWhys; ++i) {
            if (!by_[i]) continue;
            const std::string one = std::string(text.empty() ? "" : " ") + Name(Why(i)) + "=" + std::to_string(by_[i]);
            if (text.size() + one.size() >= size) break;
            text += one;
        }
        std::memcpy(out, text.c_str(), text.size() + 1);
    }
private:
    std::array<uint64_t, kWhys> by_{};
};

// A setting the effect cannot take without forgetting: NVIDIA's model starts its look over at every new detail strength
// (measured 2026-12-29: moving the slider from 50 to 100 gave the same pictures with our own restart and without). While
// such a setting moves, the value in use stays; the new one is taken once it has rested `rest_ms`, so one move of the
// slider costs one restart instead of one at every step. A value that does not make it forget is taken at once.
class Settle {
public:
    explicit constexpr Settle(uint64_t rest_ms) : rest_(rest_ms) {}
    bool Has() const { return has_; }
    uint32_t Used() const { return used_; }
    // `forgets`: going from the value in use to `wanted` would start the look over (and nothing else does so now).
    uint32_t Use(uint32_t wanted, bool forgets, uint64_t now_ms)
    {
        if (wanted != seen_ || !has_) { seen_ = wanted; since_ = now_ms; }
        if (!has_ || !forgets || now_ms - since_ >= rest_) used_ = wanted;
        has_ = true;
        return used_;
    }
private:
    uint64_t rest_, since_ = 0;
    uint32_t used_ = 0, seen_ = 0;
    bool has_ = false;
};

} // namespace na::effect_history
