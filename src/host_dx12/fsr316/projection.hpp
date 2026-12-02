#pragma once

#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/effects/xegtao.hpp"
#include "providers/camera/camera_tracker.hpp"
#include <cmath>
#include <limits>

namespace na::fsr316 {
// Device depth = a + b / view-distance. Reuse the scene camera decomposition
// already used for AO, including when AO itself is switched off.
inline void SetPerspective(dlss::EvalDesc& d, const camera::Matrix& row_vp)
{
    const auto column = camera::TransposeMatrix(row_vp);
    xegtao::Projection p{};
    if (!xegtao::FromViewProjection(column.data(), p)) return;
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
