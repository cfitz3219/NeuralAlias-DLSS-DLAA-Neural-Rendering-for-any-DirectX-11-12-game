#pragma once
#include <cstdint>

namespace na::fg {
// What NVIDIA's Frame Generation asks to know about a camera. All zero where NeuralAlias has none to give
// (EvalInputs::camera_free).
struct Camera {
    float view_to_clip[16], clip_to_view[16], clip_to_lens[16];
    float clip_to_previous[16], previous_to_clip[16];
    float jitter[2], motion_scale[2], pinhole[2];
    float position[3], up[3], right[3], forward[3];
    float near_plane, far_plane, fov, aspect, invalid_motion;
    uint8_t inverted, camera_motion, motion_3d, reset, not_game, ortho, dilated, jittered;
};
}
