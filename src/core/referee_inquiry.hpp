#pragma once
// Keep candidate selection independent of the renderer and of the check's measurement.
#include "core/referee_ledger.hpp"

#include <array>
#include <cmath>
#include <initializer_list>

namespace na::referee {

enum class Unknown : uint8_t { WhereIsWorld, IsHudKept, DidEffectReachWorld, Count };

struct Explanation {
    uint8_t id;
    float belief;
    bool on_probation;
};

struct Check {
    uint8_t id;
    float cost_ms;
    uint8_t separates;
    bool eligible;
    Control needs;
};

class Inquiry {
public:
    static constexpr unsigned kExplanations = 8;

    void Open(Unknown unknown, std::initializer_list<Explanation> explanations)
    {
        if (!Valid(unknown)) return;
        active_ = unknown;
        auto& question = questions_[unsigned(unknown)];
        question = {};
        for (const auto& e : explanations) {
            if (e.id >= kExplanations) continue;
            question.items[e.id] = e;
            question.alive |= Bit(e.id);
        }
    }

    template<size_t N>
    int Next(const std::array<Check, N>& checks) const
    {
        if (!Valid(active_)) return -1;
        const uint8_t alive = questions_[unsigned(active_)].alive;
        if (!AtLeastTwo(alive)) return -1;
        const Check* best = nullptr;
        for (const auto& c : checks) {
            if (!c.eligible || !AtLeastTwo(uint8_t(c.separates & alive)) ||
                !std::isfinite(c.cost_ms) || c.cost_ms < 0.f) continue;
            if (!best || Score(c) < Score(*best) || (Score(c) == Score(*best) && c.id < best->id)) best = &c;
        }
        return best ? int(best->id) : -1;
    }

    bool Choose(unsigned id)
    {
        if (!Valid(active_) || id >= kExplanations) return false;
        auto& question = questions_[unsigned(active_)];
        if (!(question.alive & Bit(id))) return false;
        if (question.choice != int(id)) question.supports = 0;
        question.choice = int(id);
        return true;
    }

    // Returns true when a choice already in effect has to be withdrawn.
    bool Result(int check, uint8_t supported, uint8_t contradicted, uint64_t now)
    {
        if (!Valid(active_) || check < 0) return false;
        auto& question = questions_[unsigned(active_)];
        question.check = check;
        question.when = now;
        question.alive &= uint8_t(~contradicted);
        const bool withdrawn = question.choice >= 0 && !(question.alive & Bit(unsigned(question.choice)));
        if (withdrawn) {
            question.choice = -1;
            question.supports = 0;
        } else if (question.choice >= 0) {
            const unsigned id = unsigned(question.choice);
            auto& e = question.items[id];
            if (e.on_probation) {
                if (!(supported & Bit(id))) question.supports = 0;
                else if (++question.supports >= 3) e.on_probation = false;
            }
        }
        if (question.choice < 0 && question.alive && !AtLeastTwo(question.alive)) {
            for (unsigned i = 0; i < kExplanations; ++i)
                if (question.alive & Bit(i)) question.choice = int(i);
        }
        return withdrawn;
    }

    const Explanation* Chosen(Unknown unknown) const
    {
        if (!Valid(unknown)) return nullptr;
        const auto& question = questions_[unsigned(unknown)];
        return question.choice < 0 ? nullptr : &question.items[unsigned(question.choice)];
    }

    uint8_t Alive(Unknown unknown) const { return Valid(unknown) ? questions_[unsigned(unknown)].alive : 0; }

    void Format(char* out, size_t size) const
    {
        if (!out || !size) return;
        if (!Valid(active_)) { out[0] = 0; return; }
        const auto& q = questions_[unsigned(active_)];
        unsigned alive = 0;
        for (unsigned i = 0; i < kExplanations; ++i) alive += (q.alive & Bit(i)) != 0;
        constexpr const char* names[] = {"where_is_world", "is_hud_kept", "did_effect_reach_world"};
        std::snprintf(out, size, "unknown=%s alive=%u chosen=%d check=%d at_ms=%llu",
                      names[unsigned(active_)], alive, q.choice, q.check, static_cast<unsigned long long>(q.when));
    }

    static constexpr uint8_t Bit(unsigned id) { return uint8_t(1u << id); }

private:
    static bool Valid(Unknown unknown) { return unsigned(unknown) < unsigned(Unknown::Count); }
    static bool AtLeastTwo(uint8_t bits) { return (bits & (bits - 1)) != 0; }
    static float Score(const Check& check) { return check.cost_ms; }

    struct Question {
        std::array<Explanation, kExplanations> items{};
        uint8_t alive = 0;
        int choice = -1, check = -1;
        unsigned supports = 0;
        uint64_t when = 0;
    };
    std::array<Question, unsigned(Unknown::Count)> questions_{};
    Unknown active_ = Unknown::Count;
};

} // namespace na::referee
