#pragma once
// VARIANT: jitter/small-overlays-by-cover on DirectX 12 (core/small_draw_cover.hpp; DirectX 11: native11/provider_jitter.cpp).
// Counts the pixels the card shades for a game's draw of two triangles or fewer that reads a picture of the frame, with a
// pipeline-statistics query on the game's own list, and keeps the ledger that says which pipelines draw small pictures.
//
// On a list the count is begun before the draw, ended before the list's next draw (or its close) and written out for
// reading when the list is closed: never inside a render pass, where that is not allowed. A count is read only after a
// fence, signalled on the queue that executed the list, proves the card has written it (the protocol of
// diag/gpu_timing.cpp): never a wait, never a flush. A recording that is reset gives its places back; one that is closed
// and never executed, or whose fence never arrives, keeps its place for good so that a late execution cannot write into
// a count begun since.
#include "core/small_draw_cover.hpp"

#include <d3d12.h>

#include <cstdint>

namespace na::smallcover {

void SetDevice(ID3D12Device* device);

// What is known of this pipeline's small draws in a scene of w x h. `*measure` is set when the coming draw is to be
// counted: the caller then calls Begin once it holds none of its own locks.
neural_alias::Cover Of(uint64_t pipeline, uint32_t scene_w, uint32_t scene_h, uint32_t frame, bool* measure);
// Starts the count for the draw that follows on `list`. `blocks`: pixels a shader invocation stands for (4 in 2x2 blocks).
void Begin(ID3D12GraphicsCommandList* list, uint64_t pipeline, uint32_t frame, uint32_t blocks);
// Whether any list holds a count begun and not ended, or ended and not written out: one atomic read, asked on every draw
// and every close before anything else is done.
bool HasOpen();
bool HasUnwritten();
// Before every later draw on a list: ends the count begun on it.
void EndOpen(ID3D12GraphicsCommandList* list);
// Before the list is closed: ends an open count and writes the list's counts out for reading.
void Closing(ID3D12GraphicsCommandList* list);
// The list starts a new recording: what the old one held was either executed (and stays) or is discarded.
void ListReset(ID3D12GraphicsCommandList* list);
void OnExecuted(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists);
void Poll(); // once a Present

struct Stats {
    uint32_t small = 0, whole = 0, mixed = 0; // pipelines proven small, full-screen, small and then full-screen
    uint64_t measured = 0, busy = 0, abandoned = 0, unsupported = 0;
};
Stats Get();

} // namespace na::smallcover
