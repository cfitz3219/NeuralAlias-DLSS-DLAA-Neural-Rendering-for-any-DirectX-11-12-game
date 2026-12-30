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
    *out = learned;
    out->vp = m;
    out->reversed = c.reversed;
    return true;
}

inline CameraPick FindCamera(const std::vector<uint8_t>& bytes, uint64_t identity,
                             uint32_t width = 0, uint32_t height = 0, uint64_t exclude = UINT64_MAX)
{
    CameraPick r;
    na::camera::Candidate c{};
    if (!na::camera::Known(identity) || !na::camera::FindPairedViewProjection(bytes, c,
        [&](const na::camera::Candidate& vp) {
            return vp.byte_offset != exclude && na::camera::scene::Fits(vp.matrix, width, height);
        })) return r;
    r.found = true;
    r.offset = c.byte_offset;
    r.inverse_delta = static_cast<int64_t>(c.inverse_byte_offset) - static_cast<int64_t>(c.byte_offset);
    r.layout = c.layout;
    r.vp = c.matrix;
    r.reversed = c.reversed;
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

// VARIANT: camera/same-camera-in-another-buffer
// Does this picture's camera go on from the last one's? A game may write its camera into another buffer on every picture, or
// draw with two copies of it, in ranges of different size. Which buffer it was read from says nothing about the view then, and
// starting over at each change left every picture without a previous camera: its motion was measured on the pictures, and thin
// repeating lines in a still view were told to move.
// A camera without an inverse is admitted because it goes on from the last one, by position, direction and lens, wherever it is
// read (providers/camera/camera_admission.hpp): its place is no news. One with its inverse goes on at the same slot, size and
// offset. A real cut is found from the camera's own step (CameraTracker), as on DX12, which never asks for the buffer.
struct CameraSource {
    enum class Kind : uint8_t { None, Lone, Paired, Other };
    Kind kind = Kind::None;
    uint64_t slot = 0, count = 0, offset = 0;
};
inline bool GoesOn(const CameraSource& last, const CameraSource& now, bool same_scene)
{
    if (!same_scene || last.kind != now.kind) return false;
    if (now.kind == CameraSource::Kind::Lone) return true;
    return now.kind == CameraSource::Kind::Paired && last.slot == now.slot && last.count == now.count && last.offset == now.offset;
}

// VARIANT: camera11/all-uploads-when-buffers-rotate
// A game that writes its constants into another buffer on every picture leaves the short list of kept buffers (last picture's
// best-ranked) without the camera. Two pictures in a row that go "all kept: found, short list: nothing" say so. Where the
// camera is uploaded twice, or a buffer comes back after a few pictures, the short list holds one of the copies now and then:
// "found, found, nothing" over and over. Such a find says nothing against the misses beside it, only a long run of them does.
class RotationWatch {
public:
    static constexpr uint32_t kInARow = 2;   // misses with no find on the short list between them
    static constexpr uint32_t kMisses = 4;   // misses with some between them ...
    static constexpr uint32_t kSteady = 30;  // ... but never this many finds on the short list in a row
    // One picture with a scene. `all_kept`: every upload was kept for it. `no_bytes`: nothing was kept of any range its scene
    // bound. True: keep every upload from now on.
    bool Note(bool all_kept, bool found, bool no_bytes)
    {
        if (all_kept) {
            known_ = found;
        } else if (found) {
            in_a_row_ = 0;
            if (++steady_ >= kSteady) misses_ = 0;
        } else {
            if (no_bytes && known_) { ++in_a_row_; ++misses_; }
            steady_ = 0;
            known_ = false; // the next miss counts once the camera was seen with every upload kept
        }
        return in_a_row_ >= kInARow || misses_ >= kMisses;
    }
    uint32_t Misses() const { return misses_; }
    void Reset() { *this = {}; }

private:
    uint32_t in_a_row_ = 0, misses_ = 0, steady_ = 0;
    bool known_ = false;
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
