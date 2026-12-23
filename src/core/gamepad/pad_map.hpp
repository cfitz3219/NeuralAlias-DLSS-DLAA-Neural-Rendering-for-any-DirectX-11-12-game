// Any controller, read the same way: what the buttons and sticks of an Xbox, PlayStation,
// Nintendo or plain USB/Bluetooth pad mean, put into one shape (the Xbox one, because XInput pads
// arrive in it already). Nothing here touches Windows, so it is the same for every API and can be
// checked anywhere. The reading itself: pad_reader.hpp.
//
// Buttons are mapped by what they MEAN, not where they sit: "confirm" is A on an Xbox pad, Cross
// on a PlayStation pad and A (by its printed letter) on a Nintendo pad; "back" is B, Circle and B.
#pragma once

#include <cstddef>
#include <cstdint>

namespace na::pad {

// The Xbox (XInput) button bits.
enum : uint16_t {
    kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008,
    kStart = 0x0010, kBack = 0x0020,             // Start / Select: Options / Share (Create), + / -; held 2 s, Select opens the menu
    kShoulderL = 0x0100, kShoulderR = 0x0200,
    kConfirm = 0x1000, kCancel = 0x2000,          // A / B (the meaning, whatever the pad prints)
    kWest = 0x4000, kNorth = 0x8000,              // X / Y
};

struct State {
    uint16_t buttons = 0;
    int16_t lx = 0, ly = 0; // left stick, up positive (the XInput way)
};

// Several pads at once: every button any of them holds, and the stick pushed furthest.
inline void Merge(State& into, const State& pad)
{
    into.buttons |= pad.buttons;
    const auto size = [](const State& s) { return (s.lx < 0 ? -s.lx : s.lx) + (s.ly < 0 ? -s.ly : s.ly); };
    if (size(pad) > size(into)) { into.lx = pad.lx; into.ly = pad.ly; }
}

// Which numbered HID button (1-based) means what, by the pad's maker. 0: none.
struct ButtonLayout { uint8_t confirm, cancel, west, north, shoulder_l, shoulder_r, select, start; };
inline ButtonLayout LayoutFor(uint16_t vendor)
{
    switch (vendor) {
    case 0x057E: return {2, 1, 3, 4, 5, 6, 9, 10}; // Nintendo: 1 B (bottom), 2 A (right), 3 Y, 4 X, 9 -, 10 +
    case 0x0079: return {3, 2, 4, 1, 5, 6, 9, 10}; // DragonRise plain USB pads: 1 top, 2 right, 3 bottom, 4 left
    default:     return {2, 3, 1, 4, 5, 6, 9, 10}; // PlayStation, Logitech / 8BitDo in DirectInput mode and most
                                                    // others: 1 left, 2 bottom, 3 right, 4 top, 9 select, 10 start
    }
}
inline uint16_t ButtonsFrom(const uint16_t* pressed, size_t count, const ButtonLayout& l)
{
    uint16_t out = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint16_t b = pressed[i];
        if (!b) continue;
        if (b == l.confirm) out |= kConfirm;
        else if (b == l.cancel) out |= kCancel;
        else if (b == l.west) out |= kWest;
        else if (b == l.north) out |= kNorth;
        else if (b == l.shoulder_l) out |= kShoulderL;
        else if (b == l.shoulder_r) out |= kShoulderR;
        else if (b == l.select) out |= kBack;
        else if (b == l.start) out |= kStart;
    }
    return out;
}

// A hat switch (the D-pad of most HID pads): 8 directions clockwise from up, or 4; anything
// outside the range is "not pressed".
inline uint16_t HatToDpad(long value, long logical_min, long logical_max)
{
    const long count = logical_max - logical_min + 1, v = value - logical_min;
    if (v < 0 || v >= count) return 0;
    static const uint16_t eight[8] = {kUp, kUp | kRight, kRight, kRight | kDown, kDown, kDown | kLeft, kLeft, kLeft | kUp};
    static const uint16_t four[4] = {kUp, kRight, kDown, kLeft};
    if (count == 8) return eight[v];
    if (count == 4) return four[v];
    return 0;
}

// An HID value as the report holds it (`bits` wide), read against its logical range.
inline long SignedValue(unsigned long raw, unsigned bits, long logical_min)
{
    if (logical_min >= 0 || bits == 0 || bits >= 32) return static_cast<long>(raw);
    const unsigned long sign = 1ul << (bits - 1);
    return (raw & sign) ? static_cast<long>(raw | ~((sign << 1) - 1)) : static_cast<long>(raw);
}
// A stick axis to -32768..32767; `flip` for HID's Y (down positive) into XInput's (up positive).
inline int16_t Axis(long value, long logical_min, long logical_max, unsigned bits, bool flip)
{
    if (logical_max <= logical_min && bits > 0 && bits < 32) logical_max = static_cast<long>((1ul << bits) - 1); // a range the descriptor wrote signed
    if (logical_max <= logical_min) return 0;
    const double t = (static_cast<double>(value) - logical_min) / static_cast<double>(logical_max - logical_min); // 0..1
    double v = (t * 2.0 - 1.0) * 32767.0;
    if (flip) v = -v;
    if (v > 32767.0) v = 32767.0;
    if (v < -32768.0) v = -32768.0;
    return static_cast<int16_t>(v);
}

// PlayStation pads over Bluetooth once a game or Steam has asked for their full report: report
// 0x11 (DualShock 4) and 0x31 (DualSense), which their descriptors do not describe. False for
// any other report.
inline bool SonyFullReport(const uint8_t* r, size_t n, State& out)
{
    size_t stick = 0, face = 0;
    if (n >= 1 && r[0] == 0x11) { stick = 3; face = stick + 4; }      // DualShock 4: LX LY RX RY, buttons
    else if (n >= 1 && r[0] == 0x31) { stick = 2; face = stick + 7; } // DualSense: LX LY RX RY L2 R2 count, buttons
    else return false;
    if (n < face + 2) return false;
    State s;
    const auto axis = [](uint8_t v, bool flip) {
        int a = (static_cast<int>(v) - 128) * 256;
        if (flip) a = -a;
        if (a > 32767) a = 32767;
        if (a < -32768) a = -32768;
        return static_cast<int16_t>(a);
    };
    s.lx = axis(r[stick], false);
    s.ly = axis(r[stick + 1], true);
    const uint8_t f = r[face], g = r[face + 1];
    s.buttons = HatToDpad(f & 0x0F, 0, 7);
    if (f & 0x10) s.buttons |= kWest;    // Square
    if (f & 0x20) s.buttons |= kConfirm; // Cross
    if (f & 0x40) s.buttons |= kCancel;  // Circle
    if (f & 0x80) s.buttons |= kNorth;   // Triangle
    if (g & 0x01) s.buttons |= kShoulderL;
    if (g & 0x02) s.buttons |= kShoulderR;
    if (g & 0x10) s.buttons |= kBack;    // Share / Create
    if (g & 0x20) s.buttons |= kStart;   // Options
    out = s;
    return true;
}

// Hold Select (View on Xbox, Share / Create on PlayStation, - on Nintendo) for two seconds: fires
// once. Select + Start was tried first (Dec 20), but Start also opened the game's own settings, so
// the menu could not be used beside the live game. SelectGate keeps the hold from the game.
class HoldToOpen {
public:
    static constexpr uint64_t kHoldMs = 2000;
    bool Update(uint16_t buttons, uint64_t now_ms)
    {
        if (!(buttons & kBack)) { since_ = 0; fired_ = false; return false; }
        if (!since_) since_ = now_ms ? now_ms : 1;
        if (fired_ || now_ms - since_ < kHoldMs) return false;
        fired_ = true;
        return true;
    }

private:
    uint64_t since_ = 0;
    bool fired_ = false;
};

// What the game is shown of Select, so holding it for the menu never acts in the game: Select is
// held back while it is down. Let go before the menu opened, the game gets an ordinary short press
// then (Select still works in every game, on release); held until the menu opened (or closed), the
// game never sees it. `used` says the press now down (or just let go) was taken by the menu; it
// comes from the reading thread, which watches the pad itself, so it holds even when the game did
// not ask for the pad during the hold.
class SelectGate {
public:
    static constexpr uint64_t kTapMs = 120; // long enough for a game polling at 10 frames a second
    uint16_t Filter(uint16_t buttons, bool used, uint64_t now_ms)
    {
        const bool down = (buttons & kBack) != 0;
        if (down && !down_) { down_ = true; tap_until_ = 0; }
        else if (!down && down_) { down_ = false; if (!used) tap_until_ = now_ms + kTapMs; }
        uint16_t out = static_cast<uint16_t>(buttons & ~kBack);
        if (!down && now_ms < tap_until_) out |= kBack;
        return out;
    }

private:
    bool down_ = false;
    uint64_t tap_until_ = 0;
};

// The XInput packet number a game is shown. Games may skip a state whose packet number did not
// change, so a change made by us alone (the held-back Select arriving, the pad resting while the
// menu is open) moves the number on as well.
class PacketCounter {
public:
    uint32_t Shown(uint32_t packet, uint16_t shown_buttons, bool resting)
    {
        if (seen_ && packet == last_packet_ && (shown_buttons != last_buttons_ || resting != last_resting_)) ++extra_;
        seen_ = true;
        last_packet_ = packet;
        last_buttons_ = shown_buttons;
        last_resting_ = resting;
        return packet + extra_;
    }

private:
    bool seen_ = false, last_resting_ = false;
    uint16_t last_buttons_ = 0;
    uint32_t last_packet_ = 0, extra_ = 0;
};

} // namespace na::pad
