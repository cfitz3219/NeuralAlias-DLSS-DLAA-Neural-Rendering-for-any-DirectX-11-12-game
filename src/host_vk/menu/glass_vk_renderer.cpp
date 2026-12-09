#include "glass_vk_renderer.hpp"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers" // Vulkan structs: {sType} then fields by name
#endif

#include "host_dx12/overlay/glass/glass_fringe.hpp"
#include "host_dx12/overlay/glass/glass_images.hpp"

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

#include <algorithm>
#include <cmath>
#include <cstring>

namespace na::vkmenu {
namespace {

#include "shaders/glass_blur_frag_spv.h"
#include "shaders/glass_down_frag_spv.h"
#include "shaders/glass_frost_frag_spv.h"
#include "shaders/glass_full_vert_spv.h"
#include "shaders/glass_gradient_frag_spv.h"
#include "shaders/glass_texture_frag_spv.h"
#include "shaders/glass_vert_spv.h"

constexpr int kMaxStops = 16;
constexpr uint64_t kFirstSlotBytes = 512 * 1024;
constexpr uint64_t kConstantsRange = 512; // what the constants descriptor reads from its offset
constexpr int kFrostFunc = 100;           // Gradient::constants.func of `decorator: shader(frost)`

struct PostConstants { // "Post" in shaders/glass_post.glsl
    float texel[2];
    float step[2];
    float pad[4];
};

struct DrawConstants { // the push constants
    float transform[16];
    float translate[2];
    float pad[2];
    float tint[4];
};
static_assert(sizeof(DrawConstants) == 96, "push constants: 24 values");

struct GradientConstants { // "GradientData" in shaders/glass_gradient.frag (std140)
    int32_t func;
    int32_t num_stops;
    float p[2];
    float v[2];
    float pad[2];
    float stop_colors[kMaxStops][4];
    float stop_positions[kMaxStops];
};
static_assert(sizeof(GradientConstants) == 32 + 256 + 64, "must match the shader's layout");
static_assert(sizeof(GradientConstants) <= kConstantsRange, "one draw's constants fit the descriptor's range");

// How a picture's bytes are laid out, for the colour read-back. 0: not read.
int FormatFamily(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 1;
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return 2;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 3; // red in the low bits
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 4;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return 5; // blue in the low bits
    default: return 0;
    }
}
uint32_t BytesPerPixel(int family) { return family == 4 ? 8u : 4u; }

// a x b for column-major 4x4 matrices (RmlUi's layout).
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

float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h >> 15) & 1u, exponent = (h >> 10) & 0x1Fu, mantissa = h & 0x3FFu;
    float value;
    if (exponent == 0) value = static_cast<float>(mantissa) / 1024.0f / 16384.0f;
    else if (exponent == 31) value = 65504.0f;
    else value = (1.0f + static_cast<float>(mantissa) / 1024.0f) * static_cast<float>(std::pow(2.0, static_cast<int>(exponent) - 15));
    return sign ? -value : value;
}

void LayoutChange(const Api& vk, VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = b.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    if (from == VK_IMAGE_LAYOUT_UNDEFINED) b.srcAccessMask = 0;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    vk.CmdPipelineBarrier(cb, from == VK_IMAGE_LAYOUT_UNDEFINED ? static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) : stages, stages, 0, 0, nullptr, 0, nullptr, 1, &b);
}

} // namespace

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};

struct Renderer::Geometry {
    std::vector<Rml::Vertex> vertices;
    std::vector<int> indices;
};

struct Renderer::Texture {
    Image image;
};

struct Renderer::Gradient {
    GradientConstants constants{};
};

// The game's picture, copied (grab), shrunk to a quarter (a) and an eighth (b), blurred between b and c.
struct Renderer::Frost {
    Image grab, a, b, c;
    VkFormat format = VK_FORMAT_UNDEFINED;
    // `b` copied to memory now and then, to find the game's leading colour.
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    uint8_t* readback_mapped = nullptr;
    int pending_slot = -1; // the frame slot whose draw holds the copy; read when that slot is handed back
};

Renderer::Renderer() = default;
Renderer::~Renderer() { Destroy(); }

bool Renderer::Create(const RendererHost& host, std::string& error)
{
    Destroy();
    if (!host.api || !host.api->Complete() || !host.api->set_loader_data || !host.queue || !host.slots) {
        error = "the menu renderer was not given a device, a queue and frame slots";
        return false;
    }
    host_ = host;
    vk_ = host.api;
    if (!BuildObjects(error)) { Destroy(); return false; }
    slots_.assign(host_.slots, {});
    const uint8_t white[4] = {255, 255, 255, 255};
    white_ = MakeTexture(white, 1, 1);
    if (!white_) { error = "the menu renderer's plain texture could not be created"; Destroy(); return false; }
    ready_ = true;
    return true;
}

void Renderer::FreeFrameBuffer(FrameBuffer& b)
{
    if (!vk_) return;
    if (b.set) vk_->FreeDescriptorSets(vk_->device, pool_, 1, &b.set);
    if (b.buffer) vk_->DestroyBuffer(vk_->device, b.buffer, nullptr);
    if (b.memory) vk_->FreeMemory(vk_->device, b.memory, nullptr); // unmaps
    b = {};
}

void Renderer::Destroy()
{
    ready_ = false;
    cb_ = VK_NULL_HANDLE;
    slot_ = nullptr;
    if (!vk_) return;
    const Api& vk = *vk_;
    CollectUploads(true);
    for (Texture* t : released_) FreeTexture(t);
    released_.clear();
    for (Frost* f : frost_released_) FreeFrost(f);
    frost_released_.clear();
    if (frost_) { FreeFrost(frost_); frost_ = nullptr; }
    frost_ready_ = false;
    if (white_) { FreeTexture(white_); white_ = nullptr; }
    for (Slot& s : slots_) {
        FreeFrameBuffer(s.now);
        for (FrameBuffer& b : s.outgrown) FreeFrameBuffer(b);
    }
    slots_.clear();
    for (VkPipeline* p : {&pipe_texture_, &pipe_gradient_, &pipe_frost_, &pipe_down_, &pipe_blur_}) {
        if (*p) vk.DestroyPipeline(vk.device, *p, nullptr);
        *p = VK_NULL_HANDLE;
    }
    if (pass_target_) vk.DestroyRenderPass(vk.device, pass_target_, nullptr);
    if (pass_frost_) vk.DestroyRenderPass(vk.device, pass_frost_, nullptr);
    if (layout_) vk.DestroyPipelineLayout(vk.device, layout_, nullptr);
    if (pool_) vk.DestroyDescriptorPool(vk.device, pool_, nullptr);
    if (dsl_texture_) vk.DestroyDescriptorSetLayout(vk.device, dsl_texture_, nullptr);
    if (dsl_constants_) vk.DestroyDescriptorSetLayout(vk.device, dsl_constants_, nullptr);
    if (sampler_wrap_) vk.DestroySampler(vk.device, sampler_wrap_, nullptr);
    if (sampler_clamp_) vk.DestroySampler(vk.device, sampler_clamp_, nullptr);
    if (upload_pool_) vk.DestroyCommandPool(vk.device, upload_pool_, nullptr); // frees upload
    pass_target_ = pass_frost_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    pool_ = VK_NULL_HANDLE;
    dsl_texture_ = dsl_constants_ = VK_NULL_HANDLE;
    sampler_wrap_ = sampler_clamp_ = VK_NULL_HANDLE;
    upload_pool_ = VK_NULL_HANDLE;
    host_ = {};
    vk_ = nullptr;
    stats_ = {};
}

VkPipeline Renderer::MakePipeline(VkShaderModule vs, VkShaderModule fs, VkRenderPass pass, bool vertices, bool blend)
{
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    static_assert(sizeof(Rml::Vertex) == 20, "the vertex layout assumes RmlUi's 20-byte vertex");
    const VkVertexInputBindingDescription binding{0, sizeof(Rml::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[3] = {
        {0, 0, VK_FORMAT_R32G32_SFLOAT, 0}, {1, 0, VK_FORMAT_R8G8B8A8_UNORM, 8}, {2, 0, VK_FORMAT_R32G32_SFLOAT, 12}};
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (vertices) {
        input.vertexBindingDescriptionCount = 1;
        input.pVertexBindingDescriptions = &binding;
        input.vertexAttributeDescriptionCount = 3;
        input.pVertexAttributeDescriptions = attributes;
    }
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = blend ? VK_TRUE : VK_FALSE; // premultiplied colours
    attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1;
    blending.pAttachments = &attachment;
    const VkDynamicState dynamic_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pColorBlendState = &blending;
    info.pDynamicState = &dynamic;
    info.layout = layout_;
    info.renderPass = pass;
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vk_->CreateGraphicsPipelines(vk_->device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pipeline;
}

bool Renderer::BuildObjects(std::string& error)
{
    const Api& vk = *vk_;
    // Samplers: wrapped for the menu's own textures; clamped for the game's picture (never past its edge).
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.maxLod = VK_LOD_CLAMP_NONE;
    if (vk.CreateSampler(vk.device, &sampler, nullptr, &sampler_wrap_) != VK_SUCCESS) { error = "the menu's sampler could not be created"; return false; }
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vk.CreateSampler(vk.device, &sampler, nullptr, &sampler_clamp_) != VK_SUCCESS) { error = "the menu's sampler could not be created"; return false; }

    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = 1;
    dsl.pBindings = &binding;
    if (vk.CreateDescriptorSetLayout(vk.device, &dsl, nullptr, &dsl_texture_) != VK_SUCCESS) { error = "the menu's texture layout could not be created"; return false; }
    binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    if (vk.CreateDescriptorSetLayout(vk.device, &dsl, nullptr, &dsl_constants_) != VK_SUCCESS) { error = "the menu's constants layout could not be created"; return false; }

    const VkDescriptorSetLayout sets[2] = {dsl_texture_, dsl_constants_};
    const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DrawConstants)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 2;
    layout.pSetLayouts = sets;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push;
    if (vk.CreatePipelineLayout(vk.device, &layout, nullptr, &layout_) != VK_SUCCESS) { error = "the menu's pipeline layout could not be created"; return false; }

    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 64}};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool.maxSets = 576;
    pool.poolSizeCount = 2;
    pool.pPoolSizes = sizes;
    if (vk.CreateDescriptorPool(vk.device, &pool, nullptr, &pool_) != VK_SUCCESS) { error = "the menu's descriptor pool could not be created"; return false; }

    VkCommandPoolCreateInfo cpool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpool.queueFamilyIndex = host_.queue_family;
    if (vk.CreateCommandPool(vk.device, &cpool, nullptr, &upload_pool_) != VK_SUCCESS) { error = "the menu's upload pool could not be created"; return false; }

    // Passes. Target: the screen's picture is kept and drawn over. Frost: the whole picture is replaced.
    VkAttachmentDescription attachment{};
    attachment.format = host_.format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    pass.attachmentCount = 1;
    pass.pAttachments = &attachment;
    pass.subpassCount = 1;
    pass.pSubpasses = &subpass;
    if (vk.CreateRenderPass(vk.device, &pass, nullptr, &pass_target_) != VK_SUCCESS) { error = "the menu's pass could not be created for this screen format"; return false; }
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const bool frost_pass = vk.CreateRenderPass(vk.device, &pass, nullptr, &pass_frost_) == VK_SUCCESS;

    const auto module = [&](const uint32_t* words, size_t bytes) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = bytes;
        info.pCode = words;
        VkShaderModule m = VK_NULL_HANDLE;
        vk.CreateShaderModule(vk.device, &info, nullptr, &m);
        return m;
    };
    const VkShaderModule vs = module(kGlassVertSpv, sizeof kGlassVertSpv), vs_full = module(kGlassFullVertSpv, sizeof kGlassFullVertSpv),
                         fs_texture = module(kGlassTextureFragSpv, sizeof kGlassTextureFragSpv),
                         fs_gradient = module(kGlassGradientFragSpv, sizeof kGlassGradientFragSpv),
                         fs_frost = module(kGlassFrostFragSpv, sizeof kGlassFrostFragSpv), fs_down = module(kGlassDownFragSpv, sizeof kGlassDownFragSpv),
                         fs_blur = module(kGlassBlurFragSpv, sizeof kGlassBlurFragSpv);
    if (vs && fs_texture) pipe_texture_ = MakePipeline(vs, fs_texture, pass_target_, true, true);
    if (vs && fs_gradient) pipe_gradient_ = MakePipeline(vs, fs_gradient, pass_target_, true, true);
    // Frosted glass. If any of this cannot be made the menu still draws, with plain glass.
    if (frost_pass && vs && vs_full && fs_frost && fs_down && fs_blur) {
        pipe_frost_ = MakePipeline(vs, fs_frost, pass_target_, true, true);
        pipe_down_ = MakePipeline(vs_full, fs_down, pass_frost_, false, false);
        pipe_blur_ = MakePipeline(vs_full, fs_blur, pass_frost_, false, false);
        if (!pipe_frost_ || !pipe_down_ || !pipe_blur_) {
            for (VkPipeline* p : {&pipe_frost_, &pipe_down_, &pipe_blur_}) {
                if (*p) vk.DestroyPipeline(vk.device, *p, nullptr);
                *p = VK_NULL_HANDLE;
            }
        }
    }
    for (VkShaderModule m : {vs, vs_full, fs_texture, fs_gradient, fs_frost, fs_down, fs_blur})
        if (m) vk.DestroyShaderModule(vk.device, m, nullptr);
    if (!pipe_texture_ || !pipe_gradient_) { error = "the menu's pipelines could not be created for this screen format"; return false; }
    if (!pipe_frost_) Rml::Log::Message(Rml::Log::LT_WARNING, "Frosted glass is not available on this screen format; the menu uses plain glass.");
    return true;
}

bool Renderer::MakeImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage, VkSampler sampler, bool framebuffer, Image& out)
{
    const Api& vk = *vk_;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {w, h, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(vk.device, &info, nullptr, &out.image) != VK_SUCCESS) return false;
    VkMemoryRequirements need{};
    vk.GetImageMemoryRequirements(vk.device, out.image, &need);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = need.size;
    alloc.memoryTypeIndex = vk.MemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == ~0u) alloc.memoryTypeIndex = vk.MemoryType(need.memoryTypeBits, 0);
    if (alloc.memoryTypeIndex == ~0u || vk.AllocateMemory(vk.device, &alloc, nullptr, &out.memory) != VK_SUCCESS ||
        vk.BindImageMemory(vk.device, out.image, out.memory, 0) != VK_SUCCESS)
        return false;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.CreateImageView(vk.device, &view, nullptr, &out.view) != VK_SUCCESS) return false;
    if (framebuffer) {
        VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fb.renderPass = pass_frost_;
        fb.attachmentCount = 1;
        fb.pAttachments = &out.view;
        fb.width = w;
        fb.height = h;
        fb.layers = 1;
        if (vk.CreateFramebuffer(vk.device, &fb, nullptr, &out.framebuffer) != VK_SUCCESS) return false;
    }
    VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sets.descriptorPool = pool_;
    sets.descriptorSetCount = 1;
    sets.pSetLayouts = &dsl_texture_;
    if (vk.AllocateDescriptorSets(vk.device, &sets, &out.set) != VK_SUCCESS) { out.set = VK_NULL_HANDLE; return false; }
    const VkDescriptorImageInfo image{sampler, out.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = out.set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    vk.UpdateDescriptorSets(vk.device, 1, &write, 0, nullptr);
    out.w = w;
    out.h = h;
    return true;
}

void Renderer::FreeImage(Image& image)
{
    if (!vk_) return;
    const Api& vk = *vk_;
    if (image.set) vk.FreeDescriptorSets(vk.device, pool_, 1, &image.set);
    if (image.framebuffer) vk.DestroyFramebuffer(vk.device, image.framebuffer, nullptr);
    if (image.view) vk.DestroyImageView(vk.device, image.view, nullptr);
    if (image.image) vk.DestroyImage(vk.device, image.image, nullptr);
    if (image.memory) vk.FreeMemory(vk.device, image.memory, nullptr);
    image = {};
}

void Renderer::FreeFrost(Frost* frost)
{
    if (!frost) return;
    for (Image* image : {&frost->grab, &frost->a, &frost->b, &frost->c}) FreeImage(*image);
    if (vk_ && frost->readback) vk_->DestroyBuffer(vk_->device, frost->readback, nullptr);
    if (vk_ && frost->readback_memory) vk_->FreeMemory(vk_->device, frost->readback_memory, nullptr);
    delete frost;
}

// The pictures the blur works in, for a target of this size. False: no frosted glass this frame.
bool Renderer::EnsureFrost(uint32_t width, uint32_t height)
{
    if (frost_ && frost_->grab.w == width && frost_->grab.h == height && frost_->format == host_.format) return true;
    if (frost_) { frost_released_.push_back(frost_); frost_ = nullptr; } // an earlier menu draw may still read it
    const Api& vk = *vk_;
    auto frost = new Frost;
    frost->format = host_.format;
    const auto quarter_w = (std::max)(1u, (width + 3) / 4), quarter_h = (std::max)(1u, (height + 3) / 4);
    const auto eighth_w = (std::max)(1u, (quarter_w + 1) / 2), eighth_h = (std::max)(1u, (quarter_h + 1) / 2);
    const VkImageUsageFlags work = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!MakeImage(width, height, host_.format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, sampler_clamp_, false, frost->grab) ||
        !MakeImage(quarter_w, quarter_h, host_.format, work, sampler_clamp_, true, frost->a) ||
        !MakeImage(eighth_w, eighth_h, host_.format, work | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, sampler_clamp_, true, frost->b) ||
        !MakeImage(eighth_w, eighth_h, host_.format, work, sampler_clamp_, true, frost->c)) {
        ++stats_.failures;
        FreeFrost(frost);
        return false;
    }
    // The read-back copy. Without it the frosted glass still draws; only the colours stay as designed.
    const int family = FormatFamily(host_.format);
    if (family) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = static_cast<VkDeviceSize>(eighth_w) * eighth_h * BytesPerPixel(family);
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkMemoryRequirements need{};
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        void* mapped = nullptr;
        bool ok = vk.CreateBuffer(vk.device, &info, nullptr, &frost->readback) == VK_SUCCESS;
        if (ok) {
            vk.GetBufferMemoryRequirements(vk.device, frost->readback, &need);
            alloc.allocationSize = need.size;
            alloc.memoryTypeIndex = vk.MemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            ok = alloc.memoryTypeIndex != ~0u && vk.AllocateMemory(vk.device, &alloc, nullptr, &frost->readback_memory) == VK_SUCCESS &&
                 vk.BindBufferMemory(vk.device, frost->readback, frost->readback_memory, 0) == VK_SUCCESS &&
                 vk.MapMemory(vk.device, frost->readback_memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS;
        }
        if (ok) frost->readback_mapped = static_cast<uint8_t*>(mapped);
        else {
            if (frost->readback) vk.DestroyBuffer(vk.device, frost->readback, nullptr);
            if (frost->readback_memory) vk.FreeMemory(vk.device, frost->readback_memory, nullptr);
            frost->readback = VK_NULL_HANDLE;
            frost->readback_memory = VK_NULL_HANDLE;
        }
    }
    frost_ = frost;
    return true;
}

// The leading colour of the game's picture: a mean of hue weighted by how colourful each pixel is.
// A grey picture gives no leading colour and the menu keeps its own.
void Renderer::ReadGameHue(Frost& frost)
{
    if (!frost.readback_mapped) return;
    const int family = FormatFamily(frost.format);
    const size_t pitch = static_cast<size_t>(frost.b.w) * BytesPerPixel(family);
    double sum_x = 0, sum_y = 0, count = 0;
    for (uint32_t y = 0; y < frost.b.h; y += 2) {
        const uint8_t* row = frost.readback_mapped + static_cast<size_t>(y) * pitch;
        for (uint32_t x = 0; x < frost.b.w; x += 2) {
            float r, g, b;
            if (family == 1 || family == 2) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4;
                r = p[family == 1 ? 0 : 2] / 255.0f; g = p[1] / 255.0f; b = p[family == 1 ? 2 : 0] / 255.0f;
            } else if (family == 3 || family == 5) {
                uint32_t v;
                std::memcpy(&v, row + static_cast<size_t>(x) * 4, 4);
                const float low = (v & 1023u) / 1023.0f, high = ((v >> 20) & 1023u) / 1023.0f;
                r = family == 3 ? low : high; g = ((v >> 10) & 1023u) / 1023.0f; b = family == 3 ? high : low;
            } else {
                uint16_t v[3];
                std::memcpy(v, row + static_cast<size_t>(x) * 8, 6);
                r = (std::min)(1.0f, (std::max)(0.0f, HalfToFloat(v[0]))); g = (std::min)(1.0f, (std::max)(0.0f, HalfToFloat(v[1]))); b = (std::min)(1.0f, (std::max)(0.0f, HalfToFloat(v[2])));
            }
            const float mx = (std::max)(r, (std::max)(g, b)), mn = (std::min)(r, (std::min)(g, b)), chroma = mx - mn;
            count += 1;
            if (chroma < 0.02f) continue;
            float hue = mx == r ? (g - b) / chroma : (mx == g ? 2.0f + (b - r) / chroma : 4.0f + (r - g) / chroma);
            hue *= 1.0471976f; // 60 degrees in radians
            sum_x += chroma * std::cos(hue);
            sum_y += chroma * std::sin(hue);
        }
    }
    if (count < 1) return;
    const double strength = std::sqrt(sum_x * sum_x + sum_y * sum_y) / count;
    hue_known_ = true;
    if (strength < 0.025) { // a grey picture
        hue_amount_target_ = 0;
        stats_.tint = false;
        return;
    }
    float hue = static_cast<float>(std::atan2(sum_y, sum_x) * 57.29577951);
    if (hue < 0) hue += 360.0f;
    stats_.game_hue = hue;
    stats_.tint = true;
    hue_target_ = hue;
    hue_amount_target_ = 1.0f;
}

// Copies the game's picture, shrinks it to an eighth and blurs it there (three rounds), outside
// any pass. False: nothing was recorded and frost elements draw nothing.
bool Renderer::BlurBackdrop(VkImage backdrop)
{
    if (!pipe_frost_ || !backdrop) { stats_.frost_why = !pipe_frost_ ? "not available on this screen format" : "the game's picture cannot be copied here"; return false; }
    uint64_t constants_at = 0;
    if (!EnsureFrost(target_w_, target_h_) || !Allocate(8 * 256, 256, constants_at)) { stats_.frost_why = "its pictures could not be made"; return false; }
    const Api& vk = *vk_;
    Frost& f = *frost_;
    LayoutChange(vk, cb_, backdrop, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    LayoutChange(vk, cb_, f.grab.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {target_w_, target_h_, 1};
    vk.CmdCopyImage(cb_, backdrop, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.grab.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    LayoutChange(vk, cb_, f.grab.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    LayoutChange(vk, cb_, backdrop, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    int pass_index = 0;
    const auto pass = [&](VkPipeline pipeline, const Image& read, const Image& write, float step_x, float step_y) {
        PostConstants constants{};
        constants.texel[0] = 1.0f / static_cast<float>(read.w);
        constants.texel[1] = 1.0f / static_cast<float>(read.h);
        constants.step[0] = step_x;
        constants.step[1] = step_y;
        const uint64_t at = constants_at + static_cast<uint64_t>(pass_index++) * 256;
        std::memcpy(slot_->now.mapped + at, &constants, sizeof constants);
        VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        begin.renderPass = pass_frost_;
        begin.framebuffer = write.framebuffer;
        begin.renderArea = {{0, 0}, {write.w, write.h}};
        vk.CmdBeginRenderPass(cb_, &begin, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport viewport{0, 0, static_cast<float>(write.w), static_cast<float>(write.h), 0, 1};
        vk.CmdSetViewport(cb_, 0, 1, &viewport);
        vk.CmdSetScissor(cb_, 0, 1, &begin.renderArea);
        vk.CmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const VkDescriptorSet sets[2] = {read.set, slot_->now.set};
        const uint32_t offset = static_cast<uint32_t>(at);
        vk.CmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 2, sets, 1, &offset);
        vk.CmdDraw(cb_, 3, 1, 0, 0);
        vk.CmdEndRenderPass(cb_);
        ++stats_.draws;
    };
    pass(pipe_down_, f.grab, f.a, 1.0f, 1.0f);
    pass(pipe_down_, f.a, f.b, 0.5f, 0.5f);
    for (int round = 0; round < 3; ++round) {
        pass(pipe_blur_, f.b, f.c, 1.0f, 0.0f);
        pass(pipe_blur_, f.c, f.b, 0.0f, 1.0f);
    }
    // The colour read-back: take the copy made when this frame slot was last used (that draw has
    // finished: the slot was handed back), then make a new one about three times a second.
    if (f.readback) {
        if (f.pending_slot == static_cast<int>(slot_index_)) {
            ReadGameHue(f);
            f.pending_slot = -1;
        }
        if (f.pending_slot < 0 && (hue_first_ || frames_ % 20 == 0)) {
            LayoutChange(vk, cb_, f.b.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {f.b.w, f.b.h, 1};
            vk.CmdCopyImageToBuffer(cb_, f.b.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.readback, 1, &region);
            LayoutChange(vk, cb_, f.b.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            f.pending_slot = static_cast<int>(slot_index_);
        }
    }
    bound_pipe_ = VK_NULL_HANDLE;
    stats_.frost = true;
    stats_.frost_w = f.b.w;
    stats_.frost_h = f.b.h;
    stats_.frost_why = "";
    return true;
}

bool Renderer::GrowSlot(Slot& slot, uint64_t at_least)
{
    const Api& vk = *vk_;
    uint64_t capacity = slot.now.capacity ? slot.now.capacity * 2 : kFirstSlotBytes;
    while (capacity < at_least) capacity *= 2;
    FrameBuffer made;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = capacity;
    info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    void* mapped = nullptr;
    VkMemoryRequirements need{};
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sets.descriptorPool = pool_;
    sets.descriptorSetCount = 1;
    sets.pSetLayouts = &dsl_constants_;
    bool ok = vk.CreateBuffer(vk.device, &info, nullptr, &made.buffer) == VK_SUCCESS;
    if (ok) {
        vk.GetBufferMemoryRequirements(vk.device, made.buffer, &need);
        alloc.allocationSize = need.size;
        alloc.memoryTypeIndex = vk.MemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        ok = alloc.memoryTypeIndex != ~0u && vk.AllocateMemory(vk.device, &alloc, nullptr, &made.memory) == VK_SUCCESS &&
             vk.BindBufferMemory(vk.device, made.buffer, made.memory, 0) == VK_SUCCESS &&
             vk.MapMemory(vk.device, made.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS &&
             vk.AllocateDescriptorSets(vk.device, &sets, &made.set) == VK_SUCCESS;
    }
    if (!ok) {
        made.set = VK_NULL_HANDLE; // not allocated, or the pool call failed
        FreeFrameBuffer(made);
        return false;
    }
    const VkDescriptorBufferInfo range{made.buffer, 0, kConstantsRange};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = made.set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    write.pBufferInfo = &range;
    vk.UpdateDescriptorSets(vk.device, 1, &write, 0, nullptr);
    made.mapped = static_cast<uint8_t*>(mapped);
    made.capacity = capacity;
    if (slot.now.buffer) slot.outgrown.push_back(slot.now); // this frame's earlier draws still read it
    slot.now = made;
    slot.used = 0;
    return true;
}

bool Renderer::Allocate(uint64_t bytes, uint64_t align, uint64_t& offset)
{
    if (!slot_) return false;
    bytes += kConstantsRange; // the constants descriptor may read this far past any offset
    uint64_t at = (slot_->used + align - 1) / align * align;
    if (!slot_->now.buffer || at + bytes > slot_->now.capacity) {
        if (!GrowSlot(*slot_, bytes)) return false;
        at = 0;
    }
    offset = at;
    slot_->used = at + bytes - kConstantsRange;
    stats_.upload_bytes += static_cast<uint32_t>(bytes - kConstantsRange);
    return true;
}

void Renderer::BeginTargetPass()
{
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = pass_target_;
    begin.framebuffer = framebuffer_;
    begin.renderArea = {{0, 0}, {target_w_, target_h_}};
    vk_->CmdBeginRenderPass(cb_, &begin, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport{0, 0, static_cast<float>(target_w_), static_cast<float>(target_h_), 0, 1};
    vk_->CmdSetViewport(cb_, 0, 1, &viewport);
}

bool Renderer::Begin(VkCommandBuffer cb, uint32_t slot, float layout_w, float layout_h, uint32_t target_w, uint32_t target_h, VkFramebuffer framebuffer,
                     VkImage backdrop)
{
    if (!ready_ || !cb || !framebuffer || slot >= slots_.size() || layout_w <= 0 || layout_h <= 0 || !target_w || !target_h) return false;
    cb_ = cb;
    slot_ = &slots_[slot];
    slot_index_ = slot;
    framebuffer_ = framebuffer;
    ++frames_;
    slot_->used = 0;
    for (FrameBuffer& b : slot_->outgrown) FreeFrameBuffer(b); // the draw that used them has finished: that is why this slot was handed back
    slot_->outgrown.clear();
    layout_w_ = layout_w;
    layout_h_ = layout_h;
    target_w_ = target_w;
    target_h_ = target_h;
    stats_.draws = stats_.triangles = stats_.upload_bytes = 0;
    // Layout units to clip space; Vulkan's clip space has y down already. Depth is set in the shader.
    std::memset(projection_, 0, sizeof projection_);
    projection_[0] = 2.0f / layout_w;
    projection_[5] = 2.0f / layout_h;
    projection_[10] = 1.0f / 20000.0f;
    projection_[12] = -1.0f;
    projection_[13] = -1.0f;
    projection_[14] = 0.5f;
    projection_[15] = 1.0f;
    std::memcpy(transform_, projection_, sizeof transform_);
    scissor_on_ = false;
    bound_pipe_ = VK_NULL_HANDLE;
    stats_.frost = false;
    stats_.frost_w = stats_.frost_h = 0;
    stats_.frost_why = "switched off";
    stats_.screen = screen_;
    stats_.screen_white = screen_ == 1 || screen_ == 2 ? screen_white_ : 0;
    frost_ready_ = backdrop && BlurBackdrop(backdrop);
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
    BeginTargetPass();
    ApplyScissor();
    return true;
}

void Renderer::End()
{
    if (cb_) vk_->CmdEndRenderPass(cb_);
    cb_ = VK_NULL_HANDLE;
    slot_ = nullptr;
}

void Renderer::CollectUploads(bool stopping)
{
    if (!vk_) return;
    const Api& vk = *vk_;
    for (auto it = uploads_.begin(); it != uploads_.end();) {
        const auto r = stopping ? vk.WaitForFences(vk.device, 1, &it->fence, VK_TRUE, UINT64_MAX) : vk.GetFenceStatus(vk.device, it->fence);
        if (r != VK_SUCCESS && r != VK_ERROR_DEVICE_LOST) { ++it; continue; }
        vk.FreeCommandBuffers(vk.device, upload_pool_, 1, &it->cmd);
        vk.DestroyFence(vk.device, it->fence, nullptr);
        vk.DestroyBuffer(vk.device, it->buffer, nullptr);
        vk.FreeMemory(vk.device, it->memory, nullptr);
        it = uploads_.erase(it);
    }
}

void Renderer::Collect(bool all_draws_complete)
{
    CollectUploads(false);
    if (all_draws_complete && uploads_.empty()) {
        for (Texture* t : released_) FreeTexture(t);
        released_.clear();
        for (Frost* f : frost_released_) FreeFrost(f);
        frost_released_.clear();
    }
    stats_.waiting = static_cast<uint32_t>(released_.size());
}

void Renderer::ApplyScissor()
{
    if (!cb_) return;
    int32_t left = 0, top = 0, right = static_cast<int32_t>(target_w_), bottom = static_cast<int32_t>(target_h_);
    if (scissor_on_) {
        const float sx = static_cast<float>(target_w_) / layout_w_, sy = static_cast<float>(target_h_) / layout_h_;
        left = (std::max)(0, static_cast<int32_t>(static_cast<float>(scissor_.Left()) * sx));
        top = (std::max)(0, static_cast<int32_t>(static_cast<float>(scissor_.Top()) * sy));
        right = (std::min)(right, static_cast<int32_t>(static_cast<float>(scissor_.Right()) * sx + 0.999f));
        bottom = (std::min)(bottom, static_cast<int32_t>(static_cast<float>(scissor_.Bottom()) * sy + 0.999f));
        if (right < left) right = left;
        if (bottom < top) bottom = top;
    }
    const VkRect2D rect{{left, top}, {static_cast<uint32_t>(right - left), static_cast<uint32_t>(bottom - top)}};
    vk_->CmdSetScissor(cb_, 0, 1, &rect);
}

bool Renderer::Draw(const Geometry& geometry, Rml::Vector2f translation, const Texture* texture, const Gradient* gradient)
{
    if (!cb_ || geometry.indices.empty() || geometry.vertices.empty()) return false;
    const bool frost = gradient && gradient->constants.func == kFrostFunc;
    if (frost && !(frost_ready_ && frost_)) return true; // no blurred picture this frame: the glass over it is drawn plain
    const Api& vk = *vk_;
    const uint64_t vertex_bytes = geometry.vertices.size() * sizeof(Rml::Vertex);
    const uint64_t index_bytes = geometry.indices.size() * sizeof(int);
    // One allocation for the whole draw, so growing the buffer can never split a draw across two buffers.
    const uint64_t gradient_bytes = gradient ? 512 : 0;
    uint64_t at = 0;
    if (!Allocate(vertex_bytes + index_bytes + gradient_bytes + 256, 256, at)) {
        ++stats_.failures;
        return false;
    }
    uint8_t* mapped = slot_->now.mapped;
    uint64_t cursor = at;
    const uint64_t gradient_at = cursor;
    if (frost) {
        PostConstants post{};
        post.texel[0] = 1.0f / static_cast<float>(target_w_);
        post.texel[1] = 1.0f / static_cast<float>(target_h_);
        std::memcpy(mapped + cursor, &post, sizeof post);
        cursor += gradient_bytes;
    } else if (gradient) {
        std::memcpy(mapped + cursor, &gradient->constants, sizeof(GradientConstants));
        cursor += gradient_bytes;
    }
    const uint64_t vertex_at = cursor;
    std::memcpy(mapped + cursor, geometry.vertices.data(), vertex_bytes);
    cursor += (vertex_bytes + 3) / 4 * 4;
    const uint64_t index_at = cursor;
    std::memcpy(mapped + cursor, geometry.indices.data(), index_bytes);

    const VkPipeline pipeline = frost ? pipe_frost_ : gradient ? pipe_gradient_ : pipe_texture_;
    if (pipeline != bound_pipe_) {
        vk.CmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        bound_pipe_ = pipeline;
    }
    DrawConstants constants{};
    std::memcpy(constants.transform, transform_, sizeof constants.transform);
    constants.translate[0] = translation.x;
    constants.translate[1] = translation.y;
    constants.tint[0] = hue_turn_;
    constants.tint[1] = static_cast<float>(screen_);
    constants.tint[2] = hue_amount_;
    constants.tint[3] = screen_white_;
    vk.CmdPushConstants(cb_, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof constants, &constants);
    const Texture* bound = texture ? texture : white_;
    const VkDescriptorSet sets[2] = {frost ? frost_->b.set : bound->image.set, slot_->now.set};
    const uint32_t offset = static_cast<uint32_t>(gradient_at);
    vk.CmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 2, sets, 1, &offset);
    const VkDeviceSize vertex_offset = vertex_at;
    vk.CmdBindVertexBuffers(cb_, 0, 1, &slot_->now.buffer, &vertex_offset);
    vk.CmdBindIndexBuffer(cb_, slot_->now.buffer, index_at, VK_INDEX_TYPE_UINT32);
    vk.CmdDrawIndexed(cb_, static_cast<uint32_t>(geometry.indices.size()), 1, 0, 0, 0);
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
    na::glass::AddSmoothEdge(geometry->vertices, geometry->indices, pixel);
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
    if (!vk_ || !rgba || width <= 0 || height <= 0) return nullptr;
    const Api& vk = *vk_;
    auto texture = new Texture;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    VkCommandBuffer upload{};
    VkFence fence{};
    const auto done = [&](bool ok) -> Texture* {
        if (upload) vk.FreeCommandBuffers(vk.device, upload_pool_, 1, &upload);
        if (fence) vk.DestroyFence(vk.device, fence, nullptr);
        if (staging) vk.DestroyBuffer(vk.device, staging, nullptr);
        if (staging_memory) vk.FreeMemory(vk.device, staging_memory, nullptr);
        if (ok) return texture;
        ++stats_.failures;
        FreeImage(texture->image);
        delete texture;
        return nullptr;
    };
    const uint32_t w = static_cast<uint32_t>(width), h = static_cast<uint32_t>(height);
    if (!MakeImage(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, sampler_wrap_, false, texture->image))
        return done(false);
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vk.CreateBuffer(vk.device, &info, nullptr, &staging) != VK_SUCCESS) return done(false);
    VkMemoryRequirements need{};
    vk.GetBufferMemoryRequirements(vk.device, staging, &need);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = need.size;
    alloc.memoryTypeIndex = vk.MemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    if (alloc.memoryTypeIndex == ~0u || vk.AllocateMemory(vk.device, &alloc, nullptr, &staging_memory) != VK_SUCCESS ||
        vk.BindBufferMemory(vk.device, staging, staging_memory, 0) != VK_SUCCESS ||
        vk.MapMemory(vk.device, staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
        return done(false);
    std::memcpy(mapped, rgba, static_cast<size_t>(bytes));
    vk.UnmapMemory(vk.device, staging_memory);

    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkCommandBufferAllocateInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commands.commandPool = upload_pool_; commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; commands.commandBufferCount = 1;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.AllocateCommandBuffers(vk.device, &commands, &upload) != VK_SUCCESS ||
        vk.set_loader_data(vk.device, upload) != VK_SUCCESS || vk.CreateFence(vk.device, &fi, nullptr, &fence) != VK_SUCCESS ||
        vk.BeginCommandBuffer(upload, &begin) != VK_SUCCESS) return done(false);
    LayoutChange(vk, upload, texture->image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vk.CmdCopyBufferToImage(upload, staging, texture->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    LayoutChange(vk, upload, texture->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (vk.EndCommandBuffer(upload) != VK_SUCCESS) return done(false);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &upload;
    // The subsequent menu draw is submitted to this same queue. Its shader-read barrier
    // orders texture use. Staging storage belongs to the upload until its fence signals.
    if (vk.QueueSubmit(host_.queue, 1, &submit, fence) != VK_SUCCESS) return done(false);
    uploads_.push_back({upload, fence, staging, staging_memory});
    ++stats_.textures;
    ++stats_.texture_uploads;
    return texture;
}

void Renderer::FreeTexture(Texture* texture)
{
    if (!texture) return;
    FreeImage(texture->image);
    if (stats_.textures) --stats_.textures;
    delete texture;
}

Rml::TextureHandle Renderer::LoadTexture(Rml::Vector2i& texture_dimensions, const Rml::String& source)
{
    std::vector<uint8_t> rgba;
    int width = 0, height = 0;
    if (!na::glass::GenerateImage(source.c_str(), rgba, width, height)) {
        char name[96]; // copied out: one GCC version reads a null string into a "%s" given c_str() here
        name[source.copy(name, sizeof name - 1)] = 0;
        Rml::Log::Message(Rml::Log::LT_WARNING, "The menu asked for a picture this build does not make: '%s'.", name);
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

} // namespace na::vkmenu
