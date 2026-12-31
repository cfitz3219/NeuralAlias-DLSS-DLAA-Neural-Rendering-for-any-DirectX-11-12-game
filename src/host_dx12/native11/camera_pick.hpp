// DX11 camera pick: finds the camera ViewProjection in a constant buffer's
// bytes, with the same rule as the DX12 host (live_dlaa.cpp, find_camera): a
// ViewProjection whose inverse sits in the same block (engines that rebuild
// positions from depth upload both; object constants rarely do). Uses the paired
// VP subset of the shared matrix scanner and the same camera tests as DX12.
// Once found, the offset is learned and checked first next frame.
//
// Portable C++17 (Linux-tested).
#pragma once

#include "providers/camera/matrix_candidates.hpp"
#include "providers/camera/scene_selection.hpp"

#include <cstdint>
#include <cstring>
#include <vector>

namespace na::native11 {

struct CameraPick {
    bool found = false;
    uint64_t offset = 0;          // byte offset of the ViewProjection in the block
    int64_t inverse_delta = 0;    // inverse's offset minus the VP's
    na::camera::Layout layout = na::camera::Layout::RowMajor;
    na::camera::Matrix vp{};      // column-vector convention, as FindMatrices normalises
    bool reversed = false;        // reverse-Z
    bool camera_relative = false; // the game adapter proved this pose without an inverse pair
    bool raster_jitter_qualified = true; // adapter can limit a pose to motion reconstruction
    // Admitted by the shared no-inverse rules (providers/camera/camera_admission.hpp): the game
    // uploads no inverse, so the matrix's own shape at the learned place is the re-read's proof.
    bool derived_inverse = false;
    bool withhold = false; // transient, never authorizes re-use of a pose
    bool lens = false; // found as a lens alone, and its place never showed more (camera/lens-is-no-camera)
};

// Re-reads a learned camera at `learned` (same layout); true if it still is a
// perspective ViewProjection with its inverse at the same distance.
// A camera learned without an inverse is re-read only from the binding it was
// learned at (`learned_binding`): an inverse pair proves itself in any block, a
// lone matrix at the same offset of another block proves nothing.
inline bool CheckLearned(const std::vector<uint8_t>& bytes, const CameraPick& learned, CameraPick* out,
                         bool learned_binding = true)
{
    if (!learned.found || learned.camera_relative || learned.offset + 64 > bytes.size()) return false;
    const auto m = na::camera::LoadMatrix(bytes, static_cast<size_t>(learned.offset), learned.layout);
    na::camera::Candidate c{};
    if (!na::camera::ViewProjection(m, c)) return false;
    if (learned.derived_inverse) {
        if (!learned_binding) return false;
        *out = learned;
        out->vp = m;
        out->reversed = c.reversed;
        return true;
    }
    const int64_t io = static_cast<int64_t>(learned.offset) + learned.inverse_delta;
    if (io < 0 || static_cast<uint64_t>(io) + 64 > bytes.size()) return false;
    const auto inv = na::camera::LoadMatrix(bytes, static_cast<size_t>(io), learned.layout);
    if (!na::camera::IsInversePair(m, inv)) return false;
    const bool lens = learned.lens && na::camera::LensAlone(m);
    na::camera::Candidate camera{};
    if (lens && na::camera::FindPairedViewProjection(bytes, camera, [](const na::camera::Candidate& vp) {
            return !na::camera::LensAlone(vp.matrix); })) return false; // the block shows its camera now: FindCamera takes it
    *out = learned;
    out->vp = m;
    out->reversed = c.reversed;
    out->lens = lens;
    return true;
}

inline CameraPick FindCamera(const std::vector<uint8_t>& bytes, uint64_t identity,
                             uint32_t width = 0, uint32_t height = 0, uint64_t exclude = UINT64_MAX)
{
    CameraPick r;
    na::camera::Candidate c{};
    // A second camera beside the one at `exclude`: a lens is none, unless that one is a lens itself.
    const auto lens_at = [&](uint64_t offset) {
        return offset + 64 <= bytes.size() && offset < bytes.size() &&
               (na::camera::LensAlone(na::camera::LoadMatrix(bytes, static_cast<size_t>(offset), na::camera::Layout::RowMajor)) ||
                na::camera::LensAlone(na::camera::LoadMatrix(bytes, static_cast<size_t>(offset), na::camera::Layout::ColumnMajor)));
    };
    const bool lens_too = exclude == UINT64_MAX || lens_at(exclude);
    if (!na::camera::Known(identity) || !na::camera::FindPairedViewProjection(bytes, c,
        [&](const na::camera::Candidate& vp) {
            return vp.byte_offset != exclude && (lens_too || !na::camera::LensAlone(vp.matrix)) && na::camera::scene::Fits(vp.matrix, width, height);
        })) return r;
    r.found = true;
    r.offset = c.byte_offset;
    r.inverse_delta = static_cast<int64_t>(c.inverse_byte_offset) - static_cast<int64_t>(c.byte_offset);
    r.layout = c.layout;
    r.vp = c.matrix;
    r.reversed = c.reversed;
    r.lens = na::camera::LensAlone(c.matrix);
    return r;
}

// VARIANT: camera/visitor-with-an-inverse
// A game whose camera has no inverse beside it (camera_admission.hpp) may still draw something now and then, a decal or a
// light, whose own block holds the same camera with its inverse. An inverse pair is the better proof, so for that one
// picture the camera was read from there and on the next from its own place again. Each change of place left the picture
// without a previous camera, and its motion was measured instead. While the camera goes on at its own place it is read
// there; a pair that is there on kSettled pictures in a row is no visitor and takes over. (DX12 follows the camera by its
// movement and not by its place, so a visitor changes nothing there.)
class PairVisitor {
public:
    static constexpr uint32_t kSettled = 30;
    // A pair was found. `lone_before`: the last picture's camera had no inverse. True: look whether that one goes on.
    bool AskOwnPlace(bool lone_before) const { return lone_before && in_a_row_ < kSettled; }
    void Stayed() { ++in_a_row_; } // it did, and is read there
    void Gone() { in_a_row_ = 0; } // no pair on this picture, or it took over

private:
    uint32_t in_a_row_ = 0;
};

// Writes a column-vector matrix back into the block in the block's own layout
// (for jitter injection at the game's upload).
inline void StoreMatrix(uint8_t* bytes, size_t size, uint64_t offset, na::camera::Layout layout, const na::camera::Matrix& m)
{
    if (offset + 64 > size) return;
    float f[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            const float v = static_cast<float>(m[r * 4 + c]);
            if (layout == na::camera::Layout::RowMajor) f[r * 4 + c] = v;
            else f[c * 4 + r] = v;
        }
    std::memcpy(bytes + offset, f, 64);
}

} // namespace na::native11
