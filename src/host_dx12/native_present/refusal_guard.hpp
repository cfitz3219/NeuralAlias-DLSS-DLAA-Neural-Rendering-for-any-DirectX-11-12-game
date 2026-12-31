// May this game be told "no" when it asks for its fullscreen back? A game whose window is over the whole screen can be told that
// it is in a window, and some follow their window's size then. Asked for fullscreen meanwhile, a "no" is only right for a game
// that can take one: some close themselves over any answer but "done", others over "done" without being in fullscreen. So:
//  - the game's own code says it, read where our answer goes back to: it never looks at the answer, or it knows this very error
//    by name. Anything else is unknown, and an unknown game gets its fullscreen, truly, and the level goes to the Fold;
//  - a question the game never asked before, right after a "no", ends the trial: it may be checking what it got;
//  - a trial has few asks, few rebuilds and a time limit;
//  - a trial is written down before it begins. A program that ended during one is never tried again.
// Pure rules, no Windows calls. The bytes are only read, never changed or run.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "../../../third_party/minhook/src/hde/hde64.h"

namespace na::native_present::refusal {
constexpr uint32_t kNotNow = 0x887A0022u; // DXGI_ERROR_NOT_CURRENTLY_AVAILABLE: documented for a fullscreen that can't be had now
enum class Proof : uint32_t { Unknown, Ignored, Named };
inline const char* Name(Proof p) { return p == Proof::Ignored ? "never_looked_at" : p == Proof::Named ? "known_by_name" : "unknown"; }

// What x64 code does with kNotNow in eax, from the place a call came from. It is followed with that very value, so a branch on
// it goes one way. Every instruction that is not understood ends it as unknown.
inline Proof ReadAnswerUse(const uint8_t* code, size_t size)
{
    enum : uint32_t { kRax = 1, kArguments = 1u << 1 | 1u << 2 | 1u << 8 | 1u << 9, kVolatile = 1u << 0 | 1u << 1 | 1u << 2 | 0xFu << 8 };
    uint32_t held = kRax;  // the registers that hold the answer
    bool looked = false;   // the code has compared it with something
    bool known = false;    // the flags are those of answer - against
    uint32_t against = 0;
    size_t at = 0;
    for (int steps = 0; steps < 48; ++steps) {
        if (!held) return looked ? Proof::Unknown : Proof::Ignored;
        if (at >= size) return Proof::Unknown;
        uint8_t bytes[32]{};
        std::memcpy(bytes, code + at, size - at < 15 ? size - at : 15);
        hde64s h{};
        hde64_disasm(bytes, &h);
        if (!h.len || (h.flags & F_ERROR) || h.len > size - at || h.p_67 || h.p_lock) return Proof::Unknown;
        const size_t next = at + h.len;
        const uint32_t reg = 1u << (h.modrm_reg | h.rex_r << 3), rm = 1u << (h.modrm_rm | h.rex_b << 3), low = 1u << ((h.opcode & 7) | h.rex_b << 3);
        const bool modrm = (h.flags & F_MODRM) != 0, direct = modrm && h.modrm_mod == 3;
        if (modrm && !direct) { // an address made of the answer
            if (h.flags & F_SIB) {
                const uint32_t base = h.sib_base | h.rex_b << 3, index = h.sib_index | h.rex_x << 3;
                if (((h.sib_base != 5 || h.modrm_mod) && (held >> base & 1)) || (index != 4 && (held >> index & 1))) return Proof::Unknown;
            } else if (!(h.modrm_mod == 0 && h.modrm_rm == 5) && (held & rm)) return Proof::Unknown;
        }
        const uint32_t place = direct ? rm : 0; // the register the r/m operand is, if it is one
        const auto wide = [&] { return !h.p_66; };
        const auto write = [&](uint32_t to) { held &= ~to; };
        const auto jump = [&](int64_t by) { const int64_t to = int64_t(next) + by; if (to < 0 || uint64_t(to) >= size) return false; at = size_t(to); return true; };
        const auto branch = [&](uint32_t cc, int64_t by) { // false: not known
            if (!known) return false;
            const uint32_t a = kNotNow, r = a - against;
            const bool zero = r == 0, carry = a < against, sign = (r >> 31) != 0, over = (((a ^ against) & (a ^ r)) >> 31) != 0;
            bool yes;
            switch (cc >> 1) {
            case 0: yes = over; break;
            case 1: yes = carry; break;
            case 2: yes = zero; break;
            case 3: yes = carry || zero; break;
            case 4: yes = sign; break;
            case 6: yes = sign != over; break;
            case 7: yes = zero || sign != over; break;
            default: return false;
            }
            if (cc & 1) yes = !yes;
            if (yes) return jump(by);
            at = next;
            return true;
        };
        const uint8_t op = h.opcode;
        if (op == 0x0F) {
            const uint8_t b = h.opcode2;
            if (b >= 0x80 && b <= 0x8F) { if (!branch(b & 15u, int32_t(h.imm.imm32))) return Proof::Unknown; continue; }
            if (b == 0x1F) {}
            else if (b == 0xB6 || b == 0xB7 || b == 0xBE || b == 0xBF) { if (held & place) return Proof::Unknown; if (!wide() && (held & reg)) return Proof::Unknown; write(reg); }
            else if ((b >= 0x40 && b <= 0x4F) || b == 0xAF) { if (held & (place | reg)) return Proof::Unknown; if (b == 0xAF) known = false; }
            else if (b >= 0x90 && b <= 0x9F) { if (held & place) return Proof::Unknown; }
            else if (b == 0x6E || b == 0x7E) { if (held & place) return Proof::Unknown; }
            else if (b == 0x10 || b == 0x11 || (b >= 0x12 && b <= 0x17) || b == 0x28 || b == 0x29 || b == 0x54 || b == 0x57 || (b >= 0x58 && b <= 0x5F) || b == 0x6F || b == 0x7F || b == 0xD6 || b == 0xEF) {}
            else return Proof::Unknown;
        } else if (op < 0x40 && (op & 7) < 6) { // add or adc sbb and sub xor cmp
            const uint32_t kind = op >> 3, form = op & 7;
            if (form < 4) {
                if ((kind == 6 || kind == 5) && direct && rm == reg && (form & 1) && wide()) write(rm); // set to nothing
                else if (held & (place | reg)) return Proof::Unknown;
            } else if (held & kRax) {
                if (kind != 7 || form != 5 || !wide()) return Proof::Unknown;
                looked = known = true; against = h.imm.imm32;
                if (against == kNotNow) return Proof::Named;
                at = next; continue;
            }
            known = false;
        } else if (op >= 0x50 && op <= 0x57) { if (held & low) return Proof::Unknown; }
        else if (op >= 0x58 && op <= 0x5F) write(low);
        else if (op == 0x63) { if (held & place) return Proof::Unknown; write(reg); }
        else if (op >= 0x70 && op <= 0x7F) { if (!branch(op & 15u, int8_t(h.imm.imm8))) return Proof::Unknown; continue; }
        else if (op == 0x80 || op == 0x81 || op == 0x83) {
            if (held & place) {
                if (op == 0x80 || h.modrm_reg != 7 || !wide()) return Proof::Unknown;
                looked = known = true; against = op == 0x81 ? h.imm.imm32 : uint32_t(int32_t(int8_t(h.imm.imm8)));
                if (against == kNotNow) return Proof::Named;
                at = next; continue;
            }
            known = false;
        } else if (op == 0x84 || op == 0x85) {
            if (held & (place | reg)) {
                if (op == 0x84 || !wide() || !direct || !(held & rm) || !(held & reg)) return Proof::Unknown; // both are the answer: itself against nothing
                looked = known = true; against = 0;
                at = next; continue;
            }
            known = false;
        } else if (op == 0x88 || op == 0x89) {
            if (held & reg) { if (op == 0x88 || !direct || !wide()) return Proof::Unknown; held |= rm; } // kept in memory: may be looked at later
            else { if ((op == 0x88 || !wide()) && (held & place)) return Proof::Unknown; write(place); }
        } else if (op == 0x8A || op == 0x8B) {
            if (held & place) { if (op == 0x8A || !wide()) return Proof::Unknown; held |= reg; }
            else { if ((op == 0x8A || !wide()) && (held & reg)) return Proof::Unknown; write(reg); }
        } else if (op == 0x8D) { if (!wide() && (held & reg)) return Proof::Unknown; write(reg); }
        else if (op == 0x90) { if (h.rex_b) return Proof::Unknown; }
        else if (op == 0xA8 || op == 0xA9) { if (held & kRax) return Proof::Unknown; known = false; }
        else if (op >= 0xB8 && op <= 0xBF) { if (!wide() && (held & low)) return Proof::Unknown; write(low); }
        else if (op == 0xC1 || op == 0xD1) { if (held & place) return Proof::Unknown; known = false; }
        else if (op == 0xC6 || op == 0xC7) { if ((op == 0xC6 || !wide()) && (held & place)) return Proof::Unknown; write(place); }
        else if (op == 0xEB) { if (!jump(int8_t(h.imm.imm8))) return Proof::Unknown; continue; }
        else if (op == 0xE9) { if (!jump(int32_t(h.imm.imm32))) return Proof::Unknown; continue; }
        else if (op == 0xE8 || (op == 0xFF && h.modrm_reg == 2)) {
            if ((held & kArguments) || (held & place)) return Proof::Unknown; // handed on
            held &= ~kVolatile;
            known = false;
        } else if (op == 0xFF && h.modrm_reg < 2) { if (held & place) return Proof::Unknown; known = false; }
        else return Proof::Unknown; // a return hands it on, among others
        at = next;
    }
    return Proof::Unknown;
}

// One trial for each level picked, and what the program has shown so far. The caller holds a lock.
enum class Answer : uint32_t { No, Fullscreen };
constexpr uint32_t kAsks = 6;        // for fullscreen, by a game that has not followed its window
constexpr uint32_t kRebuilds = 3;    // at a size of its own, during a trial
constexpr uint64_t kFollowMs = 3500; // it follows its window within this time, or the trial is over
constexpr uint64_t kSureMs = 10000;  // running on this long after the first "no", it has coped
constexpr uint64_t kQuietMs = 3000;  // closed later than this, and with this many pictures shown since, its player did it
constexpr uint64_t kQuietPictures = 30;
constexpr uint64_t kCheckPictures = 3; // a new question this soon after a "no" may be a check of it
class Guard {
public:
    void Forbid() { forbidden_ = true; } // it ended during a trial once
    bool Allowed() const { return !forbidden_; }
    void Begin(uint64_t picture, uint64_t now) { on_ = true; pending_ = true; said_no_ = false; asks_ = 0; began_ = last_ = now; last_picture_ = picture; }
    void End() { on_ = false; }
    bool On() const { return on_; }
    // It asks for fullscreen. `proof` comes from the place it asks from.
    Answer Asked(Proof proof, bool followed, uint64_t picture, uint64_t now)
    {
        if (!on_ || forbidden_ || proof == Proof::Unknown || (!followed && asks_ >= kAsks)) return Answer::Fullscreen;
        ++asks_;
        if (!said_no_) { last_ = now; last_picture_ = picture; } // the first one counts: a game may go on asking on every picture
        said_no_ = true; no_at_ = picture;
        return Answer::No;
    }
    // It asks whether it is in fullscreen, from `site`. True: the trial ends here, and the answer is yes.
    bool Checks(uint64_t site, uint64_t picture)
    {
        if (!on_) return false;
        for (uint32_t i = 0; i < count_; ++i) if (sites_[i] == site) return false;
        if (said_no_ && picture - no_at_ < kCheckPictures) return true;
        if (count_ < kSites) sites_[count_++] = site;
        return false;
    }
    bool TooLong(bool followed, uint64_t now) const { return on_ && !followed && now > began_ && now - began_ >= kFollowMs; }
    // Once, when the note of the trial can be crossed out.
    bool Coped(uint64_t now)
    {
        if (!pending_ || now <= last_ || now - last_ < kSureMs) return false;
        pending_ = false;
        return true;
    }
    bool Pending() const { return pending_; }
    // Its window is told to close while the note stands. True: the trial is not the reason, and the note can be crossed out.
    bool ClosedByPlayer(uint64_t picture, uint64_t now)
    {
        if (!pending_ || now <= last_ || now - last_ < kQuietMs || picture < last_picture_ + kQuietPictures) return false;
        pending_ = false;
        return true;
    }
    uint32_t Asks() const { return asks_; }
private:
    static constexpr uint32_t kSites = 32;
    uint64_t sites_[kSites]{};
    uint64_t began_ = 0, last_ = 0, last_picture_ = 0, no_at_ = 0;
    uint32_t count_ = 0, asks_ = 0;
    bool on_ = false, pending_ = false, said_no_ = false, forbidden_ = false;
};
} // namespace na::native_present::refusal
