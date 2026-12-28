// RmlUi drawing for the glass Home menu on Direct3D 12 (DX11 games reach it through the same
// overlay path the earlier menu uses, so there is one renderer for both).
//
// It records into the overlay's own command list and follows the overlay's rules:
//  - it never waits on the game's queue. Per-frame data lives in "slots"; the overlay only hands
//    a slot back once the draw that used it has finished on the GPU;
//  - textures RmlUi lets go of are kept until every earlier menu draw has finished (Collect);
//  - texture uploads go through the overlay's private upload queue and finish before returning.
//
// Drawn: coloured and textured triangles, 2D/3D transforms, scissor, the linear, radial and
// conic gradient decorators, and `decorator: shader(frost)`: the game's picture, blurred, behind
// the element (frosted glass). Not drawn (the menu document does not use them;
// counts what it uses): clip masks, layers, filters.
//
// Frosted glass: Begin is given the game's picture (the render target itself, or a copy of it when
// the menu is drawn on a separate sheet). It is copied, shrunk to an eighth and blurred, once per
// menu frame; frost elements then sample that small picture at their own place on the screen.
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
#include <memory>
#include <vector>

namespace na::glass {

struct RendererHost {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* upload_queue = nullptr; // private; runs nothing but these uploads
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;   // the render target the menu is drawn on
    uint32_t slots = 0;                         // per-frame buffer sets, one per overlay frame slot
    // One descriptor in the heap the overlay binds before Begin.
    bool (*alloc_srv)(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) = nullptr;
    void (*free_srv)(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE gpu) = nullptr;
};

// The game's picture for frosted glass. `source` has the render target's size.
struct Backdrop {
    ID3D12Resource* source = nullptr;
    // The state `source` is in when Begin is called. COMMON means a shared, simultaneous-access
    // picture that needs no state change to be read; anything else is changed and changed back.
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    D3D12_CPU_DESCRIPTOR_HANDLE target_rtv{}; // the menu's render target, bound again after the blur
};

struct RendererStats {
    bool frost = false;        // this frame: the frosted glass was drawn
    uint32_t frost_w = 0, frost_h = 0; // size of the blurred picture
    const char* frost_why = ""; // when not: why
    uint32_t screen = 0;       // this frame: 0 SDR, 1 HDR10, 2 scRGB
    float screen_white = 0;    // nits, HDR screens
    bool tint = false;         // the menu's colours follow the game's picture
    float game_hue = 0;        // degrees, the picture's leading colour (when tint)
    float hue_strength = 0;    // how colourful it is, 0..1 (GameHue::kGrey: too little to follow)
    float bar_mean = 0, bar_spread = 0; // brightness of the picture behind the bar, 0..1; spread 0: one flat colour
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
    // How the screen reads the render target's numbers: 0 SDR (display-encoded), 1 HDR10 (PQ, BT.2020),
    // 2 scRGB (linear, 1.0 = 80 nits); and the brightness of the menu's white on an HDR screen, in nits.
    // Takes effect with the next Begin.
    void SetScreen(uint32_t encoding, float white_nits) { screen_ = encoding > 2 ? 0 : encoding; screen_white_ = white_nits; }
    // The menu was just opened: the colours go to the game's leading colour at once when it is next known.
    void Opened() { hue_first_ = true; hue_known_ = false; }

    // One menu frame: Begin, Rml::Context::Render, End. `layout_*` is the size the menu was laid
    // out for (the window's client area); `target_*` is the texture's size.
    bool Begin(ID3D12GraphicsCommandList* list, uint32_t slot, float layout_w, float layout_h, uint32_t target_w, uint32_t target_h,
               const Backdrop* backdrop = nullptr);
    void End();
    // Everything is made ready (letters, pictures) and nothing is drawn.
    void Mute(bool on) { muted_ = on; }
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
    struct Frost;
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
    bool EnsureFrost(uint32_t width, uint32_t height);
    void FreeFrost(Frost* frost);
    bool BlurBackdrop(const Backdrop& backdrop);
    void ReadGameHue(Frost& frost);

    RendererHost host_{};
    bool ready_ = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_texture_, pso_gradient_, pso_frost_, pso_down_, pso_blur_;
    Frost* frost_ = nullptr;
    std::vector<Frost*> frost_released_;
    bool frost_ready_ = false; // this frame
    // Colours that follow the game: the leading hue of the blurred picture, read back now and then,
    // eased, which the menu's own greens take on.
    uint32_t slot_index_ = 0;
    uint64_t frames_ = 0;
    bool hue_known_ = false, hue_first_ = true;
    float hue_target_ = 0, hue_amount_target_ = 0; // hue in degrees; 0..1
    float hue_turn_ = 0, hue_amount_ = 0;          // eased, what is drawn
    uint32_t screen_ = 0;       // 0 SDR, 1 HDR10, 2 scRGB
    float screen_white_ = 200;  // nits
    // One upload: what the card still reads stays here until its value is reached, then the place is used again.
    struct Upload {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer, target;
        uint64_t value = 0;
    };
    Upload* FreeUpload();
    std::vector<std::unique_ptr<Upload>> uploads_;
    Microsoft::WRL::ComPtr<ID3D12Fence> upload_fence_;
    void* upload_event_ = nullptr;
    uint64_t upload_value_ = 0;
    std::vector<Slot> slots_;
    Texture* white_ = nullptr;
    std::vector<Texture*> released_;

    // Frame state
    ID3D12GraphicsCommandList* list_ = nullptr;
    bool muted_ = false;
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
