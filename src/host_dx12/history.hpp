#pragma once
// The program's one account of DLSS's (or FSR's) history starting over (core/history_line.hpp), for both APIs and every
// route: inside the frame, at Present in the smaller window, in the 64-bit companion.
#include "core/history_line.hpp"
#include "host_dx12/capture/referee_gpu.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include <mutex>

namespace na::history {

namespace detail {
inline std::mutex g_m; // held for the line only, never while calling another part
inline Line g_line;
}

// DLSS was given this picture with its history started over. Said once per picture, before the Referee records it: what the
// Referee has gathered so far says nothing about the pictures that follow.
inline void StartedOver(const nr::GameFrame& picture, referee::RestartWhy why)
{
    if (why == referee::RestartWhy::Unsaid) why = referee::RestartWhy::Feature; // DLSS's own working set was made anew
    {
        std::lock_guard<std::mutex> lock(detail::g_m);
        detail::g_line.Say(static_cast<uint32_t>(picture.source), picture.ordinal, why);
    }
    referee::gpu::NotifyEvaluationReset();
    referee::gpu::NoteRestart(why);
}

// Asked by a part that keeps a history of its own, under its own lock, for the picture it is about to use.
inline bool Due(Reader& reader, const nr::GameFrame& picture, referee::RestartWhy* why = nullptr)
{
    if (picture.source == nr::FrameSource::External) return false; // the game's own DLSS says it with its inputs
    std::lock_guard<std::mutex> lock(detail::g_m);
    return detail::g_line.Due(reader, static_cast<uint32_t>(picture.source), picture.ordinal, why);
}

} // namespace na::history
