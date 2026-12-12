#pragma once

#include "core/referee_coverage_motion.hpp"

namespace na::referee {
// Independent DX11 (0) and DX12 (1) trials. Only the Referee changes the
// active ticket. The motion stage can report a rejection after retirement.
inline CoverageSignal& CoverageMotion(unsigned lane)
{
    static CoverageSignal signals[2];
    return signals[lane];
}
} // namespace na::referee
