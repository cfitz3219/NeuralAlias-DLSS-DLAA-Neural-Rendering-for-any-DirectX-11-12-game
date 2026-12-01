#include "glass_renderer.hpp"

#include "glass_fringe.hpp"
#include "glass_images.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/Dictionary.h>
#include <RmlUi/Core/Log.h>
#include <RmlUi/Core/Math.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace na::glass {
namespace {

constexpr int kMaxStops = 16;
constexpr uint64_t kFirstSlotBytes = 512 * 1024;

// One vertex shader for everything; two pixel shaders. Colours and textures are premultiplied
// (RmlUi 6), so the blend is ONE / INV_SRC_ALPHA.
const char kShaderSource[] = R"hlsl(
cbuffer Draw : register(b0) {
    float4x4 g_transform;
    float2 g_translate;
    float2 g_pad;
};
cbuffer GradientData : register(b1) {
    int g_func;        // 0 linear, 1 radial, 2 conic, 3..5 the repeating forms
    int g_num_stops;
    float2 g_p;        // linear: start point; radial and conic: centre
    float2 g_v;        // linear: vector to the end point; radial: 1/radius; conic: unit vector of the start angle
    float2 g_pad2;
    float4 g_stop_colors[16];
    float4 g_stop_positions[4]; // 16 floats
};
Texture2D g_texture : register(t0);
SamplerState g_sampler : register(s0);

struct VsIn { float2 position : POSITION; float4 colour : COLOR0; float2 uv : TEXCOORD0; };
struct VsOut { float4 position : SV_POSITION; float4 colour : COLOR0; float2 uv : TEXCOORD0; };

VsOut VsMain(VsIn input)
{
    VsOut output;
    output.position = mul(g_transform, float4(input.position + g_translate, 0.0, 1.0));
    output.colour = input.colour;
    output.uv = input.uv;
    return output;
}

float4 PsTexture(VsOut input) : SV_TARGET
{
    return input.colour * g_texture.Sample(g_sampler, input.uv);
}

float StopPosition(int i) { return g_stop_positions[i >> 2][i & 3]; }

float4 PsGradient(VsOut input) : SV_TARGET
{
    float t = 0.0;
    if (g_func == 0 || g_func == 3) {
        float2 V = input.uv - g_p;
        t = dot(g_v, V) / dot(g_v, g_v);
    } else if (g_func == 1 || g_func == 4) {
        float2 V = input.uv - g_p;
        t = length(g_v * V);
    } else {
        float2 d = input.uv - g_p;
        float2 V = float2(g_v.x * d.x + g_v.y * d.y, -g_v.y * d.x + g_v.x * d.y);
        t = 0.5 + atan2(-V.x, V.y) / (2.0 * 3.14159265);
    }
    if (g_func >= 3) {
        float t0 = StopPosition(0);
        float t1 = StopPosition(g_num_stops - 1);
        float span = max(t1 - t0, 1e-6);
        t = t0 + (t - t0) - span * floor((t - t0) / span);
    }
    float4 colour = g_stop_colors[0];
    for (int i = 1; i < g_num_stops; i++)
        colour = lerp(colour, g_stop_colors[i], smoothstep(StopPosition(i - 1), StopPosition(i), t));
    return input.colour * colour;
}
)hlsl";

struct DrawConstants { // b0, as root constants
    float transform[16];
    float translate[2];
    float pad[2];
};
static_assert(sizeof(DrawConstants) == 80, "root constants: 20 values");

struct GradientConstants { // b1
    int32_t func;
    int32_t num_stops;
    float p[2];
    float v[2];
    float pad[2];
    float stop_colors[kMaxStops][4];
    float stop_positions[kMaxStops];
};
static_assert(sizeof(GradientConstants) == 32 + 256 + 64, "must match the HLSL layout");

// a x b for column-major 4x4 matrices (RmlUi's and HLSL's default layout).
void Multiply(const float* a, const float* b, float* out)
{
    float r[16];
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[k * 4 + row] * b[c * 4 + k];
            r[c * 4 + row] = s;
        }
    std::memcpy(out, r, sizeof r);
}

bool CompileHlsl(const char* entry, const char* target, ComPtr<ID3DBlob>& out, std::string& error)
{
    ComPtr<ID3DBlob> messages;
    const HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "NeuralAlias glass menu", nullptr, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &messages);
    if (SUCCEEDED(hr)) return true;
    error = std::string("menu shader ") + entry + " did not compile";
    if (messages && messages->GetBufferSize()) {
        error += ": ";
        error.append(static_cast<const char*>(messages->GetBufferPointer()), messages->GetBufferSize());
    }
    return false;
}

} // namespace

struct Renderer::Geometry {
    std::vector<Rml::Vertex> vertices;
    std::vector<int> indices;
};

struct Renderer::Texture {
    ComPtr<ID3D12Resource> resource;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
};

struct Renderer::Gradient {
    GradientConstants constants{};
};

Renderer::Renderer() = default;
Renderer::~Renderer() { Destroy(); }

bool Renderer::Create(const RendererHost& host, std::string& error)
{
    Destroy();
    if (!host.device || !host.upload_queue || !host.alloc_srv || !host.free_srv || !host.slots) {
        error = "the menu renderer was not given a device, an upload queue, descriptors and frame slots";
        return false;
    }
    host_ = host;
    if (FAILED(host_.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&upload_allocator_))) ||
        FAILED(host_.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, upload_allocator_.Get(), nullptr, IID_PPV_ARGS(&upload_list_))) ||
        FAILED(host_.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&upload_fence_)))) {
        error = "the menu renderer's upload objects could not be created";
        Destroy();
        return false;
    }
    upload_list_->Close();
    upload_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!upload_event_) { error = "the menu renderer's upload event could not be created"; Destroy(); return false; }
    if (!BuildPipelines(error)) { Destroy(); return false; }
    slots_.assign(host_.slots, {});
    const uint8_t white[4] = {255, 255, 255, 255};
    white_ = MakeTexture(white, 1, 1);
    if (!white_) { error = "the menu renderer's plain texture could not be created"; Destroy(); return false; }
    ready_ = true;
    return true;
}

void Renderer::Destroy()
{
    ready_ = false;
    list_ = nullptr;
    slot_ = nullptr;
    for (Texture* t : released_) FreeTexture(t);
    released_.clear();
    if (white_) { FreeTexture(white_); white_ = nullptr; }
    for (Slot& s : slots_)
        if (s.buffer && s.mapped) s.buffer->Unmap(0, nullptr);
    slots_.clear();
    pso_texture_.Reset();
    pso_gradient_.Reset();
    root_.Reset();
    upload_list_.Reset();
    upload_allocator_.Reset();
    upload_fence_.Reset();
    if (upload_event_) { CloseHandle(static_cast<HANDLE>(upload_event_)); upload_event_ = nullptr; }
    host_ = {};
    stats_ = {};
}

bool Renderer::Reconfigure(DXGI_FORMAT format, uint32_t slots, std::string& error)
{
    if (!host_.device) { error = "the menu renderer is not created"; return false; }
    if (slots && slots != slots_.size()) {
        for (Slot& s : slots_)
            if (s.buffer && s.mapped) s.buffer->Unmap(0, nullptr);
        slots_.assign(slots, {});
        host_.slots = slots;
    }
    if (format != host_.format) {
        host_.format = format;
        pso_texture_.Reset();
        pso_gradient_.Reset();
        if (!BuildPipelines(error)) { ready_ = false; return false; }
    }
    ready_ = white_ != nullptr && pso_texture_ && pso_gradient_;
    return ready_;
}

bool Renderer::BuildPipelines(std::string& error)
{
    if (!root_) {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = sizeof(DrawConstants) / 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].Descriptor.ShaderRegister = 1;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &range;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 3;
        desc.pParameters = params;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> blob, messages;
        if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages)) ||
            FAILED(host_.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)))) {
            error = "the menu renderer's root signature could not be created";
            return false;
        }
    }
    ComPtr<ID3DBlob> vs, ps_texture, ps_gradient;
    if (!CompileHlsl("VsMain", "vs_5_0", vs, error) || !CompileHlsl("PsTexture", "ps_5_0", ps_texture, error) ||
        !CompileHlsl("PsGradient", "ps_5_0", ps_gradient, error))
        return false;
    static const D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    static_assert(sizeof(Rml::Vertex) == 20, "the input layout assumes RmlUi's 20-byte vertex");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = root_.Get();
    pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    pso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    pso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    pso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.SampleMask = 0xFFFFFFFFu;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = FALSE; // elements tipped in 3D must not be cut by the depth range
    pso.InputLayout = {layout, 3};
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = host_.format;
    pso.SampleDesc.Count = 1;
    pso.PS = {ps_texture->GetBufferPointer(), ps_texture->GetBufferSize()};
    if (FAILED(host_.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pso_texture_)))) {
        error = "the menu renderer's picture pipeline could not be created for this screen format";
        return false;
    }
    pso.PS = {ps_gradient->GetBufferPointer(), ps_gradient->GetBufferSize()};
    if (FAILED(host_.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pso_gradient_)))) {
        error = "the menu renderer's gradient pipeline could not be created for this screen format";
        return false;
    }
    return true;
}

bool Renderer::GrowSlot(Slot& slot, uint64_t at_least)
{
    uint64_t capacity = slot.capacity ? slot.capacity * 2 : kFirstSlotBytes;
    while (capacity < at_least) capacity *= 2;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = capacity;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    void* mapped = nullptr;
    const D3D12_RANGE no_read{};
    if (FAILED(host_.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))) ||
        FAILED(buffer->Map(0, &no_read, &mapped)))
        return false;
    buffer->SetName(L"NeuralAlias glass menu frame data");
    if (slot.buffer) {
        slot.buffer->Unmap(0, nullptr);
        slot.outgrown.push_back(slot.buffer); // this frame's earlier draws still read it
    }
    slot.buffer = buffer;
    slot.mapped = static_cast<uint8_t*>(mapped);
    slot.capacity = capacity;
    slot.used = 0;
    return true;
}

bool Renderer::Allocate(uint64_t bytes, uint64_t align, uint64_t& offset)
{
    if (!slot_) return false;
    uint64_t at = (slot_->used + align - 1) / align * align;
    if (!slot_->buffer || at + bytes > slot_->capacity) {
        if (!GrowSlot(*slot_, bytes)) return false;
        at = 0;
    }
    offset = at;
    slot_->used = at + bytes;
    stats_.upload_bytes += static_cast<uint32_t>(bytes);
    return true;
}

bool Renderer::Begin(ID3D12GraphicsCommandList* list, uint32_t slot, float layout_w, float layout_h, uint32_t target_w, uint32_t target_h)
{
    if (!ready_ || !list || slot >= slots_.size() || layout_w <= 0 || layout_h <= 0 || !target_w || !target_h) return false;
    list_ = list;
    slot_ = &slots_[slot];
    slot_->used = 0;
    slot_->outgrown.clear(); // the draw that used them has finished: that is why this slot was handed back
    layout_w_ = layout_w;
    layout_h_ = layout_h;
    target_w_ = target_w;
    target_h_ = target_h;
    stats_.draws = stats_.triangles = stats_.upload_bytes = 0;
    // Layout units to clip space, y down, with a wide depth range for elements tipped in 3D.
    std::memset(projection_, 0, sizeof projection_);
    projection_[0] = 2.0f / layout_w;
    projection_[5] = -2.0f / layout_h;
    projection_[10] = 1.0f / 20000.0f;
    projection_[12] = -1.0f;
    projection_[13] = 1.0f;
    projection_[14] = 0.5f;
    projection_[15] = 1.0f;
    std::memcpy(transform_, projection_, sizeof transform_);
    scissor_on_ = false;
    bound_pso_ = nullptr;
    list_->SetGraphicsRootSignature(root_.Get());
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target_w), static_cast<float>(target_h), 0, 1};
    list_->RSSetViewports(1, &viewport);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ApplyScissor();
    return true;
}

void Renderer::End()
{
    list_ = nullptr;
    slot_ = nullptr;
}

void Renderer::Collect(bool all_draws_complete)
{
    if (all_draws_complete) {
        for (Texture* t : released_) FreeTexture(t);
        released_.clear();
    }
    stats_.waiting = static_cast<uint32_t>(released_.size());
}

void Renderer::ApplyScissor()
{
    if (!list_) return;
    D3D12_RECT rect{0, 0, static_cast<LONG>(target_w_), static_cast<LONG>(target_h_)};
    if (scissor_on_) {
        const float sx = static_cast<float>(target_w_) / layout_w_, sy = static_cast<float>(target_h_) / layout_h_;
        rect.left = (std::max)(0L, static_cast<LONG>(scissor_.Left() * sx));
        rect.top = (std::max)(0L, static_cast<LONG>(scissor_.Top() * sy));
        rect.right = (std::min)(static_cast<LONG>(target_w_), static_cast<LONG>(scissor_.Right() * sx + 0.999f));
        rect.bottom = (std::min)(static_cast<LONG>(target_h_), static_cast<LONG>(scissor_.Bottom() * sy + 0.999f));
        if (rect.right < rect.left) rect.right = rect.left;
        if (rect.bottom < rect.top) rect.bottom = rect.top;
    }
    list_->RSSetScissorRects(1, &rect);
}

bool Renderer::Draw(const Geometry& geometry, Rml::Vector2f translation, const Texture* texture, const Gradient* gradient)
{
    if (!list_ || geometry.indices.empty() || geometry.vertices.empty()) return false;
    const uint64_t vertex_bytes = geometry.vertices.size() * sizeof(Rml::Vertex);
    const uint64_t index_bytes = geometry.indices.size() * sizeof(int);
    // One allocation for the whole draw, so growing the buffer can never split a draw across two buffers.
    const uint64_t gradient_bytes = gradient ? 512 : 0;
    uint64_t at = 0;
    if (!Allocate(vertex_bytes + index_bytes + gradient_bytes + 256, 256, at)) {
        ++stats_.failures;
        return false;
    }
    uint64_t cursor = at;
    const uint64_t gradient_at = cursor;
    if (gradient) {
        std::memcpy(slot_->mapped + cursor, &gradient->constants, sizeof(GradientConstants));
        cursor += gradient_bytes;
    }
    const uint64_t vertex_at = cursor;
    std::memcpy(slot_->mapped + cursor, geometry.vertices.data(), vertex_bytes);
    cursor += (vertex_bytes + 3) / 4 * 4;
    const uint64_t index_at = cursor;
    std::memcpy(slot_->mapped + cursor, geometry.indices.data(), index_bytes);

    const D3D12_GPU_VIRTUAL_ADDRESS base = slot_->buffer->GetGPUVirtualAddress();
    ID3D12PipelineState* pso = gradient ? pso_gradient_.Get() : pso_texture_.Get();
    if (pso != bound_pso_) {
        list_->SetPipelineState(pso);
        bound_pso_ = pso;
    }
    DrawConstants constants{};
    std::memcpy(constants.transform, transform_, sizeof constants.transform);
    constants.translate[0] = translation.x;
    constants.translate[1] = translation.y;
    list_->SetGraphicsRoot32BitConstants(0, sizeof(DrawConstants) / 4, &constants, 0);
    if (gradient) list_->SetGraphicsRootConstantBufferView(1, base + gradient_at);
    const Texture* bound = texture ? texture : white_;
    list_->SetGraphicsRootDescriptorTable(2, bound->gpu);
    const D3D12_VERTEX_BUFFER_VIEW vbv{base + vertex_at, static_cast<UINT>(vertex_bytes), sizeof(Rml::Vertex)};
    const D3D12_INDEX_BUFFER_VIEW ibv{base + index_at, static_cast<UINT>(index_bytes), DXGI_FORMAT_R32_UINT};
    list_->IASetVertexBuffers(0, 1, &vbv);
    list_->IASetIndexBuffer(&ibv);
    list_->DrawIndexedInstanced(static_cast<UINT>(geometry.indices.size()), 1, 0, 0, 0);
    ++stats_.draws;
    stats_.triangles += static_cast<uint32_t>(geometry.indices.size() / 3);
    return true;
}

Rml::CompiledGeometryHandle Renderer::CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices)
{
    auto* geometry = new Geometry;
    geometry->vertices.assign(vertices.begin(), vertices.end());
    geometry->indices.assign(indices.begin(), indices.end());
    // One screen pixel in layout units (the target can be larger than the window's client area).
    const float pixel = target_w_ && layout_w_ > 0 ? layout_w_ / static_cast<float>(target_w_) : 1.0f;
    AddSmoothEdge(geometry->vertices, geometry->indices, pixel);
    return reinterpret_cast<Rml::CompiledGeometryHandle>(geometry);
}

void Renderer::RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture)
{
    if (!geometry) return;
    Draw(*reinterpret_cast<const Geometry*>(geometry), translation, reinterpret_cast<const Texture*>(texture), nullptr);
}

void Renderer::ReleaseGeometry(Rml::CompiledGeometryHandle geometry)
{
    delete reinterpret_cast<Geometry*>(geometry); // copied into the frame's buffer at draw time; nothing on the GPU refers to it
}

Renderer::Texture* Renderer::MakeTexture(const uint8_t* rgba, int width, int height)
{
    if (!host_.device || !rgba || width <= 0 || height <= 0) return nullptr;
    auto texture = new Texture;
    const auto fail = [&]() -> Texture* {
        ++stats_.failures;
        if (texture->cpu.ptr) host_.free_srv(texture->cpu, texture->gpu);
        delete texture;
        return nullptr;
    };
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = static_cast<UINT64>(width);
    desc.Height = static_cast<UINT>(height);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    if (FAILED(host_.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture->resource))))
        return fail();
    texture->resource->SetName(L"NeuralAlias glass menu texture");

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 upload_bytes = 0;
    host_.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &upload_bytes);
    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = upload_bytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upload;
    void* mapped = nullptr;
    const D3D12_RANGE no_read{};
    if (FAILED(host_.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) ||
        FAILED(upload->Map(0, &no_read, &mapped)))
        return fail();
    for (int y = 0; y < height; ++y)
        std::memcpy(static_cast<uint8_t*>(mapped) + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    rgba + static_cast<size_t>(y) * width * 4, static_cast<size_t>(width) * 4);
    upload->Unmap(0, nullptr);

    if (FAILED(upload_allocator_->Reset()) || FAILED(upload_list_->Reset(upload_allocator_.Get(), nullptr))) return fail();
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    to.pResource = texture->resource.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    upload_list_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture->resource.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    upload_list_->ResourceBarrier(1, &barrier);
    if (FAILED(upload_list_->Close())) return fail();
    ID3D12CommandList* lists[] = {upload_list_.Get()};
    host_.upload_queue->ExecuteCommandLists(1, lists);
    // The private upload queue runs nothing else, so this wait is short and never depends on the game.
    const uint64_t value = ++upload_value_;
    if (FAILED(host_.upload_queue->Signal(upload_fence_.Get(), value))) return fail();
    if (upload_fence_->GetCompletedValue() < value) {
        if (FAILED(upload_fence_->SetEventOnCompletion(value, static_cast<HANDLE>(upload_event_))) ||
            WaitForSingleObject(static_cast<HANDLE>(upload_event_), 5000) != WAIT_OBJECT_0)
            return fail();
    }
    if (!host_.alloc_srv(&texture->cpu, &texture->gpu)) return fail();
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = 1;
    host_.device->CreateShaderResourceView(texture->resource.Get(), &view, texture->cpu);
    ++stats_.textures;
    ++stats_.texture_uploads;
    return texture;
}

void Renderer::FreeTexture(Texture* texture)
{
    if (!texture) return;
    if (texture->cpu.ptr && host_.free_srv) host_.free_srv(texture->cpu, texture->gpu);
    if (stats_.textures) --stats_.textures;
    delete texture;
}

Rml::TextureHandle Renderer::LoadTexture(Rml::Vector2i& texture_dimensions, const Rml::String& source)
{
    std::vector<uint8_t> rgba;
    int width = 0, height = 0;
    if (!GenerateImage(source.c_str(), rgba, width, height)) {
        Rml::Log::Message(Rml::Log::LT_WARNING, "The menu asked for a picture this build does not make: '%s'.", source.c_str());
        return {};
    }
    texture_dimensions = {width, height};
    return reinterpret_cast<Rml::TextureHandle>(MakeTexture(rgba.data(), width, height));
}

Rml::TextureHandle Renderer::GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions)
{
    if (source.size() < static_cast<size_t>(source_dimensions.x) * static_cast<size_t>(source_dimensions.y) * 4) return {};
    return reinterpret_cast<Rml::TextureHandle>(MakeTexture(source.data(), source_dimensions.x, source_dimensions.y));
}

void Renderer::ReleaseTexture(Rml::TextureHandle texture)
{
    // An earlier menu draw may still be sampling it on the GPU: keep it until Collect sees them all finished.
    if (texture) released_.push_back(reinterpret_cast<Texture*>(texture));
    stats_.waiting = static_cast<uint32_t>(released_.size());
}

void Renderer::EnableScissorRegion(bool enable)
{
    scissor_on_ = enable;
    ApplyScissor();
}

void Renderer::SetScissorRegion(Rml::Rectanglei region)
{
    scissor_ = region;
    ApplyScissor();
}

void Renderer::SetTransform(const Rml::Matrix4f* transform)
{
    if (transform) Multiply(projection_, transform->data(), transform_);
    else std::memcpy(transform_, projection_, sizeof transform_);
}

Rml::CompiledShaderHandle Renderer::CompileShader(const Rml::String& name, const Rml::Dictionary& parameters)
{
    Gradient gradient;
    GradientConstants& c = gradient.constants;
    const bool repeating = Rml::Get(parameters, "repeating", false);
    if (name == "linear-gradient") {
        c.func = repeating ? 3 : 0;
        const Rml::Vector2f p0 = Rml::Get(parameters, "p0", Rml::Vector2f(0.f));
        const Rml::Vector2f p1 = Rml::Get(parameters, "p1", Rml::Vector2f(0.f));
        c.p[0] = p0.x; c.p[1] = p0.y;
        c.v[0] = p1.x - p0.x; c.v[1] = p1.y - p0.y;
    } else if (name == "radial-gradient") {
        c.func = repeating ? 4 : 1;
        const Rml::Vector2f centre = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
        const Rml::Vector2f radius = Rml::Get(parameters, "radius", Rml::Vector2f(1.f));
        c.p[0] = centre.x; c.p[1] = centre.y;
        c.v[0] = 1.0f / radius.x; c.v[1] = 1.0f / radius.y;
    } else if (name == "conic-gradient") {
        c.func = repeating ? 5 : 2;
        const Rml::Vector2f centre = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
        const float angle = Rml::Get(parameters, "angle", 0.f);
        c.p[0] = centre.x; c.p[1] = centre.y;
        c.v[0] = Rml::Math::Cos(angle); c.v[1] = Rml::Math::Sin(angle);
    } else {
        Rml::Log::Message(Rml::Log::LT_WARNING, "The menu asked for an effect this renderer does not draw: '%s'.", name.c_str());
        return {};
    }
    const auto it = parameters.find("color_stop_list");
    if (it == parameters.end() || it->second.GetType() != Rml::Variant::COLORSTOPLIST) return {};
    const Rml::ColorStopList& stops = it->second.GetReference<Rml::ColorStopList>();
    c.num_stops = (std::min)(static_cast<int>(stops.size()), kMaxStops);
    if (c.num_stops < 1) return {};
    for (int i = 0; i < c.num_stops; ++i) {
        const Rml::ColorStop& stop = stops[static_cast<size_t>(i)];
        c.stop_positions[i] = stop.position.number;
        c.stop_colors[i][0] = stop.color.red / 255.0f;
        c.stop_colors[i][1] = stop.color.green / 255.0f;
        c.stop_colors[i][2] = stop.color.blue / 255.0f;
        c.stop_colors[i][3] = stop.color.alpha / 255.0f;
    }
    return reinterpret_cast<Rml::CompiledShaderHandle>(new Gradient(gradient));
}

void Renderer::RenderShader(Rml::CompiledShaderHandle shader, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle)
{
    if (!shader || !geometry) return;
    Draw(*reinterpret_cast<const Geometry*>(geometry), translation, nullptr, reinterpret_cast<const Gradient*>(shader));
}

void Renderer::ReleaseShader(Rml::CompiledShaderHandle shader)
{
    delete reinterpret_cast<Gradient*>(shader); // its numbers are copied into the frame's buffer at draw time
}

} // namespace na::glass
