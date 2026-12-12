#pragma once
#include "host_dx12/nvof/flow_expand.hpp"
#include "screen_motion_gpu_audit.hpp"

inline int AuditFlowExpandCoordinates(test::Device& device)
{
    constexpr unsigned width = 8;
    screen_audit::Gpu gpu(device);
    na::nvof::FlowExpand expand;
    REQUIRE(expand.Init(device.device.Get(), 1));
    const auto check = [&](unsigned grid, float jitter, const std::array<float,width>& depths,
                           float clear, unsigned pixel, unsigned good_cell, float expected) -> int {
        std::array<int16_t, width * 2> raw{};
        for (unsigned i = 0; i < width / grid; ++i) raw[2*i] = (i == good_cell ? 3 : 9) * 32;
        auto cells = gpu.Upload(width / grid, 1, DXGI_FORMAT_R16G16_SINT, 4, raw.data());
        auto depth = gpu.Upload(width, 1, DXGI_FORMAT_R32_FLOAT, 4, depths.data());
        auto output = test::CreateTexture(device.device.Get(),width,1,DXGI_FORMAT_R32G32_FLOAT,
                                          screen_audit::U,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto valid = test::CreateTexture(device.device.Get(),width,1,DXGI_FORMAT_R32_FLOAT,
                                         screen_audit::U,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        REQUIRE(cells && depth && output && valid);
        na::nvof::ExpandParams params;
        params.depth = depth.Get();
        params.validity_out = valid.Get();
        params.depth_clear = clear;
        params.image_to_raster_px[0] = jitter;
        REQUIRE(expand.DispatchDepthAware(gpu.l.list.Get(),cells.Get(),grid,params,output.Get(),width,1,0));
        auto xy = gpu.Read(output.Get(),width,1,DXGI_FORMAT_R32G32_FLOAT,8,screen_audit::U);
        auto mask = gpu.Read(valid.Get(),width,1,DXGI_FORMAT_R32_FLOAT,4,screen_audit::U);
        REQUIRE(gpu.Execute() == 0);
        CHECK(gpu.Floats(mask.Get(),width,1,1)[pixel] == 1.f);
        CHECK(std::abs(gpu.Floats(xy.Get(),width,1,2)[pixel*2] - expected) < .001f);
        gpu.Reset();
        return 0;
    };
    // Fractional camera jitter must not select the previous pixel's depth.
    REQUIRE(check(1,-.25f,{.2f,.8f,.2f,.8f,.2f,.8f,.2f,.8f},0.f,1,1,3.f) == 0);
    // Exactly on a block centre, a neighbouring block with zero weight has no vote.
    REQUIRE(check(2,-.5f,{.5f,.5f,.5f,.5f,.5f,.5f,.5f,.5f},0.f,0,0,3.f) == 0);
    // Reversing depth encoding must preserve both the accepted vector and its validity.
    std::array<float,width> z{.981f,.981f,.98f,.98f,.98f,.98f,.98f,.98f};
    REQUIRE(check(2,0,z,1.f,2,1,3.f) == 0);
    for (auto& v : z) v = 1.f-v;
    REQUIRE(check(2,0,z,0.f,2,1,3.f) == 0);
    return 0;
}
