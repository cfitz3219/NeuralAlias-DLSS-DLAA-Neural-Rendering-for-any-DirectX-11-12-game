#pragma once
// A DirectX 12 pipeline description as bytes, and back. Every field is written by itself, never a structure
// as it lies in memory: the padding between fields and the slots a description says it does not use hold
// whatever the game's stack held, and would make the same pipeline look new at every launch. Shader programs
// are named by fingerprint and stored once (core/pipeline_store.hpp). A game's own cached pipeline blob is
// never taken: it belongs to one driver. One set of field lists serves both directions, so writing and
// reading cannot drift apart.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>
#include <windows.h>
#include <d3d12.h>
#include "core/pipeline_store.hpp"

namespace na::pipelines {

enum class Kind : uint32_t { Graphics = 1, Compute = 2, Stream = 3 };

class Writer {
public:
    struct Blob { Key key; const void* data; size_t size; };
    std::vector<uint8_t> bytes;
    std::vector<Blob> blobs;
    bool ok = true;

    template <typename T>
    void num(T& v)
    {
        static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        bytes.insert(bytes.end(), p, p + sizeof v);
    }
    void code(D3D12_SHADER_BYTECODE& c)
    {
        Key k;
        if (c.pShaderBytecode && c.BytecodeLength) k = blob(c.pShaderBytecode, c.BytecodeLength);
        num(k.a);
        num(k.b);
    }
    Key blob(const void* data, size_t size)
    {
        const Key k = Fingerprint(data, size);
        for (const Blob& b : blobs) if (b.key == k) return k;
        blobs.push_back({k, data, size});
        return k;
    }
    void text(LPCSTR& s)
    {
        uint32_t n = s ? static_cast<uint32_t>(std::strlen(s)) + 1 : 0;
        num(n);
        if (n) bytes.insert(bytes.end(), s, s + n);
    }
    template <typename T, typename F>
    void list(const T*& items, UINT& count, F&& each)
    {
        UINT n = items ? count : 0;
        num(n);
        for (UINT i = 0; i < n; ++i) { T one = items[i]; each(one); }
    }
};

class Reader {
public:
    using Find = std::function<View(const Key&)>;
    Reader(View body, Find find) : p_(body.data), left_(body.size), find_(std::move(find)) {}
    bool ok = true;

    template <typename T>
    void num(T& v)
    {
        if (left_ < sizeof v) { ok = false; v = T{}; return; }
        std::memcpy(&v, p_, sizeof v);
        p_ += sizeof v;
        left_ -= sizeof v;
    }
    void code(D3D12_SHADER_BYTECODE& c)
    {
        Key k;
        num(k.a);
        num(k.b);
        c = {};
        if (!k) return;
        const View v = find_(k);
        if (!v.data) { ok = false; return; }
        c = {v.data, v.size};
    }
    void text(LPCSTR& s)
    {
        uint32_t n = 0;
        num(n);
        s = nullptr;
        if (!n || !ok) return;
        if (n > left_ || p_[n - 1] != 0) { ok = false; return; }
        auto* own = static_cast<char*>(keep(n));
        std::memcpy(own, p_, n);
        s = own;
        p_ += n;
        left_ -= n;
    }
    template <typename T, typename F>
    void list(const T*& items, UINT& count, F&& each)
    {
        num(count);
        items = nullptr;
        if (count > left_) ok = false; // every item takes at least a byte
        if (!ok) { count = 0; return; }
        if (!count) return;
        auto* own = static_cast<T*>(keep(sizeof(T) * count));
        for (UINT i = 0; i < count && ok; ++i) each(own[i]);
        items = own;
    }
    bool done() const { return ok && left_ == 0; }
    std::vector<std::unique_ptr<uint64_t[]>> TakeMemory() { return std::move(memory_); }

private:
    void* keep(size_t size)
    {
        memory_.push_back(std::make_unique<uint64_t[]>((size + 7) / 8)); // zeroed, aligned for every D3D12 structure
        return memory_.back().get();
    }
    const uint8_t* p_;
    size_t left_;
    Find find_;
    std::vector<std::unique_ptr<uint64_t[]>> memory_;
};

// ---- the field lists
template <class A> void Fields(A& a, D3D12_RENDER_TARGET_BLEND_DESC& v)
{
    a.num(v.BlendEnable); a.num(v.LogicOpEnable); a.num(v.SrcBlend); a.num(v.DestBlend); a.num(v.BlendOp);
    a.num(v.SrcBlendAlpha); a.num(v.DestBlendAlpha); a.num(v.BlendOpAlpha); a.num(v.LogicOp); a.num(v.RenderTargetWriteMask);
}
template <class A> void Fields(A& a, D3D12_BLEND_DESC& v)
{
    a.num(v.AlphaToCoverageEnable); a.num(v.IndependentBlendEnable);
    for (int i = 0; i < (v.IndependentBlendEnable ? 8 : 1); ++i) Fields(a, v.RenderTarget[i]); // the others are not read
}
template <class A> void Fields(A& a, D3D12_RASTERIZER_DESC& v)
{
    a.num(v.FillMode); a.num(v.CullMode); a.num(v.FrontCounterClockwise); a.num(v.DepthBias); a.num(v.DepthBiasClamp);
    a.num(v.SlopeScaledDepthBias); a.num(v.DepthClipEnable); a.num(v.MultisampleEnable); a.num(v.AntialiasedLineEnable);
    a.num(v.ForcedSampleCount); a.num(v.ConservativeRaster);
}
template <class A> void Fields(A& a, D3D12_DEPTH_STENCILOP_DESC& v)
{
    a.num(v.StencilFailOp); a.num(v.StencilDepthFailOp); a.num(v.StencilPassOp); a.num(v.StencilFunc);
}
template <class A> void Fields(A& a, D3D12_DEPTH_STENCIL_DESC& v)
{
    a.num(v.DepthEnable); a.num(v.DepthWriteMask); a.num(v.DepthFunc); a.num(v.StencilEnable); a.num(v.StencilReadMask);
    a.num(v.StencilWriteMask); Fields(a, v.FrontFace); Fields(a, v.BackFace);
}
template <class A> void Fields(A& a, D3D12_DEPTH_STENCIL_DESC1& v)
{
    a.num(v.DepthEnable); a.num(v.DepthWriteMask); a.num(v.DepthFunc); a.num(v.StencilEnable); a.num(v.StencilReadMask);
    a.num(v.StencilWriteMask); Fields(a, v.FrontFace); Fields(a, v.BackFace); a.num(v.DepthBoundsTestEnable);
}
template <class A> void Fields(A& a, D3D12_INPUT_LAYOUT_DESC& v)
{
    a.list(v.pInputElementDescs, v.NumElements, [&](D3D12_INPUT_ELEMENT_DESC& e) {
        a.text(e.SemanticName); a.num(e.SemanticIndex); a.num(e.Format); a.num(e.InputSlot); a.num(e.AlignedByteOffset);
        a.num(e.InputSlotClass); a.num(e.InstanceDataStepRate);
    });
}
template <class A> void Fields(A& a, D3D12_STREAM_OUTPUT_DESC& v)
{
    a.list(v.pSODeclaration, v.NumEntries, [&](D3D12_SO_DECLARATION_ENTRY& e) {
        a.num(e.Stream); a.text(e.SemanticName); a.num(e.SemanticIndex); a.num(e.StartComponent); a.num(e.ComponentCount);
        a.num(e.OutputSlot);
    });
    a.list(v.pBufferStrides, v.NumStrides, [&](UINT& s) { a.num(s); });
    a.num(v.RasterizedStream);
}
template <class A> void Fields(A& a, D3D12_VIEW_INSTANCING_DESC& v)
{
    a.list(v.pViewInstanceLocations, v.ViewInstanceCount, [&](D3D12_VIEW_INSTANCE_LOCATION& l) {
        a.num(l.ViewportArrayIndex); a.num(l.RenderTargetArrayIndex);
    });
    a.num(v.Flags);
}
template <class A> void Fields(A& a, D3D12_RT_FORMAT_ARRAY& v)
{
    a.num(v.NumRenderTargets);
    for (UINT i = 0; i < v.NumRenderTargets && i < 8; ++i) a.num(v.RTFormats[i]);
}
template <class A> void Fields(A& a, DXGI_SAMPLE_DESC& v) { a.num(v.Count); a.num(v.Quality); }
template <class A> void Fields(A& a, D3D12_SHADER_BYTECODE& v) { a.code(v); }
template <class A> void Fields(A&, ID3D12RootSignature*&) {}          // set by whoever builds it
template <class A> void Fields(A&, D3D12_CACHED_PIPELINE_STATE&) {}   // stays empty
template <class A, typename T, typename = std::enable_if_t<std::is_arithmetic_v<T> || std::is_enum_v<T>>>
void Fields(A& a, T& v) { a.num(v); }
template <class A> void Fields(A& a, D3D12_GRAPHICS_PIPELINE_STATE_DESC& v)
{
    a.code(v.VS); a.code(v.PS); a.code(v.DS); a.code(v.HS); a.code(v.GS);
    Fields(a, v.StreamOutput); Fields(a, v.BlendState); a.num(v.SampleMask); Fields(a, v.RasterizerState);
    Fields(a, v.DepthStencilState); Fields(a, v.InputLayout); a.num(v.IBStripCutValue); a.num(v.PrimitiveTopologyType);
    a.num(v.NumRenderTargets);
    for (UINT i = 0; i < v.NumRenderTargets && i < 8; ++i) a.num(v.RTVFormats[i]);
    a.num(v.DSVFormat); Fields(a, v.SampleDesc); a.num(v.NodeMask); a.num(v.Flags);
}
template <class A> void Fields(A& a, D3D12_COMPUTE_PIPELINE_STATE_DESC& v) { a.code(v.CS); a.num(v.NodeMask); a.num(v.Flags); }

// ---- pipeline streams: a row of (type, value) pairs, each padded to pointer alignment
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // that padding is the stream's layout
#endif
template <typename T>
struct alignas(void*) StreamItem {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T value;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
template <typename T> struct Tag { using type = T; };
// Calls f(Tag<value type>) for a type this build knows; false for a newer one.
template <typename F>
bool WithStreamType(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, F&& f)
{
    switch (t) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: f(Tag<ID3D12RootSignature*>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: f(Tag<D3D12_SHADER_BYTECODE>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: f(Tag<D3D12_STREAM_OUTPUT_DESC>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: f(Tag<D3D12_BLEND_DESC>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: f(Tag<UINT>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: f(Tag<D3D12_RASTERIZER_DESC>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: f(Tag<D3D12_DEPTH_STENCIL_DESC>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: f(Tag<D3D12_DEPTH_STENCIL_DESC1>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: f(Tag<D3D12_INPUT_LAYOUT_DESC>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: f(Tag<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: f(Tag<D3D12_PRIMITIVE_TOPOLOGY_TYPE>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: f(Tag<D3D12_RT_FORMAT_ARRAY>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: f(Tag<DXGI_FORMAT>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: f(Tag<DXGI_SAMPLE_DESC>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: f(Tag<D3D12_CACHED_PIPELINE_STATE>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: f(Tag<D3D12_PIPELINE_STATE_FLAGS>{}); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: f(Tag<D3D12_VIEW_INSTANCING_DESC>{}); return true;
    default: return false;
    }
}

// ---- whole pipelines. `root`: the serialized root signature the pipeline is made with; empty when it is
// embedded in the shaders. False: a description this build cannot take down whole; it is left out.
inline void WriteHead(Writer& w, Kind kind, const std::vector<uint8_t>& root)
{
    w.num(kind);
    Key k;
    if (!root.empty()) k = w.blob(root.data(), root.size());
    w.num(k.a);
    w.num(k.b);
}
inline bool Write(Writer& w, const std::vector<uint8_t>& root, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d)
{
    WriteHead(w, Kind::Graphics, root);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC copy = d;
    Fields(w, copy);
    return w.ok && d.NumRenderTargets <= 8;
}
inline bool Write(Writer& w, const std::vector<uint8_t>& root, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d)
{
    WriteHead(w, Kind::Compute, root);
    D3D12_COMPUTE_PIPELINE_STATE_DESC copy = d;
    Fields(w, copy);
    return w.ok;
}
inline bool Write(Writer& w, const std::vector<uint8_t>& root, const D3D12_PIPELINE_STATE_STREAM_DESC& d)
{
    WriteHead(w, Kind::Stream, root);
    const auto* p = static_cast<const uint8_t*>(d.pPipelineStateSubobjectStream);
    for (size_t at = 0; p && at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= d.SizeInBytes;) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        std::memcpy(&type, p + at, sizeof type);
        bool fits = false;
        const bool known = WithStreamType(type, [&](auto tag) {
            using T = typename decltype(tag)::type;
            if (at + sizeof(StreamItem<T>) > d.SizeInBytes) return;
            fits = true;
            T value;
            std::memcpy(&value, p + at + offsetof(StreamItem<T>, value), sizeof value);
            w.num(type);
            Fields(w, value);
            at += sizeof(StreamItem<T>);
        });
        if (!known || !fits) return false;
    }
    return w.ok && p;
}

// A description read back, with everything it points at. Shader programs stay in the store's memory.
struct Rebuilt {
    Kind kind = Kind::Graphics;
    View root; // empty: embedded in the shaders
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
    std::vector<uintptr_t> stream; // aligned for its items
    size_t root_at = SIZE_MAX;    // byte offset of the stream's root-signature pointer
    std::vector<std::unique_ptr<uint64_t[]>> memory;

    void SetRoot(ID3D12RootSignature* rs)
    {
        graphics.pRootSignature = compute.pRootSignature = rs;
        if (root_at != SIZE_MAX) std::memcpy(reinterpret_cast<uint8_t*>(stream.data()) + root_at, &rs, sizeof rs);
    }
    D3D12_PIPELINE_STATE_STREAM_DESC StreamDesc() { return {stream.size() * sizeof(uintptr_t), stream.data()}; }
};
inline bool Read(View body, const Reader::Find& find, Rebuilt& out)
{
    Reader r(body, find);
    r.num(out.kind);
    Key root;
    r.num(root.a);
    r.num(root.b);
    if (root) {
        out.root = find(root);
        if (!out.root.data) return false;
    }
    switch (out.kind) {
    case Kind::Graphics: Fields(r, out.graphics); if (out.graphics.NumRenderTargets > 8) return false; break;
    case Kind::Compute: Fields(r, out.compute); break;
    case Kind::Stream:
        while (r.ok && !r.done()) {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
            r.num(type);
            if (!r.ok || !WithStreamType(type, [&](auto tag) {
                    using T = typename decltype(tag)::type;
                    StreamItem<T> item{};
                    item.type = type;
                    Fields(r, item.value);
                    static_assert(sizeof item % sizeof(void*) == 0);
                    const size_t at = out.stream.size() * sizeof(uintptr_t);
                    if constexpr (std::is_same_v<T, ID3D12RootSignature*>) out.root_at = at + offsetof(StreamItem<T>, value);
                    out.stream.resize(out.stream.size() + sizeof item / sizeof(uintptr_t));
                    std::memcpy(reinterpret_cast<uint8_t*>(out.stream.data()) + at, &item, sizeof item);
                })) return false;
        }
        break;
    default: return false;
    }
    out.memory = r.TakeMemory();
    return r.done();
}

} // namespace na::pipelines
