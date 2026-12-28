#include "glass_view.hpp"

#include "core/upscaler_choice.hpp"

#include <cstdio>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <RmlUi/Core.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace na::glass {
namespace {

template <typename T>
bool Assign(T& slot, const T& value)
{
    if (slot == value) return false;
    slot = value;
    return true;
}

} // namespace

bool View::Create(Rml::Context* context, const std::string& rml, std::string& error)
{
    Destroy();
    context_ = context;
    Rml::DataModelConstructor c = context->CreateDataModel("na");
    if (!c) { error = "the menu's data model could not be created"; return false; }
    if (auto row = c.RegisterStruct<LevelRow>()) {
        row.RegisterMember("name", &LevelRow::name);
        row.RegisterMember("offered", &LevelRow::offered);
    }
    c.RegisterArray<Rml::Vector<LevelRow>>();
    if (auto row = c.RegisterStruct<DebugRow>()) {
        row.RegisterMember("id", &DebugRow::id);
        row.RegisterMember("label", &DebugRow::label);
        row.RegisterMember("button", &DebugRow::button);
        row.RegisterMember("on", &DebugRow::on);
        row.RegisterMember("available", &DebugRow::available);
    }
    c.RegisterArray<Rml::Vector<DebugRow>>();
    c.Bind("debug_capture", &debug_capture_);
    c.Bind("debug_diagnose", &debug_diagnose_);
    c.Bind("debug_note", &debug_note_);
    c.Bind("debug_open", &debug_open_);
    c.Bind("lod_can", &lod_can_);
    c.Bind("lod_word", &lod_word_);
    c.Bind("lod_text", &lod_text_);
    // LOD Bias: the number is a button; pressing it opens a short list of totals.
    if (auto row = c.RegisterStruct<LodOption>()) {
        row.RegisterMember("x100", &LodOption::x100);
        row.RegisterMember("text", &LodOption::text);
    }
    c.RegisterArray<Rml::Vector<LodOption>>();
    c.RegisterArray<std::vector<int>>();
    lod_options_ = {{-1, "Automatic"}, {0, "0"}, {100, "-1"}, {158, "-1.58"}, {200, "-2"}, {225, "-2.25"}};
    c.Bind("lod_options", &lod_options_);
    c.Bind("lod", &lod_);
    c.Bind("lod_open", &lod_open_);
    c.BindEventCallback("toggle_lod", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        SetLodOpen(!lod_open_ && lod_can_);
    });
    c.BindEventCallback("pick_lod", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty() || !lod_open_ || !lod_can_) return;
        const int v = args[0].Get<int>(-2);
        SetLodOpen(false);
        for (const LodOption& o : lod_options_) {
            if (o.x100 != v) continue;
            if (v >= 0 && Assign(lod_, v)) SetLodText();
            if (model_) model_.DirtyVariable("lod");
            if (actions_.set_lod) actions_.set_lod(v);
            return;
        }
    });
    // A press anywhere outside the LOD number and its list puts the list away.
    c.BindEventCallback("body_down", [this](Rml::DataModelHandle, Rml::Event& event, const Rml::VariantList&) {
        if (!lod_open_) return;
        for (Rml::Element* e = event.GetTargetElement(); e; e = e->GetParentNode())
            if (e->GetId() == "lodbox") return;
        SetLodOpen(false);
    });
    c.Bind("loupe_available", &loupe_available_);
    c.Bind("loupe_open", &loupe_open_);
    c.Bind("loupe_ready", &loupe_ready_);
    c.Bind("loupe_split", &loupe_split_);
    c.Bind("loupe_saving", &loupe_saving_);
    c.Bind("loupe_note", &loupe_note_);
    c.Bind("careful_note", &careful_note_);
    c.Bind("stretch_note", &stretch_note_);
    c.Bind("stretch_offered", &stretch_offered_);
    c.Bind("stretch_on", &stretch_on_);
    c.BindEventCallback("loupe", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (actions_.loupe && !args.empty()) actions_.loupe(args[0].Get<int>(0));
    });
    c.Bind("enabled", &enabled_);
    c.Bind("preparing", &preparing_);
    c.Bind("engaged", &engaged_);
    c.Bind("failed", &failed_);
    c.Bind("word", &word_);
    c.Bind("levels", &levels_);
    c.Bind("menu_edge", &menu_edge_);
    c.Bind("level", &level_);
    c.Bind("native_dlss", &native_dlss_);
    c.Bind("sharpness_offered", &sharpness_offered_);
    c.Bind("dlss_model_offered", &dlss_model_offered_);
    c.Bind("fg_model_offered", &fg_model_offered_);
    c.Bind("nr_note", &nr_note_);
    c.Bind("fg_offered", &fg_offered_);
    c.Bind("fg_can", &fg_can_);
    c.Bind("fg_note", &fg_note_);
    c.Bind("fg_count", &fg_count_);
    c.Bind("fg_x3", &fg_x3_);
    c.Bind("fg_model", &fg_model_);
    c.Bind("fg_vsync", &fg_vsync_);
    c.Bind("msaa_title", &msaa_title_);
    c.Bind("msaa_help", &msaa_help_);
    c.Bind("msaa_action", &msaa_action_);
    c.Bind("msaa_passive", &msaa_passive_);
    c.Bind("msaa_failed", &msaa_failed_);
    c.Bind("msaa_report", &msaa_report_);
    c.Bind("game_msaa_met", &game_msaa_met_);
    c.Bind("game_msaa_on", &game_msaa_on_);
    c.Bind("sharpness_held", &sharpness_held_);
    c.Bind("dlss_model", &dlss_model_);
    c.Bind("fg_model_note", &fg_model_note_);
    c.Bind("nr_offered", &nr_offered_);
    c.Bind("nr_can", &nr_can_);
    c.Bind("nr_on", &nr_on_);
    c.Bind("nr_model", &nr_model_);
    c.Bind("frame_pacer", &frame_pacer_);
    c.Bind("reflex_offered", &reflex_offered_);
    c.Bind("reflex", &reflex_);
    c.Bind("reflex_note", &reflex_note_);
    c.Bind("upscaler_offered", &upscaler_offered_);
    c.Bind("upscaler", &upscaler_);
    c.Bind("dlss_offered", &dlss_offered_);
    c.Bind("fsr_offered", &fsr_offered_);
    c.Bind("fsr", &fsr_);
    c.Bind("more_open", &more_open_);
    c.Bind("jitter_name", &jitter_name_);
    c.Bind("game", &game_);
    // The slider writes here while it is dragged; the program is told at once so the picture follows.
    c.BindFunc("sharpness",
        [this](Rml::Variant& out) { out = sharpness_; },
        [this](const Rml::Variant& in) {
            int v = in.Get<int>(sharpness_);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            if (v == sharpness_) return;
            sharpness_ = v;
            sharpness_dirty_ = true;
            if (actions_.set_sharpness) actions_.set_sharpness(v);
        });
    c.Bind("nr_hdr", &nr_hdr_);
    c.Bind("nr_style", &nr_style_);
    c.Bind("nr_style_count", &nr_style_count_);
    c.Bind("nr_styles", &nr_styles_);
    c.BindEventCallback("set_nr_style", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int i = args[0].Get<int>(-1);
        if (i < 0 || i >= nr_style_count_ || i == nr_style_) return;
        if (actions_.set_nr_style) actions_.set_nr_style(i);
    });
    c.BindFunc("nr_strength",
        [this](Rml::Variant& out) { out = nr_strength_; },
        [this](const Rml::Variant& in) {
            int v = in.Get<int>(nr_strength_);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            if (v == nr_strength_) return;
            nr_strength_ = v;
            nr_strength_dirty_ = true;
            if (actions_.set_nr_strength) actions_.set_nr_strength(v);
        });
    c.BindFunc("nr_paper_white",
        [this](Rml::Variant& out) { out = nr_paper_white_; },
        [this](const Rml::Variant& in) {
            int v = in.Get<int>(nr_paper_white_);
            if (v < 80) v = 80;
            if (v > 1000) v = 1000;
            if (v == nr_paper_white_ || !nr_hdr_) return; // greyed out on an SDR picture: it changes nothing there
            nr_paper_white_ = v;
            nr_paper_white_dirty_ = true;
            if (actions_.set_nr_paper_white) actions_.set_nr_paper_white(v);
        });
    c.BindEventCallback("set_level", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int i = args[0].Get<int>(-1);
        if (i < 0 || i >= static_cast<int>(levels_.size()) || !levels_[static_cast<size_t>(i)].offered) return;
        if (actions_.set_level) actions_.set_level(i);
    });
    c.BindEventCallback("toggle_enabled", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.set_enabled) actions_.set_enabled(!enabled_);
    });
    // Frame Generation: Off, x2 or x3 (argument: generated pictures per rendered frame).
    c.BindEventCallback("set_fg", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int n = args[0].Get<int>(-1);
        if (n < 0 || n > 2 || n == fg_count_) return;
        if (n == 2 && !fg_x3_) return;                  // greyed: the card makes one extra picture at most
        if (actions_.set_frame_generation) actions_.set_frame_generation(n);
    });
    c.BindEventCallback("toggle_nr", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (!nr_on_ && !nr_can_) return; // switching off is always allowed
        if (actions_.set_neural_rendering) actions_.set_neural_rendering(!nr_on_);
    });
    // Neural Rendering Models: Fast (0) or Quality (1).
    c.BindEventCallback("set_nr_model", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int m = args[0].Get<int>(-1);
        if ((m != 0 && m != 1) || m == nr_model_) return;
        if (actions_.set_nr_model) actions_.set_nr_model(m);
    });
    // Low Latency Frame Pacing: On (1) or Off (0), every card. Live, no restart.
    c.BindEventCallback("set_reflex", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty() || !reflex_offered_) return;
        const int m = args[0].Get<int>(-1);
        if (m < 0 || m > 1 || m == reflex_) return;
        if (actions_.set_reflex) actions_.set_reflex(m);
    });
    // Frame Gen Models: Quality (2) or Fast (3).
    c.BindEventCallback("set_fg_model", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int m = args[0].Get<int>(-1);
        if ((m != 2 && m != 3) || m == fg_model_) return;
        if (actions_.set_frame_gen_model) actions_.set_frame_gen_model(m);
    });
    // V-Sync: On (1) or Off (0).
    c.BindEventCallback("set_fg_vsync", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int on = args[0].Get<int>(-1);
        if ((on != 0 && on != 1) || (on == 1) == fg_vsync_) return;
        if (actions_.set_frame_gen_vsync) actions_.set_frame_gen_vsync(on == 1);
    });
    c.BindEventCallback("dismiss_msaa", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.dismiss_msaa) actions_.dismiss_msaa();
    });
    c.BindEventCallback("msaa_report_help", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        msaa_report_ = !msaa_report_;
        model_.DirtyVariable("msaa_report");
    });
    // The override: Off (0) or On (1).
    c.BindEventCallback("set_game_msaa", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int on = args[0].Get<int>(-1);
        if ((on != 0 && on != 1) || (on == 1) == game_msaa_on_) return;
        if (actions_.set_game_msaa) actions_.set_game_msaa(on == 1);
    });
    // DLSS Model: which of NVIDIA's upscaling models runs. 255 Automatic, 12 L, 13 M, 11 K, 10 J.
    c.BindEventCallback("set_dlss_model", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int m = args[0].Get<int>(-1);
        if ((m != 255 && (m < 10 || m > 13)) || m == dlss_model_) return;
        if (actions_.set_dlss_model) actions_.set_dlss_model(m);
    });
    // DLSS | FSR 3.1: every menu ducks under the bottom of the screen, the program switches
    // while nothing of the menu is seen, and the strip slides back out with the other family's controls.
    c.BindEventCallback("set_upscaler", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty() || swap_wanted_ >= 0) return;
        const int family = args[0].Get<int>(-1);
        if ((family != 0 && family != 1) || family == upscaler_) return;
        if (family == 1 ? !fsr_offered_ : !dlss_offered_) return; // greyed out: not installed / not this card
        swap_wanted_ = family;
        swap_asked_at_ = Rml::GetSystemInterface()->GetElapsedTime();
        swap_told_ = false;
        SetMoreOpen(false);
        if (Rml::Element* bar = document_->GetElementById("bar")) bar->SetClass("open", false);
    });
    c.BindEventCallback("toggle_jitter", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.set_jitter_r2) actions_.set_jitter_r2(!jitter_r2_);
    });
    c.BindEventCallback("debug", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int id = args[0].Get<int>(-1);
        for (const auto* rows : {&debug_capture_, &debug_diagnose_})
            for (const DebugRow& r : *rows)
                if (r.id == id && r.available && actions_.debug) { actions_.debug(id); return; }
    });
    c.BindEventCallback("toggle_debug", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        // Opened or closed from the controller or the keyboard: the focus follows to the other card,
        // so the next press moves inside what is on screen. A mouse click leaves the focus alone.
        Rml::Element* focus = document_ ? document_->GetFocusLeafNode() : nullptr;
        const bool keys = focus && focus != document_ && focus->IsPseudoClassSet("focus-visible");
        if (Assign(debug_open_, !debug_open_) && model_) model_.DirtyVariable("debug_open");
        SetLodOpen(false);
        if (keys) FocusOn(debug_open_ ? "debug-back" : "debug-open");
    });
    c.BindEventCallback("set_menu_edge", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        const int edge = args.empty() ? -1 : args[0].Get<int>(-1);
        if (edge < 0 || edge > 3 || edge == menu_edge_ || !actions_.set_menu_edge) return;
        Rml::Element* focus = document_->GetFocusLeafNode();
        if (focus && focus->IsPseudoClassSet("focus-visible")) FocusOn("more-settings");
        actions_.set_menu_edge(edge);
    });
    c.BindEventCallback("toggle_more", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        SetMoreOpen(!more_open_);
    });
    c.BindEventCallback("full_menu", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.open_full_menu) actions_.open_full_menu();
    });
    c.BindEventCallback("close", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.close) actions_.close();
    });
    model_ = c.GetModelHandle();
    jitter_name_ = "R2";

    document_ = context->LoadDocumentFromMemory(rml, "glass menu");
    if (!document_) {
        error = "the menu document did not load (see the RmlUi messages in the log)";
        context->RemoveDataModel("na");
        model_ = {};
        return false;
    }
    document_->Show();
    return true;
}

void View::Destroy()
{
    if (context_ && document_) {
        document_->Close();
        context_->Update();
    }
    if (context_ && model_) context_->RemoveDataModel("na");
    document_ = nullptr;
    model_ = {};
    context_ = nullptr;
    menu_edge_ = -1;
    pointer_shown_ = false;
    frosted_ = false;
}

void View::ResetHighlights()
{
    for (float* cache : {level_hl_, fg_hl_, fm_hl_, vs_hl_, ga_hl_, nm_hl_, ns_hl_, up_hl_, dm_hl_, rf_hl_})
        cache[0] = cache[1] = cache[2] = cache[3] = -1;
}

// The swap between DLSS and FSR 3.1, one step per menu frame.
void View::StepSwap(const Snapshot& s)
{
    if (swap_wanted_ < 0) return;
    const double since = Rml::GetSystemInterface()->GetElapsedTime() - swap_asked_at_;
    const na::upscaler::Swap stage = na::upscaler::SwapStage(since, swap_told_ && s.upscaler == swap_wanted_);
    if (stage == na::upscaler::Swap::Down) return;
    if (!swap_told_) {
        // Out of sight: now the program is asked, so nothing is seen changing piece by piece.
        swap_told_ = true;
        if (actions_.set_upscaler) actions_.set_upscaler(swap_wanted_);
        return;
    }
    if (stage != na::upscaler::Swap::Up) return;
    // Back out with whatever the program now reports: the ordinary entrance, from the closed look.
    swap_wanted_ = -1;
    Opened();
}

void View::Opened()
{
    if (!document_) return;
    // "snap" switches the transitions off, so the closed look is taken at once instead of animated towards.
    document_->SetClass("snap", true);
    if (Rml::Element* bar = document_->GetElementById("bar")) bar->SetClass("open", false);
    SetMoreOpen(false);
    SetAdjusting(false);
    open_stage_ = 1;
}

void View::SetMoreOpen(bool open)
{
    if (Assign(more_open_, open) && model_) model_.DirtyVariable("more_open");
    // More always opens on its own two cards; the Debug menu is one press further.
    if (!open && Assign(debug_open_, false) && model_) model_.DirtyVariable("debug_open");
    if (!open) SetLodOpen(false);
}

void View::SetLodOpen(bool open)
{
    if (Assign(lod_open_, open) && model_) model_.DirtyVariable("lod_open");
}

void View::SetLodText()
{
    char text[16];
    std::snprintf(text, sizeof text, lod_ ? "-%d.%02d" : "%d.%02d", lod_ / 100, lod_ % 100);
    lod_text_ = text;
    if (model_) model_.DirtyVariable("lod_text");
}

bool View::SyncDebug(Rml::Vector<DebugRow>& rows, const std::vector<DebugItem>& items)
{
    bool changed = rows.size() != items.size();
    for (size_t i = 0; !changed && i < rows.size(); ++i)
        changed = rows[i].id != items[i].id || rows[i].on != items[i].on || rows[i].available != items[i].available ||
                  rows[i].label != items[i].label || rows[i].button != items[i].button;
    if (!changed) return false;
    rows.clear();
    for (const DebugItem& it : items) rows.push_back({it.id, Rml::String(it.label), Rml::String(it.button), it.on, it.available});
    return true;
}

void View::Update(const Snapshot& s, const Actions& actions)
{
    actions_ = actions;
    if (!document_ || !model_) return;
    if (Assign(msaa_passive_, s.msaa_passive)) model_.DirtyVariable("msaa_passive");
    if (Assign(msaa_title_, Rml::String(s.msaa_title))) model_.DirtyVariable("msaa_title");
    if (Assign(msaa_help_, Rml::String(s.msaa_help))) model_.DirtyVariable("msaa_help");
    if (Assign(msaa_action_, Rml::String(s.msaa_action))) model_.DirtyVariable("msaa_action");
    if (Assign(msaa_failed_, s.msaa_failed)) model_.DirtyVariable("msaa_failed");
    if (!s.msaa_failed && Assign(msaa_report_, false)) model_.DirtyVariable("msaa_report");
    if (s.msaa_passive) {
        SetPointer(false, 0, 0);
        return;
    }
    const int edge = s.menu_edge >= 0 && s.menu_edge <= 3 ? s.menu_edge : 0;
    if (Assign(menu_edge_, edge)) {
        model_.DirtyVariable("menu_edge");
        document_->SetClass("top", edge == 1);
        document_->SetClass("side", edge >= 2);
        document_->SetClass("left", edge == 2);
        document_->SetClass("right", edge == 3);
        ResetHighlights();
        Opened();
    }
    // The closed look has had one update to take hold; now start the entrance.
    if (open_stage_ == 2) {
        document_->SetClass("snap", false);
        if (Rml::Element* bar = document_->GetElementById("bar")) bar->SetClass("open", true);
        open_stage_ = 0;
    } else if (open_stage_ == 1) {
        open_stage_ = 2;
    }
    const auto dirty = [this](const char* name) { model_.DirtyVariable(name); };
    if (Assign(loupe_available_, s.loupe_available)) dirty("loupe_available");
    if (Assign(loupe_open_, s.loupe_open)) dirty("loupe_open");
    if (Assign(loupe_ready_, s.loupe_ready)) dirty("loupe_ready");
    if (Assign(loupe_split_, s.loupe_split)) dirty("loupe_split");
    if (Assign(loupe_saving_, s.loupe_saving)) dirty("loupe_saving");
    if (Assign(loupe_note_, s.loupe_note)) dirty("loupe_note");
    if (Assign(careful_note_, Rml::String(s.careful_note))) dirty("careful_note");
    if (Assign(stretch_note_, Rml::String(s.stretch_note))) dirty("stretch_note");
    if (Assign(stretch_offered_, s.stretch_offered)) dirty("stretch_offered");
    if (Assign(stretch_on_, s.stretch_on)) dirty("stretch_on");
    StepSwap(s);
    if (Assign(upscaler_offered_, s.upscaler_offered)) dirty("upscaler_offered");
    if (Assign(dlss_offered_, s.dlss_offered)) dirty("dlss_offered");
    if (Assign(fsr_offered_, s.fsr_offered)) dirty("fsr_offered");
    if (Assign(upscaler_, s.upscaler == 1 ? 1 : 0)) {
        dirty("upscaler");
        fsr_ = upscaler_ == 1;
        dirty("fsr");
        ResetHighlights(); // other choices in the bars: every highlight is placed again
    }
    if (Assign(enabled_, s.enabled)) dirty("enabled");
    const bool selected = s.level >= 0 && static_cast<size_t>(s.level) < s.levels.size();
    const bool upscaled = s.status == PictureStatus::Upscaled || s.status == PictureStatus::UpscaledShaders;
    if (Assign(engaged_, s.enabled && selected && s.level > 0 && upscaled)) dirty("engaged");
    if (Assign(preparing_, s.enabled && s.status == PictureStatus::Preparing)) dirty("preparing");
    if (Assign(failed_, s.status == PictureStatus::FailedToStart)) dirty("failed");
    // A mode can carry its own progress. Keep an explicit failure, and a caption when
    // a game-controlled route reports a state without identifying a selected mode.
    const bool shown_on_mode = engaged_ || (selected && preparing_);
    if (Assign(word_, Rml::String(!s.enabled || shown_on_mode ? "" : !s.word.empty() ? s.word.c_str() : StatusLabel(s.status)))) {
        dirty("word");
        // The new word rises into place: two classes with the same short animation, swapped to restart it.
        if (Rml::Element* word = document_->GetElementById("word")) {
            word_flip_ ^= 1;
            word->SetClass("in0", word_flip_ == 0);
            word->SetClass("in1", word_flip_ == 1);
        }
    }
    if (Assign(level_, s.level)) dirty("level");
    if (Assign(native_dlss_, s.native_dlss)) dirty("native_dlss");
    if (Assign(sharpness_offered_, s.sharpness_offered)) dirty("sharpness_offered");
    if (Assign(dlss_model_offered_, s.dlss_model_offered)) dirty("dlss_model_offered");
    if (Assign(fg_model_offered_, s.fg_model_offered)) dirty("fg_model_offered");
    if (Assign(nr_note_, Rml::String(s.nr_note))) dirty("nr_note");
    if (Assign(fg_offered_, s.fg_offered)) dirty("fg_offered");
    if (Assign(fg_can_, s.fg_can)) dirty("fg_can");
    if (Assign(fg_note_, Rml::String(s.fg_note))) dirty("fg_note");
    if (Assign(fg_count_, s.fg_count)) dirty("fg_count");
    if (Assign(fg_x3_, s.fg_x3)) dirty("fg_x3");
    if (Assign(fg_model_, s.fg_model)) dirty("fg_model");
    if (Assign(fg_vsync_, s.fg_vsync)) dirty("fg_vsync");
    if (Assign(game_msaa_met_, s.game_msaa_met)) dirty("game_msaa_met");
    if (Assign(game_msaa_on_, s.game_msaa_on)) dirty("game_msaa_on");
    if (Assign(sharpness_held_, s.sharpness_held)) dirty("sharpness_held");
    if (Assign(dlss_model_, s.dlss_model)) dirty("dlss_model");
    if (Assign(fg_model_note_, Rml::String(s.fg_model_note))) dirty("fg_model_note");
    if (Assign(nr_offered_, s.nr_offered)) dirty("nr_offered");
    if (Assign(nr_can_, s.nr_can)) dirty("nr_can");
    if (Assign(nr_on_, s.nr_on)) dirty("nr_on");
    if (Assign(nr_model_, s.nr_model)) dirty("nr_model");
    if (Assign(frame_pacer_, s.frame_pacer)) dirty("frame_pacer");
    if (Assign(reflex_offered_, s.reflex_offered)) dirty("reflex_offered");
    if (Assign(reflex_, s.reflex)) dirty("reflex");
    if (Assign(reflex_note_, Rml::String(s.reflex_note))) dirty("reflex_note");
    if (Assign(game_, Rml::String(s.game))) dirty("game");
    if (Assign(jitter_r2_, s.jitter_r2) || jitter_name_.empty()) {
        jitter_name_ = jitter_r2_ ? "R2" : "Halton";
        dirty("jitter_name");
    }
    if (Assign(lod_can_, s.lod_can)) dirty("lod_can");
    if (Assign(lod_word_, Rml::String(s.lod_word))) dirty("lod_word");
    if (SyncDebug(debug_capture_, s.debug_capture)) dirty("debug_capture");
    if (SyncDebug(debug_diagnose_, s.debug_diagnose)) dirty("debug_diagnose");
    if (Assign(debug_note_, Rml::String(s.debug_note))) dirty("debug_note");
    if (Assign(lod_, s.lod_x100 < 0 ? 0 : s.lod_x100 > 300 ? 300 : s.lod_x100) || lod_text_.empty()) { dirty("lod"); SetLodText(); }
    if (!lod_can_) SetLodOpen(false);
    bool levels_changed = levels_.size() != s.levels.size();
    for (size_t i = 0; !levels_changed && i < levels_.size(); ++i)
        levels_changed = levels_[i].name != s.levels[i].name || levels_[i].offered != s.levels[i].offered;
    if (levels_changed) {
        levels_.clear();
        for (const Level& l : s.levels) levels_.push_back({Rml::String(l.name), l.offered});
        dirty("levels");
        level_hl_[0] = -1;
    }
    // While the slider is held the menu owns the number; otherwise the program does.
    Rml::Element* sharp = document_->GetElementById("sharp");
    const bool held = Holding(sharp);
    if (!held) {
        if (sharpness_dirty_) {
            sharpness_dirty_ = false;
            if (actions_.commit) actions_.commit();
        }
        if (Assign(sharpness_, s.sharpness)) dirty("sharpness");
    }
    // Neural Rendering's two sliders follow the same rule.
    if (Assign(nr_hdr_, s.nr_hdr)) dirty("nr_hdr");
    if (Assign(nr_style_, s.nr_style)) dirty("nr_style");
    if (Assign(nr_style_count_, s.nr_style_count)) {
        nr_styles_.clear();
        for (int i = 1; i <= nr_style_count_; ++i) nr_styles_.push_back(i);
        dirty("nr_style_count");
        dirty("nr_styles");
    }
    const auto follow = [&](const char* id, const char* name, int& mine, int theirs, bool& changed) {
        Rml::Element* e = document_->GetElementById(id);
        if (Holding(e)) return;
        if (changed) {
            changed = false;
            if (actions_.commit) actions_.commit();
        }
        if (Assign(mine, theirs)) dirty(name);
    };
    follow("nrstrength", "nr_strength", nr_strength_, s.nr_strength, nr_strength_dirty_);
    follow("nrpaper", "nr_paper_white", nr_paper_white_, s.nr_paper_white, nr_paper_white_dirty_);
}

// One sliding bar: the highlight (and its glow) of bar `seg_id` is placed over its `chosen`-th choice; the
// stylesheet's transition makes it glide there. `cache` holds where it was last put.
void View::PlaceHighlight(const char* seg_id, const char* hl_id, const char* glow_id, int chosen_index, bool show_any, float cache[4])
{
    Rml::Element* seg = document_->GetElementById(seg_id);
    Rml::Element* hl = document_->GetElementById(hl_id);
    Rml::Element* glow = document_->GetElementById(glow_id);
    if (!seg || !hl) return;
    Rml::Element* chosen = nullptr;
    int index = 0;
    for (int i = 0; i < seg->GetNumChildren(); ++i) {
        Rml::Element* child = seg->GetChild(i);
        if (!child->IsClassSet("opt")) continue;
        if (index++ == chosen_index) { chosen = child; break; }
    }
    const bool show = chosen != nullptr && show_any;
    hl->SetProperty(Rml::PropertyId::Visibility, Rml::Property(show ? Rml::Style::Visibility::Visible : Rml::Style::Visibility::Hidden));
    if (glow) glow->SetProperty(Rml::PropertyId::Visibility, Rml::Property(show ? Rml::Style::Visibility::Visible : Rml::Style::Visibility::Hidden));
    if (!chosen) return;
    const float left = chosen->GetOffsetLeft(), width = chosen->GetOffsetWidth();
    const float top = chosen->GetOffsetTop(), height = chosen->GetOffsetHeight();
    // Wrapped mode choices can have the same horizontal bounds on different rows.
    if (left == cache[0] && width == cache[1] && top == cache[2] && height == cache[3]) return;
    cache[2] = top;
    cache[3] = height;
    cache[0] = left;
    cache[1] = width;
    const auto place = [](Rml::Element* e, float x, float y, float w, float h) {
        e->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::PX));
        e->SetProperty(Rml::PropertyId::Top, Rml::Property(y, Rml::Unit::PX));
        e->SetProperty(Rml::PropertyId::Width, Rml::Property(w, Rml::Unit::PX));
        e->SetProperty(Rml::PropertyId::Height, Rml::Property(h, Rml::Unit::PX));
    };
    place(hl, left, top, width, height);
    // The glow is the same soft image as the shadows; it reaches a little past the highlight.
    const float pad = height * 0.326f;
    if (glow) place(glow, left - pad, top - pad, width + 2 * pad, height + 2 * pad);
}

// The floating highlight: one white outline (no glow) that glides to the control under the pointer and fades away when
// the pointer is over none. A dimmed control (class "na") gets none: it cannot be used.
void View::PlaceHover()
{
    Rml::Element* ring = document_->GetElementById("hov");
    if (!ring) return;
    Rml::Element* target = nullptr;
    for (Rml::Element* e = context_->GetHoverElement(); e && e != document_; e = e->GetParentNode()) {
        const bool control = e->IsClassSet("opt") || e->IsClassSet("pi") || e->IsClassSet("val") || e->IsClassSet("sw") ||
                             e->IsClassSet("more") || e->IsClassSet("closebtn") || e->GetTagName() == "input";
        if (!control) continue;
        if (!e->IsClassSet("na") && !(e->GetParentNode() && e->GetParentNode()->IsClassSet("na"))) target = e;
        break;
    }
    const bool was_shown = hover_target_ != nullptr;
    if (!target) {
        if (was_shown) ring->SetClass("show", false);
        hover_target_ = nullptr;
        return;
    }
    const Rml::Vector2f at = target->GetAbsoluteOffset(Rml::BoxArea::Border) - document_->GetAbsoluteOffset(Rml::BoxArea::Border);
    const float h = target->GetOffsetHeight(), w = target->GetOffsetWidth();
    const float pad = 3.0f, box[4] = {at.x - pad, at.y - pad, w + 2 * pad, h + 2 * pad};
    if (target == hover_target_ && box[0] == hover_box_[0] && box[1] == hover_box_[1] && box[2] == hover_box_[2] && box[3] == hover_box_[3]) return;
    const auto place = [](Rml::Element* e, float x, float y, float bw, float bh) {
        e->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::PX));
        e->SetProperty(Rml::PropertyId::Top, Rml::Property(y, Rml::Unit::PX));
        e->SetProperty(Rml::PropertyId::Width, Rml::Property(bw, Rml::Unit::PX));
        e->SetProperty(Rml::PropertyId::Height, Rml::Property(bh, Rml::Unit::PX));
    };
    // Appearing: it is put where the pointer is at once and fades in; from then on it glides.
    ring->SetClass("jump", !was_shown);
    place(ring, box[0], box[1], box[2] - 2.0f, box[3] - 2.0f); // the 1-pixel line is drawn outside this size
    ring->SetClass("show", true);
    hover_target_ = target;
    for (int i = 0; i < 4; ++i) hover_box_[i] = box[i];
}

void View::AfterLayout()
{
    if (!document_) return;
    PlaceHighlight("seg", "hl", "hlglow", level_, enabled_, level_hl_);
    PlaceHighlight("fgseg", "fghl", "fghlglow", fg_count_, true, fg_hl_);                                   // Off | x2 | x3
    PlaceHighlight("fmseg", "fmhl", "fmhlglow", fg_model_ == 3 ? 0 : fg_model_ == 2 ? 1 : -1, true, fm_hl_); // Fast | Quality (none lit: not chosen)
    PlaceHighlight("vsseg", "vshl", "vshlglow", fg_vsync_ ? 0 : 1, true, vs_hl_);                               // V-Sync: On | Off
    PlaceHighlight("gaseg", "gahl", "gahlglow", game_msaa_on_ ? 1 : 0, true, ga_hl_);                           // MSAA Override: Off | On
    PlaceHighlight("dmseg", "dmhl", "dmhlglow", dlss_model_ == 12 ? 1 : dlss_model_ == 13 ? 2 : dlss_model_ == 11 ? 3 : dlss_model_ == 10 ? 4 : dlss_model_ == 255 ? 0 : -1, true, dm_hl_); // DLSS Model: Auto | L | M | K | J
    PlaceHighlight("nmseg", "nmhl", "nmhlglow", nr_model_ == 1 ? 1 : 0, true, nm_hl_);                           // Neural Rendering: Fast | Quality
    PlaceHighlight("nsseg", "nshl", "nshlglow", nr_style_, nr_style_count_ > 1, ns_hl_);                         // Neural Rendering Style: 1 | 2 | 3 ...
    PlaceHighlight("upseg", "uphl", "uphlglow", upscaler_, true, up_hl_);                                        // DLSS | FSR 3.1
    PlaceHighlight("rfseg", "rfhl", "rfhlglow", reflex_ > 0 ? 0 : 1, reflex_offered_, rf_hl_);                  // Low Latency Frame Pacing: On | Off (same columns as V-Sync)
    PlaceHover();
}

bool View::Animating() const
{
    return context_ && context_->GetNextUpdateDelay() == 0.0;
}

void View::SetPointer(bool show, float x, float y)
{
    if (!document_) return;
    Rml::Element* pointer = document_->GetElementById("cursor");
    if (!pointer) return;
    if (show != pointer_shown_) {
        pointer->SetProperty(Rml::PropertyId::Display, Rml::Property(show ? Rml::Style::Display::Block : Rml::Style::Display::None));
        pointer_shown_ = show;
    }
    if (show) {
        pointer->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::PX));
        pointer->SetProperty(Rml::PropertyId::Top, Rml::Property(y, Rml::Unit::PX));
    }
}

void View::SetFrosted(bool frosted)
{
    if (!document_ || frosted == frosted_) return;
    frosted_ = frosted;
    document_->SetClass("frosted", frosted);
}

bool View::SliderFocused() const
{
    if (!document_) return false;
    for (Rml::Element* e = document_->GetFocusLeafNode(); e && e != document_; e = e->GetParentNode())
        if (e->GetTagName() == "input" && e->GetAttribute<Rml::String>("type", "") == "range") return true;
    return false;
}

bool View::Holding(Rml::Element* slider) const
{
    if (!slider) return false;
    if (slider->IsPseudoClassSet("active")) return true;
    if (!adjusting_ || !document_) return false;
    for (Rml::Element* e = document_->GetFocusLeafNode(); e && e != document_; e = e->GetParentNode())
        if (e == slider) return true;
    return false;
}

void View::SetAdjusting(bool adjusting)
{
    if (adjusting_ == adjusting) return;
    adjusting_ = adjusting;
    if (document_) document_->SetClass("adjusting", adjusting);
}

void View::FocusOn(const char* id)
{
    if (!document_) return;
    if (Rml::Element* e = document_->GetElementById(id)) e->Focus(true);
}

bool View::Back()
{
    if (!document_) return false;
    SetAdjusting(false);
    if (lod_open_) {
        SetLodOpen(false);
        FocusOn("lod-number");
        return true;
    }
    if (debug_open_) {
        if (Assign(debug_open_, false) && model_) model_.DirtyVariable("debug_open");
        FocusOn("debug-open");
        return true;
    }
    if (more_open_) {
        SetMoreOpen(false);
        FocusOn("more-settings");
        return true;
    }
    return false;
}

bool View::ControlFocused() const
{
    return document_ && document_->GetFocusLeafNode() != document_;
}

} // namespace na::glass
