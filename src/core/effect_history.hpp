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

} // namespace na::effect_history
