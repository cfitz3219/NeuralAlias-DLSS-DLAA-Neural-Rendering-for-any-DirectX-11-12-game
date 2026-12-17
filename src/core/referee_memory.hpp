#pragma once

#include "core/referee_coverage.hpp"
#include "core/referee_recovery.hpp"

#include <charconv>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace na::referee {

// VARIANT: referee/launch-memory
// What the Referee's stage recovery learned in earlier launches of the same
// game with the same runtime: for each API and each stage where flicker first
// appears, how often each control was kept on the screen, ruled out as
// harmful, or left without a verdict.
//
// These are hints, never verdicts. They only change the ORDER in which the
// live trial tries the controls: one that was kept before goes first, one that
// only did harm goes last. Every control is still proved on the screen by the
// same trial before it stays, and a control that did harm before is still
// tried when nothing else is left. A missing, damaged or stale record leaves
// discovery exactly as it is without one.
//
// Nothing process-local is stored: no resource, scene, placement or reader
// identity. The record is discarded as a whole when the game's executable or
// the runtime changed (the two identity strings below), or the schema did.
class Memory {
public:
    // Schema 2 (2026-11-27): also the coverage trial's classes (core/referee_coverage.hpp), as "c" rows.
    // Schema 3 (2026-12-03): also named choices, as "k" rows: any part of the Referee can remember how often
    // one of its choices held up or did not, under a short name, without another change of schema (the way
    // the small world is given its inputs, the kind of frames the game shows, and whatever comes next).
    static constexpr unsigned schema = 3;
    static constexpr size_t max_encoded_bytes = 16 * 1024;
    static constexpr uint32_t max_votes = 1000000;
    static constexpr unsigned choices = 64, choice_name = 48;
    struct Choice { std::string name; uint32_t kept = 0, harm = 0; };
    struct Recipe {
        uint64_t value = 0, decision = 0;
        uint32_t keeps = 0;
        std::string build;
    };

    const Recipe* Remembered(Control c, unsigned lane) const
    {
        if (unsigned(c) >= kControls || lane >= kLanes) return nullptr;
        const auto& recipe = recipes_[unsigned(c) * kLanes + lane];
        return recipe.keeps ? &recipe : nullptr;
    }

    bool Keep(Control c, unsigned lane, uint64_t value, uint64_t decision, const std::string& build)
    {
        if (unsigned(c) >= kControls || lane >= kLanes || !decision || !Identity(build)) return false;
        auto& recipe = recipes_[unsigned(c) * kLanes + lane];
        recipe.value = value;
        recipe.decision = decision;
        if (recipe.keeps < max_votes) ++recipe.keeps;
        recipe.build = build;
        return true;
    }
    enum class Hint : uint8_t { Unknown, Preferred, Avoided };
    static constexpr unsigned apis = 2, stages = 3, tools = 5;
    struct Entry {
        uint32_t kept = 0, harm = 0, inconclusive = 0;
        float reduction = -1.f; // best verified reduction on the screen while kept
    };

    void Clear() { *this = {}; }
    bool Empty() const
    {
        for (const auto& e : entries_) if (e.kept || e.harm || e.inconclusive) return false;
        for (const auto& e : coverage_) if (e.kept || e.harm) return false;
        for (const auto& api : choices_) if (!api.empty()) return false;
        for (const auto& recipe : recipes_) if (recipe.keeps) return false;
        return true;
    }
    // A named choice held up on the screen (kept) or did not. Returns true when the record changed.
    bool NoteChoice(bool dx12, const std::string& name, bool kept)
    {
        if (!Identity(name) || name.size() > choice_name) return false;
        auto& list = choices_[dx12 ? 1 : 0];
        auto it = std::find_if(list.begin(), list.end(), [&](const Choice& c) { return c.name == name; });
        if (it == list.end()) {
            if (list.size() >= choices) return false;
            list.push_back({name, 0, 0});
            it = list.end() - 1;
        }
        constexpr uint32_t limit = max_votes;
        if (kept) { if (it->kept < limit) ++it->kept; }
        else if (it->harm < limit) ++it->harm;
        return true;
    }
    // Hints, never verdicts: held up at least once and at least as often as not -> Preferred; never held up
    // and failed -> Avoided.
    Hint ChoiceHint(bool dx12, const std::string& name) const
    {
        for (const auto& c : choices_[dx12 ? 1 : 0])
            if (c.name == name) return c.kept && c.kept >= c.harm ? Hint::Preferred : c.harm && !c.kept ? Hint::Avoided : Hint::Unknown;
        return Hint::Unknown;
    }
    // A verdict kept under a name prefix: the row `prefix + value` replaces any earlier row with that prefix,
    // so the newest verdict is the one read back (the small world's verdict per level, world/small-first).
    // Returns true when the record changed.
    bool SetChoiceValue(bool dx12, const std::string& prefix, const std::string& value)
    {
        const std::string name = prefix + value;
        if (prefix.empty() || !Identity(name) || name.size() > choice_name) return false;
        auto& list = choices_[dx12 ? 1 : 0];
        bool same = false;
        for (auto it = list.begin(); it != list.end();) {
            if (it->name.compare(0, prefix.size(), prefix) != 0) { ++it; continue; }
            if (it->name == name && it->kept && !it->harm) { same = true; ++it; continue; }
            it = list.erase(it);
        }
        if (same) return false;
        if (list.size() >= choices) return false;
        list.push_back({name, 1, 0});
        return true;
    }
    // The value kept under `prefix` (empty: none).
    std::string ChoiceValue(bool dx12, const std::string& prefix) const
    {
        if (prefix.empty()) return {};
        for (const auto& c : choices_[dx12 ? 1 : 0])
            if (c.name.size() > prefix.size() && c.name.compare(0, prefix.size(), prefix) == 0 && c.kept) return c.name.substr(prefix.size());
        return {};
    }
    // VARIANT: referee/coverage-trial: a class of draws left off the jitter was kept on the sample, or put back.
    bool NoteCoverage(bool dx12, unsigned cls, bool kept)
    {
        if (cls >= kLeftClasses) return false;
        auto& e = coverage_[(dx12 ? 1u : 0u) * kLeftClasses + cls];
        constexpr uint32_t limit = max_votes;
        if (kept) { if (e.kept < limit) ++e.kept; }
        else if (e.harm < limit) ++e.harm;
        return true;
    }
    // Classes put back and never kept in earlier launches: tried after the others (hints, never verdicts).
    uint32_t CoverageAvoided(bool dx12) const
    {
        uint32_t bits = 0;
        for (unsigned c = 0; c < kLeftClasses; ++c) {
            const auto& e = coverage_[(dx12 ? 1u : 0u) * kLeftClasses + c];
            if (e.harm && !e.kept) bits |= 1u << c;
        }
        return bits;
    }
    // Returns true when the record changed and should be saved.
    bool Note(bool dx12, FlickerStage stage, RecoveryTool tool, TrialOutcome outcome, float reduction = -1.f)
    {
        auto* e = Find(dx12, stage, tool);
        if (!e) return false;
        constexpr uint32_t limit = max_votes;
        switch (outcome) {
        case TrialOutcome::Improved:
            if (e->kept < limit) ++e->kept;
            if (reduction > e->reduction && reduction <= 1.f) e->reduction = reduction;
            return true;
        case TrialOutcome::Harm:
            if (e->harm < limit) ++e->harm;
            return true;
        case TrialOutcome::Insufficient:
        case TrialOutcome::Unavailable:
        case TrialOutcome::Slower:
            if (e->inconclusive < limit) ++e->inconclusive;
            return true;
        default:
            return false;
        }
    }
    const Entry* Get(bool dx12, FlickerStage stage, RecoveryTool tool) const
    {
        return const_cast<Memory*>(this)->Find(dx12, stage, tool);
    }
    // Controls kept at least once and kept at least as often as they did harm.
    uint8_t Preferred(bool dx12, FlickerStage stage) const { return Select(dx12, stage, true); }
    // Controls that did harm and were never kept.
    uint8_t Avoided(bool dx12, FlickerStage stage) const { return Select(dx12, stage, false); }

    static bool Identity(const std::string& s)
    {
        return !s.empty() && s.size() <= 128 &&
               std::all_of(s.begin(), s.end(), [](unsigned char c) { return c > 32 && c < 127; });
    }
    std::string Encode(const std::string& game, const std::string& runtime) const
    {
        if (!Identity(game) || !Identity(runtime)) return {};
        std::ostringstream out;
        out << "NA_REFEREE_MEMORY " << schema << '\n' << game << '\n' << runtime << '\n';
        for (unsigned i = 0; i < entries_.size(); ++i) {
            const auto& e = entries_[i];
            if (!e.kept && !e.harm && !e.inconclusive) continue;
            char reduction[32];
            std::snprintf(reduction, sizeof reduction, "%.4f", e.reduction);
            out << i / (stages * tools) << ' ' << i / tools % stages << ' ' << i % tools << ' '
                << e.kept << ' ' << e.harm << ' ' << e.inconclusive << ' ' << reduction << '\n';
        }
        for (unsigned i = 0; i < coverage_.size(); ++i) {
            const auto& e = coverage_[i];
            if (!e.kept && !e.harm) continue;
            out << "c " << i / kLeftClasses << ' ' << i % kLeftClasses << ' ' << e.kept << ' ' << e.harm << '\n';
        }
        for (unsigned api = 0; api < apis; ++api)
            for (const auto& c : choices_[api]) out << "k " << api << ' ' << c.name << ' ' << c.kept << ' ' << c.harm << '\n';
        for (unsigned i = 0; i < recipes_.size(); ++i) {
            const auto& recipe = recipes_[i];
            if (recipe.keeps)
                out << "r " << i / kLanes << ' ' << i % kLanes << ' ' << recipe.value << ' ' << recipe.decision
                    << ' ' << recipe.keeps << " keep " << recipe.build << '\n';
        }
        return out.str();
    }
    enum class Load { Loaded, Missing, Invalid, Stale };
    Load Decode(const std::string& text, const std::string& game, const std::string& runtime, bool previous_recipes = false)
    {
        Clear();
        if (text.empty()) return Load::Missing;
        if (text.size() > max_encoded_bytes || text.back() != '\n') return Load::Invalid;
        std::istringstream in(text);
        std::string magic, stored_game, stored_runtime;
        unsigned version = 0;
        in >> magic >> version >> stored_game >> stored_runtime;
        if (!in || magic != "NA_REFEREE_MEMORY" || !Identity(stored_game) || !Identity(stored_runtime)) return Load::Invalid;
        if (version != schema || stored_game != game || (stored_runtime != runtime && !previous_recipes)) return Load::Stale;
        const bool different_runtime = stored_runtime != runtime;
        Memory read;
        for (unsigned lines = 0;; ++lines) {
            unsigned api = 0, stage = 0, tool = 0;
            Entry e;
            in >> std::ws;
            if (in.peek() == 'r') {
                char tag = 0;
                unsigned control = 0, lane = 0;
                Recipe recipe;
                std::string outcome;
                in >> tag >> control >> lane;
                if (!ReadUnsigned(in, recipe.value) || !ReadUnsigned(in, recipe.decision) || !ReadVote(in, recipe.keeps)) return Load::Invalid;
                in >> outcome >> recipe.build;
                if (!in || control >= kControls || lane >= kLanes || !recipe.keeps || !recipe.decision ||
                    outcome != "keep" || !Identity(recipe.build)) return Load::Invalid;
                auto& slot = read.recipes_[control * kLanes + lane];
                if (slot.keeps) return Load::Invalid;
                slot = std::move(recipe);
                continue;
            }
            if (in.peek() == 'c') {
                char tag = 0;
                unsigned capi = 0, cls = 0;
                Entry ce;
                in >> tag >> capi >> cls;
                if (!ReadVote(in, ce.kept) || !ReadVote(in, ce.harm) || capi >= apis || cls >= kLeftClasses) return Load::Invalid;
                auto& slot = read.coverage_[capi * kLeftClasses + cls];
                if (slot.kept || slot.harm) return Load::Invalid;
                slot = ce;
                continue;
            }
            if (in.peek() == 'k') {
                char tag = 0;
                unsigned kapi = 0;
                Choice k;
                in >> tag >> kapi >> k.name;
                if (!ReadVote(in, k.kept) || !ReadVote(in, k.harm) || kapi >= apis || !Identity(k.name) || k.name.size() > choice_name || read.choices_[kapi].size() >= choices) return Load::Invalid;
                for (const auto& have : read.choices_[kapi]) if (have.name == k.name) return Load::Invalid; // a row may appear once
                read.choices_[kapi].push_back(k);
                continue;
            }
            in >> api;
            if (in.eof() && in.fail()) break;
            in >> stage >> tool;
            if (!ReadVote(in, e.kept) || !ReadVote(in, e.harm) || !ReadVote(in, e.inconclusive)) return Load::Invalid;
            in >> e.reduction;
            if (!in || lines >= apis * stages * tools || api >= apis || stage >= stages || tool >= tools ||
                !(e.reduction >= -1.f && e.reduction <= 1.f)) return Load::Invalid;
            auto& slot = read.entries_[(api * stages + stage) * tools + tool];
            if (slot.kept || slot.harm || slot.inconclusive) return Load::Invalid; // a row may appear once
            slot = e;
        }
        *this = std::move(read);
        // Compatibility readers may order this launch with earlier records.
        // The active judges still prove each selected recipe against this build.
        return different_runtime ? Load::Stale : Load::Loaded;
    }

private:
    static bool ReadUnsigned(std::istream& in, uint64_t& value)
    {
        std::string token;
        if (!(in >> token)) return false;
        const char* end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    }

    static bool ReadVote(std::istream& in, uint32_t& value)
    {
        std::string token;
        if (!(in >> token)) return false;
        const char* end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end && value <= max_votes;
    }

    static int ToolIndex(RecoveryTool tool)
    {
        const unsigned bit = Bit(tool);
        for (unsigned i = 0; i < tools; ++i) if (bit == (1u << i)) return int(i);
        return -1;
    }
    Entry* Find(bool dx12, FlickerStage stage, RecoveryTool tool)
    {
        const int t = ToolIndex(tool);
        const unsigned s = unsigned(stage) - 1;
        if (t < 0 || s >= stages) return nullptr;
        return &entries_[((dx12 ? 1u : 0u) * stages + s) * tools + unsigned(t)];
    }
    uint8_t Select(bool dx12, FlickerStage stage, bool preferred) const
    {
        const unsigned s = unsigned(stage) - 1;
        if (s >= stages) return 0;
        uint8_t bits = 0;
        for (unsigned t = 0; t < tools; ++t) {
            const auto& e = entries_[((dx12 ? 1u : 0u) * stages + s) * tools + t];
            if (preferred ? (e.kept && e.kept >= e.harm) : (e.harm && !e.kept)) bits |= uint8_t(1u << t);
        }
        return bits;
    }
    std::array<Recipe, kSlots> recipes_{};
    std::array<Entry, apis * stages * tools> entries_{};
    std::array<Entry, apis * kLeftClasses> coverage_{};
    std::array<std::vector<Choice>, apis> choices_{};
};

} // namespace na::referee
