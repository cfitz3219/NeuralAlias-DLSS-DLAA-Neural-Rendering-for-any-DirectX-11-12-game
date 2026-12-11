// Off-screen preview of the glass Home menu: loads the same menu.rml and glass_view.cpp the game
// uses, runs them in RmlUi with its stock OpenGL 3 renderer, and writes PPM pictures at chosen
// times. For designing and checking the menu document without a game or a Windows build.
// Build and use: see README.md beside this file.
#include "../../../src/host_dx12/overlay/glass/glass_fringe.hpp"
#include "../../../src/host_dx12/overlay/glass/glass_images.hpp"
#include "../../../src/host_dx12/overlay/glass/glass_view.hpp"

#include <RmlUi/Core.h>
#include <RmlUi_Renderer_GL3.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
struct GLFWwindow;
int glfwInit(void);
void glfwWindowHint(int hint, int value);
GLFWwindow* glfwCreateWindow(int w, int h, const char* title, void* monitor, GLFWwindow* share);
void glfwMakeContextCurrent(GLFWwindow* w);
void* glfwGetProcAddress(const char* name);
void glfwTerminate(void);
void glReadPixels(int x, int y, int w, int h, unsigned format, unsigned type, void* data);
void glClearColor(float r, float g, float b, float a);
}

namespace {

double g_time = 0;

struct System final : Rml::SystemInterface {
    double GetElapsedTime() override { return g_time; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override
    {
        std::fprintf(stderr, "[rmlui %d] %s\n", static_cast<int>(type), message.c_str());
        return true;
    }
};

struct Renderer final : RenderInterface_GL3 {
    Rml::TextureHandle LoadTexture(Rml::Vector2i& size, const Rml::String& source) override
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (na::glass::GenerateImage(source.c_str(), rgba, w, h)) {
            size = {w, h};
            return GenerateTexture({rgba.data(), rgba.size()}, size);
        }
        return RenderInterface_GL3::LoadTexture(size, source);
    }
    // The same edge smoothing the game-side renderer applies, so its effect is seen here too.
    int smoothed = 0;
    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> v, Rml::Span<const int> i) override
    {
        std::vector<Rml::Vertex> vertices(v.begin(), v.end());
        std::vector<int> indices(i.begin(), i.end());
        smoothed += na::glass::AddSmoothEdge(vertices, indices, 1.0f);
        return RenderInterface_GL3::CompileGeometry({vertices.data(), vertices.size()}, {indices.data(), indices.size()});
    }
    // What the menu document asks of a renderer, counted, so the game-side renderer's feature
    // list can be checked against it (printed at exit).
    int clip_masks = 0, layers = 0, filters = 0, transforms = 0, scissors = 0, textures = 0;
    std::string shaders;
    void EnableClipMask(bool enable) override { clip_masks += enable; RenderInterface_GL3::EnableClipMask(enable); }
    Rml::LayerHandle PushLayer() override { ++layers; return RenderInterface_GL3::PushLayer(); }
    Rml::CompiledFilterHandle CompileFilter(const Rml::String& name, const Rml::Dictionary& p) override { ++filters; return RenderInterface_GL3::CompileFilter(name, p); }
    void SetTransform(const Rml::Matrix4f* m) override { transforms += m != nullptr; RenderInterface_GL3::SetTransform(m); }
    void EnableScissorRegion(bool enable) override { scissors += enable; RenderInterface_GL3::EnableScissorRegion(enable); }
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> d, Rml::Vector2i s) override { ++textures; return RenderInterface_GL3::GenerateTexture(d, s); }
    Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& p) override
    {
        if (shaders.find(name) == std::string::npos) shaders += name + " ";
        return RenderInterface_GL3::CompileShader(name, p);
    }
};

std::string ReadFile(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

void WritePpm(const std::string& path, int w, int h)
{
    std::vector<unsigned char> px(static_cast<size_t>(w) * h * 4);
    glReadPixels(0, 0, w, h, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, px.data());
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << w << " " << h << "\n255\n";
    for (int y = h - 1; y >= 0; --y)
        for (int x = 0; x < w; ++x) f.write(reinterpret_cast<const char*>(&px[(static_cast<size_t>(y) * w + x) * 4]), 3);
}

const char* kBackdrop = R"(<rml><head><style>
body { width: 100%; height: 100%; decorator: linear-gradient(180deg, #1c2c47 0%, #4d6c8c 32%, #c99a7c 54%, #ecc48f 61%, #6f7f86 76%, #22372f 86%, #101a16 100%); }
</style></head><body/></rml>)";

} // namespace

// usage: glass-preview <repo root> <out dir> <width> <height> [script]
// script: comma-separated steps, each "t=<seconds>" (advance and save a picture),
// "level=<n>", "more", "sharp=<n>", "fg", "stop", "off", "fold", "open", "tab", "right", "enter", "click=<x>:<y>", "hover=<x>:<y>".
int main(int argc, char** argv)
{
    if (argc < 5) { std::fprintf(stderr, "usage: glass-preview <repo> <out> <w> <h> [script]\n"); return 2; }
    const std::string repo = argv[1], out = argv[2];
    const int w = std::atoi(argv[3]), h = std::atoi(argv[4]);
    const std::string script = argc > 5 ? argv[5] : "open,t=0.2,t=0.5,t=1.0,t=2.0,more,t=2.6";

    if (!glfwInit()) { std::fprintf(stderr, "no window system\n"); return 1; }
    glfwWindowHint(0x00022002, 3); glfwWindowHint(0x00022003, 3);   // context 3.3
    glfwWindowHint(0x00022008, 0x00032001);                         // core profile
    glfwWindowHint(0x00020004, 0);                                  // not visible
    GLFWwindow* window = glfwCreateWindow(w, h, "glass-preview", nullptr, nullptr);
    if (!window) { std::fprintf(stderr, "no OpenGL 3.3 context\n"); return 1; }
    glfwMakeContextCurrent(window);
    Rml::String gl_message;
    if (!RmlGL3::Initialize(&gl_message)) { std::fprintf(stderr, "OpenGL load failed\n"); return 1; }

    System system;
    Renderer renderer;
    renderer.SetViewport(w, h);
    Rml::SetSystemInterface(&system);
    Rml::SetRenderInterface(&renderer);
    Rml::Initialise();
    const char* faces[][2] = {{"assets/fonts/poise/Poise-Light.ttf", "300"}, {"assets/fonts/poise/Poise-Regular.ttf", "400"}, {"assets/fonts/poise/Poise-Medium.ttf", "500"}};
    for (auto& face : faces)
        Rml::LoadFontFace(repo + "/" + face[0], "Poise", Rml::Style::FontStyle::Normal, static_cast<Rml::Style::FontWeight>(std::atoi(face[1])));
    const bool wordmark = Rml::LoadFontFace(repo + "/assets/fonts/sharpening/NeuralAliasSharpening.ttf", "NeuralAliasSharpening", Rml::Style::FontStyle::Normal, Rml::Style::FontWeight::Normal);
    Rml::Context* context = Rml::CreateContext("menu", {w, h});
    context->SetDensityIndependentPixelRatio(na::glass::FitScale(static_cast<float>(h < 1440 ? h : 1440) / 1080.0f, float(w)));
    if (Rml::ElementDocument* backdrop = context->LoadDocumentFromMemory(kBackdrop)) backdrop->Show();

    na::glass::Snapshot snap;
    snap.game = "Preview";
    snap.status = na::glass::PictureStatus::Upscaled;
    snap.levels = {{"DLAA", true}, {"Quality", true}, {"Performance", true}};
    snap.level = 1;
    snap.fg_offered = snap.fg_can = true;
    snap.fg_count = 1;
    snap.fg_model = 2;
    snap.nr_offered = snap.nr_can = snap.nr_on = true;
    snap.nr_model = 0;
    snap.nr_strength = 50;
    snap.nr_style_count = 3;
    snap.nr_hdr = false;
    snap.lod_x100 = 158;
    snap.debug_capture = {{1, "DLAA frames, in and out", "Capture 8", false, true}, {2, "40 frames as shown", "Capture", false, true}, {3, "Debug folder for a report", "Record", false, true}};
    snap.debug_diagnose = {{4, "Show what DLAA is given", "Off", false, true}, {5, "Smear test, about 20 s", "Start", false, true}, {6, "GPU breadcrumbs for crashes", "On", true, true}, {7, "NVIDIA DLSS indicator", "Off", false, true}, {8, "Jitter pattern", "R2", false, true}};
    snap.debug_note = "Saved under LocalAppData\\NeuralAlias\\captures.";
    snap.lod_word = "Applied";
    static na::glass::Snapshot* g_snap = &snap;
    na::glass::Actions actions;
    actions.loupe = [](int action) {
        if (action != 0 && action != 3) return;
        const bool split = action == 3;
        g_snap->loupe_open = !g_snap->loupe_open || g_snap->loupe_split != split;
        g_snap->loupe_split = split && g_snap->loupe_open;
        g_snap->loupe_note = g_snap->loupe_open ? "Comparison preview" : "";
        g_snap->loupe_ready = g_snap->loupe_open;
    };
    actions.set_color_contrast = [](bool on) { g_snap->color_contrast = on; };
    actions.set_sharpness = [](int v) { g_snap->sharpness = v; };
    actions.set_nr_style = [](int v) { g_snap->nr_style = v; };
    actions.set_nr_strength = [](int v) { g_snap->nr_strength = v; };
    actions.set_nr_paper_white = [](int v) { g_snap->nr_paper_white = v; };
    actions.set_level = [](int i) {
        if (i < 0 || static_cast<size_t>(i) >= g_snap->levels.size()) return;
        std::fprintf(stderr, "action: level %d\n", i);
        g_snap->level = i;
        g_snap->status = i ? na::glass::PictureStatus::Upscaled : na::glass::PictureStatus::Quiet;
    };
    actions.commit = [] { std::fprintf(stderr, "action: commit (sharpness %d)\n", g_snap->sharpness); };
    actions.set_frame_generation = [](int n) { std::fprintf(stderr, "action: frame generation %d\n", n); g_snap->fg_count = n; };
    actions.set_frame_gen_model = [](int m) { std::fprintf(stderr, "action: frame gen model %d\n", m); g_snap->fg_model = m; };
    actions.set_dlss_model = [](int m) { g_snap->dlss_model = m; };
    actions.set_lod = [](int v) { g_snap->lod_x100 = v; };
    snap.upscaler_offered = true;
    // As the program answers: the other family's own controls (FSR 3.1 has no x3, no models, no Neural Rendering).
    actions.set_upscaler = [](int family) {
        std::fprintf(stderr, "action: upscaler %d\n", family);
        const bool fsr = family == 1;
        g_snap->upscaler = family;
        g_snap->levels[0].name = fsr ? "FSR Native AA" : "DLAA";
        g_snap->nr_offered = !fsr;
        if (fsr && g_snap->fg_count > 1) g_snap->fg_count = 1;
        g_snap->status = g_snap->level == 0 ? na::glass::PictureStatus::Quiet : na::glass::PictureStatus::Upscaled;
        for (auto& r : g_snap->debug_diagnose) if (r.id == 4) r.label = fsr ? "Show what FSR is given" : "Show what DLAA is given";
    };
    actions.debug = [](int id) { std::fprintf(stderr, "action: debug %d\n", id); };
    actions.set_enabled = [](bool on) { std::fprintf(stderr, "action: enabled %d\n", on); g_snap->enabled = on; };

    na::glass::View view;
    std::string error;
    if (!view.Create(context, ReadFile(repo + "/src/host_dx12/overlay/glass/menu.rml"), error)) {
        std::fprintf(stderr, "menu: %s\n", error.c_str());
        return 1;
    }
    // as the game does: the lettering replaces the plain text when its font loaded
    if (wordmark)
        for (int d = 0; d < context->GetNumDocuments(); ++d)
            if (Rml::Element* heading = context->GetDocument(d)->GetElementById("sharpening-name")) {
                heading->SetClass("wordmark", true);
                heading->SetInnerRML("&#xE000;");
            }

    const auto frame = [&] {
        view.Update(snap, actions);
        context->Update();
        view.AfterLayout();
        context->Update();
        renderer.BeginFrame();
        renderer.Clear();
        context->Render();
        renderer.EndFrame();
    };
    frame();
    int shot = 0;
    std::stringstream steps(script);
    std::string step;
    while (std::getline(steps, step, ',')) {
        if (step == "open") { view.Opened(); frame(); }
        else if (step == "tools") snap.loupe_available = !snap.loupe_available;
        else if (step == "more") view.SetMoreOpen(!view.MoreOpen());
        else if (step == "fg") snap.fg_count = (snap.fg_count + 1) % 3;
        else if (step == "fsr_installed") snap.fsr_offered = true;   // AMD's files are beside NeuralAlias
        else if (step == "no_dlss") snap.dlss_offered = false;       // a card that is not NVIDIA's
        else if (step == "tab") { context->ProcessKeyDown(Rml::Input::KI_TAB, 0); context->ProcessKeyUp(Rml::Input::KI_TAB, 0); }
        else if (step == "right") { context->ProcessKeyDown(Rml::Input::KI_RIGHT, 0); context->ProcessKeyUp(Rml::Input::KI_RIGHT, 0); }
        else if (step == "enter") { context->ProcessKeyDown(Rml::Input::KI_RETURN, 0); context->ProcessKeyUp(Rml::Input::KI_RETURN, 0); }
        else if (step.rfind("click=", 0) == 0) { // click=<x>:<y>
            const int x = std::atoi(step.c_str() + 6), y = std::atoi(step.c_str() + step.find(':') + 1);
            context->ProcessMouseMove(x, y, 0); frame();
            context->ProcessMouseButtonDown(0, 0); frame();
            context->ProcessMouseButtonUp(0, 0); frame();
        }
        else if (step == "preparing") snap.status = na::glass::PictureStatus::Preparing;
        else if (step == "stop") {
            snap.status = na::glass::PictureStatus::FailedToStart;
        }
        else if (step == "off") {  // DLAA switched off: the tools that need it running are dimmed
            snap.enabled = false;
            snap.status = na::glass::PictureStatus::Quiet;
            for (auto& r : snap.debug_capture) if (r.id == 1) r.available = false;
            for (auto& r : snap.debug_diagnose) if (r.id == 4 || r.id == 5) r.available = false;
        }
        else if (step == "fold") {
            snap.status = na::glass::PictureStatus::UpscaledShaders;
        }
        else if (step.rfind("hover=", 0) == 0) { // hover=<x>:<y>
            context->ProcessMouseMove(std::atoi(step.c_str() + 6), std::atoi(step.c_str() + step.find(':') + 1), 0);
            frame();
        }
        else if (step.rfind("level=", 0) == 0) actions.set_level(std::atoi(step.c_str() + 6));
        else if (step.rfind("hdr=", 0) == 0) snap.nr_hdr = std::atoi(step.c_str() + 4) != 0;
        else if (step.rfind("sharp=", 0) == 0) snap.sharpness = std::atoi(step.c_str() + 6);
        else if (step.rfind("t=", 0) == 0) {
            const double until = std::atof(step.c_str() + 2);
            while (g_time < until) { // 120 steps a second, as a game would drive it
                g_time += 1.0 / 120.0;
                frame();
            }
            char name[64];
            std::snprintf(name, sizeof name, "/shot%02d_t%.2f.ppm", shot++, until);
            WritePpm(out + name, w, h);
        }
    }
    std::fprintf(stderr, "still moving at the end: %s; a control has the focus: %s\n", view.Animating() ? "yes" : "no", view.ControlFocused() ? "yes" : "no");
    std::fprintf(stderr, "renderer use: smoothed_meshes=%d clip_masks=%d layers=%d filters=%d transforms=%d scissors=%d textures=%d shaders=[%s]\n",
                 renderer.smoothed, renderer.clip_masks, renderer.layers, renderer.filters, renderer.transforms, renderer.scissors, renderer.textures, renderer.shaders.c_str());
    view.Destroy();
    Rml::Shutdown();
    RmlGL3::Shutdown();
    glfwTerminate();
    return 0;
}
