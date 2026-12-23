// VARIANT: upscaler/light-pass-on-slow-chips
// NeuralAlias's own anti-aliasing and upscaling in one compute pass, for graphics chips on which FSR takes too much of
// the frame. It takes the same frame description as DLSS and FSR and keeps its own history.
//
// Why: measured on an Intel UHD 770 at 1600x900, FSR 3.1.6 takes 12.2 ms at DLAA and 8.0 ms at Performance (its last
// pass works at the output size), and nothing it can be given makes that much shorter. A game that ran at 60 there
// ran at about 30 with it. FSR stays the choice wherever the card runs it in time: it has more evidence for each pixel
// (locks, luminance history, disocclusion) and gives a steadier, sharper picture.
//
// How: each output pixel gathers the 3x3 samples of this frame around it, each at the place the jitter really put it,
// and adds them to the history found along the motion of the nearest surface of the nine. History that the nine samples
// contradict is pulled back to them and counts for less.
#pragma once

#include "host_dx12/dlss/dlss_backend.hpp"

namespace na::dlss::light {
// Compiles its program (into the saved shader cache). No device needed; any thread.
bool Prepare();
// `out_w` x `out_h`: the picture it makes. Null when the device cannot (the caller keeps FSR).
void* Create(ID3D12Device* device, uint32_t out_w, uint32_t out_h);
void Destroy(void* pass);
// States and rules as for DLSS and FSR (EvalDesc). Changes the list's compute state and descriptor heaps.
bool Record(void* pass, ID3D12GraphicsCommandList* list, const EvalDesc& d, bool reset);
} // namespace na::dlss::light
