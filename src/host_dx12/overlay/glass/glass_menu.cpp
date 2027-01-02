#include "core/stall_watch.hpp"
#include "glass_menu.hpp"

#include "glass_renderer.hpp"
#include "glass_view.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <RmlUi/Core.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include "glass_pad.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>

namespace na::glass {
namespace {

constexpr WORD kPoiseLight = 110, kPoiseRegular = 111, kPoiseMedium = 112, kMenuDocument = 120; // poise.rc.in
constexpr WORD kSharpeningWordmark = 114;

double Seconds()
{
    static LARGE_INTEGER frequency = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(frequency.QuadPart);
}

struct System final : Rml::SystemInterface {
    void (*log)(const char*) = nullptr;
    double start = Seconds();
    bool manual = false; // tests drive the clock themselves
    double manual_time = 0;
    double GetElapsedTime() override { return manual ? manual_time : Seconds() - start; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override
    {
        if (log && type != Rml::Log::LT_DEBUG) {
            char line[400];
            std::snprintf(line, sizeof line, "rmlui type=%d text=\"%.340s\"", static_cast<int>(type), message.c_str());
            log(line);
        }
        return true; // never break into a debugger inside a game
    }
};

// A resource of the module this code was linked into (either proxy DLL, or a test program).
bool Resource(WORD id, const uint8_t*& bytes, size_t& size)
{
    static const int anchor = 0;
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &module)) return false;
    HRSRC entry = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
    if (!entry) return false;
    HGLOBAL handle = LoadResource(module, entry);
    bytes = handle ? static_cast<const uint8_t*>(LockResource(handle)) : nullptr;
    size = SizeofResource(module, entry);
    return bytes && size;
}

// The short message shown while the menu is closed (UpdateNotice): Poise on a dark glass pill near the top of the
// screen, nothing to click. Only the text and its fade change.
constexpr const char* kNoticeDocument = R"(<rml><head><style>
body { width: 100%; height: 100%; font-family: Poise; font-weight: normal; }
#notice { position: absolute; top: 8%; left: 0; right: 0; text-align: center; }
#pill { display: inline-block; padding: 11dp 24dp 12dp 24dp; border-radius: 22dp; background-color: rgba(14, 16, 20, 205);
        border: 1dp rgba(255, 255, 255, 48); color: rgba(240, 242, 245, 255); font-size: 18dp; }
</style></head><body><div id="notice"><div id="pill"></div></div></body></rml>)";

struct Menu {
    System system;
    Renderer renderer;
    View view;
    Rml::Context* context = nullptr;
    Rml::ElementDocument* menu_document = nullptr;
    Rml::ElementDocument* notice = nullptr;   // loaded at the first message
    Rml::Element* notice_pill = nullptr;
    std::string notice_text;
    bool rml_started = false;
    bool buttons[3] = {};
    PadDriver pad_driver; // controller and Escape (glass_pad.hpp)
    int mouse_x = -1, mouse_y = -1;
    float layout_w = 0, layout_h = 0, scale = 0;
    float warm_scale = 0; // the scale whose letters are ready (WarmLetters)
    Actions actions{};
    MenuStats stats{};
    void (*log)(const char*) = nullptr;
};
// Never destroyed by the C runtime: it holds Direct3D objects (same rule as the overlay's state).
Menu* g_menu = nullptr;

void Fail(char* error, size_t n, const std::string& text)
{
    if (error && n) std::snprintf(error, n, "%s", text.c_str());
}

void Track(float value, float& last, float& average, float& peak)
{
    last = value;
    average = average > 0 ? average * 0.9f + value * 0.1f : value;
    peak = (std::max)(peak, value);
}

} // namespace

bool Started() { return g_menu && g_menu->context; }

bool Start(const MenuHost& host, char* error, size_t error_size)
{
    if (Started()) return true;
    if (g_menu) Stop();
    auto menu = std::make_unique<Menu>();
    menu->log = host.log;
    menu->system.log = host.log;
    std::string why;
    RendererHost rh{};
    rh.device = host.device;
    rh.upload_queue = host.upload_queue;
    rh.format = host.format;
    rh.slots = host.slots;
    rh.alloc_srv = host.alloc_srv;
    rh.free_srv = host.free_srv;
    if (!menu->renderer.Create(rh, why)) { Fail(error, error_size, "drawing could not be set up: " + why); return false; }

    g_menu = menu.release();
    Menu& m = *g_menu;
    Rml::SetSystemInterface(&m.system);
    Rml::SetRenderInterface(&m.renderer);
    if (!Rml::Initialise()) { Fail(error, error_size, "RmlUi did not start"); Stop(); return false; }
    m.rml_started = true;

    const struct { WORD id; Rml::Style::FontWeight weight; } faces[] = {
        {kPoiseLight, static_cast<Rml::Style::FontWeight>(300)},
        {kPoiseRegular, Rml::Style::FontWeight::Normal},
        {kPoiseMedium, static_cast<Rml::Style::FontWeight>(500)}};
    for (const auto& face : faces) {
        const uint8_t* bytes = nullptr;
        size_t size = 0;
        // The module owns the bytes for as long as it is loaded, which is longer than RmlUi runs.
        if (!Resource(face.id, bytes, size) ||
            !Rml::LoadFontFace({bytes, size}, "Poise", Rml::Style::FontStyle::Normal, face.weight, face.id == kPoiseRegular)) {
            Fail(error, error_size, "the Poise font (resource " + std::to_string(face.id) + ") could not be loaded");
            Stop();
            return false;
        }
    }
    const uint8_t* document = nullptr;
    size_t document_size = 0;
    if (!Resource(kMenuDocument, document, document_size)) { Fail(error, error_size, "the menu document (resource 120) is missing"); Stop(); return false; }

    m.context = Rml::CreateContext("glass", Rml::Vector2i(1280, 720));
    if (!m.context) { Fail(error, error_size, "the menu's context could not be created"); Stop(); return false; }
    if (!m.view.Create(m.context, std::string(reinterpret_cast<const char*>(document), document_size), why)) {
        Fail(error, error_size, why);
        Stop();
        return false;
    }
    m.menu_document = m.context->GetDocument(0);
    // The full text in the document is the fallback if the artwork cannot load.
    auto* heading = m.menu_document->GetElementById("sharpening-name");
    const uint8_t* lettering = nullptr;
    size_t lettering_size = 0;
    if (heading && Resource(kSharpeningWordmark, lettering, lettering_size) &&
        Rml::LoadFontFace({lettering, lettering_size}, "NeuralAliasSharpening", Rml::Style::FontStyle::Normal, Rml::Style::FontWeight::Normal)) {
        heading->SetClass("wordmark", true);
        heading->SetInnerRML("&#xE000;");
    }
    return true;
}

void Stop()
{
    if (!g_menu) return;
    Menu* m = g_menu;
    m->view.Destroy();
    if (m->rml_started) Rml::Shutdown(); // releases every texture and geometry through the renderer
    m->context = nullptr;
    m->renderer.Collect(true);
    m->renderer.Destroy();
    g_menu = nullptr;
    delete m;
}

bool Reconfigure(DXGI_FORMAT format, uint32_t slots)
{
    if (!Started()) return false;
    std::string why;
    if (g_menu->renderer.Reconfigure(format, slots, why)) return true;
    if (g_menu->log) {
        char line[300];
        std::snprintf(line, sizeof line, "reconfigure failed why=\"%.240s\"", why.c_str());
        g_menu->log(line);
    }
    return false;
}

void Update(const MenuInput& input, const Snapshot& snapshot, const Actions& actions, float layout_w, float layout_h, float scale)
{
    if (!Started()) return;
    Menu& m = *g_menu;
    const double begin = Seconds();
    if (layout_w < 1 || layout_h < 1) return;
    if (layout_w != m.layout_w || layout_h != m.layout_h) {
        m.context->SetDimensions(Rml::Vector2i(static_cast<int>(layout_w), static_cast<int>(layout_h)));
        m.layout_w = layout_w;
        m.layout_h = layout_h;
    }
    if (scale != m.scale) {
        m.context->SetDensityIndependentPixelRatio(scale);
        m.scale = scale;
    }
    m.actions = actions;

    if (m.notice && m.notice->IsVisible()) m.notice->Hide();
    if (m.menu_document && !m.menu_document->IsVisible()) m.menu_document->Show();
    // Passive notifications do not own input. In particular, do not synthesize releases
    // for the last menu click or pass gamepad buttons to a hidden control.
    if (snapshot.msaa_passive) {
        m.view.Update(snapshot, {});
        m.context->Update();
        return;
    }
    if (input.just_opened) {
        // Whatever was held when the menu opened belongs to the game, not to the menu.
        for (int b = 0; b < 3; ++b)
            if (m.buttons[b]) { m.context->ProcessMouseButtonUp(b, 0); m.buttons[b] = false; }
        m.pad_driver.Opened(input.pad);
        m.view.Opened();
        m.renderer.Opened();
        m.stats.update_ms_max = m.stats.record_ms_max = 0;
    }
    if (input.have_mouse) {
        const int x = static_cast<int>(input.mouse_x), y = static_cast<int>(input.mouse_y);
        if (x != m.mouse_x || y != m.mouse_y) {
            m.context->ProcessMouseMove(x, y, 0);
            m.mouse_x = x;
            m.mouse_y = y;
        }
    }
    for (int b = 0; b < 3; ++b) {
        if (input.buttons[b] == m.buttons[b]) continue;
        m.buttons[b] = input.buttons[b];
        if (m.buttons[b]) m.context->ProcessMouseButtonDown(b, 0);
        else m.context->ProcessMouseButtonUp(b, 0);
    }
    if (input.wheel != 0) m.context->ProcessMouseWheel(-input.wheel, 0);

    // Controller and Escape: one set of rules for every API (glass_pad.hpp).
    if (m.pad_driver.Apply(m.context, m.view, input.pad, input.escape, m.system.GetElapsedTime()) && m.actions.close) m.actions.close();

    m.view.SetFrosted(input.frost);
    m.view.SetPointer(input.draw_pointer && input.have_mouse, input.mouse_x, input.mouse_y);
    m.view.Update(snapshot, m.actions);
    m.context->Update();
    m.view.AfterLayout();
    m.context->Update();
    Track(static_cast<float>((Seconds() - begin) * 1000.0), m.stats.update_ms, m.stats.update_ms_avg, m.stats.update_ms_max);
}

bool UpdateNotice(const char* text, float alpha, float layout_w, float layout_h, float scale)
{
    if (!Started() || !text || !text[0] || layout_w < 1 || layout_h < 1) return false;
    Menu& m = *g_menu;
    if (!m.notice) {
        m.notice = m.context->LoadDocumentFromMemory(kNoticeDocument, "glass notice");
        m.notice_pill = m.notice ? m.notice->GetElementById("pill") : nullptr;
        if (!m.notice_pill) {
            if (m.notice) { m.notice->Close(); m.notice = nullptr; }
            return false;
        }
    }
    if (layout_w != m.layout_w || layout_h != m.layout_h) {
        m.context->SetDimensions(Rml::Vector2i(static_cast<int>(layout_w), static_cast<int>(layout_h)));
        m.layout_w = layout_w;
        m.layout_h = layout_h;
    }
    if (scale != m.scale) {
        m.context->SetDensityIndependentPixelRatio(scale);
        m.scale = scale;
    }
    if (m.menu_document && m.menu_document->IsVisible()) m.menu_document->Hide();
    if (!m.notice->IsVisible()) m.notice->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
    if (m.notice_text != text) {
        m.notice_text = text;
        std::string safe;
        for (const char* c = text; *c; ++c) {
            if (*c == '&') safe += "&amp;";
            else if (*c == '<') safe += "&lt;";
            else if (*c == '>') safe += "&gt;";
            else safe += *c;
        }
        m.notice_pill->SetInnerRML(safe);
    }
    char opacity[32];
    std::snprintf(opacity, sizeof opacity, "%.3f", static_cast<double>((std::min)(1.0f, (std::max)(0.0f, alpha))));
    m.notice->SetProperty("opacity", opacity);
    m.context->Update();
    return true;
}

void SetScreen(uint32_t encoding, float white_nits)
{
    if (Started()) g_menu->renderer.SetScreen(encoding, white_nits);
}

// Glowing letters are blurred on the processor, a whole alphabet for each glow: up to 100 ms of the game's time, and it came
// with the first click on a level. All of them are made with the first thing drawn at this scale, as a rule the message
// at the start of the game.
void WarmLetters(Menu& m)
{
    m.warm_scale = m.scale;
    Rml::Element* letters = m.menu_document ? m.menu_document->GetElementById("warm") : nullptr;
    if (!letters) return;
    const na::stall::Step step("menu: making its letters ready");
    const double begin = Seconds();
    const bool shown = m.menu_document->IsVisible();
    if (!shown) m.menu_document->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
    letters->SetClass("on", true);
    m.renderer.Mute(true);
    m.context->Update();
    m.context->Render();
    m.renderer.Mute(false);
    letters->SetClass("on", false);
    if (!shown) m.menu_document->Hide();
    m.context->Update();
    if (m.log) {
        char line[80];
        std::snprintf(line, sizeof line, "letters ready scale=%.2f ms=%.1f", static_cast<double>(m.scale), (Seconds() - begin) * 1000.0);
        m.log(line);
    }
}

bool Draw(ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t target_w, uint32_t target_h, bool all_draws_complete,
          const MenuBackdrop* backdrop)
{
    if (!Started() || !list) return false;
    Menu& m = *g_menu;
    const double begin = Seconds();
    m.renderer.Collect(all_draws_complete);
    Backdrop picture{};
    if (backdrop) {
        picture.source = backdrop->source;
        picture.state = backdrop->state;
        picture.target_rtv = backdrop->target_rtv;
    }
    if (!m.renderer.Begin(list, slot, m.layout_w, m.layout_h, target_w, target_h, backdrop && backdrop->source ? &picture : nullptr)) return false;
    if (m.warm_scale != m.scale) WarmLetters(m);
    m.context->Render();
    m.renderer.End();
    Track(static_cast<float>((Seconds() - begin) * 1000.0), m.stats.record_ms, m.stats.record_ms_avg, m.stats.record_ms_max);
    const RendererStats& r = m.renderer.Stats();
    m.stats.draws = r.draws;
    m.stats.triangles = r.triangles;
    m.stats.upload_bytes = r.upload_bytes;
    m.stats.textures = r.textures;
    m.stats.waiting = r.waiting;
    m.stats.texture_uploads = r.texture_uploads;
    m.stats.failures = r.failures;
    m.stats.frost = r.frost;
    m.stats.screen = r.screen;
    m.stats.screen_white = r.screen_white;
    m.stats.frost_w = r.frost_w;
    m.stats.frost_h = r.frost_h;
    m.stats.frost_why = r.frost_why;
    m.stats.tint = r.tint;
    m.stats.game_hue = r.game_hue;
    m.stats.hue_strength = r.hue_strength;
    m.stats.bar_mean = r.bar_mean;
    m.stats.bar_spread = r.bar_spread;
    ++m.stats.frames;
    return true;
}

bool Settled()
{
    if (!Started()) return true;
    return !g_menu->view.Animating() && !g_menu->buttons[0];
}

bool PointerOverDock()
{
    if (!Started()) return false;
    for (auto* e = g_menu->context->GetHoverElement(); e; e = e->GetParentNode()) {
        if (e->GetId() == "bar" || e->GetId() == "sheet" || e->GetId() == "loupe-tools" || e->GetId() == "stretch") return true;
    }
    return false;
}
MenuStats Stats() { return g_menu ? g_menu->stats : MenuStats{}; }

void AdvanceClockForTests(double seconds)
{
    if (!g_menu) return;
    if (!g_menu->system.manual) { g_menu->system.manual_time = g_menu->system.GetElapsedTime(); g_menu->system.manual = true; }
    g_menu->system.manual_time += seconds;
}

} // namespace na::glass
