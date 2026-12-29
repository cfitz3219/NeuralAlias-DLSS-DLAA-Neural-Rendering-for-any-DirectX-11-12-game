#include "host_dx12/color/color_space.hpp"
#undef NEAR // windows.h has both of these of its own
#undef near
#include "test_support.hpp"

using namespace na::color;

int main() { return test::run({
    {"PQ is HDR10 in both of its ranges, and only on 10-bit pictures", [] {
        for (const auto space : {DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020}) {
            CHECK(Classify(DXGI_FORMAT_R10G10B10A2_UNORM, space) == Encoding::HDR10);
            CHECK(Classify(DXGI_FORMAT_R8G8B8A8_UNORM, space) == Encoding::SDR);
        }
        CHECK(Classify(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_CUSTOM) == Encoding::SDR);
    }},
    {"a half-float picture is linear light whatever the game set, in both answers", [] {
        for (const auto space : {DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709,
                                 DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, DXGI_COLOR_SPACE_CUSTOM})
            CHECK(Classify(DXGI_FORMAT_R16G16B16A16_FLOAT, space) == Encoding::scRGB);
        CHECK(ForStoredPicture(DXGI_FORMAT_R16G16B16A16_FLOAT, false) == Encoding::scRGB);
    }},
    {"DLSS is told a floating-point scene is HDR, and no other", [] {
        for (const auto f : {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT}) CHECK(IsFloatScene(f));
        for (const auto f : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM}) CHECK(!IsFloatScene(f));
    }},
    {"every picture DLSS can be given is carried in a format it can write", [] {
        CHECK(ViewFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == DXGI_FORMAT_R8G8B8A8_UNORM && ViewFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) == DXGI_FORMAT_B8G8R8A8_UNORM);
        CHECK(ViewFormat(DXGI_FORMAT_R32G32B32A32_TYPELESS) == DXGI_FORMAT_R32G32B32A32_FLOAT);
        CHECK(ViewFormat(DXGI_FORMAT_R16G16B16A16_TYPELESS) == DXGI_FORMAT_R16G16B16A16_FLOAT && ViewFormat(DXGI_FORMAT_R10G10B10A2_TYPELESS) == DXGI_FORMAT_R10G10B10A2_UNORM);
    }},
}); }
