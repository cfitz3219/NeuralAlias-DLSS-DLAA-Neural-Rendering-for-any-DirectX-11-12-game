// RmlUi drawing for the glass Home menu on Vulkan: the same job, the same shaders' maths and the
// same rules as the Direct3D 12 renderer (src/host_dx12/overlay/glass/glass_renderer.hpp), so the
// one menu document looks the same on every API.
//
// It records into a command buffer the caller owns (the layer's own, submitted at present):
//  - per-frame data lives in "slots"; the caller hands a slot back only when the draw that used it
//    has finished on the GPU;
//  - textures RmlUi lets go of are kept until every earlier menu draw has finished (Collect);
//  - texture uploads go through the caller's queue right away and finish before returning. The
//    caller must hold that queue (it does: the menu runs inside vkQueuePresentKHR).
//
// Drawn: coloured and textured triangles, transforms, scissor, linear / radial / conic gradients
// and `decorator: shader(frost)` (the game's picture, blurred, behind the element).
#pragma once

#include "vk_api.hpp"

#include <RmlUi/Core/RenderInterface.h>

#include <cstdint>
#include <string>
#include <vector>

namespace na::vkmenu {

struct RendererHost {
    const Api* api = nullptr;
    VkQueue queue = VK_NULL_HANDLE;   // uploads; the caller holds it during every menu call
    uint32_t queue_family = 0;
    VkFormat format = VK_FORMAT_UNDEFINED; // the image the menu is drawn on
    uint32_t slots = 0;
};

struct RendererStats {
    bool frost = false;
    uint32_t frost_w = 0, frost_h = 0;
    const char* frost_why = "";
    uint32_t screen = 0;       // 0 SDR, 1 HDR10, 2 scRGB, 3 sRGB-encoding target
    float screen_white = 0;
    bool tint = false;
    float game_hue = 0;
    uint32_t draws = 0, triangles = 0, upload_bytes = 0, textures = 0, waiting = 0;
    uint64_t texture_uploads = 0, failures = 0;
};

struct Image;

class Renderer final : public Rml::RenderInterface {
public:
    Renderer();
    ~Renderer() override;

    bool Create(const RendererHost& host, std::string& error);
    void Destroy(); // only when no menu draw is in flight
    bool Ready() const { return ready_; }
    // The pass the menu is drawn in: one colour attachment of the host's format, loaded and stored,
    // in COLOR_ATTACHMENT_OPTIMAL before and after. The caller makes its framebuffers with it.
    VkRenderPass TargetPass() const { return pass_target_; }
    void SetScreen(uint32_t encoding, float white_nits) { screen_ = encoding > 3 ? 0 : encoding; screen_white_ = white_nits; }
    void Opened() { hue_first_ = true; hue_known_ = false; }

    // One menu frame: Begin, Rml::Context::Render, End. Begin records the blur of `backdrop` (the
    // game's picture: the target image itself, in COLOR_ATTACHMENT_OPTIMAL, usable as a copy source;
    // VK_NULL_HANDLE = plain glass) and begins the target pass on `framebuffer`; End ends it.
    bool Begin(VkCommandBuffer cb, uint32_t slot, float layout_w, float layout_h, uint32_t target_w, uint32_t target_h, VkFramebuffer framebuffer,
               VkImage backdrop);
    void End();
    void Collect(bool all_draws_complete);
    bool UploadsComplete() { CollectUploads(false); return uploads_.empty(); }
    const RendererStats& Stats() const { return stats_; }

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
    struct FrameBuffer { // one mapped buffer and the descriptor set that reads constants from it
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint8_t* mapped = nullptr;
        uint64_t capacity = 0;
    };
    struct Slot {
        FrameBuffer now;
        uint64_t used = 0;
        std::vector<FrameBuffer> outgrown; // still read by this slot's last draw
    };

    bool BuildObjects(std::string& error);
    VkPipeline MakePipeline(VkShaderModule vs, VkShaderModule fs, VkRenderPass pass, bool vertices, bool blend);
    bool GrowSlot(Slot& slot, uint64_t at_least);
    void FreeFrameBuffer(FrameBuffer& b);
    bool Allocate(uint64_t bytes, uint64_t align, uint64_t& offset);
    bool Draw(const Geometry& geometry, Rml::Vector2f translation, const Texture* texture, const Gradient* gradient);
    void ApplyScissor();
    Texture* MakeTexture(const uint8_t* rgba, int width, int height);
    void FreeTexture(Texture* texture);
    bool MakeImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage, VkSampler sampler, bool framebuffer, Image& out);
    void FreeImage(Image& image);
    bool EnsureFrost(uint32_t width, uint32_t height);
    void FreeFrost(Frost* frost);
    bool BlurBackdrop(VkImage backdrop);
    void ReadGameHue(Frost& frost);
    void BeginTargetPass();

    RendererHost host_{};
    const Api* vk_ = nullptr;
    bool ready_ = false;
    VkDescriptorSetLayout dsl_texture_ = VK_NULL_HANDLE, dsl_constants_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkSampler sampler_wrap_ = VK_NULL_HANDLE, sampler_clamp_ = VK_NULL_HANDLE;
    VkRenderPass pass_target_ = VK_NULL_HANDLE, pass_frost_ = VK_NULL_HANDLE;
    VkPipeline pipe_texture_ = VK_NULL_HANDLE, pipe_gradient_ = VK_NULL_HANDLE, pipe_frost_ = VK_NULL_HANDLE, pipe_down_ = VK_NULL_HANDLE,
               pipe_blur_ = VK_NULL_HANDLE;
    VkCommandPool upload_pool_ = VK_NULL_HANDLE;
    struct Upload { VkCommandBuffer cmd{}; VkFence fence{}; VkBuffer buffer{}; VkDeviceMemory memory{}; };
    std::vector<Upload> uploads_;
    void CollectUploads(bool stopping);
    Frost* frost_ = nullptr;
    std::vector<Frost*> frost_released_;
    bool frost_ready_ = false;
    uint32_t slot_index_ = 0;
    uint64_t frames_ = 0;
    bool hue_known_ = false, hue_first_ = true;
    float hue_target_ = 0, hue_amount_target_ = 0;
    float hue_turn_ = 0, hue_amount_ = 0;
    uint32_t screen_ = 0;
    float screen_white_ = 200;
    std::vector<Slot> slots_;
    Texture* white_ = nullptr;
    std::vector<Texture*> released_;

    // Frame state
    VkCommandBuffer cb_ = VK_NULL_HANDLE;
    Slot* slot_ = nullptr;
    VkFramebuffer framebuffer_ = VK_NULL_HANDLE;
    float layout_w_ = 0, layout_h_ = 0;
    uint32_t target_w_ = 0, target_h_ = 0;
    float projection_[16]{};
    float transform_[16]{};
    bool scissor_on_ = false;
    Rml::Rectanglei scissor_{};
    VkPipeline bound_pipe_ = VK_NULL_HANDLE;
    RendererStats stats_{};
};

} // namespace na::vkmenu
