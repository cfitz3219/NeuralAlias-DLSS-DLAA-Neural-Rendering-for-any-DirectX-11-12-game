// RmlUi drawing for the glass Home menu on Direct3D 12 (DX11 games reach it through the same
// overlay path the earlier menu uses, so there is one renderer for both).
//
// It records into the overlay's own command list and follows the overlay's rules:
//  - it never waits on the game's queue. Per-frame data lives in "slots"; the overlay only hands
//    a slot back once the draw that used it has finished on the GPU;
//  - textures RmlUi lets go of are kept until every earlier menu draw has finished (Collect);
//  - texture uploads go through the overlay's private upload queue and finish before returning.
//
// Drawn: coloured and textured triangles, 2D/3D transforms, scissor, and the linear, radial and
// conic gradient decorators. Not drawn (the menu document does not use them; tools/glass-preview
// counts what it uses): clip masks, layers, filters.
#pragma once

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <RmlUi/Core/RenderInterface.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace na::glass {

struct RendererHost {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* upload_queue = nullptr; // private; uploads complete before GenerateTexture returns
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;   // the render target the menu is drawn on
    uint32_t slots = 0;                         // per-frame buffer sets, one per overlay frame slot
    // One descriptor in the heap the overlay binds before Begin.
    bool (*alloc_srv)(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) = nullptr;
    void (*free_srv)(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE gpu) = nullptr;
};

struct RendererStats {
    uint32_t draws = 0;        // this frame
    uint32_t triangles = 0;    // this frame
    uint32_t upload_bytes = 0; // this frame
    uint32_t textures = 0;     // alive
    uint32_t waiting = 0;      // released by RmlUi, kept for earlier draws
    uint64_t texture_uploads = 0;
    uint64_t failures = 0;     // a draw or texture that could not be made
};

class Renderer final : public Rml::RenderInterface {
public:
    Renderer();
    ~Renderer() override;

    bool Create(const RendererHost& host, std::string& error);
    // Only when no menu draw is in flight.
    void Destroy();
    // The render target's format or the number of slots changed. Only when no menu draw is in flight.
    bool Reconfigure(DXGI_FORMAT format, uint32_t slots, std::string& error);
    bool Ready() const { return ready_; }

    // One menu frame: Begin, Rml::Context::Render, End. `layout_*` is the size the menu was laid
    // out for (the window's client area); `target_*` is the texture's size.
    bool Begin(ID3D12GraphicsCommandList* list, uint32_t slot, float layout_w, float layout_h, uint32_t target_w, uint32_t target_h);
    void End();
    // Frees what RmlUi released once every earlier menu draw has finished.
    void Collect(bool all_draws_complete);
    const RendererStats& Stats() const { return stats_; }

    // Rml::RenderInterface
    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override;
    void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override;
    void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override;
    Rml::TextureHandle LoadTexture(Rml::Vector2i& texture_dimensions, const Rml::String& source) override;
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions) override;
    void ReleaseTexture(Rml::TextureHandle texture) override;
    void EnableScissorRegion(bool enable) override;
    void SetScissorRegion(Rml::Rectanglei region) override;
    void SetTransform(const Rml::Matrix4f* transform) override;
    Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) override;
    void RenderShader(Rml::CompiledShaderHandle shader, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override;
    void ReleaseShader(Rml::CompiledShaderHandle shader) override;

private:
    struct Geometry;
    struct Texture;
    struct Gradient;
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        uint8_t* mapped = nullptr;
        uint64_t capacity = 0, used = 0;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> outgrown; // still referenced by this slot's last draw
    };

    bool BuildPipelines(std::string& error);
    bool GrowSlot(Slot& slot, uint64_t at_least);
    bool Allocate(uint64_t bytes, uint64_t align, uint64_t& offset);
    bool Draw(const Geometry& geometry, Rml::Vector2f translation, const Texture* texture, const Gradient* gradient);
    void ApplyScissor();
    Texture* MakeTexture(const uint8_t* rgba, int width, int height);
    void FreeTexture(Texture* texture);

    RendererHost host_{};
    bool ready_ = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_texture_, pso_gradient_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> upload_allocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> upload_list_;
    Microsoft::WRL::ComPtr<ID3D12Fence> upload_fence_;
    void* upload_event_ = nullptr;
    uint64_t upload_value_ = 0;
    std::vector<Slot> slots_;
    Texture* white_ = nullptr;
    std::vector<Texture*> released_;

    // Frame state
    ID3D12GraphicsCommandList* list_ = nullptr;
    Slot* slot_ = nullptr;
    float layout_w_ = 0, layout_h_ = 0;
    uint32_t target_w_ = 0, target_h_ = 0;
    float projection_[16]{};
    float transform_[16]{}; // projection x the element's transform
    bool scissor_on_ = false;
    Rml::Rectanglei scissor_{};
    ID3D12PipelineState* bound_pso_ = nullptr;
    RendererStats stats_{};
};

} // namespace na::glass
