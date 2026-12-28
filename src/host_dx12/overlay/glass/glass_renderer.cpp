#include "host_dx12/color/hdr10_shader.hpp"
#include "glass_renderer.hpp"
#include "game_hue.hpp"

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
#include "core/shader_cache.hpp"
#include "core/stall_watch.hpp"
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace na::glass {
namespace {

constexpr int kMaxStops = 16;
constexpr uint64_t kFirstSlotBytes = 512 * 1024;
constexpr DWORD kUploadWaitMs = 4; // a new picture normally is there within this; else it is drawn from the first frame that has it

// One vertex shader for everything; two pixel shaders. Colours and textures are premultiplied
// (RmlUi 6), so the blend is ONE / INV_SRC_ALPHA.
// Shared by both sources below: the draw constants and the step from the menu's own colours to the
// screen's. The menu is designed in display-encoded sRGB with premultiplied alpha. An SDR screen
// takes those numbers as they are. An HDR screen does not: scRGB reads them as linear light with
// 1.0 = 80 nits and HDR10 as PQ in BT.2020, so unconverted the menu comes out dark and grey beside
// the game. ToScreen places the menu's white at the HDR brightness reference and keeps the look of
// the SDR blend. scRGB: the colour is converted as it stands (exact over black), and the coverage
// is replaced by the one that lets the same share of the game's light through (exact for dark
// glass). HDR10: see ToScreen.
const char kOutputSource[] = R"hlsl(
cbuffer Draw : register(b0) {
    float4x4 g_transform;
    float2 g_translate;
    float2 g_pad;
    float4 g_tint; // the game's leading hue in degrees; screen: 0 SDR, 1 HDR10 (PQ), 2 scRGB; amount 0..1; HDR white in nits
};
float3 SrgbToLinear(float3 s)
{
    s = max(s, 0.0);
    return s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
}
float3 LinearToSrgb(float3 v)
{
    v = max(v, 0.0);
    return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}
float4 ToScreen(float4 c)
{
    if (g_tint.y < 0.5) return c;
    float white = max(g_tint.w, 80.0);
    float3 light = SrgbToLinear(c.rgb);
    float through = SrgbToLinear(saturate(1.0 - c.a).xxx).x; // the share of the game's light the SDR blend lets through
    if (g_tint.y > 1.5) return float4(light * (white / 80.0), 1.0 - through);
    // HDR10. PQ is far from a power curve, so converted colours cannot simply be added to one another
    // (many faint layers would pile up past white). Here the colour is PQ of the plain, un-premultiplied
    // colour, and only the coverage changes: for dark glass the one that lets the same light of a white
    // picture through, for light colours the one that is right over black, in between by brightness.
    // Every layer stays a mix of the picture and a colour no brighter than the menu's white.
    float cover = max(c.a, max(c.r, max(c.g, c.b)));
    if (cover <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    float3 plain = c.rgb / cover;
    float top = max(plain.r, max(plain.g, plain.b));
    float pq_white = NitsToPq(white.xxx).x;
    float bright = NitsToPq((SrgbToLinear(top.xxx).x * white).xxx).x;
    float dark_cover = 1.0 - NitsToPq((SrgbToLinear(saturate(1.0 - cover).xxx).x * white).xxx).x / pq_white;
    float light_cover = bright > 1e-4 ? NitsToPq((SrgbToLinear((top * cover).xxx).x * white).xxx).x / bright : dark_cover;
    float mixed = saturate(lerp(dark_cover, light_cover, saturate(bright / pq_white)));
    return float4(NitsToPq(max(Rec709To2020(SrgbToLinear(plain)), 0.0) * white) * mixed, mixed * (c.a / cover));
}
// The game's picture as the menu's own kind of colour: its brightness against the HDR reference,
// with highlights above the menu's white eased down to it (as an SDR picture never exceeds it).
float3 FromScreen(float3 c)
{
    if (g_tint.y < 0.5) return c;
    float white = max(g_tint.w, 80.0);
    float3 r = g_tint.y > 1.5 ? max(c, 0.0) * (80.0 / white) : max(Rec2020To709(PqToNits(c)), 0.0) / white;
    float peak = max(r.r, max(r.g, r.b));
    if (peak > 0.8) r *= (0.8 + 0.2 * (1.0 - exp(-(peak - 0.8) / 0.2))) / peak;
    return LinearToSrgb(r);
}
)hlsl";

const char kShaderSource[] = R"hlsl(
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

// The menu is designed in one family of greens. To follow a game, colours in that family take the
// game's leading hue (keeping a quarter of their own spread, so two-tone controls stay two-tone),
// with their own saturation and brightness. Whites, greys and the amber of a warning stay as they
// are. Works on premultiplied colour (hue and saturation do not depend on scale).
float4 Tint(float4 c)
{
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b)), d = mx - mn;
    if (g_tint.z <= 0.0 || d < 1e-4) return c;
    float h = mx == c.r ? (c.g - c.b) / d : (mx == c.g ? 2.0 + (c.b - c.r) / d : 4.0 + (c.r - c.g) / d);
    h *= 60.0;
    if (h < 0.0) h += 360.0;
    float w = smoothstep(55.0, 72.0, h) * (1.0 - smoothstep(185.0, 205.0, h)) * g_tint.z;
    if (w <= 0.0) return c;
    float t = frac((g_tint.x + (h - 120.0) * 0.25) / 360.0) * 6.0;
    float3 pure = saturate(float3(abs(t - 3.0) - 1.0, 2.0 - abs(t - 2.0), 2.0 - abs(t - 4.0)));
    float3 r = mx * lerp(float3(1.0, 1.0, 1.0), pure, d / mx);
    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    r *= dot(luma, c.rgb) / max(dot(luma, r), 1e-5);
    r = min(r, max(c.a, mx)); // premultiplied: never brighter than its own coverage
    return float4(lerp(c.rgb, r, w), c.a);
}

float4 PsTexture(VsOut input) : SV_TARGET
{
    return ToScreen(Tint(input.colour * g_texture.Sample(g_sampler, input.uv)));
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
    return ToScreen(Tint(input.colour * colour));
}
)hlsl";

// Frosted glass. Separate source: its constants share register b1 with the gradient's.
const char kPostSource[] = R"hlsl(
cbuffer Post : register(b1) {
    float2 p_texel;  // shrink, blur: one texel of the picture being read. frost: 1 / the render target's size
    float2 p_step;   // shrink: tap offset in texels. blur: the direction, in texels
    float4 p_pad;
};
Texture2D g_texture : register(t0);
SamplerState g_clamp : register(s1);

struct FullOut { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };
FullOut VsFull(uint id : SV_VertexID)
{
    FullOut output;
    float2 uv = float2((id << 1) & 2, id & 2);
    output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    output.uv = uv;
    return output;
}

// Four bilinear taps: with p_step = 1 a 4x4 box (to a quarter), with 0.5 a soft 2x2 (to a half).
// A floating-point (HDR) picture can hold numbers that are none, or endless ones: one such pixel would spread through the
// blur and make the whole glass one flat colour. max and min give the other value for them.
float3 Tap(float2 uv) { return min(max(g_texture.SampleLevel(g_clamp, uv, 0).rgb, -1.0), 125.0); }
float4 PsDown(FullOut input) : SV_TARGET
{
    float2 o = p_texel * p_step;
    float3 c = Tap(input.uv + float2(-o.x, -o.y)) + Tap(input.uv + float2(o.x, -o.y)) + Tap(input.uv + float2(-o.x, o.y)) + Tap(input.uv + float2(o.x, o.y));
    return float4(c * 0.25, 1.0);
}

// A 9-texel Gaussian in 5 bilinear taps, along p_step.
float4 PsBlur(FullOut input) : SV_TARGET
{
    float2 d = p_texel * p_step;
    float3 c = g_texture.SampleLevel(g_clamp, input.uv, 0).rgb * 0.2270270270;
    c += (g_texture.SampleLevel(g_clamp, input.uv + d * 1.3846153846, 0).rgb + g_texture.SampleLevel(g_clamp, input.uv - d * 1.3846153846, 0).rgb) * 0.3162162162;
    c += (g_texture.SampleLevel(g_clamp, input.uv + d * 3.2307692308, 0).rgb + g_texture.SampleLevel(g_clamp, input.uv - d * 3.2307692308, 0).rgb) * 0.0702702703;
    return float4(c, 1.0);
}

// The blurred picture at this pixel's own place on the screen, whatever the element's transform.
struct VsOut { float4 position : SV_POSITION; float4 colour : COLOR0; float2 uv : TEXCOORD0; };
float4 PsFrost(VsOut input) : SV_TARGET
{
    float3 c = FromScreen(g_texture.SampleLevel(g_clamp, input.position.xy * p_texel, 0).rgb);
    return ToScreen(float4(c, 1.0) * input.colour);
}
)hlsl";

struct PostConstants { // b1 in kPostSource
    float texel[2];
    float step[2];
    float pad[4];
};
constexpr int kFrostFunc = 100; // Gradient::constants.func of `decorator: shader(frost)`

// Formats that can be copied into one another (the render target's view format and the picture's own).
int FormatFamily(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 1;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 2;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 3;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 4;
    default: return 0;
    }
}

struct DrawConstants { // b0, as root constants
    float transform[16];
    float translate[2];
    float pad[2];
    float tint[4];
};
static_assert(sizeof(DrawConstants) == 96, "root constants: 24 values");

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

bool CompileHlsl(const char* entry, const char* target, ComPtr<ID3DBlob>& out, std::string& error, bool post = false)
{
    ComPtr<ID3DBlob> messages;
    const std::string source = std::string(na::color::kHdr10Shader) + kOutputSource + (post ? kPostSource : kShaderSource);
    const HRESULT hr = ::na::shader_cache::Compile(source.data(), source.size(), "NeuralAlias glass menu", nullptr, nullptr, entry, target,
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
    mutable uint64_t ready_at = 0; // the upload that fills it (0: it is there)
};

struct Renderer::Gradient {
    GradientConstants constants{};
};

// The game's picture, copied (grab), shrunk to a quarter (a) and an eighth (b), blurred between b and c.
struct Renderer::Frost {
    struct Image {
        ComPtr<ID3D12Resource> resource;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu{}, rtv{};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        uint32_t w = 0, h = 0;
    };
    Image grab, a, b, c;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    // `b` copied to memory now and then, to find the game's leading colour.
    ComPtr<ID3D12Resource> readback;
    uint8_t* readback_mapped = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    int pending_slot = -1; // the frame slot whose draw holds the copy; read when that slot is handed back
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
    if (FAILED(host_.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&upload_fence_)))) {
        error = "the menu renderer's upload objects could not be created";
        Destroy();
        return false;
    }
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
    for (Frost* f : frost_released_) FreeFrost(f);
    frost_released_.clear();
    if (frost_) { FreeFrost(frost_); frost_ = nullptr; }
    frost_ready_ = false;
    if (white_) { FreeTexture(white_); white_ = nullptr; }
    for (Slot& s : slots_)
        if (s.buffer && s.mapped) s.buffer->Unmap(0, nullptr);
    slots_.clear();
    pso_texture_.Reset();
    pso_gradient_.Reset();
    pso_frost_.Reset();
    pso_down_.Reset();
    pso_blur_.Reset();
    root_.Reset();
    if (upload_fence_ && upload_event_ && upload_fence_->GetCompletedValue() < upload_value_ &&
        (FAILED(upload_fence_->SetEventOnCompletion(upload_value_, static_cast<HANDLE>(upload_event_))) ||
         WaitForSingleObject(static_cast<HANDLE>(upload_event_), 2000) != WAIT_OBJECT_0)) {
        // The card still has not taken them: what it reads must outlive this renderer.
        static auto* kept = new std::vector<std::unique_ptr<Upload>>;
        for (auto& u : uploads_) kept->push_back(std::move(u));
    }
    uploads_.clear();
    upload_value_ = 0;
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
        if (frost_) frost_->pending_slot = -1;
    }
    if (format != host_.format) {
        host_.format = format;
        pso_texture_.Reset();
        pso_gradient_.Reset();
        pso_frost_.Reset();
        pso_down_.Reset();
        pso_blur_.Reset();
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
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; // the tint is read by the pixel shaders
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].Descriptor.ShaderRegister = 1;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &range;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        samplers[1] = samplers[0]; // s1: the frosted glass reads the game's picture, never past its edge
        samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 3;
        desc.pParameters = params;
        desc.NumStaticSamplers = 2;
        desc.pStaticSamplers = samplers;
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
    // Frosted glass. If any of this cannot be made the menu still draws, with plain glass.
    ComPtr<ID3DBlob> vs_full, ps_frost, ps_down, ps_blur;
    std::string frost_error;
    if (CompileHlsl("VsFull", "vs_5_0", vs_full, frost_error, true) && CompileHlsl("PsFrost", "ps_5_0", ps_frost, frost_error, true) &&
        CompileHlsl("PsDown", "ps_5_0", ps_down, frost_error, true) && CompileHlsl("PsBlur", "ps_5_0", ps_blur, frost_error, true)) {
        pso.PS = {ps_frost->GetBufferPointer(), ps_frost->GetBufferSize()};
        bool ok = SUCCEEDED(host_.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pso_frost_)));
        pso.VS = {vs_full->GetBufferPointer(), vs_full->GetBufferSize()};
        pso.InputLayout = {nullptr, 0};
        pso.BlendState.RenderTarget[0].BlendEnable = FALSE;
        pso.PS = {ps_down->GetBufferPointer(), ps_down->GetBufferSize()};
        ok = ok && SUCCEEDED(host_.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pso_down_)));
        pso.PS = {ps_blur->GetBufferPointer(), ps_blur->GetBufferSize()};
        ok = ok && SUCCEEDED(host_.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pso_blur_)));
        if (!ok) { pso_frost_.Reset(); pso_down_.Reset(); pso_blur_.Reset(); }
    }
    if (!pso_frost_) Rml::Log::Message(Rml::Log::LT_WARNING, "Frosted glass is not available on this screen format; the menu uses plain glass. %s", frost_error.c_str());
    return true;
}

void Renderer::FreeFrost(Frost* frost)
{
    if (!frost) return;
    for (Frost::Image* image : {&frost->grab, &frost->a, &frost->b, &frost->c})
        if (image->cpu.ptr && host_.free_srv) host_.free_srv(image->cpu, image->gpu);
    delete frost;
}

// The pictures the blur works in, for a render target of this size. False: no frosted glass this frame.
bool Renderer::EnsureFrost(uint32_t width, uint32_t height)
{
    if (frost_ && frost_->grab.w == width && frost_->grab.h == height && frost_->format == host_.format) return true;
    if (frost_) { frost_released_.push_back(frost_); frost_ = nullptr; } // an earlier menu draw may still read it
    auto frost = new Frost;
    frost->format = host_.format;
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
    if (FAILED(host_.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&frost->rtv_heap)))) { FreeFrost(frost); return false; }
    const UINT rtv_stride = host_.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const auto quarter_w = (std::max)(1u, (width + 3) / 4), quarter_h = (std::max)(1u, (height + 3) / 4);
    const auto eighth_w = (std::max)(1u, (quarter_w + 1) / 2), eighth_h = (std::max)(1u, (quarter_h + 1) / 2);
    const struct { Frost::Image* image; uint32_t w, h; int rtv; const wchar_t* name; } make[] = {
        {&frost->grab, width, height, -1, L"NeuralAlias glass menu: the game's picture"},
        {&frost->a, quarter_w, quarter_h, 0, L"NeuralAlias glass menu: frost, a quarter"},
        {&frost->b, eighth_w, eighth_h, 1, L"NeuralAlias glass menu: frost"},
        {&frost->c, eighth_w, eighth_h, 2, L"NeuralAlias glass menu: frost, working"},
    };
    for (const auto& m : make) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = m.w;
        desc.Height = m.h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = host_.format;
        desc.SampleDesc.Count = 1;
        desc.Flags = m.rtv >= 0 ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(host_.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&m.image->resource))) ||
            !host_.alloc_srv(&m.image->cpu, &m.image->gpu)) {
            ++stats_.failures;
            FreeFrost(frost);
            return false;
        }
        m.image->resource->SetName(m.name);
        m.image->w = m.w;
        m.image->h = m.h;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = host_.format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        host_.device->CreateShaderResourceView(m.image->resource.Get(), &view, m.image->cpu);
        if (m.rtv >= 0) {
            m.image->rtv = frost->rtv_heap->GetCPUDescriptorHandleForHeapStart();
            m.image->rtv.ptr += static_cast<SIZE_T>(m.rtv) * rtv_stride;
            host_.device->CreateRenderTargetView(m.image->resource.Get(), nullptr, m.image->rtv);
        }
    }
    // The read-back copy. Without it the frosted glass still draws; only the colours stay as designed.
    {
        const D3D12_RESOURCE_DESC blurred = frost->b.resource->GetDesc();
        UINT64 bytes = 0;
        host_.device->GetCopyableFootprints(&blurred, 0, 1, 0, &frost->footprint, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;
        if (SUCCEEDED(host_.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&frost->readback))) &&
            SUCCEEDED(frost->readback->Map(0, nullptr, &mapped))) {
            frost->readback_mapped = static_cast<uint8_t*>(mapped);
            frost->readback->SetName(L"NeuralAlias glass menu: colour read-back");
        } else {
            frost->readback.Reset();
        }
    }
    frost_ = frost;
    return true;
}

namespace {
float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h >> 15) & 1u, exponent = (h >> 10) & 0x1Fu, mantissa = h & 0x3FFu;
    float value;
    if (exponent == 0) value = static_cast<float>(mantissa) / 1024.0f / 16384.0f;
    else if (exponent == 31) value = 65504.0f;
    else value = (1.0f + static_cast<float>(mantissa) / 1024.0f) * static_cast<float>(std::pow(2.0, static_cast<int>(exponent) - 15));
    return sign ? -value : value;
}
} // namespace

// The leading colour of the game's picture: a mean of hue weighted by how colourful each pixel is.
// A grey picture gives no leading colour and the menu keeps its own.
void Renderer::ReadGameHue(Frost& frost)
{
    if (!frost.readback_mapped) return;
    const int family = FormatFamily(frost.format);
    GameHue game;
    // The picture is blurred: a few thousand places tell as much as all of them, on the game's own thread.
    const uint32_t step = (std::max)(2u, static_cast<uint32_t>(std::sqrt(frost.b.w * frost.b.h / 2500.0)));
    for (uint32_t y = 0; y < frost.b.h; y += step) {
        const uint8_t* row = frost.readback_mapped + frost.footprint.Offset + static_cast<size_t>(y) * frost.footprint.Footprint.RowPitch;
        for (uint32_t x = 0; x < frost.b.w; x += step) {
            Rgb c;
            if (family == 1 || family == 2) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4;
                c = {p[family == 1 ? 0 : 2] / 255.0f, p[1] / 255.0f, p[family == 1 ? 2 : 0] / 255.0f};
            } else if (family == 3) {
                uint32_t v;
                std::memcpy(&v, row + static_cast<size_t>(x) * 4, 4);
                c = {(v & 1023u) / 1023.0f, ((v >> 10) & 1023u) / 1023.0f, ((v >> 20) & 1023u) / 1023.0f};
            } else {
                uint16_t v[3];
                std::memcpy(v, row + static_cast<size_t>(x) * 8, 6);
                c = {HalfToFloat(v[0]), HalfToFloat(v[1]), HalfToFloat(v[2])};
                if (!screen_) c = {(std::min)(1.0f, (std::max)(0.0f, c.r)), (std::min)(1.0f, (std::max)(0.0f, c.g)), (std::min)(1.0f, (std::max)(0.0f, c.b))};
            }
            // The bar stands in the middle of the picture's lower edge.
            game.Add(MenuColour(c, screen_, screen_white_), y * 20 >= frost.b.h * 17 && y * 25 < frost.b.h * 24 && x * 4 >= frost.b.w && x * 4 < frost.b.w * 3);
        }
    }
    if (!game.any()) return;
    hue_known_ = true;
    stats_.hue_strength = static_cast<float>(game.strength());
    stats_.bar_mean = static_cast<float>(game.bar_mean());
    stats_.bar_spread = static_cast<float>(game.bar_spread());
    if (game.strength() < GameHue::kGrey) { // a grey picture
        hue_amount_target_ = 0;
        stats_.tint = false;
        return;
    }
    const float hue = game.degrees();
    stats_.game_hue = hue;
    stats_.tint = true;
    hue_target_ = hue;
    hue_amount_target_ = 1.0f;
}

// Copies the game's picture, shrinks it to an eighth and blurs it there (three rounds). Leaves the
// menu's render target bound. False: nothing was recorded and frost elements draw nothing.
bool Renderer::BlurBackdrop(const Backdrop& backdrop)
{
    if (!pso_frost_ || !backdrop.source) { stats_.frost_why = !pso_frost_ ? "not available on this screen format" : "the game's picture was not handed over"; return false; }
    const D3D12_RESOURCE_DESC source = backdrop.source->GetDesc();
    if (source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || source.SampleDesc.Count != 1 || source.Width != target_w_ || source.Height != target_h_ ||
        !FormatFamily(host_.format) || FormatFamily(source.Format) != FormatFamily(host_.format)) {
        stats_.frost_why = "the game's picture has another size or format than the menu's target";
        return false;
    }
    uint64_t constants_at = 0;
    if (!EnsureFrost(target_w_, target_h_) || !Allocate(8 * 256, 256, constants_at)) { stats_.frost_why = "its pictures could not be made"; return false; }
    Frost& f = *frost_;
    const auto change = [this](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = from;
        barrier.Transition.StateAfter = to;
        list_->ResourceBarrier(1, &barrier);
    };
    const bool shared = backdrop.state == D3D12_RESOURCE_STATE_COMMON; // read with no state change
    if (!shared) change(backdrop.source, backdrop.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    change(f.grab.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = backdrop.source;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = f.grab.resource.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    change(f.grab.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!shared) change(backdrop.source, D3D12_RESOURCE_STATE_COPY_SOURCE, backdrop.state);

    const D3D12_GPU_VIRTUAL_ADDRESS base = slot_->buffer->GetGPUVirtualAddress();
    int pass_index = 0;
    const auto pass = [&](ID3D12PipelineState* pso, const Frost::Image& read, const Frost::Image& write, float step_x, float step_y) {
        PostConstants constants{};
        constants.texel[0] = 1.0f / static_cast<float>(read.w);
        constants.texel[1] = 1.0f / static_cast<float>(read.h);
        constants.step[0] = step_x;
        constants.step[1] = step_y;
        const uint64_t at = constants_at + static_cast<uint64_t>(pass_index++) * 256;
        std::memcpy(slot_->mapped + at, &constants, sizeof constants);
        change(write.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list_->OMSetRenderTargets(1, &write.rtv, FALSE, nullptr);
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(write.w), static_cast<float>(write.h), 0, 1};
        const D3D12_RECT rect{0, 0, static_cast<LONG>(write.w), static_cast<LONG>(write.h)};
        list_->RSSetViewports(1, &viewport);
        list_->RSSetScissorRects(1, &rect);
        list_->SetPipelineState(pso);
        list_->SetGraphicsRootConstantBufferView(1, base + at);
        list_->SetGraphicsRootDescriptorTable(2, read.gpu);
        list_->IASetVertexBuffers(0, 0, nullptr);
        list_->DrawInstanced(3, 1, 0, 0);
        change(write.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ++stats_.draws;
    };
    pass(pso_down_.Get(), f.grab, f.a, 1.0f, 1.0f);
    pass(pso_down_.Get(), f.a, f.b, 0.5f, 0.5f);
    for (int round = 0; round < 3; ++round) {
        pass(pso_blur_.Get(), f.b, f.c, 1.0f, 0.0f);
        pass(pso_blur_.Get(), f.c, f.b, 0.0f, 1.0f);
    }
    // The colour read-back: take the copy made when this frame slot was last used (that draw has
    // finished: the slot was handed back), then make a new one about three times a second.
    if (f.readback) {
        if (f.pending_slot == static_cast<int>(slot_index_)) {
            ReadGameHue(f);
            f.pending_slot = -1;
        }
        if (f.pending_slot < 0 && (hue_first_ || frames_ % 20 == 0)) {
            change(f.b.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION picture{}, memory{};
            picture.pResource = f.b.resource.Get();
            picture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            memory.pResource = f.readback.Get();
            memory.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            memory.PlacedFootprint = f.footprint;
            list_->CopyTextureRegion(&memory, 0, 0, 0, &picture, nullptr);
            change(f.b.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            f.pending_slot = static_cast<int>(slot_index_);
        }
    }
    list_->OMSetRenderTargets(1, &backdrop.target_rtv, FALSE, nullptr);
    bound_pso_ = nullptr;
    stats_.frost = true;
    stats_.frost_w = f.b.w;
    stats_.frost_h = f.b.h;
    stats_.frost_why = "";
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

bool Renderer::Begin(ID3D12GraphicsCommandList* list, uint32_t slot, float layout_w, float layout_h, uint32_t target_w, uint32_t target_h,
                     const Backdrop* backdrop)
{
    if (!ready_ || !list || slot >= slots_.size() || layout_w <= 0 || layout_h <= 0 || !target_w || !target_h) return false;
    list_ = list;
    slot_ = &slots_[slot];
    slot_index_ = slot;
    ++frames_;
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
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    stats_.frost = false;
    stats_.frost_w = stats_.frost_h = 0;
    stats_.frost_why = "switched off";
    stats_.screen = screen_;
    stats_.screen_white = screen_ ? screen_white_ : 0;
    frost_ready_ = backdrop && BlurBackdrop(*backdrop);
    // The menu's colours move to the game's leading colour: at once the first time it is known
    // (the menu is still sliding in), gently after that. With no picture they go back to the design.
    if (!frost_ready_) hue_amount_target_ = 0;
    if (hue_known_ && hue_first_) {
        hue_turn_ = hue_target_;
        hue_amount_ = hue_amount_target_;
        hue_first_ = false;
    } else {
        float gap = hue_target_ - hue_turn_;
        while (gap > 180.0f) gap -= 360.0f;
        while (gap < -180.0f) gap += 360.0f;
        hue_turn_ += gap * 0.04f;
        if (hue_turn_ < 0.0f) hue_turn_ += 360.0f;
        if (hue_turn_ >= 360.0f) hue_turn_ -= 360.0f;
        hue_amount_ += (hue_amount_target_ - hue_amount_) * 0.04f;
    }
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target_w), static_cast<float>(target_h), 0, 1};
    list_->RSSetViewports(1, &viewport);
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
        for (Frost* f : frost_released_) FreeFrost(f);
        frost_released_.clear();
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
    if (muted_) return true;
    const bool frost = gradient && gradient->constants.func == kFrostFunc;
    if (frost && !(frost_ready_ && frost_)) return true; // no blurred picture this frame: the glass over it is drawn plain
    if (const Texture* wanted = texture ? texture : white_; wanted && wanted->ready_at) {
        if (upload_fence_->GetCompletedValue() < wanted->ready_at) return true; // still on its way to the card
        wanted->ready_at = 0;
    }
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
    if (frost) {
        PostConstants post{};
        post.texel[0] = 1.0f / static_cast<float>(target_w_);
        post.texel[1] = 1.0f / static_cast<float>(target_h_);
        std::memcpy(slot_->mapped + cursor, &post, sizeof post);
        cursor += gradient_bytes;
    } else if (gradient) {
        std::memcpy(slot_->mapped + cursor, &gradient->constants, sizeof(GradientConstants));
        cursor += gradient_bytes;
    }
    const uint64_t vertex_at = cursor;
    std::memcpy(slot_->mapped + cursor, geometry.vertices.data(), vertex_bytes);
    cursor += (vertex_bytes + 3) / 4 * 4;
    const uint64_t index_at = cursor;
    std::memcpy(slot_->mapped + cursor, geometry.indices.data(), index_bytes);

    const D3D12_GPU_VIRTUAL_ADDRESS base = slot_->buffer->GetGPUVirtualAddress();
    ID3D12PipelineState* pso = frost ? pso_frost_.Get() : gradient ? pso_gradient_.Get() : pso_texture_.Get();
    if (pso != bound_pso_) {
        list_->SetPipelineState(pso);
        bound_pso_ = pso;
    }
    DrawConstants constants{};
    std::memcpy(constants.transform, transform_, sizeof constants.transform);
    constants.translate[0] = translation.x;
    constants.translate[1] = translation.y;
    constants.tint[0] = hue_turn_;
    constants.tint[1] = static_cast<float>(screen_);
    constants.tint[2] = hue_amount_;
    constants.tint[3] = screen_white_;
    list_->SetGraphicsRoot32BitConstants(0, sizeof(DrawConstants) / 4, &constants, 0);
    if (gradient) list_->SetGraphicsRootConstantBufferView(1, base + gradient_at);
    const Texture* bound = texture ? texture : white_;
    list_->SetGraphicsRootDescriptorTable(2, frost ? frost_->b.gpu : bound->gpu);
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

Renderer::Upload* Renderer::FreeUpload()
{
    const uint64_t done = upload_fence_->GetCompletedValue();
    Upload* free = nullptr;
    for (auto& u : uploads_)
        if (u->value <= done) {
            u->buffer.Reset();
            u->target.Reset();
            free = u.get();
        }
    if (free) return FAILED(free->allocator->Reset()) || FAILED(free->list->Reset(free->allocator.Get(), nullptr)) ? nullptr : free;
    auto made = std::make_unique<Upload>();
    if (FAILED(host_.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&made->allocator))) ||
        FAILED(host_.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, made->allocator.Get(), nullptr, IID_PPV_ARGS(&made->list))))
        return nullptr;
    uploads_.push_back(std::move(made));
    return uploads_.back().get();
}

Renderer::Texture* Renderer::MakeTexture(const uint8_t* rgba, int width, int height)
{
    if (!host_.device || !rgba || width <= 0 || height <= 0) return nullptr;
    const na::stall::Step making("menu: making its own pictures and letters");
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

    // Everything that can fail comes before the hand-over: from there on the card reads the picture.
    if (!host_.alloc_srv(&texture->cpu, &texture->gpu)) return fail();
    Upload* const job = FreeUpload();
    if (!job) return fail();
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    to.pResource = texture->resource.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    job->list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture->resource.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    job->list->ResourceBarrier(1, &barrier);
    if (FAILED(job->list->Close())) return fail();
    job->buffer = upload;
    job->target = texture->resource;
    ID3D12CommandList* lists[] = {job->list.Get()};
    host_.upload_queue->ExecuteCommandLists(1, lists);
    // The game's thread stands here. On a card short of memory even this small copy can take seconds, so it is given a
    // moment and otherwise the picture is left out of the menu until it has arrived.
    job->value = ++upload_value_;
    if (FAILED(host_.upload_queue->Signal(upload_fence_.Get(), job->value))) return fail(); // only a lost device: the job keeps the picture
    if (upload_fence_->GetCompletedValue() < job->value) {
        texture->ready_at = job->value;
        if (SUCCEEDED(upload_fence_->SetEventOnCompletion(job->value, static_cast<HANDLE>(upload_event_))))
            WaitForSingleObject(static_cast<HANDLE>(upload_event_), kUploadWaitMs);
    }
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
    if (name == "shader") { // decorator: shader(frost)
        if (Rml::Get(parameters, "value", Rml::String()) != "frost") {
            Rml::Log::Message(Rml::Log::LT_WARNING, "The menu asked for a shader this renderer does not draw.");
            return {};
        }
        c.func = kFrostFunc;
        return reinterpret_cast<Rml::CompiledShaderHandle>(new Gradient(gradient));
    }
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
