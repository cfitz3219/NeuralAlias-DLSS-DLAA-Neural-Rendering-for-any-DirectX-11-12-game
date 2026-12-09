// A small Vulkan "game" under the real NeuralAlias layer (software Vulkan
// driver on CI: Mesa lavapipe), in the shape of a real one:
//   shadow pass (512x512 depth, its own camera) -> scene pass A (RGBA16F colour
//   + D32 depth, camera block with ViewProjection at byte 64 and its inverse at
//   192, per-object block with dynamic offsets) -> a mid-scene copy of the
//   colour (refraction) -> scene pass B -> the tonemap read (barrier + copy)
//   -> HUD on the swap chain -> present.
// The layer runs with copy_test=2 (red and blue swapped instead of DLSS), so the
// test can see exactly which read got the processed picture.
//
//   vk_layer_test <layer manifest dir> <work dir> plain|jitter|motion
// (motion: copy_test=3 shows the camera motion vectors, checked against the truth;
//  flip: the same, with a D3D-style projection and a negative viewport height;
//  dynamic: Vulkan 1.3 dynamic rendering, half the scene from a secondary command buffer)
// Exit 77 = skipped (no Vulkan device / no headless surface).
#include "host_vk/vk_layer.hpp"

#if defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include <vulkan/vulkan.h>

#include <cstdint>
#include "game_frag_spv.h"
#include "game_vert_spv.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include "sharpen_reference.hpp"
#else
#include <dlfcn.h>
#endif

#if !defined(_MSC_VER)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace {

int g_failed = 0;
std::atomic<unsigned> g_validation_errors{0};
VkDebugUtilsMessengerEXT g_messenger = VK_NULL_HANDLE;
VKAPI_ATTR VkBool32 VKAPI_CALL ValidationError(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT,
                                                const VkDebugUtilsMessengerCallbackDataEXT* message, void*) {
    ++g_validation_errors;
    std::fprintf(stderr,"Khronos error: %s\n",message->pMessage);
    return VK_FALSE;
}
void expect(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    std::fflush(stdout);
    if (!ok) ++g_failed;
}
#define VKCHECK(x)                                                                         \
    do {                                                                                   \
        const VkResult r_ = (x);                                                           \
        if (r_ != VK_SUCCESS) {                                                            \
            std::printf("FAIL %s -> %d (line %d)\n", #x, static_cast<int>(r_), __LINE__); \
            std::exit(1);                                                                  \
        }                                                                                  \
    } while (0)

void SetEnv(const char* k, const std::string& v)
{
#if defined(_WIN32)
    _putenv_s(k, v.c_str());
#else
    setenv(k, v.c_str(), 1);
#endif
}

using Mat = std::array<double, 16>; // row-major storage, column-vector algebra
Mat Mul(const Mat& a, const Mat& b)
{
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
    return r;
}
bool Invert(const Mat& m, Mat& out)
{
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1 : 0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12) return false;
        for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[p][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j) a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = a[r][c];
                for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
            }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[i * 4 + j] = a[i][j + 4];
    return true;
}
// Vulkan clip space (+Y down, depth 0..1), camera at (cx, cy, cz) looking down +Z.
// `flip`: D3D-style clip space (+Y up), drawn with a negative viewport height,
// as many ported engines do.
bool g_flip = false;
// `dynamic`: Vulkan 1.3 dynamic rendering (no render passes), and the second
// half of the scene drawn from a secondary command buffer.
bool g_dynamic = false;
bool g_texture = false; // the scene's draws show the test texture, so the LOD it is sampled at can be read (LOD Bias test)
bool g_measure = false; // the scene's draws write how far each pixel was moved (jitter test)
// "cuts": the frame is recorded over several command buffers whose cut points, pass counts and
// number of mid-scene reads change from frame to frame (as a job-system engine does).
bool g_cuts = false;
bool g_present_scene = false, g_hdr = false, g_parity = false;
bool g_sky = false;  // the shown picture is the evening sky of the DX menu's reference pictures
bool g_squares = false; // the menu test's scene is laid in squares (edges for the sharpening check)
bool g_menu = false; // the Home menu test: the shown picture is a warm colour, so the menu's colours have something to follow
Mat ViewProj(double cx, double cy, double cz, double aspect)
{
    const double fy = 1.0 / std::tan(0.5), fx = fy / aspect, n = 0.1, f = 1000.0;
    const Mat P{fx, 0, 0, 0, 0, g_flip ? fy : -fy, 0, 0, 0, 0, f / (f - n), -n * f / (f - n), 0, 0, 1, 0};
    const Mat V{1, 0, 0, -cx, 0, 1, 0, -cy, 0, 0, 1, -cz, 0, 0, 0, 1};
    return Mul(P, V);
}
void StoreColumnMajor(uint8_t* dst, const Mat& m)
{
    float f[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) f[c * 4 + r] = static_cast<float>(m[r * 4 + c]);
    std::memcpy(dst, f, 64);
}

struct Vk {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkPhysicalDeviceMemoryProperties mem{};
    VkSurfaceKHR surface = VK_NULL_HANDLE;
#if defined(_WIN32)
    HWND window = nullptr;
#endif
};

uint32_t MemType(const Vk& v, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < v.mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (v.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    std::printf("FAIL no memory type\n");
    std::exit(1);
}

struct Img { VkImage image = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
Img MakeImage(const Vk& v, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    Img i;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    VKCHECK(vkCreateImage(v.dev, &ci, nullptr, &i.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(v.dev, i.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemType(v, req.memoryTypeBits, 0);
    VKCHECK(vkAllocateMemory(v.dev, &ai, nullptr, &i.mem));
    VKCHECK(vkBindImageMemory(v.dev, i.image, i.mem, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = i.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {aspect, 0, 1, 0, 1};
    VKCHECK(vkCreateImageView(v.dev, &vi, nullptr, &i.view));
    return i;
}
void FreeImage(const Vk& v, Img& i)
{
    vkDestroyImageView(v.dev, i.view, nullptr);
    vkDestroyImage(v.dev, i.image, nullptr);
    vkFreeMemory(v.dev, i.mem, nullptr);
    i = Img{};
}

struct Buf { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; uint8_t* ptr = nullptr; };
Buf MakeBuffer(const Vk& v, VkDeviceSize size, VkBufferUsageFlags usage)
{
    Buf b;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    VKCHECK(vkCreateBuffer(v.dev, &ci, nullptr, &b.buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(v.dev, b.buf, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemType(v, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKCHECK(vkAllocateMemory(v.dev, &ai, nullptr, &b.mem));
    VKCHECK(vkBindBufferMemory(v.dev, b.buf, b.mem, 0));
    void* p = nullptr;
    VKCHECK(vkMapMemory(v.dev, b.mem, 0, VK_WHOLE_SIZE, 0, &p));
    b.ptr = static_cast<uint8_t*>(p);
    return b;
}

void ImageBarrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

float Half(uint16_t h)
{
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? INFINITY : std::ldexp(float(m | 1024), int(e) - 25);
    return s ? -v : v;
}

// ---------------------------------------------------------------- the game
struct Game {
    Vk v;
    uint32_t w = 320, h = 180;
    VkSwapchainKHR swap = VK_NULL_HANDLE;
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    VkColorSpaceKHR swap_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkFormat swap_format = VK_FORMAT_B8G8R8A8_UNORM;
    Img color, depth, shadow;
    Buf cam, shadow_cam, obj, refr_rb, tone_rb, refr2_rb;
    VkRenderPass rp_clear = VK_NULL_HANDLE, rp_load = VK_NULL_HANDLE, rp_shadow = VK_NULL_HANDLE, rp_hud = VK_NULL_HANDLE;
    VkFramebuffer fb_scene = VK_NULL_HANDLE, fb_shadow = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> fb_hud;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe_scene = VK_NULL_HANDLE, pipe_shadow = VK_NULL_HANDLE, pipe_hud = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set_main = VK_NULL_HANDLE, set_shadow = VK_NULL_HANDLE;
    // The test texture (mip level N holds N/8) with a texture sampler, in two sets of their own layout: one
    // written once at the start, one written again every frame through an update template.
    VkDescriptorSetLayout tex_dsl = VK_NULL_HANDLE;
    VkDescriptorSet set_tex_once = VK_NULL_HANDLE, set_tex_fresh = VK_NULL_HANDLE, set_tex = VK_NULL_HANDLE;
    VkDescriptorUpdateTemplate tex_template = VK_NULL_HANDLE;
    VkSampler tex_sampler = VK_NULL_HANDLE;
    VkDeviceMemory texture_memory = VK_NULL_HANDLE;
    VkImage tex_image = VK_NULL_HANDLE;
    VkImageView tex_view = VK_NULL_HANDLE;
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE, sec = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> lists;  // cuts: this frame's command buffers, in GPU order (cb = the one being filled)
    std::vector<VkCommandBuffer> spare;  // cuts: command buffers to take the next one from
    uint32_t cut_bits = 0;
    VkCommandBuffer rec = VK_NULL_HANDLE; // the one being recorded
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquire = VK_NULL_HANDLE;
    std::vector<VkSemaphore> done;
    uint64_t frame = 0;
    Mat last_vp{}, prev_vp{};
    std::vector<uint8_t> cam_written; // what the game wrote this frame (before the layer)
};

constexpr uint32_t kObjects = 40;

VkRenderPass MakePass(VkDevice dev, VkFormat cf, VkFormat df, VkAttachmentLoadOp load, VkImageLayout color_initial, VkImageLayout color_final)
{
    VkAttachmentDescription a[2] = {};
    uint32_t n = 0;
    VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dref{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (cf != VK_FORMAT_UNDEFINED) {
        a[n] = {0, cf, VK_SAMPLE_COUNT_1_BIT, load, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                color_initial, color_final};
        cref.attachment = n++;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &cref;
    }
    if (df != VK_FORMAT_UNDEFINED) {
        a[n] = {0, df, VK_SAMPLE_COUNT_1_BIT, load, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                load == VK_ATTACHMENT_LOAD_OP_LOAD ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        dref.attachment = n++;
        sub.pDepthStencilAttachment = &dref;
    }
    VkSubpassDependency dep{VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0};
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = n;
    ci.pAttachments = a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sub;
    ci.dependencyCount = 1;
    ci.pDependencies = &dep;
    VkRenderPass rp;
    VKCHECK(vkCreateRenderPass(dev, &ci, nullptr, &rp));
    return rp;
}

VkPipeline MakePipeline(Game& g, VkRenderPass rp, bool depth, bool color, VkFormat cf = VK_FORMAT_UNDEFINED, VkFormat df = VK_FORMAT_UNDEFINED)
{
    VkShaderModule vs, fs;
    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = sizeof(kGameVertSpv);
    sm.pCode = kGameVertSpv;
    VKCHECK(vkCreateShaderModule(g.v.dev, &sm, nullptr, &vs));
    sm.codeSize = sizeof(kGameFragSpv);
    sm.pCode = kGameFragSpv;
    VKCHECK(vkCreateShaderModule(g.v.dev, &sm, nullptr, &fs));
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = ds.depthWriteEnable = depth;
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = color ? 1 : 0;
    cbs.pAttachments = &cba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = color ? 2u : 1u;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cbs;
    ci.pDynamicState = &dy;
    ci.layout = g.pl;
    ci.renderPass = rp;
    VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    if (!rp) { // dynamic rendering
        pr.colorAttachmentCount = cf != VK_FORMAT_UNDEFINED ? 1 : 0;
        pr.pColorAttachmentFormats = &cf;
        pr.depthAttachmentFormat = df;
        ci.pNext = &pr;
    }
    VkPipeline p;
    VKCHECK(vkCreateGraphicsPipelines(g.v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
    vkDestroyShaderModule(g.v.dev, vs, nullptr);
    vkDestroyShaderModule(g.v.dev, fs, nullptr);
    return p;
}

void MakeSized(Game& g)
{
    // The game asks for no copy or sampling access: the layer adds what DLSS needs.
    g.color = MakeImage(g.v, g.w, g.h, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    g.depth = MakeImage(g.v, g.w, g.h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (g_parity ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), VK_IMAGE_ASPECT_DEPTH_BIT);
    g.refr_rb = MakeBuffer(g.v, VkDeviceSize(g.w) * g.h * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    g.tone_rb = MakeBuffer(g.v, VkDeviceSize(g.w) * g.h * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    g.refr2_rb = MakeBuffer(g.v, VkDeviceSize(g.w) * g.h * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkImageView att[2] = {g.color.view, g.depth.view};
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = g.rp_clear;
    fi.attachmentCount = 2;
    fi.pAttachments = att;
    fi.width = g.w;
    fi.height = g.h;
    fi.layers = 1;
    VKCHECK(vkCreateFramebuffer(g.v.dev, &fi, nullptr, &g.fb_scene));

    VkSurfaceCapabilitiesKHR caps;
#if defined(_WIN32)
    SetWindowPos(g.v.window, nullptr, 0, 0, g.w, g.h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
    VKCHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.v.phys, g.v.surface, &caps));
    VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sc.surface = g.v.surface;
    sc.minImageCount = std::max(2u, caps.minImageCount);
    sc.imageFormat = g.swap_format;
    sc.imageColorSpace = g.swap_space;
    sc.imageExtent = {g.w, g.h};
    sc.imageArrayLayers = 1;
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (g_present_scene ? VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    sc.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sc.oldSwapchain = g.swap;
    VkSwapchainKHR ns;
    VKCHECK(vkCreateSwapchainKHR(g.v.dev, &sc, nullptr, &ns));
    if (g.swap) vkDestroySwapchainKHR(g.v.dev, g.swap, nullptr);
    g.swap = ns;
    uint32_t n = 0;
    vkGetSwapchainImagesKHR(g.v.dev, g.swap, &n, nullptr);
    g.swap_images.resize(n);
    vkGetSwapchainImagesKHR(g.v.dev, g.swap, &n, g.swap_images.data());
    for (VkImage im : g.swap_images) {
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore done{};
        VKCHECK(vkCreateSemaphore(g.v.dev, &sci, nullptr, &done));
        g.done.push_back(done);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = g.swap_format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        VKCHECK(vkCreateImageView(g.v.dev, &vi, nullptr, &view));
        g.swap_views.push_back(view);
        VkFramebufferCreateInfo hf{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        hf.renderPass = g.rp_hud;
        hf.attachmentCount = 1;
        hf.pAttachments = &view;
        hf.width = g.w;
        hf.height = g.h;
        hf.layers = 1;
        VkFramebuffer fb;
        VKCHECK(vkCreateFramebuffer(g.v.dev, &hf, nullptr, &fb));
        g.fb_hud.push_back(fb);
    }
}

void FreeSized(Game& g)
{
    vkDeviceWaitIdle(g.v.dev);
    for (VkFramebuffer f : g.fb_hud) vkDestroyFramebuffer(g.v.dev, f, nullptr);
    for (VkImageView v : g.swap_views) vkDestroyImageView(g.v.dev, v, nullptr);
    for (VkSemaphore done : g.done) vkDestroySemaphore(g.v.dev, done, nullptr);
    g.done.clear();
    g.fb_hud.clear();
    g.swap_views.clear();
    vkDestroyFramebuffer(g.v.dev, g.fb_scene, nullptr);
    FreeImage(g.v, g.color);
    FreeImage(g.v, g.depth);
    for (Buf* b : {&g.refr_rb, &g.tone_rb, &g.refr2_rb}) {
        vkDestroyBuffer(g.v.dev, b->buf, nullptr);
        vkFreeMemory(g.v.dev, b->mem, nullptr);
        *b = Buf{};
    }
}

void CloseGame(Game& g)
{
    const auto d = g.v.dev;
    FreeSized(g);
    vkDestroySwapchainKHR(d, g.swap, nullptr);
    vkDestroyCommandPool(d, g.cpool, nullptr);
    vkDestroyFence(d, g.fence, nullptr);
    vkDestroySemaphore(d, g.acquire, nullptr);
    vkDestroyDescriptorPool(d, g.pool, nullptr);
    vkDestroyDescriptorUpdateTemplate(d, g.tex_template, nullptr);
    vkDestroySampler(d, g.tex_sampler, nullptr);
    vkDestroyImageView(d, g.tex_view, nullptr);
    vkDestroyImage(d, g.tex_image, nullptr);
    vkFreeMemory(d, g.texture_memory, nullptr);
    for (auto p : {g.pipe_scene, g.pipe_shadow, g.pipe_hud}) vkDestroyPipeline(d, p, nullptr);
    vkDestroyPipelineLayout(d, g.pl, nullptr);
    for (auto layout : {g.tex_dsl, g.dsl}) vkDestroyDescriptorSetLayout(d, layout, nullptr);
    vkDestroyFramebuffer(d, g.fb_shadow, nullptr);
    for (auto rp : {g.rp_shadow, g.rp_clear, g.rp_load, g.rp_hud}) vkDestroyRenderPass(d, rp, nullptr);
    FreeImage(g.v, g.shadow);
    for (Buf* b : {&g.cam, &g.shadow_cam, &g.obj}) {
        vkDestroyBuffer(d, b->buf, nullptr);
        vkFreeMemory(d, b->mem, nullptr);
    }
    vkDestroyDevice(d, nullptr);
    vkDestroySurfaceKHR(g.v.inst, g.v.surface, nullptr);
    if (g_messenger) {
        reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(g.v.inst,"vkDestroyDebugUtilsMessengerEXT"))(g.v.inst,g_messenger,nullptr);
        g_messenger=VK_NULL_HANDLE;
    }
    vkDestroyInstance(g.v.inst, nullptr);
    if (const auto count=g_validation_errors.load()) { g_failed+=int(count); std::printf("FAIL: %u Khronos validation errors\n",count); }
#if defined(_WIN32)
    DestroyWindow(g.v.window);
#endif
}

// The test texture and its two sets (see Game).
void WriteTexSet(Game& g, VkDescriptorSet set, bool by_template)
{
    const VkDescriptorImageInfo info[2] = {{g.tex_sampler, g.tex_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {g.tex_sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED}};
    if (by_template) {
        vkUpdateDescriptorSetWithTemplate(g.v.dev, set, g.tex_template, info);
        return;
    }
    VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &info[0], nullptr, nullptr},
                                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &info[1], nullptr, nullptr}};
    vkUpdateDescriptorSets(g.v.dev, 2, wr, 0, nullptr);
}
void MakeTexture(Game& g)
{
    constexpr uint32_t kSize = 64, kMips = 7;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {kSize, kSize, 1};
    ci.mipLevels = kMips;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VKCHECK(vkCreateImage(g.v.dev, &ci, nullptr, &g.tex_image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g.v.dev, g.tex_image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemType(g.v, req.memoryTypeBits, 0);
    VkDeviceMemory mem;
    VKCHECK(vkAllocateMemory(g.v.dev, &ai, nullptr, &mem));
    VKCHECK(vkBindImageMemory(g.v.dev, g.tex_image, mem, 0));
    g.texture_memory = mem;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g.tex_image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, kMips, 0, 1};
    VKCHECK(vkCreateImageView(g.v.dev, &vi, nullptr, &g.tex_view));
    Buf up = MakeBuffer(g.v, kSize * kSize * 4 * 2, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::vector<VkBufferImageCopy> regions;
    VkDeviceSize at = 0;
    for (uint32_t m = 0; m < kMips; ++m) {
        const uint32_t side = kSize >> m;
        std::memset(up.ptr + at, static_cast<int>(m * 32), size_t(side) * side * 4); // level m reads back as m * 32 / 255
        VkBufferImageCopy r{};
        r.bufferOffset = at;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1};
        r.imageExtent = {side, side, 1};
        regions.push_back(r);
        at += VkDeviceSize(side) * side * 4;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VKCHECK(vkBeginCommandBuffer(g.cb, &bi));
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g.tex_image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, kMips, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkCmdCopyBufferToImage(g.cb, up.buf, g.tex_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(regions.size()), regions.data());
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VKCHECK(vkEndCommandBuffer(g.cb));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    VKCHECK(vkQueueSubmit(g.v.q, 1, &si, VK_NULL_HANDLE));
    VKCHECK(vkQueueWaitIdle(g.v.q));
    vkDestroyBuffer(g.v.dev, up.buf, nullptr);
    vkFreeMemory(g.v.dev, up.mem, nullptr);
    // A texture sampler as games make them: trilinear, tiling, no bias of its own.
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.maxLod = 16.f;
    VKCHECK(vkCreateSampler(g.v.dev, &sci, nullptr, &g.tex_sampler));
    const VkDescriptorSetLayout two[2] = {g.tex_dsl, g.tex_dsl};
    VkDescriptorSet sets[2];
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = g.pool;
    dai.descriptorSetCount = 2;
    dai.pSetLayouts = two;
    VKCHECK(vkAllocateDescriptorSets(g.v.dev, &dai, sets));
    g.set_tex_once = sets[0];
    g.set_tex_fresh = sets[1];
    const VkDescriptorUpdateTemplateEntry te[2] = {{0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, sizeof(VkDescriptorImageInfo)},
                                                   {1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, sizeof(VkDescriptorImageInfo), sizeof(VkDescriptorImageInfo)}};
    VkDescriptorUpdateTemplateCreateInfo tci{VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO};
    tci.descriptorUpdateEntryCount = 2;
    tci.pDescriptorUpdateEntries = te;
    tci.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
    tci.descriptorSetLayout = g.tex_dsl;
    VKCHECK(vkCreateDescriptorUpdateTemplate(g.v.dev, &tci, nullptr, &g.tex_template));
    WriteTexSet(g, g.set_tex_once, false);
    WriteTexSet(g, g.set_tex_fresh, true);
    g.set_tex = g.set_tex_once;
}

bool Init(Game& g)
{
    // NA_VK_TEST_VALIDATION=1: Khronos validation BELOW our layer, so it checks the commands we add too.
    const char* layers[] = {"VK_LAYER_NEURALALIAS_host", "VK_LAYER_KHRONOS_validation"};
    const char* val = std::getenv("NA_VK_TEST_VALIDATION");
    const uint32_t layer_count = val && *val == '1' ? 2 : 1;
    std::vector<const char*> iext = {VK_KHR_SURFACE_EXTENSION_NAME,
#if defined(_WIN32)
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME};
#else
        VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME};
#endif
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "na-synthetic-vulkan-game";
    app.apiVersion = g_dynamic ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledLayerCount = layer_count;
    ici.ppEnabledLayerNames = layers;
    if (!g_hdr) iext.pop_back();
    VkDebugUtilsMessengerCreateInfoEXT debug{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    if (layer_count==2) {
        SetEnv("VK_LAYER_VALIDATE_SYNC","1");
        debug.messageSeverity=VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        debug.messageType=VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debug.pfnUserCallback=ValidationError;
        iext.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        ici.pNext=&debug;
    }
    ici.enabledExtensionCount = static_cast<uint32_t>(iext.size());
    ici.ppEnabledExtensionNames = iext.data();
    const VkResult r = vkCreateInstance(&ici, nullptr, &g.v.inst);
    if (r != VK_SUCCESS) {
        std::printf("SKIP: no Vulkan instance with the layer and a headless surface (%d)\n", static_cast<int>(r));
        return false;
    }
    if (layer_count==2) {
        auto create=reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(g.v.inst,"vkCreateDebugUtilsMessengerEXT"));
        if (!create || create(g.v.inst,&debug,nullptr,&g_messenger)!=VK_SUCCESS) { ++g_failed; return false; }
    }
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g.v.inst, &n, nullptr);
    if (!n) { std::printf("SKIP: no Vulkan device\n"); return false; }
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(g.v.inst, &n, pds.data());
    g.v.phys = pds[0];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(g.v.phys, &props);
    std::printf("device: %s\n", props.deviceName);
    vkGetPhysicalDeviceMemoryProperties(g.v.phys, &g.v.mem);
#if defined(_WIN32)
    // An unshown window exercises the installed Windows Vulkan driver without a game.
    HINSTANCE instance = GetModuleHandleW(nullptr);
    g.v.window = CreateWindowExW(0, L"STATIC", L"NeuralAlias Vulkan fixture", WS_POPUP,
                                 0, 0, g.w, g.h, nullptr, nullptr, instance, nullptr);
    if (!g.v.window) return false;
    VkWin32SurfaceCreateInfoKHR surface{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    surface.hinstance = instance;
    surface.hwnd = g.v.window;
    VKCHECK(vkCreateWin32SurfaceKHR(g.v.inst, &surface, nullptr, &g.v.surface));
#else
    VkHeadlessSurfaceCreateInfoEXT hs{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    auto create_headless = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(vkGetInstanceProcAddr(g.v.inst, "vkCreateHeadlessSurfaceEXT"));
    if (!create_headless || create_headless(g.v.inst, &hs, nullptr, &g.v.surface) != VK_SUCCESS) { std::printf("SKIP: no headless surface\n"); return false; }
#endif
    if (g_hdr) {
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(g.v.phys, g.v.surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(g.v.phys, g.v.surface, &count, formats.data());
        for (auto f : formats) if (f.format == VK_FORMAT_R16G16B16A16_SFLOAT) { g.swap_format = f.format; g.swap_space = f.colorSpace; break; }
        if (g.swap_format != VK_FORMAT_R16G16B16A16_SFLOAT) { std::puts("SKIP: no 16-bit float presentation surface"); return false; }
    }
    float prio = 1.f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dext;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    if (g_dynamic) {
        if (props.apiVersion < VK_API_VERSION_1_3) { std::printf("SKIP: no Vulkan 1.3 device for dynamic rendering\n"); return false; }
        f13.dynamicRendering = VK_TRUE;
        dci.pNext = &f13;
    }
    VKCHECK(vkCreateDevice(g.v.phys, &dci, nullptr, &g.v.dev));
    vkGetDeviceQueue(g.v.dev, 0, 0, &g.v.q);

    // Passes: shadow (depth only), scene clear, scene load (after the mid-scene copy), HUD.
    g.rp_shadow = MakePass(g.v.dev, VK_FORMAT_UNDEFINED, VK_FORMAT_D32_SFLOAT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED);
    g.rp_clear = MakePass(g.v.dev, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_IMAGE_LAYOUT_UNDEFINED,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    g.rp_load = MakePass(g.v.dev, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT, VK_ATTACHMENT_LOAD_OP_LOAD,
                         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    g.rp_hud = MakePass(g.v.dev, g.swap_format, VK_FORMAT_UNDEFINED, g_present_scene ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, g_present_scene ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
                                         {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 2;
    dl.pBindings = b;
    VKCHECK(vkCreateDescriptorSetLayout(g.v.dev, &dl, nullptr, &g.dsl));
    VkPushConstantRange pc{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo plc{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkDescriptorSetLayoutBinding tb[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                          {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    dl.pBindings = tb;
    VKCHECK(vkCreateDescriptorSetLayout(g.v.dev, &dl, nullptr, &g.tex_dsl));
    const VkDescriptorSetLayout both[2] = {g.dsl, g.tex_dsl};
    plc.setLayoutCount = 2;
    plc.pSetLayouts = both;
    plc.pushConstantRangeCount = 1;
    plc.pPushConstantRanges = &pc;
    VKCHECK(vkCreatePipelineLayout(g.v.dev, &plc, nullptr, &g.pl));
    g.pipe_scene = g_dynamic ? MakePipeline(g, VK_NULL_HANDLE, true, true, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT)
                             : MakePipeline(g, g.rp_clear, true, true);
    g.pipe_shadow = g_dynamic ? MakePipeline(g, VK_NULL_HANDLE, true, false, VK_FORMAT_UNDEFINED, VK_FORMAT_D32_SFLOAT)
                              : MakePipeline(g, g.rp_shadow, true, false);
    g.pipe_hud = MakePipeline(g, g.rp_hud, false, true);

    g.cam = MakeBuffer(g.v, 512, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    g.shadow_cam = MakeBuffer(g.v, 512, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    g.obj = MakeBuffer(g.v, 256 * kObjects, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    for (uint32_t i = 0; i < kObjects; ++i) {
        const float off[4] = {0.f, 0.f, 0.05f * i, 0.f};
        std::memcpy(g.obj.ptr + 256 * i, off, 16);
    }
    VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4},
                                  {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 8;
    pci.poolSizeCount = 4;
    pci.pPoolSizes = ps;
    VKCHECK(vkCreateDescriptorPool(g.v.dev, &pci, nullptr, &g.pool));
    VkDescriptorSetLayout two[2] = {g.dsl, g.dsl};
    VkDescriptorSet sets[2];
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = g.pool;
    dai.descriptorSetCount = 2;
    dai.pSetLayouts = two;
    VKCHECK(vkAllocateDescriptorSets(g.v.dev, &dai, sets));
    g.set_main = sets[0];
    g.set_shadow = sets[1];
    for (int s = 0; s < 2; ++s) {
        VkDescriptorBufferInfo cbi{s == 0 ? g.cam.buf : g.shadow_cam.buf, 0, 512}, obi{g.obj.buf, 0, 16};
        VkWriteDescriptorSet wr[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[s], 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &cbi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[s], 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &obi, nullptr}};
        vkUpdateDescriptorSets(g.v.dev, 2, wr, 0, nullptr);
    }
    g.shadow = MakeImage(g.v, 512, 512, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkFramebufferCreateInfo sf{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    sf.renderPass = g.rp_shadow;
    sf.attachmentCount = 1;
    sf.pAttachments = &g.shadow.view;
    sf.width = sf.height = 512;
    sf.layers = 1;
    VKCHECK(vkCreateFramebuffer(g.v.dev, &sf, nullptr, &g.fb_shadow));

    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VKCHECK(vkCreateCommandPool(g.v.dev, &cpi, nullptr, &g.cpool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g.cpool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VKCHECK(vkAllocateCommandBuffers(g.v.dev, &cai, &g.cb));
    cai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    VKCHECK(vkAllocateCommandBuffers(g.v.dev, &cai, &g.sec));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VKCHECK(vkCreateFence(g.v.dev, &fci, nullptr, &g.fence));
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VKCHECK(vkCreateSemaphore(g.v.dev, &sci, nullptr, &g.acquire));

    MakeSized(g);
    MakeTexture(g);
    return true;
}

void Draws(Game& g, VkDescriptorSet set, uint32_t first, uint32_t count, const float color[4])
{
    const float squares[4] = {color[0], color[1], color[2], 2.f}; // menu test: edges for the sharpening check
    const float measure[4] = {float(g.w), float(g.h), 0.f, 4.f};  // jitter test: each pixel says how far the layer moved it
    const float texture[4] = {float(g.w), float(g.h), 0.f, 5.f};  // LOD Bias test: the test texture
    vkCmdBindDescriptorSets(g.rec, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pl, 1, 1, &g.set_tex, 0, nullptr);
    vkCmdPushConstants(g.rec, g.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, g_texture ? texture : g_measure ? measure : color[3] > 2.5f ? color : g_squares ? squares : color);
    for (uint32_t i = first; i < first + count; ++i) {
        const uint32_t off = 256 * i;
        vkCmdBindDescriptorSets(g.rec, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pl, 0, 1, &set, 1, &off);
        vkCmdDraw(g.rec, 3, 1, 0, 0);
    }
}

void Viewport(Game& g, uint32_t w, uint32_t h)
{
    VkViewport vp{0, 0, float(w), float(h), 0, 1};
    if (g_flip) { vp.y = float(h); vp.height = -float(h); }
    VkRect2D sc{{0, 0}, {w, h}};
    vkCmdSetViewport(g.rec, 0, 1, &vp);
    vkCmdSetScissor(g.rec, 0, 1, &sc);
}

void MidSceneCopy(Game& g, const VkBufferImageCopy& bc)
{
    ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(g.cb, g.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.refr_rb.buf, 1, &bc);
    ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
}

// The same frame with dynamic rendering; scene part B comes from a secondary command buffer.
void DynamicScene(Game& g, const float red[4], const float grey[4])
{
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.clearValue.depthStencil = {1.f, 0};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.layerCount = 1;
    ri.pDepthAttachment = &depth;
    // Shadow.
    ImageBarrier(g.cb, g.shadow.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, 0,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    depth.imageView = g.shadow.view;
    ri.renderArea = {{0, 0}, {512, 512}};
    vkCmdBeginRendering(g.cb, &ri);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_shadow);
    Viewport(g, 512, 512);
    Draws(g, g.set_shadow, 0, 30, grey);
    vkCmdEndRendering(g.cb);
    // Scene A.
    ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    ImageBarrier(g.cb, g.depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, 0,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = g.color.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color = {{0.1f, 0.2f, 0.3f, 1.f}};
    depth.imageView = g.depth.view;
    ri.renderArea = {{0, 0}, {g.w, g.h}};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &color;
    vkCmdBeginRendering(g.cb, &ri);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_scene);
    Viewport(g, g.w, g.h);
    Draws(g, g.set_main, 0, kObjects / 2, red);
    vkCmdEndRendering(g.cb);
    VkBufferImageCopy bc{};
    bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bc.imageExtent = {g.w, g.h, 1};
    MidSceneCopy(g, bc);
    // Scene B, recorded in a secondary command buffer.
    const VkFormat cf = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkCommandBufferInheritanceRenderingInfo ir{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
    ir.colorAttachmentCount = 1;
    ir.pColorAttachmentFormats = &cf;
    ir.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
    ir.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkCommandBufferInheritanceInfo ii{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    ii.pNext = &ir;
    VkCommandBufferBeginInfo sb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    sb.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    sb.pInheritanceInfo = &ii;
    VKCHECK(vkResetCommandBuffer(g.sec, 0));
    VKCHECK(vkBeginCommandBuffer(g.sec, &sb));
    g.rec = g.sec;
    vkCmdBindPipeline(g.sec, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_scene);
    Viewport(g, g.w, g.h);
    Draws(g, g.set_main, kObjects / 2, kObjects / 2, red);
    VKCHECK(vkEndCommandBuffer(g.sec));
    g.rec = g.cb;
    color.loadOp = depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
    vkCmdBeginRendering(g.cb, &ri);
    vkCmdExecuteCommands(g.cb, 1, &g.sec);
    vkCmdEndRendering(g.cb);
}

// cuts: closes the command buffer being filled and goes on in a new one, when this frame's bit says so.
void Cut(Game& g, uint32_t bit)
{
    if (!g_cuts || !(g.cut_bits & (1u << bit))) return;
    VKCHECK(vkEndCommandBuffer(g.cb));
    g.lists.push_back(g.cb);
    if (g.spare.size() <= g.lists.size()) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g.cpool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer n;
        VKCHECK(vkAllocateCommandBuffers(g.v.dev, &ai, &n));
        g.spare.push_back(n);
    }
    g.cb = g.spare[g.lists.size()];
    VKCHECK(vkResetCommandBuffer(g.cb, 0));
    VkCommandBufferBeginInfo nb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    nb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKCHECK(vkBeginCommandBuffer(g.cb, &nb));
    g.rec = g.cb;
    // A new command buffer starts with nothing bound.
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_scene);
    Viewport(g, g.w, g.h);
}

// One frame. Returns false if the swap chain could not be used.
void Frame(Game& g)
{
    ++g.frame;
    // The game writes its cameras (main: moving slowly; shadow: square, fixed).
    // The camera moves right and up a little every frame.
    g.prev_vp = g.last_vp;
    const Mat vp = ViewProj(0.02 * double(g.frame), 1.0 + 0.01 * double(g.frame), 0.0, double(g.w) / g.h);
    Mat inv{};
    Invert(vp, inv);
    std::memset(g.cam.ptr, 0, 512);
    const float junk[4] = {0.5f, 0.25f, 3.f, 1.f};
    std::memcpy(g.cam.ptr, junk, 16);
    StoreColumnMajor(g.cam.ptr + 64, vp);
    StoreColumnMajor(g.cam.ptr + 192, inv);
    g.cam_written.assign(g.cam.ptr, g.cam.ptr + 512);
    g.last_vp = vp;
    const Mat svp = ViewProj(3.0, 1.0, -2.0, 1.0);
    Mat sinv{};
    Invert(svp, sinv);
    StoreColumnMajor(g.shadow_cam.ptr + 64, svp);
    StoreColumnMajor(g.shadow_cam.ptr + 192, sinv);

    uint32_t img = 0;
    VKCHECK(vkAcquireNextImageKHR(g.v.dev, g.swap, UINT64_MAX, g.acquire, VK_NULL_HANDLE, &img));
    // cuts: a different pattern every frame (cut points, extra passes, number of mid-scene reads).
    uint32_t rnd = uint32_t(g.frame) * 2654435761u;
    rnd ^= rnd >> 15;
    g.cut_bits = rnd & 0xff;
    const uint32_t extra_passes = g_cuts ? (rnd >> 8) % 3 : 0, mid_reads = g_cuts ? 1 + (rnd >> 11) % 3 : 0;
    if (g_cuts) {
        if (g.spare.empty()) g.spare.push_back(g.cb);
        g.lists.clear();
        g.cb = g.spare[0];
    }
    VKCHECK(vkResetCommandBuffer(g.cb, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKCHECK(vkBeginCommandBuffer(g.cb, &bi));
    g.rec = g.cb;
    const float red[4] = {1.f, 0.25f, 0.f, 1.f}, grey[4] = {0.5f, 0.5f, 0.5f, 1.f};
    if (g_dynamic) {
        DynamicScene(g, red, grey);
    } else {

    // Shadow pass.
    VkClearValue cd{};
    cd.depthStencil = {1.f, 0};
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = g.rp_shadow;
    rb.framebuffer = g.fb_shadow;
    rb.renderArea = {{0, 0}, {512, 512}};
    rb.clearValueCount = 1;
    rb.pClearValues = &cd;
    vkCmdBeginRenderPass(g.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_shadow);
    Viewport(g, 512, 512);
    Draws(g, g.set_shadow, 0, 30, grey);
    vkCmdEndRenderPass(g.cb);
    for (uint32_t i = 0; i < extra_passes; ++i) { // cuts: passes that come and go (more shadow maps some frames)
        vkCmdBeginRenderPass(g.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(g.cb);
    }
    Cut(g, 0);

    // Scene pass A.
    VkClearValue cv[2]{};
    cv[0].color = {{0.1f, 0.2f, 0.3f, 1.f}};
    cv[1].depthStencil = {1.f, 0};
    rb.renderPass = g.rp_clear;
    rb.framebuffer = g.fb_scene;
    rb.renderArea = {{0, 0}, {g.w, g.h}};
    rb.clearValueCount = 2;
    rb.pClearValues = cv;
    vkCmdBeginRenderPass(g.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_scene);
    Viewport(g, g.w, g.h);
    Draws(g, g.set_main, 0, kObjects / 2, red);
    vkCmdEndRenderPass(g.cb);
    Cut(g, 1);

    // Mid-scene read (refraction copy): must NOT get the processed picture.
    {
        VkBufferImageCopy mc{};
        mc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        mc.imageExtent = {g.w, g.h, 1};
        MidSceneCopy(g, mc);
    }
    Cut(g, 2);

    // Scene pass B.
    rb.renderPass = g.rp_load;
    uint32_t drawn = kObjects / 2;
    const uint32_t in_b = g_cuts ? 12 : kObjects / 2;
    vkCmdBeginRenderPass(g.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_scene);
    Viewport(g, g.w, g.h);
    Draws(g, g.set_main, drawn, in_b, red);
    drawn += in_b;
    vkCmdEndRenderPass(g.cb);
    // cuts: the scene colour is read by a pass, then the scene goes on (1 to 3 times, as water or glass do).
    for (uint32_t i = 0; i < mid_reads; ++i) {
        if (i == 1) Cut(g, 3);
        ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        VkRenderPassBeginInfo sb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        sb.renderPass = g.rp_shadow;
        sb.framebuffer = g.fb_shadow;
        sb.renderArea = {{0, 0}, {512, 512}};
        sb.clearValueCount = 1;
        sb.pClearValues = &cd;
        vkCmdBeginRenderPass(g.cb, &sb, VK_SUBPASS_CONTENTS_INLINE); // stands for the pass that samples the colour
        vkCmdEndRenderPass(g.cb);
        ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        const uint32_t n = i + 1 == mid_reads ? kObjects - drawn : 2;
        vkCmdBeginRenderPass(g.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        Draws(g, g.set_main, drawn, n, red);
        drawn += n;
        vkCmdEndRenderPass(g.cb);
    }
    }
    Cut(g, 4);
    VkBufferImageCopy bc{};
    bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bc.imageExtent = {g.w, g.h, 1};
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderArea = {{0, 0}, {g.w, g.h}};

    // Tonemap read: <- the DLSS point.
    ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(g.cb, g.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.tone_rb.buf, 1, &bc);
    Cut(g, 5);
    if (g_cuts) {
        // The same use of the picture a second time (same kind of read, same target): only the
        // first one, right after the scene, is the DLSS point.
        ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        ImageBarrier(g.cb, g.color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferMemoryBarrier again{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        again.srcAccessMask=again.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        again.srcQueueFamilyIndex=again.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        again.buffer=g.tone_rb.buf; again.size=VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(g.cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,1,&again,0,nullptr);
        vkCmdCopyImageToBuffer(g.cb, g.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.tone_rb.buf, 1, &bc);
    }
    if (g_cuts) vkCmdCopyImageToBuffer(g.cb, g.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.refr2_rb.buf, 1, &bc); // a later read
    Cut(g, 6);
    if (g_cuts && (g.cut_bits & 0x80)) Cut(g, 5); // some frames: one more list

    if (g_parity) {
        ImageBarrier(g.cb, g.depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        auto region = bc; region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCmdCopyImageToBuffer(g.cb, g.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.refr2_rb.buf, 1, &region);
        ImageBarrier(g.cb, g.depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    }
    // The end-to-end cases present the processed scene, then draw a native HUD patch over it.
    if (g_present_scene) {
        ImageBarrier(g.cb, g.swap_images[img], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = blit.dstOffsets[1] = {static_cast<int>(g.w), static_cast<int>(g.h), 1};
        vkCmdBlitImage(g.cb, g.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.swap_images[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        ImageBarrier(g.cb, g.swap_images[img], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    }
    // HUD on the swap chain.
    VkClearValue hc{};
    hc.color = {{0.f, 0.f, 0.f, 1.f}};
    rb.renderPass = g.rp_hud;
    rb.framebuffer = g.fb_hud[img];
    rb.clearValueCount = 1;
    rb.pClearValues = &hc;
    vkCmdBeginRenderPass(g.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe_hud);
    Viewport(g, g.w, g.h); // state is undefined after secondary command buffers
    const float warm[4] = {0.80f, 0.42f, 0.16f, 1.f};
    const float sky[4] = {static_cast<float>(g.h), 0.f, 0.f, 3.f};
    if (g_present_scene) {
        VkRect2D hud{{0,0},{16,16}};
        vkCmdSetScissor(g.cb, 0, 1, &hud);
        VkClearAttachment marker{}; marker.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; marker.clearValue.color.float32[1] = 1; marker.clearValue.color.float32[3] = 1;
        VkClearRect rect{hud, 0, 1};
        vkCmdClearAttachments(g.cb, 1, &marker, 1, &rect);
    } else Draws(g, g.set_main, 0, 4, g_sky ? sky : g_menu ? warm : grey);
    vkCmdEndRenderPass(g.cb);
    if (g_present_scene) {
        ImageBarrier(g.cb, g.swap_images[img], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(g.cb, g.swap_images[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.refr2_rb.buf, 1, &bc);
        ImageBarrier(g.cb, g.swap_images[img], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0);
    }
    VKCHECK(vkEndCommandBuffer(g.cb));

    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &g.acquire;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    if (g_cuts) {
        g.lists.push_back(g.cb);
        si.commandBufferCount = uint32_t(g.lists.size());
        si.pCommandBuffers = g.lists.data();
    }
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g.done[img];
    VKCHECK(vkQueueSubmit(g.v.q, 1, &si, g.fence));
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &g.done[img];
    pi.swapchainCount = 1;
    pi.pSwapchains = &g.swap;
    pi.pImageIndices = &img;
    VKCHECK(vkQueuePresentKHR(g.v.q, &pi));
    VKCHECK(vkWaitForFences(g.v.dev, 1, &g.fence, VK_TRUE, UINT64_MAX));
    VKCHECK(vkResetFences(g.v.dev, 1, &g.fence));
}

void Pixel(const Buf& b, uint32_t w, uint32_t x, uint32_t y, float out[4])
{
    uint16_t px[4];
    std::memcpy(px, b.ptr + (size_t(y) * w + x) * 8, 8);
    for (int i = 0; i < 4; ++i) out[i] = Half(px[i]);
}
// Where the surface at world z = 5 (the nearest object) seen at pixel (x, y) was
// last frame, minus where it is now: the camera motion vector DLSS should get.
std::array<double, 2> ExpectedMotion(const Game& g, double x, double y)
{
    Mat inv{};
    Invert(g.last_vp, inv);
    const double nx = x / g.w * 2 - 1, ny = g_flip ? 1 - y / g.h * 2 : y / g.h * 2 - 1;
    auto unproject = [&](double z) {
        std::array<double, 4> p{nx, ny, z, 1}, r{};
        for (int i = 0; i < 4; ++i)
            for (int k = 0; k < 4; ++k) r[i] += inv[i * 4 + k] * p[k];
        for (int i = 0; i < 3; ++i) r[i] /= r[3];
        return r;
    };
    const auto a = unproject(0.2), b = unproject(0.9);
    const double t = (5.0 - a[2]) / (b[2] - a[2]);
    const std::array<double, 4> w{a[0] + t * (b[0] - a[0]), a[1] + t * (b[1] - a[1]), 5.0, 1.0};
    std::array<double, 4> c{};
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 4; ++k) c[i] += g.prev_vp[i * 4 + k] * w[k];
    const double px = (c[0] / c[3] + 1) * 0.5 * g.w, py = g_flip ? (1 - c[1] / c[3]) * 0.5 * g.h : (c[1] / c[3] + 1) * 0.5 * g.h;
    return {px - x, py - y};
}

bool Near(const float a[4], float r, float g, float b) { return std::fabs(a[0] - r) < 0.01f && std::fabs(a[1] - g) < 0.01f && std::fabs(a[2] - b) < 0.01f; }

using GetStatsFn = int (*)(NaVkStats*);
GetStatsFn g_get_stats = nullptr;
using MenuTestFn = int (*)(int, int, int, char*, uint32_t);
MenuTestFn g_menu_test = nullptr;
NaVkStats Stats()
{
    NaVkStats s{};
    s.size = sizeof(s);
    if (!g_get_stats || !g_get_stats(&s)) std::printf("(no stats from the layer)\n");
    return s;
}
void Print(const char* when, const NaVkStats& s)
{
    std::printf("%s: frames=%llu selected=%u %ux%u fmt=%u depth fmt=%u camera=%u at %llu y_down=%u draws=%u scene=%u inserts=%llu "
                "delivered=%llu refused=%llu no_camera=%llu failed=%llu motion=%llu jitter=%llu biased=%llu missed=%llu contra=%llu "
                "not_unique=%llu reason='%s'\n",
                when, (unsigned long long)s.frames, s.selected, s.color_w, s.color_h, s.color_format, s.depth_format, s.camera,
                (unsigned long long)s.camera_offset, s.y_down, s.last_draws, s.last_scene_draws, (unsigned long long)s.recorded_inserts,
                (unsigned long long)s.delivered, (unsigned long long)s.refused, (unsigned long long)s.no_camera, (unsigned long long)s.failed,
                (unsigned long long)s.motion_dispatches, (unsigned long long)s.jitter_writes, (unsigned long long)s.samplers_biased,
                (unsigned long long)s.missed, (unsigned long long)s.contradictions, (unsigned long long)s.tag_not_unique, s.reason);
    std::fflush(stdout);
}

} // namespace

// ---------------------------------------------------------------- the in-game menu
struct Box { int x = 0, y = 0, w = 0, h = 0, grey = -1; bool found = false; };
Box Where(const char* name, int index = 0)
{
    char text[128];
    std::snprintf(text, sizeof text, "%s", name);
    Box b;
    if (g_menu_test(3, index, 0, text, sizeof text) == 1) b.found = std::sscanf(text, "%d %d %d %d %d", &b.x, &b.y, &b.w, &b.h, &b.grey) == 5;
    return b;
}
std::string MenuState()
{
    char text[256] = {};
    g_menu_test(4, 0, 0, text, sizeof text);
    return text;
}
long long StateNumber(const std::string& state, const char* key)
{
    const size_t at = state.find(std::string(key) + "=");
    return at == std::string::npos ? -1 : std::atoll(state.c_str() + at + std::strlen(key) + 1);
}
void Settle(Game& g, int at_least = 8)
{
    for (int i = 0; i < 600; ++i) {
        Frame(g);
        if (i >= at_least && StateNumber(MenuState(), "moving") == 0) return;
    }
}
void Click(Game& g, const Box& b)
{
    g_menu_test(1, b.x + b.w / 2, b.y + b.h / 2, nullptr, 0);
    Frame(g);
    Frame(g);
    g_menu_test(2, 1, 0, nullptr, 0);
    Frame(g);
    g_menu_test(2, 0, 0, nullptr, 0);
    Frame(g);
}
void ClickAt(Game& g, int x, int y)
{
    Box b;
    b.x = x;
    b.y = y;
    Click(g, b);
}
// The scene as the tonemap read saw it, over one whole jitter cycle (16 frames): one number per
// frame, sorted, so two cycles can be compared whatever frame each started on.
std::vector<uint64_t> SceneCycle(Game& g)
{
    std::vector<uint64_t> out;
    for (int i = 0; i < 16; ++i) {
        Frame(g);
        uint64_t hash = 1469598103934665603ull;
        const size_t bytes = size_t(g.w) * g.h * 8;
        for (size_t k = 0; k < bytes; ++k) hash = (hash ^ g.tone_rb.ptr[k]) * 1099511628211ull;
        out.push_back(hash);
    }
    std::sort(out.begin(), out.end());
    return out;
}
void Shot(Game& g, const std::string& path)
{
    std::remove(path.c_str());
    std::string p = path;
    g_menu_test(5, 0, 0, p.data(), static_cast<uint32_t>(p.size() + 1));
    Frame(g);
    std::ifstream f(path, std::ios::binary);
    expect(f.good(), "a picture of the menu frame was saved");
}

// The Home menu on the game's picture: the DX menu's own page, DLAA only, everything else greyed out.
int MenuRun(Game& g, const std::string& work, const std::string& log)
{
    expect(g_menu_test != nullptr, "the layer has the menu's test door");
    if (!g_menu_test) return 1;
    for (int i = 0; i < 30; ++i) Frame(g);
    NaVkStats s = Stats();
    Print("before the menu", s);
    expect(s.delivered >= 15, "DLAA (copy test) is on the picture before the menu opens");
    float tone[4];
    Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, tone);
    expect(Near(tone, 0.f, 0.25f, 1.f), "the tonemap read sees the processed scene");

    g_menu_test(0, 1, 0, nullptr, 0); // what the Home key does
    Settle(g, 30);
    std::string st = MenuState();
    std::printf("menu: %s\n", st.c_str());
    expect(StateNumber(st, "open") == 1 && StateNumber(st, "started") == 1 && StateNumber(st, "frames") >= 20, "the menu opens and is drawn on the game's picture");
    expect(StateNumber(st, "draws") >= 20 && StateNumber(st, "failures") == 0, "the menu's page is drawn in full, with no drawing failure");
    expect(StateNumber(st, "frost") == 1, "the glass is frosted: the game's picture is read and blurred behind it");
    expect(StateNumber(st, "tint") == 1, "the menu's colours follow the game's picture");
    expect(StateNumber(st, "skipped") == 0, "no menu frame was skipped");
    s = Stats();
    expect(s.missed == 0 && s.contradictions == 0, "the menu's own drawing is not mistaken for the game's");

    const Box power = Where(".sw", 0), neural = Where(".sw", 1), dlaa = Where("#seg", 1), quality = Where("#seg", 2), balanced = Where("#seg", 3),
              performance = Where("#seg", 4), sharp = Where("#sharp"), fg_off = Where("#fgseg", 1), fg_x2 = Where("#fgseg", 2), fg_x3 = Where("#fgseg", 3),
              more = Where(".more", 0), close = Where(".closebtn");
    std::printf("menu: power %d,%d %dx%d; DLAA %d,%d %dx%d; More %d,%d %dx%d\n", power.x, power.y, power.w, power.h, dlaa.x, dlaa.y, dlaa.w, dlaa.h, more.x,
                more.y, more.w, more.h);
    expect(power.found && power.grey == 0 && power.w > 10 && power.y > static_cast<int>(g.h) / 2, "the power switch is there, live, in the strip at the bottom");
    expect(dlaa.found && dlaa.grey == 0, "DLAA is live");
    expect(quality.grey == 0 && balanced.grey == 0 && performance.grey == 0, "Quality, Balanced and Performance are live");
    expect(sharp.found && sharp.grey == 0, "NeuralAlias Sharpening is live");
    expect(fg_off.found && fg_x2.grey == 1 && fg_x3.grey == 1, "Frame Generation x2 and x3 are greyed out");
    Click(g, fg_x2); Click(g, fg_x3); Settle(g);
    expect(Where("#fgseg", 2).grey && Where("#fgseg", 3).grey, "clicks cannot enable either frame generation multiplier");
    expect(neural.grey == 1, "Neural Rendering is greyed out");
    expect(!Where(".more", 1).found, "Loupe and Split screen are not in the menu until Ctrl+Delete+Home");
    expect(more.x + more.w <= Where("#bar").x + Where("#bar").w, "the last button sits inside the strip");
    expect(more.found && more.grey == 0 && close.found && close.grey == 0, "More and Close Menu are live");
    Shot(g, work + "/menu-strip.ppm");

    // The power switch: DLAA off and on again, live.
    Click(g, power);
    uint64_t delivered = Stats().delivered, off = Stats().user_off;
    for (int i = 0; i < 20; ++i) Frame(g);
    s = Stats();
    std::printf("menu: switched off: delivered %llu -> %llu, found-but-off %llu -> %llu\n", (unsigned long long)delivered, (unsigned long long)s.delivered,
                (unsigned long long)off, (unsigned long long)s.user_off);
    expect(s.delivered <= delivered + 3 && s.user_off >= off + 15, "the power switch turns DLAA off at once, with no restart");
    Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, tone);
    expect(Near(tone, 1.f, 0.25f, 0.f), "switched off, the game's picture is its own again");
    expect(s.missed == 0, "the DLSS spot stays found while switched off");
    Settle(g);
    Shot(g, work + "/menu-off.ppm");
    delivered = s.delivered;
    Click(g, Where(".sw", 0));
    for (int i = 0; i < 20; ++i) Frame(g);
    s = Stats();
    expect(s.delivered >= delivered + 15, "the power switch turns DLAA back on at once");
    Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, tone);
    expect(Near(tone, 0.f, 0.25f, 1.f), "and the processed scene is back");
    expect(s.jitter_mismatch == 0, "DLSS is never told a jitter the scene did not get, across off and on");

    // NeuralAlias Sharpening: the slider works while the game plays, as on DX11/DX12.
    {
        s = Stats();
        expect(s.sharpness == 67 && s.sharpened >= 20, "sharpening starts at 67, the DX default, and runs on the DLAA picture");
        ClickAt(g, sharp.x + 2, sharp.y + sharp.h / 2);
        Settle(g);
        s = Stats();
        const uint64_t before = s.sharpened;
        expect(s.sharpness == 0, "the slider's left end is 0");
        const std::vector<uint64_t> at0 = SceneCycle(g);
        expect(Stats().sharpened == before, "at 0 nothing is sharpened");
        ClickAt(g, sharp.x + sharp.w - 12, sharp.y + sharp.h / 2);
        Settle(g);
        std::printf("menu: slider box %d,%d %dx%d; after the right-end click: %u\n", sharp.x, sharp.y, sharp.w, sharp.h, Stats().sharpness);
        expect(Stats().sharpness == 100, "the slider's right end is 100");
        const std::vector<uint64_t> at100 = SceneCycle(g);
        expect(Stats().sharpened >= before + 16, "at 100 every frame is sharpened");
        {
            std::vector<uint64_t> colours;
            for (size_t k = 0; k < size_t(g.w) * g.h; ++k) {
                uint64_t v;
                std::memcpy(&v, g.tone_rb.ptr + k * 8, 8);
                if (std::find(colours.begin(), colours.end(), v) == colours.end() && colours.size() < 64) colours.push_back(v);
            }
            std::printf("menu: the scene holds %zu different colours at sharpening 100\n", colours.size());
        }
        expect(at0 != at100, "the picture at 100 differs from the picture at 0");
        Shot(g, work + "/menu-sharp100.ppm");
        ClickAt(g, sharp.x + 2, sharp.y + sharp.h / 2);
        Settle(g);
        expect(SceneCycle(g) == at0, "back at 0 the picture is exactly what it was at 0 before");
        ClickAt(g, sharp.x + (sharp.w * 67) / 100, sharp.y + sharp.h / 2);
        Settle(g);
        std::printf("menu: sharpening back near the default: %u\n", Stats().sharpness);
        std::ifstream cf(work + "/choices-menu.ini");
        std::stringstream cs;
        cs << cf.rdbuf();
        expect(cs.str().find("sharpness=") != std::string::npos, "letting go of the slider saves the choice for the next run");
        s = Stats();
    }

    // Ctrl+Delete+Home: Loupe and Split screen appear (greyed out here), and go away again.
    g_menu_test(6, 0, 0, nullptr, 0);
    Settle(g);
    {
        const Box loupe = Where(".more", 0), split = Where(".more", 1), more3 = Where(".more", 2), bar = Where("#bar");
        expect(loupe.found && loupe.grey == 1 && split.found && split.grey == 1 && more3.found && more3.grey == 0,
               "Ctrl+Delete+Home shows Loupe and Split screen, greyed out, beside More");
        expect(loupe.x + loupe.w < split.x && split.x + split.w < more3.x && more3.x + more3.w <= bar.x + bar.w && split.h == more3.h,
               "with every control showing, the buttons neither touch nor wrap, and stay inside the strip");
        Shot(g, work + "/menu-tools.ppm");
    }
    g_menu_test(6, 0, 0, nullptr, 0);
    Settle(g);
    expect(!Where(".more", 1).found, "Ctrl+Delete+Home again puts them away");

    // More: the two cards above the strip.
    Click(g, more);
    Settle(g, 30);
    const Box dlss_model = Where("#dmseg", 1), fsr = Where("#upseg", 2), reflex = Where("#rfseg", 2), lod = Where("#lodbox"), close2 = Where(".closebtn");
    expect(dlss_model.found && dlss_model.grey == 0, "under More: DLSS Model is live");
    expect(!Where("#color-contrast").found, "under More: Color and contrast is hidden when the renderer has no handler");
    expect(fsr.grey == 1 && reflex.found && lod.grey == 0, "under More: FSR 3.1 is unavailable and LOD Bias is live");
    if (!reflex.grey) {
        for (int mode : {0, 2, 1}) {
            Click(g, Where("#rfseg", mode + 1)); Settle(g);
            std::ifstream choices(work + "/choices-menu.ini");
            std::stringstream saved; saved << choices.rdbuf();
            expect(saved.str().find("reflex=" + std::to_string(mode)) != std::string::npos, "Reflex mode is saved on a capable device");
        }
    }
    expect(Where("#dmseg", 2).grey && Where("#dmseg", 3).grey, "L and M are unavailable after Vulkan validation");
    Click(g, Where("#dmseg", 4));
    Settle(g);
    {
        std::ifstream cf(work + "/choices-menu.ini");
        std::stringstream cs;
        cs << cf.rdbuf();
        std::printf("menu: saved choices:\n%s", cs.str().c_str());
        expect(cs.str().find("dlss_model=11\n") != std::string::npos, "picking a DLSS model saves it");
    }
    Click(g, Where("#dmseg", 1));
    Settle(g);
    expect(close2.found && close2.grey == 0 && close2.y < power.y, "Close Menu is on its card above the strip");
    Shot(g, work + "/menu-more.ppm");
    Click(g, close2);
    for (int i = 0; i < 5; ++i) Frame(g);
    st = MenuState();
    std::printf("menu: %s\n", st.c_str());
    expect(StateNumber(st, "open") == 0, "Close Menu closes it");
    expect(StateNumber(st, "skipped") <= 2, "hardly any menu frame was skipped");

    // The Debug menu: the buttons in the page's order are 0 "Debug menu", 1-3 the captures,
    // 4 view, 5 smear test, 6 breadcrumbs, 7 jitter pattern, 8 NVIDIA's indicator.
    {
        namespace fs = std::filesystem;
        const fs::path captures = fs::path(work) / "state" / "NeuralAlias" / "captures";
        const auto folder = [&](const char* kind) {
            fs::path found;
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(captures, ec))
                if (e.path().filename().string().find(kind) != std::string::npos) found = e.path();
            return found;
        };
        const auto wait_for = [&](const fs::path& file, int frames) {
            for (int i = 0; i < frames && !fs::exists(file); ++i) Frame(g);
            for (int i = 0; i < 100 && !(fs::exists(file) && fs::file_size(file) > 1000); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return fs::exists(file) && fs::file_size(file) > 1000;
        };
        const auto open_debug = [&] {
            g_menu_test(0, 1, 0, nullptr, 0);
            Settle(g, 10);
            Click(g, Where(".more", 0));
            Settle(g, 30);
            Click(g, Where(".val", 0));
            Settle(g, 30);
        };
        open_debug();
        const Box capture_dlaa = Where(".val", 1), capture_shown = Where(".val", 2), record = Where(".val", 3), view = Where(".val", 4), smear = Where(".val", 5),
                  crumbs = Where(".val", 6), pattern = Where(".val", 7);
        expect(capture_dlaa.grey == 0 && capture_shown.grey == 0 && record.grey == 0 && pattern.grey == 0, "Debug menu: the three captures and the jitter pattern are live");
        expect(view.grey == 1 && smear.grey == 1 && crumbs.grey == 1, "Debug menu: the DX-only tools are greyed out");
        Shot(g, work + "/menu-debug.ppm");
        Click(g, pattern);
        Settle(g);
        {
            std::ifstream cf(work + "/choices-menu.ini");
            std::stringstream cs;
            cs << cf.rdbuf();
            expect(cs.str().find("jitter_r2=0") != std::string::npos, "the jitter pattern button switches R2 to Halton and saves it");
        }
        const uint64_t before = Stats().delivered;
        for (int i = 0; i < 20; ++i) Frame(g);
        expect(Stats().delivered >= before + 15 && Stats().jitter_mismatch == 0, "DLAA carries on with the other pattern, the jitter still matching");
        Click(g, pattern);
        Settle(g);

        // Record: a folder for a report; the menu stays.
        Click(g, record);
        const fs::path report = folder("-vulkan-report");
        expect(StateNumber(MenuState(), "open") == 1, "Record leaves the menu open");
        expect(!report.empty() && wait_for(report / "shown-003.bmp", 60) && wait_for(report / "dlaa-003-out.bmp", 60) && fs::exists(report / "dlaa-003-in.raw") &&
                   fs::exists(report / "status-log.txt") && fs::exists(report / "debug-note.txt") && fs::exists(report / "meta.txt"),
               "Record saves 3 shown pictures, 3 DLAA frames in and out, the log and a note");

        // 40 frames as shown: the menu goes, the pictures start 3 seconds later.
        Click(g, capture_shown);
        for (int i = 0; i < 3; ++i) Frame(g);
        expect(StateNumber(MenuState(), "open") == 0, "the capture button takes the menu out of view");
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        const fs::path shown = folder("-vulkan-shown");
        expect(!shown.empty() && wait_for(shown / "shown-040.bmp", 200), "40 frames as shown are saved, with the menu closed");
        expect(Stats().missed == 0, "capturing does not disturb the DLSS spot");

        // DLAA frames, in and out.
        open_debug();
        Click(g, Where(".val", 1));
        for (int i = 0; i < 3; ++i) Frame(g);
        expect(StateNumber(MenuState(), "open") == 0, "the DLAA capture button takes the menu out of view too");
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));
        const fs::path dlaa_dir = folder("-vulkan-dlaa");
        expect(!dlaa_dir.empty() && wait_for(dlaa_dir / "dlaa-008-out.bmp", 120) && fs::exists(dlaa_dir / "dlaa-008-in.raw"), "8 DLAA frames, in and out, are saved");
        std::printf("menu: captures under %s\n", captures.string().c_str());
    }

    // Open again, then a resize with the menu open: a new swap chain, the menu carries on.
    g_sky = true;
    for (int i = 0; i < 5; ++i) Frame(g);
    g_menu_test(0, 1, 0, nullptr, 0);
    Settle(g, 40);
    Shot(g, work + "/menu-wide-sky.ppm");
    g_sky = false;
    FreeSized(g);
    g.w = 1920;
    g.h = 1080;
    MakeSized(g);
    Settle(g, 10);
    st = MenuState();
    expect(StateNumber(st, "open") == 1 && StateNumber(st, "failures") == 0, "the menu carries on over a resize");
    Shot(g, work + "/menu-1080p.ppm");
    // The same menu over the evening sky the DX menu's reference pictures use, to lay the two side by side.
    g_sky = true;
    g_menu_test(0, 0, 0, nullptr, 0);
    for (int i = 0; i < 5; ++i) Frame(g);
    g_menu_test(0, 1, 0, nullptr, 0);
    Settle(g, 40);
    Shot(g, work + "/menu-1080p-sky.ppm");
    g_sky = false;
    g_menu_test(0, 0, 0, nullptr, 0);
    for (int i = 0; i < 5; ++i) Frame(g);

    vkDeviceWaitIdle(g.v.dev);
    std::string text;
    {
        std::ifstream lf(log);
        std::stringstream ss;
        ss << lf.rdbuf();
        text = ss.str();
    }
    expect(text.find("menu: opened") != std::string::npos && text.find("menu: started") != std::string::npos &&
               text.find("menu: the person switched DLAA off") != std::string::npos && text.find("menu: while open:") != std::string::npos,
           "the log says when the menu opened, started, what was switched, and what it drew");
    CloseGame(g);
    if (g_failed) std::printf("FAIL: %d check(s) failed\n", g_failed);
    else std::printf("PASS: the Home menu on a synthetic Vulkan game\n");
    return g_failed ? 1 : 0;
}

// Quality, Balanced and Performance from the menu: the world is drawn small and DLSS (here the
// copy test) makes the full picture. The menu's order is DLAA, Quality, Balanced, Performance;
// the layer numbers them as DX does (0 DLAA, 1 Quality, 2 Performance, 3 Balanced).
// `fold`: the game draws with dynamic rendering, which the first method (world drawn small) does not take yet, so the
// levels are shown by the second method (shaders): the scene shaded in blocks, DLSS given one pixel of each block.
int LevelsRun(Game& g, const std::string& work, const std::string& log, bool fold)
{
    expect(g_menu_test != nullptr, "the layer has the menu's test door");
    if (!g_menu_test) return 1;
    for (int i = 0; i < 30; ++i) Frame(g);
    NaVkStats s = Stats();
    Print("before the menu", s);
    expect(s.delivered >= 15 && s.level_shown == 0 && s.render_w == g.w && s.render_h == g.h, "DLAA at full size before a level is picked");
    g_menu_test(0, 1, 0, nullptr, 0);
    Settle(g, 30);
    struct Pick { const char* name; int seg; uint32_t level; float scale; int positions; int lod; };
    const Pick picks[] = {{"Quality", 2, 1, 0.66666667f, 20, 158}, {"Balanced", 3, 3, 0.58f, 24, 200}, {"Performance", 4, 2, 0.5f, 32, 225}, {"DLAA", 1, 0, 1.f, 16, 100}};
    float px[4];
    for (const Pick& p : picks) {
        const Box box = Where("#seg", p.seg);
        if (fold && p.level == 3) { // Balanced exists only as a smaller picture: not offered while the world cannot be drawn small
            expect(box.found && box.grey != 0, "Balanced is greyed while the shaders method is the one in use");
            Click(g, box);
            for (int i = 0; i < 6; ++i) Frame(g);
            expect(Stats().level == 1, "a click on the greyed Balanced changes nothing");
            continue;
        }
        expect(box.found && box.grey == 0, "the level is live in the menu");
        Click(g, box);
        for (int i = 0; i < 12; ++i) Frame(g);
        const NaVkStats a = Stats();
        for (int i = 0; i < 40; ++i) {
            Frame(g);
            Pixel(g.refr_rb, g.w, g.w / 2, g.h / 2, px);
            if (!(std::fabs(px[0] - 1.f) < 0.02f && std::fabs(px[1] - 0.25f) < 0.02f && std::fabs(px[2]) < 0.02f)) {
                ++g_failed;
                std::printf("FAIL %s frame %d: the mid-scene copy at full size reads %.3f %.3f %.3f\n", p.name, i, px[0], px[1], px[2]);
                break;
            }
        }
        const NaVkStats b = Stats();
        const uint32_t shown = p.level;
        const uint32_t rw = fold ? (p.level ? g.w / 2 : g.w) : uint32_t(float(g.w) * p.scale + 0.5f);
        const uint32_t rh = fold ? (p.level == 2 ? g.h / 2 : g.h) : uint32_t(float(g.h) * p.scale + 0.5f);
        const int lod = p.lod;
        std::printf("levels: %s: level %u shown %u method %u hold %u render %ux%u (wanted %ux%u) upscaled +%llu small passes +%llu catch-ups +%llu seeds +%llu "
                    "delivered +%llu missed %llu jitter mismatch %llu LOD total %d\n",
                    p.name, b.level, b.level_shown, b.method_shown, b.world_hold, b.render_w, b.render_h, rw, rh, (unsigned long long)(b.upscaled - a.upscaled),
                    (unsigned long long)(b.world_small_passes - a.world_small_passes), (unsigned long long)(b.world_restores - a.world_restores),
                    (unsigned long long)(b.world_seeds - a.world_seeds), (unsigned long long)(b.delivered - a.delivered), (unsigned long long)b.missed,
                    (unsigned long long)b.jitter_mismatch, b.lod_total_x100);
        std::fflush(stdout);
        expect(b.level == p.level && b.level_shown == shown, "the picked level is the one on screen, with no restart");
        expect(b.render_w == rw && b.render_h == rh, "DLSS is given the picture at the level's size");
        expect(b.delivered >= a.delivered + 38 && b.missed == a.missed, "DLSS is on every frame at the level");
        if (p.level && fold) {
            std::printf("levels: %s: scene draws shaded in blocks +%llu\n", p.name, (unsigned long long)(b.fold_draws - a.fold_draws));
            expect(b.method_shown == 2 && b.upscaled >= a.upscaled + 38, "the method is the shaders one, on every frame");
            expect(b.fold_draws >= a.fold_draws + 38, "the scene's draws are the ones shaded in blocks");
            expect(b.world_small_passes == a.world_small_passes, "nothing is drawn small under the shaders method");
        } else if (p.level) {
            expect(b.method_shown == 1 && b.upscaled >= a.upscaled + 38, "the method is the world drawn small, on every frame");
            expect(b.world_small_passes >= a.world_small_passes + 80, "both scene passes are drawn small");
            expect(b.world_restores >= a.world_restores + 38, "the mid-scene copy gets the picture caught up at full size first");
        } else expect(b.method_shown == 0 && b.upscaled == a.upscaled, "back at DLAA the world is drawn at full size");
        expect(b.jitter_mismatch == 0, "DLSS is never told a jitter the scene did not get");
        expect(b.lod_total_x100 == lod, "LOD Bias follows the level");
        Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, px);
        expect(Near(px, 0.f, 0.25f, 1.f), "the tonemap read sees the processed scene at full size");
        Pixel(g.tone_rb, g.w, g.w - 2, g.h - 2, px);
        const bool corner = px[3] == 1.f || px[3] == 0.f;
        expect(corner && !(px[0] == 0.f && px[1] == 0.f && px[2] == 0.f && px[3] == 0.f), "the far corner of the full picture is filled too");
        // LOD Bias, measured on the picture: the test texture's mip level N holds N/8, laid at 8 texels a pixel
        // of the full picture, so a draw reads 3 + (what the smaller picture adds) - (the total in force).
        // Once through the set written at the start (it holds a sampler written for the old total, so the
        // layer binds its copy), once through the set the game writes again every frame.
        {
            const NaVkStats c = Stats();
            const double want = 3.0 + (fold ? 0.0 : std::log2(1.0 / double(p.scale))) - lod / 100.0; // blocks leave the picture's size alone
            g_texture = true;
            for (int fresh = 0; fresh < 2; ++fresh) {
                g.set_tex = fresh ? g.set_tex_fresh : g.set_tex_once;
                double got = 0;
                for (int i = 0; i < 3; ++i) {
                    if (fresh) WriteTexSet(g, g.set_tex_fresh, true);
                    Frame(g);
                    Pixel(g.refr_rb, g.w, g.w / 2, g.h / 2, px);
                    got = px[0] * 255.0 / 32.0;
                }
                std::printf("levels: %s: texture sampled at mip %.3f through the set %s (wanted %.3f)\n", p.name, got,
                            fresh ? "written every frame" : "written once at the start", want);
                if (std::fabs(got - want) > 0.08) {
                    ++g_failed;
                    std::printf("FAIL %s: LOD Bias on screen is not the level's (%s)\n", p.name, fresh ? "set written every frame" : "set written once");
                }
            }
            g_texture = false;
            g.set_tex = g.set_tex_once;
            const NaVkStats d = Stats();
            std::printf("levels: %s: LOD: %llu twins, %llu entries written as twins (+%llu), %llu sets copied (+%llu), %llu left behind\n", p.name,
                        (unsigned long long)d.lod_twins, (unsigned long long)d.lod_swaps, (unsigned long long)(d.lod_swaps - c.lod_swaps),
                        (unsigned long long)d.lod_shadows, (unsigned long long)(d.lod_shadows - c.lod_shadows), (unsigned long long)d.lod_left);
            expect(d.lod_left == 0, "no sampler is left behind");
            expect(d.lod_swaps > c.lod_swaps, "a set written while the total is in force gets the twin when it is written");
        }
        Settle(g);
        Shot(g, work + (fold ? "/fold-" : "/levels-") + p.name + ".ppm");
    }
    if (fold) {
        // Balanced picked from DLAA (offered there: nothing is held yet). The world cannot be drawn small, so it is
        // shown with Quality's blocks at once, never as DLAA, and becomes Quality in the menu after 300 pictures.
        const Box box = Where("#seg", 3);
        expect(box.found && box.grey == 0, "Balanced is offered at DLAA");
        Click(g, box);
        for (int i = 0; i < 12; ++i) Frame(g);
        const NaVkStats a = Stats();
        expect(a.level == 3 && a.level_shown == 1 && a.method_shown == 2 && a.render_w == g.w / 2 && a.render_h == g.h, "Balanced is shown with Quality's blocks, not as DLAA");
        int n = 0;
        for (; n < 400 && Stats().level != 1; ++n) Frame(g);
        for (int i = 0; i < 12; ++i) Frame(g);
        const NaVkStats b = Stats();
        std::printf("levels: Balanced under the shaders method: became level %u after %d more frames; shown %u method %u upscaled +%llu missed %llu LOD total %d\n",
                    b.level, n, b.level_shown, b.method_shown, (unsigned long long)(b.upscaled - a.upscaled), (unsigned long long)b.missed, b.lod_total_x100);
        expect(b.level == 1 && b.level_shown == 1 && b.method_shown == 2, "Balanced becomes Quality, so the menu names the level on screen");
        expect(b.upscaled >= a.upscaled + uint64_t(n) + 10 && b.missed == a.missed, "the picture stays upscaled on every frame through the change");
        expect(b.lod_total_x100 == 158, "LOD Bias is Quality's");
        Settle(g);
        Shot(g, work + "/fold-Balanced-became-Quality.ppm");
    }
    g_menu_test(0, 0, 0, nullptr, 0);
    for (int i = 0; i < 5; ++i) Frame(g);
    vkDeviceWaitIdle(g.v.dev);
    std::string text;
    {
        std::ifstream lf(log);
        std::stringstream ss;
        ss << lf.rdbuf();
        text = ss.str();
    }
    const std::vector<const char*> small_lines = {"positions=16", "positions=20", "positions=24", "positions=32", "sequence=R2", "method=world-small",
                                                  "level Quality is on screen", "level Balanced is on screen", "level Performance is on screen"};
    const std::vector<const char*> fold_lines = {"positions=16", "positions=20", "positions=32", "sequence=R2", "method=shaders",
                                                 "level Quality is shown by the second method", "level Balanced is shown by the second method",
                                                 "level Performance is shown by the second method", "this method has no Balanced", "2x2 blocks",
                                                 "dlss_level api=vulkan asked=Balanced now=Quality"};
    for (const char* line : fold ? fold_lines : small_lines)
        if (text.find(line) == std::string::npos) {
            ++g_failed;
            std::printf("FAIL the log does not say: %s\n", line);
        }
    {
        std::ifstream cf(work + (fold ? "/choices-fold.ini" : "/choices-levels.ini"));
        std::stringstream cs;
        cs << cf.rdbuf();
        expect(cs.str().find(fold ? "level=1" : "level=0") != std::string::npos, "the level is saved for the next run");
    }
    CloseGame(g);
    if (g_failed) std::printf("FAIL: %d check(s) failed\n", g_failed);
    else std::printf("PASS: Quality, Balanced and Performance on a synthetic Vulkan game (%s)\n", fold ? "shaders method" : "world drawn small");
    return g_failed ? 1 : 0;
}

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::printf("usage: vk_layer_test <layer dir> <work dir> plain|jitter|motion|flip|dynamic|cuts|menu|levels|fold\n");
        return 2;
    }
    const std::string layer_dir = argv[1], mode = argv[3];
    const std::string work = (std::filesystem::path(argv[2]) / ("vk-test-" + mode)).string();
    std::filesystem::create_directories(work + "/no-implicit");
    SetEnv("VK_IMPLICIT_LAYER_PATH", work + "/no-implicit");
    SetEnv("DISABLE_NEURALALIAS_VK", "1"); // applies only to the installed implicit layer
    g_parity = mode == "sharpen";
    g_hdr = mode == "hdr";
    const bool ngx = mode == "ngx" || mode == "ngx-j" || mode == "ngx-k" || mode == "ngx-l" || mode == "ngx-m";
    g_present_scene = ngx || mode == "reject" || g_hdr;
    g_flip = mode == "flip";
    g_cuts = mode == "cuts";
    g_dynamic = mode == "dynamic" || mode == "fold";                        // motion, drawn D3D-style with a flipped viewport
    const bool motion = mode == "motion" || g_flip; // copy_test=3: the tonemap read shows the motion vectors
    const bool jitter = mode == "jitter" || motion || g_cuts || mode == "menu" || mode == "levels" || mode == "fold" || ngx || mode == "reject";
    const std::string ini = work + "/NeuralAliasHost-" + mode + ".ini", log = work + "/NeuralAliasVulkan-" + mode + ".log";
    {
        std::ofstream f(ini);
        f << "[vulkan]\nenabled=1\njitter=" << (jitter ? 1 : 0) << (mode=="jitter" ? "\nmip_bias=-1.25\ncopy_test=" : "\nmip_bias=-1.0\ncopy_test=") << (ngx ? 0 : mode == "reject" ? 4 : motion ? 3 : 2) << "\nlog=" << log << "\n";
        if (ngx && mode.size() == 5) f << "preset=" << (mode.back()=='j' ? 10 : mode.back()=='k' ? 11 : mode.back()=='l' ? 12 : 13) << "\n";
        if (mode == "fold") f << "fold_without_rate=1\n"; // the CPU driver cannot shade in blocks; everything else of the method runs
    }
    {
        // VK_LAYER_PATH replaces the system's layer folders; keep them when validation is asked for.
        const char* val = std::getenv("NA_VK_TEST_VALIDATION");
        if (!(val && *val == '1')) SetEnv("VK_LAYER_PATH", layer_dir);
    }
    SetEnv("VK_ADD_LAYER_PATH", layer_dir);
    SetEnv("NEURALALIAS_VK_INI", ini);
    {
        const std::string choices = work + "/choices-" + mode + ".ini";
        std::remove(choices.c_str());
        if (mode == "menu") { std::ofstream seed(choices); seed << "fg_count=2\nframe_generation=1\n"; }
        SetEnv("NEURALALIAS_VK_CHOICES", choices);
        std::error_code ec;
        std::filesystem::remove_all(work + "/state", ec);
#if defined(_WIN32)
        SetEnv("LOCALAPPDATA", work + "/state");
#endif
        SetEnv("XDG_STATE_HOME", work + "/state"); // the layer's captures and state go here, not into the home folder
    }

    Game g;
    g_menu = mode == "menu" || mode == "levels" || mode == "fold" || g_present_scene;
    g_squares = mode == "menu" || g_parity;
    if (mode == "levels" || mode == "fold" || g_present_scene || g_parity) { g.w = 1280; g.h = 720; }
    else if (g_menu) { g.w = 2580; g.h = 1080; } // the shape of a 3440x1440 screen, at the 1080 lines the menu was designed on
    if (!Init(g)) return g_failed || g_validation_errors.load() || (std::getenv("NA_VK_TEST_VALIDATION") && *std::getenv("NA_VK_TEST_VALIDATION")=='1') ? 1 : 77;
#if defined(_WIN32)
    HMODULE m = GetModuleHandleA("NeuralAliasVulkan.dll");
    wchar_t loaded[32768]{};
    if (!m || !GetModuleFileNameW(m, loaded, 32768) ||
        !std::filesystem::equivalent(loaded, std::filesystem::path(layer_dir) / "NeuralAliasVulkan.dll")) {
        std::puts("FAIL: Windows loaded a different Vulkan layer than the one under test");
        return 1;
    }
    g_get_stats = m ? reinterpret_cast<GetStatsFn>(GetProcAddress(m, "NeuralAliasVk_GetStats")) : nullptr;
    g_menu_test = m ? reinterpret_cast<MenuTestFn>(GetProcAddress(m, "NeuralAliasVk_MenuTest")) : nullptr;
#else
    void* m = dlopen((layer_dir + "/libNeuralAliasVulkan.so").c_str(), RTLD_NOW | RTLD_NOLOAD);
    g_get_stats = m ? reinterpret_cast<GetStatsFn>(dlsym(m, "NeuralAliasVk_GetStats")) : nullptr;
    g_menu_test = m ? reinterpret_cast<MenuTestFn>(dlsym(m, "NeuralAliasVk_MenuTest")) : nullptr;
#endif
    expect(g_get_stats != nullptr, "the layer is loaded into the game");
#if defined(_WIN32)
    if (g_parity) {
        for (int i=0;i<32;++i) Frame(g);
        g_menu_test(0,1,0,nullptr,0); Settle(g,20);
        const Box slider = Where("#sharp");
        const int y = slider.y + slider.h/2;
        ClickAt(g,slider.x+2,y); Settle(g);
        expect(Stats().sharpness==0,"Vulkan sharpening is bypassed for the reference input");
        const size_t bytes=size_t(g.w)*g.h*8;
        std::vector<uint16_t> input(bytes/2);
        std::memcpy(input.data(),g.tone_rb.ptr,bytes);
        for (int x : {slider.x+slider.w*67/100,slider.x+slider.w-2}) {
            ClickAt(g,x,y); Settle(g);
            const auto s=Stats();
            expect(s.sharpened && s.sharpness && CompareVulkanSharpenReference(g.w,g.h,input.data(),g.refr2_rb.ptr,g.tone_rb.ptr,s.sharpness),
                   "the Vulkan slider output matches its reference on identical color and depth");
        }
        CloseGame(g); return g_failed ? 1 : 0;
    }
#endif
    if (g_present_scene) {
        const bool reject = mode == "reject";
        for (int i = 0; i < 24; ++i) Frame(g);
        expect(g_menu_test != nullptr, "actual Vulkan menu loaded");
        g_menu_test(0, 1, 0, nullptr, 0); Settle(g, 20);
        for (int idx : {0, 1, 2, 3, 0}) {
            Click(g, Where("#seg", idx + 1));
            for (int i = 0; i < 30; ++i) Frame(g);
            const auto s = Stats(); Print("evaluator", s);
            const unsigned level = idx == 2 ? 3u : idx == 3 ? 2u : static_cast<unsigned>(idx);
            float pixel[4]; Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, pixel);
            std::printf("level %u: actual %ux%u, scene %.4f %.4f %.4f, sharpen recordings %llu\n", level, s.render_w, s.render_h, pixel[0], pixel[1], pixel[2], static_cast<unsigned long long>(s.sharpened));
            if (!g_hdr) {
                const auto* center = g.refr2_rb.ptr + (size_t(g.h / 2) * g.w + g.w / 2) * 4;
                const auto* hud = g.refr2_rb.ptr;
                expect(std::abs(center[2] - int(std::lround(pixel[0] * 255))) <= 1 && std::abs(center[1] - int(std::lround(pixel[1] * 255))) <= 1 && hud[0] == 0 && hud[1] == 255 && hud[2] == 0, "presented image contains the processed scene and the intact native HUD pixel");
            }
            if (g_hdr) {
                float center[4], hud[4]; Pixel(g.refr2_rb, g.w, g.w/2, g.h/2, center); Pixel(g.refr2_rb, g.w, 0, 0, hud);
                expect(Near(center, 0.f, .25f, 1.f) && Near(hud, 0.f, 1.f, 0.f), "float swapchain carries the processed scene and native HUD");
                std::string dest = work + "/state/hdr-shown";
                std::filesystem::create_directories(dest);
                g_menu_test(7, 1, 0, dest.data(), static_cast<uint32_t>(dest.size() + 1));
                for (int i = 0; i < 100; ++i) {
                    std::error_code ec;
                    if (std::filesystem::file_size(dest + "/shown-001.raw",ec) == size_t(g.w)*g.h*8 && !ec) break;
                    Frame(g);
                }
                std::ifstream raw(dest + "/shown-001.raw", std::ios::binary | std::ios::ate);
                expect(raw && raw.tellg() == static_cast<std::streamoff>(size_t(g.w)*g.h*8), "captured HDR raw has every 8-byte pixel");
                if (raw) { uint16_t p[4]{}; raw.seekg(0); raw.read(reinterpret_cast<char*>(p), sizeof p); expect(Half(p[1]) == 1.f && Half(p[0]) == 0.f, "saved HDR capture retains the native HUD"); }
                g_menu_test(0,1,0,nullptr,0); Settle(g,16);
                Click(g,Where(".more",0)); Settle(g,20);
                const Box paper=Where("#nrpaper");
                expect(paper.found && !paper.grey,"HDR Brightness is active on a real scRGB target");
                auto capture_brightness = [&](const char* name,int x,int expected) {
                    ClickAt(g,x,paper.y+paper.h/2); Settle(g);
                    std::ifstream choices(work+"/choices-hdr.ini"); std::stringstream prefs; prefs<<choices.rdbuf();
                    expect(prefs.str().find("paper_white="+std::to_string(expected)+"\n")!=std::string::npos,"HDR brightness choice persists");
                    std::string path=work+"/state/"+name;
                    std::filesystem::create_directories(path);
                    g_menu_test(7,1,1,path.data(),static_cast<uint32_t>(path.size()+1));
                    const size_t size=size_t(g.w)*g.h*8;
                    for(int frame=0;frame<120;++frame) {std::error_code ec; if(std::filesystem::file_size(path+"/shown-001.raw",ec)==size&&!ec) break; Frame(g);}
                    std::ifstream in(path+"/shown-001.raw",std::ios::binary); std::vector<uint16_t> rgba(size/2);
                    if(!in.read(reinterpret_cast<char*>(rgba.data()),size)) {expect(false,"exact HDR menu capture was written"); return 0u;}
                    expect(Half(rgba[0])==0.f && Half(rgba[1])==1.f,"HDR slider leaves the game's native HUD pixel unchanged");
                    unsigned bright=0;
                    for(size_t i=0;i<rgba.size();i+=4) if(Half(rgba[i])>2.f && Half(rgba[i+1])>2.f && Half(rgba[i+2])>2.f) ++bright;
                    return bright;
                };
                const auto low=capture_brightness("paper-low",paper.x+2,80);
                const auto high=capture_brightness("paper-high",paper.x+paper.w-2,1000);
                std::printf("scRGB menu pixels above 160 nits: low %u, high %u\n",low,high);
                expect(high>low+100,"the HDR dial changes actual UI brightness on the presented image");
                break;
            }
            if (reject) expect(!s.delivered && !s.upscaled && !s.sharpened && !s.method_shown && s.failed && Near(pixel, 1.f, .25f, 0.f), "rejected evaluation preserves the current scene and earns no upscale or sharpening credit");
            else expect(s.dlss_built && s.delivered && !s.failed && s.sharpened && s.level_shown == level && s.render_w && (idx ? s.render_w < g.w : s.render_w == g.w) && Near(pixel, 1.f, .25f, 0.f), "NVIDIA DLSS actually evaluated this level and returned the scene to the game");
        }
        if (mode == "ngx") {
            Click(g, Where(".more", 0)); Settle(g, 20);
            const int models[]{255,12,13,11,10};
            expect(Where("#dmseg",2).grey && Where("#dmseg",3).grey,"L and M are visibly unavailable");
            for (int i : {3,1,2,4,0}) {
                const auto before = Stats(); Click(g, Where("#dmseg",i+1)); Settle(g, 22);
                std::ifstream choices(work+"/choices-ngx.ini"); std::stringstream saved; saved << choices.rdbuf();
                const auto after=Stats();
                expect(saved.str().find("dlss_model="+std::to_string(i==1 || i==2 ? 11 : models[i])+"\n") != std::string::npos && after.delivered>before.delivered && after.failed==before.failed,"selected model persists and real NVIDIA evaluation continues");
            }
        }
        g_menu_test(0, 0, 0, nullptr, 0); CloseGame(g);
        return g_failed ? 1 : 0;
    }
    if (mode == "menu") return MenuRun(g, work, log);
    if (mode == "levels" || mode == "fold") return LevelsRun(g, work, log, mode == "fold");

    // A mip-mapped sampler made after the device: biased when jitter is on.
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.maxLod = 8.f;
    VkSampler smp;
    VKCHECK(vkCreateSampler(g.v.dev, &sci, nullptr, &smp));

    uint32_t jitter_rows_ok = 0, jitter_rows_bad = 0, jitter_sign_ok = 0, jitter_sign_bad = 0;
    for (int i = 0; i < 40; ++i) {
        Frame(g);
        if (jitter) g_measure = i >= 4 && i < 36; // frames 5..36 are drawn with the measuring colour
        if (jitter && i >= 5 && i < 37) {
            // The game's camera block must be exactly as the game wrote it: the jitter goes through the viewports.
            if (std::memcmp(g.cam_written.data() + 64, g.cam.ptr + 64, 64) == 0) ++jitter_rows_ok;
            else ++jitter_rows_bad;
            // The picture must have moved by exactly the jitter DLSS was told (pixels, +x right, +y down).
            // A full-picture viewport W x H is drawn as (-.5, -.5, W+1, H+1) moved by the jitter, so at the pixel
            // centre x the content is the one the game's own viewport has at W * (x - jx + .5) / (W + 1).
            const NaVkStats js = Stats();
            float px[4];
            const uint32_t cx = g.w / 2, cy = g.h / 2;
            // Where the tonemap read shows motion vectors (motion, flip), the mid-scene copy is measured instead.
            Pixel(g.refr_rb, g.w, cx, cy, px); // measure the raster before sharpening or motion visualization
            if (px[0] != px[2]) continue; // not a pixel of a measuring draw (the scene's first half left it clear)
            px[0] -= 2.f; // the shader writes the distance plus 2
            px[1] -= 2.f;
            const double x = cx + 0.5, y = cy + 0.5, W = g.w, H = g.h;
            const double dx = x + 0.5 - (px[0] + x) * (W + 1) / W;
            const double dy = g_flip ? y + 0.5 - (1.0 - (px[1] + y) / H) * (H + 1) : y + 0.5 - (px[1] + y) * (H + 1) / H;
            if (std::fabs(dx - js.jitter_x) < 0.02 && std::fabs(dy - js.jitter_y) < 0.02 && (std::fabs(dx) + std::fabs(dy)) > 1e-3) ++jitter_sign_ok;
            else {
                ++jitter_sign_bad;
                if (jitter_sign_bad <= 4) std::printf("jitter: frame %d picture moved %.4f %.4f px, DLSS told %.4f %.4f (raw %.4f %.4f %.4f)\n", i, dx, dy, js.jitter_x, js.jitter_y, px[0], px[1], px[2]);
            }
        }
    }
    g_measure = false;
    NaVkStats s = Stats();
    Print("phase 1", s);
    expect(s.active == 1, "the ini turned the layer on");
    expect(s.selected && s.color_w == 320 && s.color_h == 180 && s.color_format == VK_FORMAT_R16G16B16A16_SFLOAT &&
               s.depth_format == VK_FORMAT_D32_SFLOAT,
           "scene colour RGBA16F 320x180 and its D32 depth are selected (the 512x512 shadow map is not)");
    expect(s.camera && s.camera_offset == 64, "the camera is found in the vertex uniform buffer at byte 64");
    expect(s.y_down == (g_flip ? 0u : 1u), g_flip ? "the flipped viewport (D3D-style +Y up) is seen" : "the Vulkan clip space (+Y down) is seen from the viewport");
    expect(s.delivered >= 25, "DLSS (copy test) ran at the learned point in most frames");
    if (g_cuts) {
        std::printf("cuts: %llu of 40 frames delivered, %llu missed, %llu DLSS recordings\n", (unsigned long long)s.delivered, (unsigned long long)s.missed,
                    (unsigned long long)s.recorded_inserts);
        expect(s.delivered >= 36 && s.missed == 0, "with moving list cuts, DLSS still runs in every frame once the point is learned");
        expect(s.recorded_inserts == s.delivered, "and never more than once in a frame");
    }
    expect(s.motion_dispatches >= s.delivered, "camera motion was built for every delivered frame");
    // cuts: the frame has a look-alike of the point on purpose, so the point's key is not unique there.
    expect(s.contradictions == 0 && (g_cuts || s.tag_not_unique == 0), "no scene draw after DLSS, and the point is unique");
    expect(s.last_draws == 30 + kObjects + 4 && s.last_scene_draws == kObjects, "draws counted once each (74 per frame, 40 of them scene)");
    float tone[4], refr[4];
    Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, tone);
    Pixel(g.refr_rb, g.w, g.w / 2, g.h / 2, refr);
    std::printf("tonemap read centre = %.3f %.3f %.3f, mid-scene read centre = %.3f %.3f %.3f\n", tone[0], tone[1], tone[2], refr[0], refr[1], refr[2]);
    if (motion) {
        for (const auto& at : {std::array<uint32_t, 2>{g.w / 2, g.h / 2}, std::array<uint32_t, 2>{g.w / 4, g.h / 3}}) {
            float mv[4];
            Pixel(g.tone_rb, g.w, at[0], at[1], mv);
            const auto e = ExpectedMotion(g, at[0] + 0.5, at[1] + 0.5);
            std::printf("motion at (%u,%u): layer %.4f %.4f, expected %.4f %.4f px\n", at[0], at[1], mv[0], mv[1], e[0], e[1]);
            expect(std::fabs(mv[0] - e[0]) < 0.02 && std::fabs(mv[1] - e[1]) < 0.02 && std::fabs(e[0]) > 0.3 && std::fabs(e[1]) > 0.2,
                   "camera motion vectors match the true motion (right and up camera, jittered frames, Vulkan +Y down)");
        }
    } else {
        expect(Near(tone, 0.f, 0.25f, 1.f), "the tonemap read sees the processed scene (red and blue swapped)");
    }
    expect(Near(refr, 1.f, 0.25f, 0.f), "the mid-scene copy sees the scene as the game drew it");
    if (jitter) {
        std::printf("jitter: the game's camera block untouched in %u frames, changed in %u\n", jitter_rows_ok, jitter_rows_bad);
        expect(s.jitter_writes >= 25 && jitter_rows_ok >= 25 && jitter_rows_bad == 0,
               "the jitter goes through the game's viewports (as on DX): its camera block is left exactly as the game wrote it");
        if (mode=="jitter") expect(s.lod_total_x100 == 125, "configured custom mip bias reaches the live sampler total");
        expect(s.samplers_biased == 2, "both texture samplers (the test texture's and the one made after the device) got a twin with the mip bias");
        std::printf("jitter: picture moved by the told jitter in %u frames, wrong in %u\n", jitter_sign_ok, jitter_sign_bad);
        expect(jitter_sign_ok >= 25 && jitter_sign_bad == 0, "the picture moves by exactly the jitter DLSS is given (direction and size)");
        expect(s.jitter_mismatch == 0, "DLSS is never told a jitter the scene did not get");
    } else {
        expect(s.jitter_writes == 0 && s.samplers_biased == 0, "no jitter and no mip bias when jitter=0");
    }

    // Resize: new swap chain and scene targets.
    FreeSized(g);
    g.w = 400;
    g.h = 225;
    MakeSized(g);
    const uint64_t before = s.delivered;
    for (int i = 0; i < 20; ++i) Frame(g);
    s = Stats();
    Print("after resize", s);
    expect(s.selected && s.color_w == 400 && s.color_h == 225, "after a resize the new 400x225 scene colour is selected");
    expect(s.delivered >= before + 10, "and DLSS runs again at the new size");
    if (g_cuts) expect(s.delivered >= before + 16 && s.recorded_inserts == s.delivered, "with moving list cuts, every frame after the resize settles gets DLSS once");
    Pixel(g.tone_rb, g.w, g.w / 2, g.h / 2, tone);
    if (!motion) expect(Near(tone, 0.f, 0.25f, 1.f), "the tonemap read sees the processed scene after the resize");

    vkDeviceWaitIdle(g.v.dev);
    vkDestroySampler(g.v.dev, smp, nullptr);
    std::string text;
    {
        std::ifstream lf(log);
        std::stringstream ss;
        ss << lf.rdbuf();
        text = ss.str();
    }
    expect(text.find("selection: scene colour 320x180") != std::string::npos && text.find("camera: found") != std::string::npos &&
               text.find("resources: DLSS is given 320x180 and makes 320x180") != std::string::npos && text.find("frame 60:") != std::string::npos,
           "the log has the selection, the camera, the layer's resources and a summary line");
    CloseGame(g); // the rest goes with the process
    if (g_failed) std::printf("FAIL: %d check(s) failed\n", g_failed);
    else std::printf("PASS: Vulkan layer on a synthetic game (%s)\n", mode.c_str());
    return g_failed ? 1 : 0;
}
