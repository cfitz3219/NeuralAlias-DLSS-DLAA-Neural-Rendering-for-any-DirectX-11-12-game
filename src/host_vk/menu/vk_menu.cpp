#include "vk_menu.hpp"
#include "host_vk/vk_model_policy.hpp"

#include "host_vk/vk_capture_writer.hpp"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers" // Vulkan structs: {sType} then fields by name
#endif

#include "glass_vk_renderer.hpp"
#include "vk_menu_input.hpp"

#include "host_dx12/overlay/glass/glass_view.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <RmlUi/Core.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#if defined(_WIN32)
#include <windows.h>
#undef CreateSemaphore // Vulkan's function name here (vk_api.hpp)
#endif

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace na::vkmenu {
namespace {

// The same numbers as the DX menu (src/host_dx12/overlay/glass/glass_menu.hpp, poise.rc.in).
enum PadBit : uint32_t { kPadUp = 1, kPadDown = 2, kPadLeft = 4, kPadRight = 8, kPadAccept = 16, kPadBack = 32, kPadPrevious = 64, kPadNext = 128 };
constexpr int kPoiseLight = 110, kPoiseRegular = 111, kPoiseMedium = 112, kSharpeningWordmark = 114, kMenuDocument = 120;
constexpr uint32_t kSlots = 4;
constexpr float kMenuScale = 1.25f; // the DX menu's default [overlay] scale (na_style.hpp)

double Seconds()
{
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double>(clock::now() - start).count();
}

struct System final : Rml::SystemInterface {
    void (*log)(const char*) = nullptr;
    double start = Seconds();
    double GetElapsedTime() override { return Seconds() - start; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override
    {
        if (log && type != Rml::Log::LT_DEBUG) {
            char line[400];
            std::snprintf(line, sizeof line, "menu: rmlui type=%d text=\"%.330s\"", static_cast<int>(type), message.c_str());
            log(line);
        }
        return true; // never break into a debugger inside a game
    }
};

// The fonts and the menu document. On Windows they are resources of this DLL (the same resource
// file as the DX DLL); elsewhere they are read from the source tree (tests), or from the folder
// named by NEURALALIAS_VK_ASSETS.
bool Asset(int id, const uint8_t*& bytes, size_t& size)
{
#if defined(_WIN32)
    static const int anchor = 0;
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&anchor),
                            &module))
        return false;
    HRSRC entry = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
    if (!entry) return false;
    HGLOBAL handle = LoadResource(module, entry);
    bytes = handle ? static_cast<const uint8_t*>(LockResource(handle)) : nullptr;
    size = SizeofResource(module, entry);
    return bytes && size;
#else
    static std::vector<uint8_t> kept[5]; // RmlUi reads the font bytes for as long as it runs
    const char* name = nullptr;
    int slot = 0;
    switch (id) {
    case kPoiseLight: name = "assets/fonts/poise/Poise-Light.ttf"; slot = 0; break;
    case kPoiseRegular: name = "assets/fonts/poise/Poise-Regular.ttf"; slot = 1; break;
    case kPoiseMedium: name = "assets/fonts/poise/Poise-Medium.ttf"; slot = 2; break;
    case kSharpeningWordmark: name = "assets/fonts/sharpening/NeuralAliasSharpening.ttf"; slot = 3; break;
    case kMenuDocument: name = "src/host_dx12/overlay/glass/menu.rml"; slot = 4; break;
    default: return false;
    }
    if (kept[slot].empty()) {
        const char* root = std::getenv("NEURALALIAS_VK_ASSETS");
        std::ifstream in(std::string(root && *root ? root : NA_SOURCE_DIR) + "/" + name, std::ios::binary);
        if (!in) return false;
        kept[slot].assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    bytes = kept[slot].data();
    size = kept[slot].size();
    return size != 0;
#endif
}

// What this stage adds to the DX menu's document: nothing is taken away or moved. Controls the
// document would show as working, but that Vulkan cannot do yet, get the document's own greyed-out
// look (class `na`) and stop taking the pointer (class `vkna`).
const char kExtraStyle[] =
    "<style>\n"
    ".vkna { pointer-events: none; tab-index: none; nav: none; }\n"
    ".vkna input.range { pointer-events: none; tab-index: none; nav: none; }\n"
    "#bar.open .more.vkna { opacity: 0.4; }\n"
    "#bar.open .c.vkna { opacity: 0.4; }\n"
    "</style>\n";

struct Shot {
    std::string path;           // tests: a PPM, written at once
    std::filesystem::path stem; // a capture: handed to the background writer once the copy has left the GPU
    std::string meta;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

struct Slot {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool used = false; // submitted at least once: the fence says whether that draw has finished
    VkSemaphore capture_wait = VK_NULL_HANDLE;
    bool capture_accepted = false;
    Shot capture;      // a captured picture still on its way through the GPU
};

struct Target {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    uint32_t w = 0, h = 0;
    bool readable = false;
    void* window = nullptr;
    bool drawable = false;
    std::vector<VkSemaphore> present_ready; // one per swapchain image, retained across renderer restarts
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers; // made with the running renderer's pass; empty when it is not running
};

struct State {
    // "40 frames as shown" and the report folder's pictures (the Debug menu).
    uint32_t capture_left = 0, capture_asked = 0, capture_taken = 0, capture_dropped = 0;
    std::vector<VkSemaphore> uncertain_waits; // retained until device teardown after a failed present
    double capture_at = 0; // not before this time, so the menu has gone from the pictures
    std::filesystem::path capture_dir;
    std::string capture_prefix;
    std::recursive_mutex mu; // the layer's services are called under it and may call back in (captures)
    Services services{};
    Api api{};               // the device the menu is for: the one that presents
    bool have_api = false;
    std::vector<Api> devices; // every live device the layer is on
    std::vector<Target> targets;

    // The running menu (made on first use, for one queue family and one picture format).
    bool started = false, start_failed = false;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkCommandPool pool = VK_NULL_HANDLE;
    Slot slots[kSlots];
    std::unique_ptr<System> system;
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<na::glass::View> view;
    Rml::Context* context = nullptr;
    bool rml_started = false;

    // Open or closed, and what the menu last saw of the mouse and controller.
    bool open = false, just_opened = false;
    bool hdr_target = false, paper_changed = false;
    bool tools_revealed = false; // Loupe and Split screen: out of the menu until Ctrl+Delete+Home (as on DX)
    void* window = nullptr;
    bool buttons[3] = {};
    uint32_t pad = 0, keys_down = 0;
    int mouse_x = -1, mouse_y = -1;
    float layout_w = 0, layout_h = 0, scale = 0;
    na::glass::Snapshot snapshot;

    // Counters for the log and tests.
    uint64_t frames = 0, skipped = 0, presents = 0;
    uint64_t logged_skipped = 0;
    std::string last_why;

    // Tests.
    bool test_input = false;
    float test_x = 0, test_y = 0;
    bool test_button = false;
    std::string shot_path;
};
// Never destroyed by the C runtime: it holds Vulkan objects of a device that may already be gone.
State& S()
{
    static State* s = new State;
    return *s;
}

void Say(State& s, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
void Say(State& s, const char* fmt, ...)
{
    if (!s.services.log) return;
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    s.services.log(line);
}

// One reason per change, not one per frame.
void Why(State& s, const char* why)
{
    if (s.open) { s.open = false; input::SetOpen(false); } // never hold game input for an invisible menu
    if (s.last_why == why) return;
    s.last_why = why;
    Say(s, "menu: not drawn: %s", why);
}

void FreeFramebuffers(State& s, Target& t)
{
    for (VkFramebuffer f : t.framebuffers)
        if (f) s.api.DestroyFramebuffer(s.api.device, f, nullptr);
    for (VkImageView v : t.views)
        if (v) s.api.DestroyImageView(s.api.device, v, nullptr);
    t.framebuffers.clear();
    t.views.clear();
}

// Every menu draw has left the GPU (called only outside play: start, stop, a swap chain going away).
void WaitForDraws(State& s)
{
    if (!s.started) return;
    for (Slot& slot : s.slots)
        if (slot.used && slot.fence) s.api.WaitForFences(s.api.device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
}

void Harvest(State& s, Slot& slot);
void Stop(State& s)
{
    if (!s.started && !s.rml_started && !s.renderer && !s.pool) return;
    WaitForDraws(s);
    for (Slot& slot : s.slots) Harvest(s, slot); // captured pictures still held are saved, not lost
    if (s.view) s.view->Destroy();
    if (s.rml_started) Rml::Shutdown(); // gives every texture and geometry back through the renderer
    s.rml_started = false;
    s.context = nullptr;
    for (Target& t : s.targets) FreeFramebuffers(s, t);
    if (s.renderer) {
        s.renderer->Collect(true);
        s.renderer->Destroy();
    }
    s.view.reset();
    s.renderer.reset();
    s.system.reset();
    for (Slot& slot : s.slots) {
        if (slot.fence) s.api.DestroyFence(s.api.device, slot.fence, nullptr);
        slot = Slot{};
    }
    if (s.pool) s.api.DestroyCommandPool(s.api.device, s.pool, nullptr); // frees the command buffers too
    s.pool = VK_NULL_HANDLE;
    s.started = false;
    s.layout_w = s.layout_h = s.scale = 0;
    s.mouse_x = s.mouse_y = -1;
    s.pad = s.keys_down = 0;
    for (bool& b : s.buttons) b = false;
}

bool Start(State& s, VkQueue queue, uint32_t family, VkFormat format, std::string& why)
{
    const Api& vk = s.api;
    s.queue = queue;
    s.family = family;
    s.format = format;

    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = family;
    if (vk.CreateCommandPool(vk.device, &pi, nullptr, &s.pool) != VK_SUCCESS) { why = "no command pool"; return false; }
    VkCommandBuffer cbs[kSlots] = {};
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = s.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = kSlots;
    if (vk.AllocateCommandBuffers(vk.device, &ai, cbs) != VK_SUCCESS) { why = "no command buffers"; return false; }
    for (uint32_t i = 0; i < kSlots; ++i) {
        // A command buffer a layer makes itself must be given to the loader before its first use.
        if (vk.set_loader_data) vk.set_loader_data(vk.device, cbs[i]);
        s.slots[i].cb = cbs[i];
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vk.CreateFence(vk.device, &fi, nullptr, &s.slots[i].fence) != VK_SUCCESS) {
            why = "no fence or semaphore";
            return false;
        }
    }

    s.system = std::make_unique<System>();
    s.system->log = s.services.log;
    s.renderer = std::make_unique<Renderer>();
    s.view = std::make_unique<na::glass::View>();
    RendererHost rh{};
    rh.api = &s.api;
    rh.queue = queue;
    rh.queue_family = family;
    rh.format = format;
    rh.slots = kSlots;
    std::string detail;
    if (!s.renderer->Create(rh, detail)) { why = "drawing could not be set up: " + detail; return false; }

    Rml::SetSystemInterface(s.system.get());
    Rml::SetRenderInterface(s.renderer.get());
    if (!Rml::Initialise()) { why = "RmlUi did not start"; return false; }
    s.rml_started = true;

    const struct { int id; Rml::Style::FontWeight weight; } faces[] = {
        {kPoiseLight, static_cast<Rml::Style::FontWeight>(300)},
        {kPoiseRegular, Rml::Style::FontWeight::Normal},
        {kPoiseMedium, static_cast<Rml::Style::FontWeight>(500)}};
    for (const auto& face : faces) {
        const uint8_t* bytes = nullptr;
        size_t size = 0;
        if (!Asset(face.id, bytes, size) ||
            !Rml::LoadFontFace({bytes, size}, "Poise", Rml::Style::FontStyle::Normal, face.weight, face.id == kPoiseRegular)) {
            why = "the Poise font (" + std::to_string(face.id) + ") could not be loaded";
            return false;
        }
    }
    const uint8_t* document = nullptr;
    size_t document_size = 0;
    if (!Asset(kMenuDocument, document, document_size)) { why = "the menu document (120) is missing"; return false; }
    std::string rml(reinterpret_cast<const char*>(document), document_size);
    if (const size_t head = rml.find("</head>"); head != std::string::npos) rml.insert(head, kExtraStyle);

    s.context = Rml::CreateContext("glass", Rml::Vector2i(1280, 720));
    if (!s.context) { why = "the menu's context could not be created"; return false; }
    if (!s.view->Create(s.context, rml, detail)) { why = detail; return false; }
    // The full text in the document is the fallback if the artwork cannot load.
    auto* heading = s.context->GetDocument(0)->GetElementById("sharpening-name");
    const uint8_t* lettering = nullptr;
    size_t lettering_size = 0;
    if (heading && Asset(kSharpeningWordmark, lettering, lettering_size) &&
        Rml::LoadFontFace({lettering, lettering_size}, "NeuralAliasSharpening", Rml::Style::FontStyle::Normal, Rml::Style::FontWeight::Normal)) {
        heading->SetClass("wordmark", true);
        heading->SetInnerRML("&#xE000;");
    }
    s.started = true;
    return true;
}

bool EnsureFramebuffers(State& s, Target& t)
{
    const Api& vk = s.api;
    if (!t.framebuffers.empty()) return true;
    if (t.images.empty()) {
        uint32_t n = 0;
        if (vk.GetSwapchainImagesKHR(vk.device, t.swapchain, &n, nullptr) != VK_SUCCESS || !n) return false;
        t.images.resize(n);
        if (vk.GetSwapchainImagesKHR(vk.device, t.swapchain, &n, t.images.data()) < VK_SUCCESS) { t.images.clear(); return false; }
        t.images.resize(n);
    }
    for (VkImage image : t.images) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = t.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (vk.CreateImageView(vk.device, &vi, nullptr, &view) != VK_SUCCESS) { FreeFramebuffers(s, t); return false; }
        t.views.push_back(view);
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = s.renderer->TargetPass();
        fi.attachmentCount = 1;
        fi.pAttachments = &view;
        fi.width = t.w;
        fi.height = t.h;
        fi.layers = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (vk.CreateFramebuffer(vk.device, &fi, nullptr, &fb) != VK_SUCCESS) { FreeFramebuffers(s, t); return false; }
        t.framebuffers.push_back(fb);
    }
    return true;
}

// How the screen reads the picture: 0 SDR, 1 HDR10 (PQ), 2 scRGB, 3 SDR through a format that
// encodes sRGB itself.
uint32_t ScreenOf(const Target& t)
{
    if (t.space == VK_COLOR_SPACE_HDR10_ST2084_EXT) return 1;
    if (t.space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) return 2;
    switch (t.format) {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 3;
    default: return 0;
    }
}

void Barrier(const Api& vk, VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    if (from == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) b.srcAccessMask = 0;
    if (to == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) b.dstAccessMask = 0;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    vk.CmdPipelineBarrier(cb, stages, stages, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// ---------------------------------------------------------------- what the menu shows
void SetGrey(Rml::Element* e)
{
    if (!e) return;
    if (!e->IsClassSet("na")) e->SetClass("na", true);
    if (!e->IsClassSet("vkna")) e->SetClass("vkna", true);
}

void GreySegment(Rml::ElementDocument* d, const char* id)
{
    Rml::Element* seg = d->GetElementById(id);
    if (!seg) return;
    for (int i = 0; i < seg->GetNumChildren(); ++i)
        if (Rml::Element* c = seg->GetChild(i); c->IsClassSet("opt")) SetGrey(c);
}

// The controls the document shows as working on its own; see kExtraStyle. Called every menu frame:
// rows the document makes and removes by itself come back without the classes.
void GreyOut(Rml::ElementDocument* d)
{
    if (auto* seg = d->GetElementById("dmseg")) {
        for (int i=0; i<seg->GetNumChildren(); ++i) {
            auto* e=seg->GetChild(i);
            const auto click=e->GetAttribute<Rml::String>("data-event-click", "");
            if (click=="set_dlss_model(12)" || click=="set_dlss_model(13)") SetGrey(e);
        }
        auto* label=seg->GetParentNode()->GetFirstChild();
        if (label && !label->IsClassSet("vk-model-explained")) {
            label->SetInnerRML("DLSS Model (Auto uses K)"); label->SetClass("vk-model-explained",true);
        }
    }
    GreySegment(d, "fmseg"); // Frame Gen Model
    GreySegment(d, "nmseg"); // Neural Rendering model
    Rml::ElementList found;
    d->GetElementsByClassName(found, "more"); // Loupe, Split screen ("More" itself stays)
    for (Rml::Element* e : found)
        if (e->GetAttribute<Rml::String>("data-event-click", "").rfind("loupe", 0) == 0) SetGrey(e);
}

void FillSnapshot(State& s)
{
    na::glass::Snapshot& n = s.snapshot;
    n.enabled = s.services.dlaa_on ? s.services.dlaa_on() : true;
    const int picture = s.services.picture ? s.services.picture() : 0;
    // The same words as DX: nothing while DLAA is simply on the picture.
    n.status = !n.enabled || picture == 2 ? na::glass::PictureStatus::Quiet
               : picture == 3 ? na::glass::PictureStatus::FailedToStart
                              : na::glass::PictureStatus::Preparing;
    if (n.levels.size() != 4) n.levels = {{"DLAA", true}, {"Quality", false}, {"Balanced", false}, {"Performance", false}};
    n.level = 0;
    n.native_dlss = false;
    n.sharpness_offered = true;
    n.sharpness = s.services.sharpness ? s.services.sharpness() : 0;
    n.dlss_model_offered = true;
    n.dlss_model = s.services.dlss_model ? s.services.dlss_model() : 255;
    n.jitter_r2 = s.services.jitter_r2 ? s.services.jitter_r2() : true;
    n.fg_offered = true;
    n.fg_can = false;
    n.fg_count = 0;
    n.fg_model_offered = true;
    n.fg_model = 0;
    n.nr_offered = true;
    n.nr_can = false;
    n.nr_on = false;
    n.nr_hdr = s.hdr_target;
    n.nr_paper_white = s.services.paper_white ? s.services.paper_white() : 200;
    n.upscaler_offered = true;
    n.upscaler = 0;
    n.dlss_offered = true;
    n.fsr_offered = false;
    n.lod_can = false;
    n.reflex_offered = false;
    n.reflex = 0;
    if (s.services.fill) s.services.fill(n);
    n.loupe_available = s.tools_revealed;
}

void ActEnabled(bool on)
{
    State& s = S();
    if (s.services.set_dlaa_on) s.services.set_dlaa_on(on);
    Say(s, "menu: the person switched DLAA %s", on ? "on" : "off");
}
void ActSharpness(int percent)
{
    State& s = S();
    if (s.snapshot.sharpness_offered && s.services.set_sharpness) s.services.set_sharpness(percent);
}
// A drag ended: the DX menu saves here, and so does this one.
void ActCommit()
{
    State& s = S();
    if (s.services.save) s.services.save();
    if (s.paper_changed) { s.paper_changed=false; Say(s,"menu: HDR brightness set to %d nits",s.services.paper_white ? s.services.paper_white() : 200); return; }
    Say(s, "menu: NeuralAlias Sharpening set to %d", s.services.sharpness ? s.services.sharpness() : 0);
}
// As the DX menu (glass_bridge.cpp, SetDlssModel): stored, saved, and DLSS is made again with it on the next frame.
void ActDlssModel(int model)
{
    State& s = S();
    if (!na::vk::ModelOffered(model)) return;
    const int v = model;
    if (s.snapshot.dlss_model_offered && s.services.set_dlss_model) s.services.set_dlss_model(v);
    if (s.services.save) s.services.save();
    Say(s, "menu: DLSS Model set to %s", v == 11 ? "K" : v == 10 ? "J" : "Automatic (K)");
}
void ActReflex(int mode)
{
    State& s = S();
    if (s.snapshot.reflex_offered && s.services.set_reflex) s.services.set_reflex(mode);
}
void ActLevel(int index)
{
    State& s = S();
    if (index >= 0 && size_t(index) < s.snapshot.levels.size() && s.snapshot.levels[index].offered && s.services.set_level) s.services.set_level(index);
}
void ActLod(int x100)
{
    State& s = S();
    if (s.snapshot.lod_can && s.services.set_lod) s.services.set_lod(x100);
}
void ActClose();
void ActDebug(int id)
{
    State& s = S();
    if (s.services.debug && s.services.debug(id) == 1) ActClose();
}
void SetOpen(State& s, bool open, const char* how);
void ActClose() { SetOpen(S(), false, "Close Menu / Escape"); }

void SetOpen(State& s, bool open, const char* how)
{
    if (s.open == open) return;
    s.open = open;
    s.just_opened = open;
    input::SetOpen(open);
    Say(s, "menu: %s (%s); the game's input paths guarded: %u", open ? "opened" : "closed", how, input::Guards());
    if (!open && (s.frames || s.skipped)) {
        const RendererStats& r = s.renderer ? s.renderer->Stats() : RendererStats{};
        Say(s, "menu: while open: %llu frames drawn, %llu skipped (no free drawing slot), glass %s%s%s, screen %u, colours follow the game %s",
            static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.skipped), r.frost ? "frosted" : "plain",
            r.frost ? "" : ": ", r.frost ? "" : r.frost_why, r.screen, r.tint ? "yes" : "no");
        s.frames = s.skipped = 0;
    }
}

void Key(State& s, Rml::Input::KeyIdentifier key, bool down)
{
    if (down) s.context->ProcessKeyDown(key, 0);
    else s.context->ProcessKeyUp(key, 0);
}

// One menu frame's input, clicks and layout: the DX menu's Update (glass_menu.cpp), step for step.
void Update(State& s, const input::Frame& in, bool frost, float layout_w, float layout_h, float scale)
{
    if (layout_w != s.layout_w || layout_h != s.layout_h) {
        s.context->SetDimensions(Rml::Vector2i(static_cast<int>(layout_w), static_cast<int>(layout_h)));
        s.layout_w = layout_w;
        s.layout_h = layout_h;
    }
    if (scale != s.scale) {
        s.context->SetDensityIndependentPixelRatio(scale);
        s.scale = scale;
    }
    na::glass::Actions actions{};
    actions.set_enabled = &ActEnabled;
    actions.close = &ActClose;
    actions.set_sharpness = &ActSharpness;
    actions.commit = &ActCommit;
    actions.set_dlss_model = &ActDlssModel;
    actions.set_nr_paper_white = [](int nits) {
        auto& state=S();
        if (state.hdr_target && state.services.set_paper_white) { state.services.set_paper_white(nits); state.paper_changed=true; }
    };
    actions.set_reflex = &ActReflex;
    actions.set_level = &ActLevel;
    actions.set_lod = &ActLod;
    actions.debug = &ActDebug;

    if (s.just_opened) {
        // Whatever was held when the menu opened belongs to the game, not to the menu.
        for (int b = 0; b < 3; ++b)
            if (s.buttons[b]) { s.context->ProcessMouseButtonUp(b, 0); s.buttons[b] = false; }
        s.pad = in.pad;
        s.view->Opened();
        s.renderer->Opened();
        s.just_opened = false;
    }
    if (in.have_mouse) {
        const int x = static_cast<int>(in.mouse_x), y = static_cast<int>(in.mouse_y);
        if (x != s.mouse_x || y != s.mouse_y) {
            s.context->ProcessMouseMove(x, y, 0);
            s.mouse_x = x;
            s.mouse_y = y;
        }
    }
    for (int b = 0; b < 3; ++b) {
        if (in.buttons[b] == s.buttons[b]) continue;
        s.buttons[b] = in.buttons[b];
        if (s.buttons[b]) s.context->ProcessMouseButtonDown(b, 0);
        else s.context->ProcessMouseButtonUp(b, 0);
    }
    if (in.wheel != 0) s.context->ProcessMouseWheel(-in.wheel, 0);

    const uint32_t pressed = in.pad & ~s.pad, released = s.pad & ~in.pad;
    s.pad = in.pad;
    const auto step = [&s](bool forward) {
        s.context->ProcessKeyDown(Rml::Input::KI_TAB, forward ? 0 : Rml::Input::KM_SHIFT);
        s.context->ProcessKeyUp(Rml::Input::KI_TAB, forward ? 0 : Rml::Input::KM_SHIFT);
    };
    const struct { uint32_t bit; Rml::Input::KeyIdentifier key; } keys[] = {
        {kPadUp, Rml::Input::KI_UP}, {kPadDown, Rml::Input::KI_DOWN}, {kPadLeft, Rml::Input::KI_LEFT},
        {kPadRight, Rml::Input::KI_RIGHT}, {kPadAccept, Rml::Input::KI_RETURN}};
    for (const auto& k : keys) {
        if (pressed & k.bit) {
            if (!s.view->ControlFocused()) step(true);
            else if (s.view->SliderFocused() && (k.bit == kPadUp || k.bit == kPadDown)) step(k.bit == kPadDown);
            else { Key(s, k.key, true); s.keys_down |= k.bit; }
        }
        if ((released & k.bit) && (s.keys_down & k.bit)) { Key(s, k.key, false); s.keys_down &= ~k.bit; }
    }
    if (pressed & kPadPrevious) step(false);
    if (pressed & kPadNext) step(true);
    if (in.escape || (pressed & kPadBack)) {
        if (s.view->MoreOpen()) s.view->SetMoreOpen(false);
        else ActClose();
    }

    FillSnapshot(s);
    s.view->SetFrosted(frost);
    s.view->SetPointer(in.draw_pointer && in.have_mouse, in.mouse_x, in.mouse_y);
    s.view->Update(s.snapshot, actions);
    s.context->Update();
    GreyOut(s.context->GetDocument(0));
    s.view->AfterLayout();
    s.context->Update();
}

// ---------------------------------------------------------------- tests: a picture of the menu
bool ShotBegin(State& s, const Target& t, VkCommandBuffer cb, VkImage image, Shot& shot)
{
    const Api& vk = s.api;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    const uint32_t bytes = na::vkcapture::BytesPerPixel(t.format);
    if (!bytes) return false;
    bi.size = static_cast<VkDeviceSize>(t.w) * t.h * bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vk.CreateBuffer(vk.device, &bi, nullptr, &shot.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    vk.GetBufferMemoryRequirements(vk.device, shot.buffer, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = vk.MemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == ~0u || vk.AllocateMemory(vk.device, &ai, nullptr, &shot.memory) != VK_SUCCESS ||
        vk.BindBufferMemory(vk.device, shot.buffer, shot.memory, 0) != VK_SUCCESS) {
        vk.DestroyBuffer(vk.device, shot.buffer, nullptr);
        if (shot.memory) vk.FreeMemory(vk.device, shot.memory, nullptr);
        shot = Shot{};
        return false;
    }
    shot.w = t.w;
    shot.h = t.h;
    shot.format = t.format;
    Barrier(vk, cb, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {t.w, t.h, 1};
    vk.CmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot.buffer, 1, &region);
    Barrier(vk, cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    return true;
}

void ShotEnd(State& s, Shot& shot, VkFence fence)
{
    const Api& vk = s.api;
    vk.WaitForFences(vk.device, 1, &fence, VK_TRUE, UINT64_MAX); // tests only
    void* mapped = nullptr;
    const bool bgr = shot.format == VK_FORMAT_B8G8R8A8_UNORM || shot.format == VK_FORMAT_B8G8R8A8_SRGB;
    const bool rgb = shot.format == VK_FORMAT_R8G8B8A8_UNORM || shot.format == VK_FORMAT_R8G8B8A8_SRGB;
    if ((bgr || rgb) && vk.MapMemory(vk.device, shot.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
        if (FILE* f = std::fopen(shot.path.c_str(), "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", shot.w, shot.h);
            const uint8_t* p = static_cast<const uint8_t*>(mapped);
            std::vector<uint8_t> row(static_cast<size_t>(shot.w) * 3);
            for (uint32_t y = 0; y < shot.h; ++y) {
                for (uint32_t x = 0; x < shot.w; ++x, p += 4) {
                    row[x * 3 + 0] = p[bgr ? 2 : 0];
                    row[x * 3 + 1] = p[1];
                    row[x * 3 + 2] = p[bgr ? 0 : 2];
                }
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
            Say(s, "menu: picture saved to %s", shot.path.c_str());
        }
        vk.UnmapMemory(vk.device, shot.memory);
    } else {
        Say(s, "menu: picture not saved (format %d)", static_cast<int>(shot.format));
    }
    vk.DestroyBuffer(vk.device, shot.buffer, nullptr);
    vk.FreeMemory(vk.device, shot.memory, nullptr);
    shot = Shot{};
}

// A captured picture whose copy has left the GPU: its bytes go to the background writer.
void Harvest(State& s, Slot& slot)
{
    Shot& shot = slot.capture;
    if (!shot.buffer) return;
    const Api& vk = s.api;
    void* mapped = nullptr;
    if (slot.capture_accepted && vk.MapMemory(vk.device, shot.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
        na::vkcapture::Job job;
        job.stem = shot.stem;
        job.w = shot.w;
        job.h = shot.h;
        job.format = shot.format;
        job.meta = shot.meta;
        const size_t bytes = static_cast<size_t>(shot.w) * shot.h * na::vkcapture::BytesPerPixel(shot.format);
        job.bytes.assign(static_cast<const uint8_t*>(mapped), static_cast<const uint8_t*>(mapped) + bytes);
        vk.UnmapMemory(vk.device, shot.memory);
        na::vkcapture::Writer::Get().Add(std::move(job));
    } else if (slot.capture_accepted) ++s.capture_dropped;
    slot.capture_accepted = false;
    vk.DestroyBuffer(vk.device, shot.buffer, nullptr);
    vk.FreeMemory(vk.device, shot.memory, nullptr);
    shot = Shot{};
}

} // namespace

void CaptureShown(uint32_t frames, uint32_t delay_ms, const char* folder_utf8, const char* prefix)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    s.capture_left = s.capture_asked = frames;
    s.capture_taken = s.capture_dropped = 0;
    s.capture_at = Seconds() + delay_ms / 1000.0;
    s.capture_dir = std::filesystem::u8path(folder_utf8 ? folder_utf8 : "");
    s.capture_prefix = prefix ? prefix : "shown";
}

ShownState CaptureShownState()
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    ShownState out;
    out.asked = s.capture_asked;
    out.taken = s.capture_taken;
    out.dropped = s.capture_dropped;
    out.left = s.capture_left;
    const double wait = s.capture_at - Seconds();
    out.wait_ms = s.capture_left && wait > 0 ? static_cast<uint32_t>(wait * 1000.0) : 0;
    return out;
}

void Configure(const Services& services)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    s.services = services;
}

void DeviceCreated(const Api& api)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    s.devices.push_back(api);
}

void DeviceDestroyed(VkDevice device)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    for (size_t i = 0; i < s.devices.size(); ++i)
        if (s.devices[i].device == device) { s.devices.erase(s.devices.begin() + static_cast<std::ptrdiff_t>(i)); break; }
    if (!s.have_api || s.api.device != device) return;
    if (s.open) SetOpen(s, false, "the game closed its device");
    Stop(s);
    for (Target& t : s.targets) for (auto sem : t.present_ready) if (sem) s.api.DestroySemaphore(device, sem, nullptr);
    for (auto sem : s.uncertain_waits) if (sem) s.api.DestroySemaphore(device, sem, nullptr);
    s.uncertain_waits.clear();
    s.targets.clear();
    s.have_api = false;
    input::SetWindow(nullptr, nullptr); // the game's window gets its own procedure back
    s.window = nullptr;
}

void SwapchainCreated(VkDevice device, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& made, bool readable, void* window)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (!s.have_api) {
        // The menu belongs to the device that makes a swap chain (a game may make others first).
        for (const Api& a : s.devices)
            if (a.device == device) { s.api = a; s.have_api = true; s.start_failed = false; }
    }
    if (!s.have_api || s.api.device != device) return;
    Target t;
    t.device = device;
    t.swapchain = swapchain;
    t.format = made.imageFormat;
    t.space = made.imageColorSpace;
    t.w = made.imageExtent.width;
    t.h = made.imageExtent.height;
    t.drawable = (made.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !(made.flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR) && made.imageArrayLayers == 1;
    t.readable = readable;
    t.window = window;
    s.targets.push_back(std::move(t));
    if (window && window != s.window) {
        s.window = window;
        input::SetWindow(window, s.services.log);
    }
    Say(s, "menu: swap chain %ux%u format %d colour space %d: %s; press Home in the game to open the menu", made.imageExtent.width, made.imageExtent.height,
        static_cast<int>(made.imageFormat), static_cast<int>(made.imageColorSpace),
        readable ? "the picture can be read (frosted glass, colours follow the game)" : "the picture cannot be read (plain glass)");
}

void SwapchainDestroyed(VkDevice device, VkSwapchainKHR swapchain)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (!s.have_api || s.api.device != device) return;
    for (size_t i = 0; i < s.targets.size(); ++i) {
        if (s.targets[i].swapchain != swapchain) continue;
        if (!s.targets[i].framebuffers.empty()) {
            WaitForDraws(s); // a menu draw may still be writing to its pictures
            FreeFramebuffers(s, s.targets[i]);
        }
        for (auto sem : s.targets[i].present_ready) if (sem) s.api.DestroySemaphore(device, sem, nullptr);
        s.targets.erase(s.targets.begin() + static_cast<std::ptrdiff_t>(i));
        break;
    }
}

bool Present(VkDevice device, VkQueue queue, uint32_t queue_family, bool queue_draws, const VkPresentInfoKHR& present, VkSemaphore* wait)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (!s.have_api || s.api.device != device) return false;
    ++s.presents;

    input::Frame in{};
    input::Poll(s.open, in);
    if (in.toggle) SetOpen(s, !s.open, "Home key");
    if (in.reveal) {
        s.tools_revealed = !s.tools_revealed;
        Say(s, "menu: Ctrl+Delete+Home: Loupe and Split screen %s", s.tools_revealed ? "shown" : "put away");
    }
    // A capture goes on with the menu closed: the same steps, with nothing drawn.
    const bool pending_capture = std::any_of(std::begin(s.slots), std::end(s.slots), [](const Slot& slot){ return slot.capture_wait != VK_NULL_HANDLE; });
    const bool capturing = s.capture_left && !pending_capture && Seconds() >= s.capture_at;
    if (s.capture_left && Seconds() > s.capture_at + 30.0) { // nothing could be captured for half a minute: given up, and said
        Say(s, "menu: capture given up with %u of %u pictures taken (%s)", s.capture_taken, s.capture_asked, s.last_why.empty() ? "no free drawing slot" : s.last_why.c_str());
        s.capture_left = 0;
    }
    if (s.started)
        for (uint32_t i = 0; i < kSlots; ++i)
            if (s.slots[i].capture.buffer && !s.slots[i].capture_wait && s.api.GetFenceStatus(s.api.device, s.slots[i].fence) == VK_SUCCESS) Harvest(s, s.slots[i]);
    if (!s.open && !capturing) return false;
    if (present.swapchainCount != 1 || !wait) { Why(s, "no single drawable presentation target"); return false; }
    Target* target = nullptr;
    for (Target& t : s.targets)
        if (t.swapchain == present.pSwapchains[0]) target = &t;
    if (!target) { Why(s, "the picture being shown belongs to a swap chain the layer did not see being made"); return false; }
    if (!target->drawable) { Why(s, "the swap chain cannot accept an unprotected single-layer colour draw"); return false; }
    if (queue_family == ~0u) { Why(s, "the queue the game presents on was fetched in a way the layer did not see"); return false; }
    if (!queue_draws) { Why(s, "the queue the game presents on cannot draw"); return false; }
    if (!s.api.Complete()) { Why(s, "this device lacks a Vulkan function the menu needs"); return false; }

    if (s.started && (s.format != target->format || s.family != queue_family || s.queue != queue)) {
        if (s.renderer && !s.renderer->UploadsComplete()) return false;
        for (const auto& slot : s.slots)
            if (slot.used && s.api.GetFenceStatus(device, slot.fence) != VK_SUCCESS) return false;
        Stop(s);
    }
    if (!s.started) {
        if (s.start_failed) { Why(s, "the menu renderer could not start"); return false; }
        std::string why;
        const double begin = Seconds();
        if (!Start(s, queue, queue_family, target->format, why)) {
            Stop(s);
            s.start_failed = false; // close this attempt; pressing Home retries
            Why(s, why.c_str());
            Say(s, "menu: could not start: %s", why.c_str());
            return false;
        }
        s.just_opened = true;
        Say(s, "menu: started in %.0f ms (picture format %d, queue family %u)", (Seconds() - begin) * 1000.0, static_cast<int>(target->format), queue_family);
    }
    if (!EnsureFramebuffers(s, *target)) { Why(s, "the swap chain's pictures could not be prepared for drawing"); return false; }
    const uint32_t image_index = present.pImageIndices[0];
    if (image_index >= target->framebuffers.size()) return false;
    target->present_ready.resize(target->images.size(), VK_NULL_HANDLE);
    VkSemaphore& ready = target->present_ready[image_index];
    if (!ready) {
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (s.api.CreateSemaphore(device, &info, nullptr, &ready) != VK_SUCCESS) return false;
    }

    // A slot whose last draw has left the GPU. Never wait for one: the game is playing.
    const Api& vk = s.api;
    int free_slot = -1;
    bool all_complete = true;
    for (uint32_t i = 0; i < kSlots; ++i) {
        const bool finished = !s.slots[i].capture_wait && (!s.slots[i].used || vk.GetFenceStatus(vk.device, s.slots[i].fence) == VK_SUCCESS);
        if (finished && free_slot < 0) free_slot = static_cast<int>(i);
        all_complete = all_complete && finished;
    }
    if (free_slot < 0) {
        if (++s.skipped == 1 || s.skipped % 600 == 0) Say(s, "menu: a frame was skipped: every drawing slot is still on the GPU (%llu so far)", static_cast<unsigned long long>(s.skipped));
        return false;
    }
    Slot& slot = s.slots[free_slot];

    // Input: the window's client pixels to the picture's pixels (they differ when the game scales).
    if (s.test_input) {
        in.have_mouse = true;
        in.mouse_x = s.test_x;
        in.mouse_y = s.test_y;
        in.buttons[0] = s.test_button;
        in.draw_pointer = true;
    } else if (in.have_mouse && in.client_w >= 1 && in.client_h >= 1) {
        in.mouse_x *= static_cast<float>(target->w) / in.client_w;
        in.mouse_y *= static_cast<float>(target->h) / in.client_h;
    }
    const float w = static_cast<float>(target->w), h = static_cast<float>(target->h);
    // Designed on a 1080-line screen; the same rule as the DX menu (overlay.cpp, glass_frame_locked).
    float scale = (kMenuScale / 1.25f) * (std::min)(h, 1440.0f) / 1080.0f;
    scale = na::glass::FitScale(scale, w); // the DX menu's rule: smaller where the full strip does not fit
    const uint32_t encoding = ScreenOf(*target);
    s.hdr_target = encoding == 1 || encoding == 2;
    if (s.open) Update(s, in, target->readable, w, h, scale);
    if (!s.open && !capturing) return false; // closed by this frame's click or key
    const bool draw = s.open;

    const VkImage image = target->images[image_index];
    vk.ResetCommandBuffer(slot.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk.BeginCommandBuffer(slot.cb, &bi) != VK_SUCCESS) { Why(s, "the menu's command buffer could not be begun"); return false; }
    Barrier(vk, slot.cb, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    s.renderer->Collect(all_complete);
    s.renderer->SetScreen(encoding, static_cast<float>((std::min)(400, s.services.paper_white ? s.services.paper_white() : 200)));
    const bool drawn = draw && s.renderer->Begin(slot.cb, static_cast<uint32_t>(free_slot), s.layout_w, s.layout_h, target->w, target->h,
                                                 target->framebuffers[image_index], target->readable ? image : VK_NULL_HANDLE);
    if (drawn) {
        s.context->Render();
        s.renderer->End();
    }
    Shot shot;
    if (drawn && !s.shot_path.empty() && target->readable) {
        shot.path = s.shot_path;
        s.shot_path.clear();
        if (!ShotBegin(s, *target, slot.cb, image, shot)) shot = Shot{};
    }
    Shot capture;
    if (capturing && !shot.buffer) {
        if (!target->readable || !na::vkcapture::BytesPerPixel(target->format)) {
            Say(s, "menu: capture not possible: %s", target->readable ? "the picture's format is not one the capture can save" : "this game's shown pictures cannot be copied");
            s.capture_left = 0;
        } else if (ShotBegin(s, *target, slot.cb, image, capture)) {
            char name[64];
            std::snprintf(name, sizeof name, "%s-%03u", s.capture_prefix.c_str(), s.capture_taken + 1);
            capture.stem = s.capture_dir / name;
            char meta[160];
            std::snprintf(meta, sizeof meta, "The picture as shown, present %llu, screen %u (0 SDR, 1 HDR10, 2 scRGB, 3 sRGB format)", static_cast<unsigned long long>(s.presents), ScreenOf(*target));
            capture.meta = meta;
        } else ++s.capture_dropped;
    }
    Barrier(vk, slot.cb, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vk.EndCommandBuffer(slot.cb);

    // The draw waits for what the present was to wait for, and the present waits for the draw.
    std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = present.waitSemaphoreCount;
    si.pWaitSemaphores = present.pWaitSemaphores;
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot.cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &ready;
    vk.ResetFences(vk.device, 1, &slot.fence);
    if (vk.QueueSubmit(queue, 1, &si, slot.fence) != VK_SUCCESS) {
        // Nothing was handed to the GPU: the present goes down exactly as the game asked.
        slot.used = false;
        if (shot.buffer) { vk.DestroyBuffer(vk.device, shot.buffer, nullptr); vk.FreeMemory(vk.device, shot.memory, nullptr); }
        if (capture.buffer) { vk.DestroyBuffer(vk.device, capture.buffer, nullptr); vk.FreeMemory(vk.device, capture.memory, nullptr); }
        Why(s, "the menu's drawing could not be handed to the GPU");
        return false;
    }
    slot.used = true;
    if (shot.buffer) ShotEnd(s, shot, slot.fence);
    if (capture.buffer) {
        slot.capture = std::move(capture);
        slot.capture_wait = ready;
        slot.capture_accepted = false;
    }
    if (drawn) {
        ++s.frames;
        s.last_why.clear();
    } else if (draw) {
        Why(s, "the drawing part refused this frame");
    }
    *wait = ready;
    return true;
}

void PresentComplete(VkDevice device, VkSwapchainKHR chain, uint32_t image, VkSemaphore ready, VkResult result)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (!s.have_api || s.api.device != device) return;
    const bool accepted = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
    if (!accepted) for (auto& t : s.targets) {
        if (t.swapchain == chain && image < t.present_ready.size() && t.present_ready[image] == ready) {
            s.uncertain_waits.push_back(ready);
            t.present_ready[image] = VK_NULL_HANDLE;
        }
    }
    for (auto& slot : s.slots) if (slot.capture_wait == ready) {
        slot.capture_wait = VK_NULL_HANDLE;
        slot.capture_accepted = accepted;
        if (!accepted) { ++s.capture_dropped; break; }
        ++s.capture_taken;
        if (s.capture_left && --s.capture_left == 0) Say(s, "menu: capture: %u pictures accepted for presentation", s.capture_taken);
        break;
    }
}

int Test(int what, int a, int b, char* text, size_t text_size)
{
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    switch (what) {
    case 0:
        s.test_input = true;
        SetOpen(s, a != 0, "test");
        return 1;
    case 1:
        s.test_input = true;
        s.test_x = static_cast<float>(a);
        s.test_y = static_cast<float>(b);
        return 1;
    case 2:
        s.test_input = true;
        s.test_button = a != 0;
        return 1;
    case 3: {
        if (!s.context || !text || !text_size) return 0;
        Rml::ElementDocument* d = s.context->GetDocument(0);
        Rml::Element* e = nullptr;
        if (text[0] == '#') {
            e = d->GetElementById(text + 1);
            for (int i = 0, seen = 0; e && a > 0 && i < e->GetNumChildren(); ++i) // the a-th choice inside it
                if (e->GetChild(i)->IsClassSet("opt") && ++seen == a) { e = e->GetChild(i); break; }
        }
        else if (text[0] == '.') {
            Rml::ElementList found;
            d->GetElementsByClassName(found, text + 1);
            int seen = 0; // only what is shown counts: the page keeps rows it hides
            for (Rml::Element* f : found)
                if (f->IsVisible(true) && seen++ == (a < 0 ? 0 : a)) { e = f; break; }
        }
        if (!e || !e->IsVisible(true)) return 0;
        const Rml::Vector2f at = e->GetAbsoluteOffset(Rml::BoxArea::Border), size = e->GetBox().GetSize(Rml::BoxArea::Border);
        bool grey = false;
        for (Rml::Element* p = e; p && !grey; p = p->GetParentNode()) grey = p->IsClassSet("na") || p->IsClassSet("vkna");
        std::snprintf(text, text_size, "%d %d %d %d %d", static_cast<int>(at.x), static_cast<int>(at.y), static_cast<int>(size.x), static_cast<int>(size.y),
                      grey ? 1 : 0);
        return 1;
    }
    case 4: {
        if (!text || !text_size) return 0;
        const RendererStats r = s.renderer ? s.renderer->Stats() : RendererStats{};
        std::snprintf(text, text_size, "open=%d started=%d frames=%llu skipped=%llu draws=%u triangles=%u frost=%d tint=%d screen=%u failures=%llu moving=%d",
                      s.open ? 1 : 0, s.started ? 1 : 0, static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.skipped), r.draws,
                      r.triangles, r.frost ? 1 : 0, r.tint ? 1 : 0, r.screen, static_cast<unsigned long long>(r.failures),
                      s.view && s.view->Animating() ? 1 : 0);
        return 1;
    }
    case 7:
        if (!text) return 0;
        if (s.open && !b) SetOpen(s, false, "fixture capture");
        CaptureShown(1, 0, text, "shown");
        return 1;
    case 5:
        if (!text) return 0;
        s.shot_path = text;
        return 1;
    case 6: // what Ctrl+Delete+Home does
        s.tools_revealed = !s.tools_revealed;
        return 1;
    default: return 0;
    }
}

} // namespace na::vkmenu
