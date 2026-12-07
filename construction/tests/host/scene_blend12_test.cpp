#include "test_support.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/capture/scene_blend.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/host_observe.h"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/observe/producers.hpp"

#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace {
constexpr UINT kWidth = 96, kHeight = 64;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr char kShader[] = R"(
float4 vs(uint vertex : SV_VertexID) : SV_Position {
    return float4(vertex==1?3:-1, vertex==2?-3:1, 0, 1);
}
float4 ps() : SV_Target { return float4(1, 0, 0, .5); }
)";
void __cdecl IgnoreEvents(const na_event_batch*, void*) {}
}

int main()
{
    test::Device d;
    if (!test::CreateDevice(d)) return test::SkipNoDevice("scene_blend12_test");
    auto* device = d.device.Get();
    REQUIRE(na::observe::InstallProducers(device, d.queue.Get(), true));
    REQUIRE(na::observe::InstallListResetTracking(device, na::nr::native::Reset));
    na_observe_config config{};
    config.size_bytes = sizeof(config);
    REQUIRE(na_observe_start(&config, &IgnoreEvents, nullptr) == NA_OK);
    auto target = test::CreateTexture(device, kWidth, kHeight, kFormat, D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    REQUIRE(target);
    const auto color = na::observe::IdOf(target.Get());
    REQUIRE(color);
    na::observe::SetLiveSelection(0, color);

    test::ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC descriptors{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&heap))));
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    test::ComPtr<ID3DBlob> root_bytes, vs, ps;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_bytes, nullptr)));
    test::ComPtr<ID3D12RootSignature> root;
    REQUIRE(SUCCEEDED(device->CreateRootSignature(0, root_bytes->GetBufferPointer(), root_bytes->GetBufferSize(), IID_PPV_ARGS(&root))));
    REQUIRE(SUCCEEDED(D3DCompile(kShader, sizeof(kShader), "blend", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, nullptr)));
    REQUIRE(SUCCEEDED(D3DCompile(kShader, sizeof(kShader), "blend", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, nullptr)));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    auto& blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = kFormat;
    desc.SampleDesc.Count = 1;
    test::ComPtr<ID3D12PipelineState> pso;
    REQUIRE(SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso))));

    test::List list;
    REQUIRE(list.Create(device));
    REQUIRE(SUCCEEDED(list.list->Close()));
    std::filesystem::path parent = std::filesystem::temp_directory_path() /
        (L"NA-scene-blend12-" + std::to_wstring(GetCurrentProcessId()));
    REQUIRE(std::filesystem::create_directory(parent));
    for (unsigned submissions : {0u, 1u, 2u}) {
        const auto folder = parent / std::to_wstring(submissions);
        REQUIRE(std::filesystem::create_directory(folder));
        na::capture::scene_blend::ArmDx12(folder.c_str(), 2);
        list.Reset();
        auto* l = list.list.Get();
        auto transition = test::Transition(target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        l->ResourceBarrier(1, &transition);
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const float black[] = {0, 0, 0, 1};
        l->ClearRenderTargetView(rtv, black, 0, nullptr);
        l->SetGraphicsRootSignature(root.Get());
        l->SetPipelineState(pso.Get());
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0, 0, kWidth, kHeight, 0, 1};
        const D3D12_RECT scissor{0, 0, kWidth, kHeight};
        l->RSSetViewports(1, &viewport);
        l->RSSetScissorRects(1, &scissor);
        na::observe::DrawInfo observed;
        uint32_t state = 0;
        const bool draw_known = na::observe::ListDrawState(l, observed);
        const auto state_known = na::observe::ListStateSub(l, color, 0, &state);
        std::printf("draw inputs: known=%d target=%llu/%llu sub=%u safe=%d format=%u blend=%u shader=%llu state=%u/%u\n",
            draw_known, (unsigned long long)observed.rt, (unsigned long long)color, observed.rt_subresource,
            observed.known_target_state, observed.rtv_format, observed.blend_mask,
            (unsigned long long)observed.pixel_shader, unsigned(state_known), state);
        REQUIRE(draw_known && observed.rt == color && observed.rt_subresource == 0 && observed.known_target_state &&
                observed.pipeline_known && observed.pixel_shader && (observed.blend_mask & 1) &&
                state_known == na::observe::StateLookup::Known && state == D3D12_RESOURCE_STATE_RENDER_TARGET);
        l->DrawInstanced(3, 1, 0, 0);
        transition.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        transition.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        l->ResourceBarrier(1, &transition);
        REQUIRE(SUCCEEDED(l->Close()));
        na::capture::scene_blend::PollDx12(false);
        CHECK(std::filesystem::is_empty(folder));
        for (unsigned i = 0; i < submissions; ++i) {
            ID3D12CommandList* lists[]{l};
            na::nr::Execute(d.queue.Get(), 1, lists, [](ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* ls) {
                q->ExecuteCommandLists(n, ls);
            });
            d.WaitIdle();
        }
        list.Reset();
        REQUIRE(SUCCEEDED(l->Close())); // the frame's readback is no longer executable
        na::capture::scene_blend::PollDx12(true);
        na::capture::scene_blend::PollDx12(true);
        REQUIRE(na::background::WaitIdle(5000));
        if (submissions != 1) {
            CHECK(std::filesystem::is_empty(folder));
            std::filesystem::remove(folder);
            continue;
        }
        std::filesystem::path raw;
        for (const auto& file : std::filesystem::directory_iterator(folder))
            if (file.path().extension() == L".raw") raw = file.path();
        REQUIRE(!raw.empty());
        std::ifstream file(raw, std::ios::binary);
        const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)), {});
        REQUIRE(bytes.size() == kWidth * 8 * 8 * 4);
        for (size_t i = 0; i < bytes.size() / 2; i += 4) {
            if (bytes[i] || bytes[i + bytes.size() / 2] < 127 || bytes[i + bytes.size() / 2] > 128) {
                CHECK(false);
                break;
            }
        }
        file.close();
        const auto manifest = folder / L"scene-blends.jsonl";
        CHECK(std::filesystem::exists(manifest));
        std::filesystem::remove(raw);
        std::filesystem::remove(manifest);
        std::filesystem::remove(folder);
    }
    std::filesystem::remove(parent);
    CHECK(device->GetDeviceRemovedReason() == S_OK);
    na_observe_stop();
    na::observe::SetProcessExiting();
    return test::finish("scene_blend12_test");
}
