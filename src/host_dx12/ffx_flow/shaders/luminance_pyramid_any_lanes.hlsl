// VARIANT: flow/amd-any-lane-count
// AMD's luminance pyramid (third_party/ffx-opticalflow, included unmodified) with the group-memory path
// AMD wrote for chips without wave operations: it does not depend on how the driver places threads in waves.
#define FFX_SPD_NO_WAVE_OPERATIONS 1
#include "ffx_opticalflow_compute_luminance_pyramid_pass.hlsl"
