#pragma once

namespace na::color {
inline constexpr char kHdr10Shader[] = R"hlsl(
static const float pq_m1 = 0.1593017578125, pq_m2 = 78.84375, pq_c1 = 0.8359375, pq_c2 = 18.8515625, pq_c3 = 18.6875;
float3 NitsToPq(float3 n)
{
    float3 y = pow(saturate(n / 10000.0), pq_m1);
    return pow((pq_c1 + pq_c2 * y) / (1.0 + pq_c3 * y), pq_m2);
}
float3 PqToNits(float3 e)
{
    float3 ep = pow(saturate(e), 1.0 / pq_m2);
    return pow(max(ep - pq_c1, 0.0) / (pq_c2 - pq_c3 * ep), 1.0 / pq_m1) * 10000.0;
}
float3 Rec709To2020(float3 c)
{
    return float3(dot(c, float3(0.6274, 0.3293, 0.0433)), dot(c, float3(0.0691, 0.9195, 0.0114)), dot(c, float3(0.0164, 0.0880, 0.8956)));
}
float3 Rec2020To709(float3 c)
{
    return float3(dot(c, float3(1.6605, -0.5876, -0.0728)), dot(c, float3(-0.1246, 1.1329, -0.0083)), dot(c, float3(-0.0182, -0.1006, 1.1187)));
}
)hlsl";
} // namespace na::color
