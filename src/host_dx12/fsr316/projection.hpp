#pragma once

#include "host_dx12/dlss/dlss_backend.hpp"
#include "providers/camera/camera_tracker.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace na::fsr316 {
// Camera geometry in the column-vector VP convention. No game-specific offsets.
// Device depth = a + b / view-distance.
struct Projection { float sx = 0, sy = 0, dx = 0, dy = 0, a = 0, b = 0; };
inline bool FromViewProjection(const double* data, Projection& p)
{
    if (!data) return false;
    camera::Matrix m{};
    std::copy(data, data + 16, m.begin());
    camera::VpGeometry g{};
    if (!camera::DecomposeViewProjection(m, g)) return false;
    double norm = 0, dot = 0;
    for (unsigned i = 0; i < 3; ++i) { norm += m[12 + i] * m[12 + i]; dot += m[8 + i] * m[12 + i]; }
    const double a = dot / norm, b = (m[11] - a * m[15]) / std::sqrt(norm);
    if (!std::isfinite(a) || !std::isfinite(b) || std::abs(b) < 1e-12) return false;
    p = {float(g.sx), float(g.sy), float(g.dx), float(g.dy), float(a), float(b)};
    return true;
}

inline void SetPerspective(dlss::EvalDesc& d, const camera::Matrix& row_vp)
{
    const auto column = camera::TransposeMatrix(row_vp);
    Projection p{};
    if (!FromViewProjection(column.data(), p)) return;
    const double near_den = (d.depth_inverted ? 1.0 : 0.0) - p.a;
    const double far_den = (d.depth_inverted ? 0.0 : 1.0) - p.a;
    if (std::abs(near_den) < 1e-8 || !(p.sy > 0.f)) return;
    const double near_plane = p.b / near_den;
    const bool infinite = std::abs(far_den) < 1e-8;
    const double far_plane = infinite ? std::numeric_limits<float>::max() : p.b / far_den;
    if (!std::isfinite(near_plane) || !std::isfinite(far_plane) || !(near_plane > 0.0 && far_plane > near_plane)) return;
    d.camera_near = static_cast<float>(near_plane);
    d.camera_far = static_cast<float>(far_plane);
    d.vertical_fov = 2.f * std::atan(1.f / p.sy);
    d.infinite_depth = infinite;
}
} // namespace na::fsr316
