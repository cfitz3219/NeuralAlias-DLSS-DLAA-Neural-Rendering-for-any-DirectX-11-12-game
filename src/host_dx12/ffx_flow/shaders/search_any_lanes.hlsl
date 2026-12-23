// VARIANT: flow/amd-any-lane-count
// AMD's block search (third_party/ffx-opticalflow, included unmodified) adds up and compares the 64
// threads of a group with wave operations, and joins the halves only for waves of exactly 32. On a
// graphics chip with other wave sizes (Intel: 8, 16 or 32, chosen by the driver) that would leave
// threads out. Here the same two sums are made in group memory: whole numbers, so the answer is the
// same on every chip, and no wave operation is used at all.
groupshared uint na_group_sum;
groupshared uint na_group_min;

uint NaGroupSum(uint value, uint thread_index)
{
    GroupMemoryBarrierWithGroupSync(); // every thread has read the answer before
    if (thread_index == 0) na_group_sum = 0;
    GroupMemoryBarrierWithGroupSync();
    InterlockedAdd(na_group_sum, value);
    GroupMemoryBarrierWithGroupSync();
    return na_group_sum;
}

uint NaGroupMin(uint value, uint thread_index)
{
    GroupMemoryBarrierWithGroupSync();
    if (thread_index == 0) na_group_min = 0xffffffff;
    GroupMemoryBarrierWithGroupSync();
    InterlockedMin(na_group_min, value);
    GroupMemoryBarrierWithGroupSync();
    return na_group_min;
}

// Both places that use these have the thread's number at hand as iLocalIndex. A lane count of 64 says
// "the whole group is already joined", so AMD's own joining of two halves is left out.
#define WaveActiveSum(value) NaGroupSum(value, iLocalIndex)
#define WaveActiveMin(value) NaGroupMin(value, iLocalIndex)
#define WaveGetLaneCount() 64
#define WaveIsFirstLane() false

#include "ffx_opticalflow_compute_optical_flow_advanced_pass_v5.hlsl"
