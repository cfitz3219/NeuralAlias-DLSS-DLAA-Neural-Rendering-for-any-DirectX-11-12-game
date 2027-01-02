// Loupe and Split screen: which presented frames may be kept as the Before picture (the game without NeuralAlias, at its
// own full size) and as the After picture (the level the player chose, settled). Pure rules, the same for DX11 and DX12;
// overlay.cpp feeds them.
#pragma once
#include "core/fold_shading.hpp"
#include <cstdint>

namespace na::looking_glass::gate {

constexpr uint64_t kResizedMs = 700;    // after the game rebuilt its pictures at another size: its brightness and streaming settle
constexpr uint64_t kPatienceMs = 5000;  // then what the player is really shown counts, although it is not the level asked for
constexpr uint64_t kWaitMs = 15000, kWaitResizeMs = 25000; // given up after this; longer while the game changes size
constexpr uint32_t kBeforeFrames = 4, kAfterFramesLeast = 8;

// The game draws a smaller picture now, and switching NeuralAlias off for a moment does not bring its full size back: no
// true Before picture exists. A route that is only available, or is at full size, is no obstacle. At a level of the smaller
// window the game gets its full size back for the Before picture (small_window.hpp, off), unless the card has no room for it.
struct SmallerPicture {
    bool small_level = false; // the smaller window carries the level, and the card is too full for a change of size
    bool older_small = false; // the smaller picture without the judge, now drawn small
    bool slider = false;      // the game's settings file is read with another render scale
    double slider_fraction = 1.0;
    bool native = false;      // the game's own scale function is driven
    double native_fraction = 1.0;
    bool window_test = false;
    double window_fraction = 1.0;
};
constexpr bool FullSizeOutOfReach(const SmallerPicture& f)
{
    return f.small_level || f.older_small || (f.slider && f.slider_fraction > 0.0 && f.slider_fraction < 1.0) ||
           (f.native && f.native_fraction < 1.0) || (f.window_test && f.window_fraction < 1.0);
}

// Before: scaled = this Present enlarged a smaller picture; asked_small = the game's buffers still have a size of ours.
constexpr bool FullSize(bool scaled, bool asked_small) { return !scaled && !asked_small; }

// Why this Present cannot be the Before picture: the first thing in the way, in words for the log. nullptr: it can.
struct Before {
    bool this_chain = true;        // the picture belongs to the swap chain the menu is drawn on
    bool new_frame = true;         // a frame of the game not looked at yet
    bool scene = true;             // the game drew its 3D scene
    bool submitted = false;        // DLAA or the Fold still ran in it
    bool jittered = false;         // the game's camera or viewports were still moved by a fraction of a pixel
    bool older_recording = false;  // it ran commands recorded before NeuralAlias stepped aside
    bool busy = false;             // more of the game's work is being handed over right now
    bool small_draws = false;      // the scene was drawn into smaller pictures of ours
    bool coarse = false;           // the scene was shaded in blocks
    bool samplers_changing = false; // the game's own texture filtering is not back yet
    bool samplers_kept = false;    // the game holds copies of texture filters we changed
    bool full_size = true;
};
constexpr const char* Missing(const Before& b)
{
    return !b.this_chain ? "another swap chain" : !b.new_frame ? "no new frame" : !b.full_size ? "the game is not at its full size" :
           b.submitted ? "NeuralAlias still ran in it" : b.jittered ? "the camera was still shifted" :
           b.small_draws ? "the scene was drawn into smaller pictures" : b.coarse ? "the scene was shaded in blocks" :
           b.samplers_kept ? "the game keeps texture filters we changed" : b.samplers_changing ? "texture filters are still changing back" :
           b.busy ? "the game was still handing over work" : b.older_recording ? "work from before we stepped aside, or not only the game's own" :
           !b.scene ? "no 3D scene seen" : nullptr;
}

// DX12: why a submission during the capture is not the game's own picture, in words for the log (observe/producers.cpp).
enum Spoiled : uint32_t { kTextureFilters = 1, kUnknownList = 2, kOlderList = 4, kBundle = 8, kShifted = 16, kFilterCopies = 32, kOtherWork = 64 };
constexpr const char* SpoiledBy(uint32_t why)
{
    return why & kUnknownList ? "a command list never seen being recorded" : why & kBundle ? "a command list that runs a bundle" :
           why & kOlderList ? "a command list recorded before we stepped aside" : why & kShifted ? "a command list with a shifted camera" :
           why & kFilterCopies ? "a command list with our copies of the game's texture filters" :
           why & kTextureFilters ? "texture filters we changed are still in the game's hands" :
           why & kOtherWork ? "other work ran on the queue at the same time" : "nothing";
}

// DX12: a fence signal or wait made by the thread that is handing the game's command lists over, from inside that same
// call (our own bookkeeping, a library's, an overlay's). It draws nothing, so the picture stays the game's own. The queue
// counts every overlap (observe/queue_occurrences.hpp); this follows the ones that are only such signals, and any other
// overlap still shows as a difference.
struct SignalsInside {
    const void* queue = nullptr;
    uint64_t generation = 0; // the queue's overlap count, as far as signals of this thread explain it
    constexpr void Signal(const void* on, uint64_t now) { if (on && on == queue && now == generation + 1) generation = now; }
};

struct After {
    bool small_level = false;  // the smaller window carries the level
    bool scaled = false;       // this Present enlarged a smaller picture
    bool upscaled = false;     // and DLSS or FSR did it, not a plain stretch
    bool submitted = false;    // DLAA or the Fold ran inside this frame
    uint32_t asked = 0, shown = 0; // levels: 0 DLAA, 1 Quality, 2 Performance
    uint64_t waited_ms = 0;
};
constexpr bool LevelOnScreen(const After& a)
{
    if (a.small_level) return a.scaled && a.upscaled;
    if (a.scaled) return false; // on its way back to full size
    return a.submitted && (a.shown == a.asked || a.waited_ms >= kPatienceMs);
}
// Two rounds of the level's sample positions: with fewer, After would show a picture still gathering its detail.
constexpr uint32_t AfterFrames(uint32_t level, uint64_t waited_ms)
{
    const uint32_t full = 2 * na::fold::JitterCycle(level);
    return waited_ms >= kPatienceMs || full < kAfterFramesLeast ? kAfterFramesLeast : full;
}
constexpr bool Settled(uint32_t frames, uint32_t wanted, bool resized, uint64_t clean_ms)
{
    return frames >= wanted && (!resized || clean_ms >= kResizedMs);
}

} // namespace na::looking_glass::gate
