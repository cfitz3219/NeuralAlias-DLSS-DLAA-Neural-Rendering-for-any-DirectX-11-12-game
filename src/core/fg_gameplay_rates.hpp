#pragma once

#include <cstdint>

namespace na::fglive {

// One coherent reading for the menu. Tag each window with the selection
// that queued the work, so a delayed x2 result cannot confirm a new x3.
struct GameplayRates {
    uint32_t selection = 0;
    uint16_t produced = 0;
    uint16_t accepted = 0;
};

// Used only by the presentation worker. Times are group completion ticks.
// No menu frames, synthetic extrapolation from render FPS or GPU readback.
struct GameplayWindow {
    int64_t start = 0, last = 0;
    uint32_t key = 0, made = 0, sent = 0, generated_sent = 0;

    bool Finish(int64_t now, int64_t frequency, uint32_t selection, unsigned generated,
                unsigned accepted_generated, bool accepted_real, GameplayRates& result) {
        if (!selection || frequency <= 0) { *this = {}; return false; }
        if (key != selection || now < last || now - last > frequency / 2) {
            *this = {};
            key = selection;
            start = last = now;
            result = {key, 0, 0};
            return true;
        }
        last = now;
        made += 1 + generated;
        sent += accepted_generated + (accepted_real ? 1u : 0u);
        generated_sent += accepted_generated;
        const auto elapsed = now - start;
        if (elapsed < frequency) return false;
        auto fps = [&](uint32_t count) {
            return static_cast<uint16_t>((count * frequency + elapsed / 2) / elapsed);
        };
        result = {key, 0, 0};
        if (generated_sent) result = {key, fps(made), fps(sent)};
        made = sent = generated_sent = 0;
        start = now;
        return true;
    }
};

} // namespace na::fglive
