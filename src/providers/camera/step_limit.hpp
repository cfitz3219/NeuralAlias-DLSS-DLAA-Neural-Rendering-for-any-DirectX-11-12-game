// How far a camera may move from one picture to the next and still be the same camera.
//
// The limits were world units: 25 a picture. What a unit is, the game decides. Where it is a metre, 25 is far; in an engine
// that counts centimetres a car at 60 km/h passes it on every picture at 60 pictures a second, and each of them was taken
// for a cut to another view. The near plane tells the scale without knowing the engine: it is placed about ten centimetres
// before the eye, whatever that is in units. So a limit of 25 is the larger of 25 and 250 times the near plane (25 metres
// where the near plane is at ten centimetres), and the other limits grow in the same proportion.
#pragma once
#include <algorithm>

namespace na::camera {

// `units`: the limit in a world of metres. `near_plane`: 0 when not known.
inline double StepLimit(double units, double near_plane)
{
    constexpr double kNearShare = 10., kNearMost = 1000.;
    return near_plane > 0 ? (std::max)(units, units * kNearShare * (std::min)(near_plane, kNearMost)) : units;
}

} // namespace na::camera
