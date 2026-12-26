#pragma once
// Recorded pictures on disk. The data is a compressed ".nacap" (core/capture_codec.hpp: every value
// within a known error); pictures a person may want to look at get a ".jpg" beside it, made from the .nacap
// afterwards, so that making it never holds up the recording. Used by the DX11/DX12 recorders and the Vulkan layer.
#include "core/capture_codec.hpp"

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace na::capture {

// What a recorder's plane holds, by the name it gives it ("color", "motion", "source_depth", ...).
codec::Content ContentOf(std::string_view plane);

// The compressed bytes of one picture, ready to be written. Several helper threads share the work.
bool PackPicture(const codec::Plane& plane, codec::Content content, const void* data, std::vector<uint8_t>& out,
                 double pixels_per_unit = 1.0);

// <stem>.nacap. Returns the bytes written, 0 when it failed (nothing usable is left behind).
uint64_t WritePacked(const std::filesystem::path& stem, const std::vector<uint8_t>& packed);

// <stem>.jpg from <stem>.nacap (a .bmp where Windows' own JPEG writer is missing). False: not a picture format, or not saved.
bool SaveView(const std::filesystem::path& stem);

} // namespace na::capture
