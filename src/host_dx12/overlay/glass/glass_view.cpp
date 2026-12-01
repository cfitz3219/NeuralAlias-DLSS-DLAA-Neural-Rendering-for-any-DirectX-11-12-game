#include "glass_view.hpp"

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
    c.RegisterArray<Rml::Vector<Rml::String>>();
    c.Bind("lods", &lod_numbers_);
    c.Bind("lod", &lod_);
    c.Bind("lod_can", &lod_can_);
    c.Bind("lod_word", &lod_word_);
    c.Bind("enabled", &enabled_);
    c.Bind("state", &state_);
    c.Bind("word", &word_);
    c.Bind("reason", &reason_);
    c.Bind("levels", &levels_);
    c.Bind("level", &level_);
    c.Bind("level_word", &level_word_);
    c.Bind("fg_offered", &fg_offered_);
    c.Bind("fg_can", &fg_can_);
    c.Bind("fg_on", &fg_on_);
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
    c.BindEventCallback("set_level", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty()) return;
        const int i = args[0].Get<int>(-1);
        if (i < 0 || i >= static_cast<int>(levels_.size()) || !levels_[static_cast<size_t>(i)].offered) return;
        if (actions_.set_level) actions_.set_level(i);
    });
    c.BindEventCallback("toggle_enabled", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.set_enabled) actions_.set_enabled(!enabled_);
    });
    c.BindEventCallback("toggle_fg", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (!fg_on_ && !fg_can_) return; // switching off is always allowed
        if (actions_.set_frame_generation) actions_.set_frame_generation(!fg_on_);
    });
    c.BindEventCallback("toggle_jitter", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        if (actions_.set_jitter_r2) actions_.set_jitter_r2(!jitter_r2_);
    });
    c.BindEventCallback("set_lod", [this](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (args.empty() || !lod_can_) return;
        const int i = args[0].Get<int>(-1);
        if (i < 0 || i >= static_cast<int>(lod_numbers_.size()) || i == lod_) return;
        if (actions_.set_lod) actions_.set_lod(i);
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
    jitter_name_ = "Halton";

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
    hl_left_ = hl_width_ = -1;
    pointer_shown_ = false;
}

void View::Opened()
{
    if (!document_) return;
    if (Rml::Element* bar = document_->GetElementById("bar")) bar->SetClass("open", false);
    SetMoreOpen(false);
    open_stage_ = 1;
}

void View::SetMoreOpen(bool open)
{
    if (Assign(more_open_, open) && model_) model_.DirtyVariable("more_open");
}

void View::Update(const Snapshot& s, const Actions& actions)
{
    actions_ = actions;
    if (!document_ || !model_) return;
    // The closed look has had one update to take hold; now start the entrance.
    if (open_stage_ == 2) {
        if (Rml::Element* bar = document_->GetElementById("bar")) bar->SetClass("open", true);
        open_stage_ = 0;
    } else if (open_stage_ == 1) {
        open_stage_ = 2;
    }
    const auto dirty = [this](const char* name) { model_.DirtyVariable(name); };
    if (Assign(enabled_, s.enabled)) dirty("enabled");
    if (Assign(state_, static_cast<int>(s.state))) dirty("state");
    if (Assign(word_, Rml::String(s.word))) dirty("word");
    if (Assign(reason_, Rml::String(s.reason))) dirty("reason");
    if (Assign(level_, s.level)) dirty("level");
    if (Assign(level_word_, Rml::String(s.level_word))) dirty("level_word");
    if (Assign(fg_offered_, s.fg_offered)) dirty("fg_offered");
    if (Assign(fg_can_, s.fg_can)) dirty("fg_can");
    if (Assign(fg_on_, s.fg_on)) dirty("fg_on");
    if (Assign(game_, Rml::String(s.game))) dirty("game");
    if (Assign(jitter_r2_, s.jitter_r2) || jitter_name_.empty()) {
        jitter_name_ = jitter_r2_ ? "R2" : "Halton";
        dirty("jitter_name");
    }
    if (Assign(lod_, s.lod)) dirty("lod");
    if (Assign(lod_can_, s.lod_can)) dirty("lod_can");
    if (Assign(lod_word_, Rml::String(s.lod_word))) dirty("lod_word");
    bool lods_changed = lod_numbers_.size() != s.lod_numbers.size();
    for (size_t i = 0; !lods_changed && i < lod_numbers_.size(); ++i) lods_changed = lod_numbers_[i] != s.lod_numbers[i];
    if (lods_changed) {
        lod_numbers_.clear();
        for (const std::string& n : s.lod_numbers) lod_numbers_.push_back(Rml::String(n));
        dirty("lods");
    }
    bool levels_changed = levels_.size() != s.levels.size();
    for (size_t i = 0; !levels_changed && i < levels_.size(); ++i)
        levels_changed = levels_[i].name != s.levels[i].name || levels_[i].offered != s.levels[i].offered;
    if (levels_changed) {
        levels_.clear();
        for (const Level& l : s.levels) levels_.push_back({Rml::String(l.name), l.offered});
        dirty("levels");
        hl_left_ = hl_width_ = -1;
    }
    // While the slider is held the menu owns the number; otherwise the program does.
    Rml::Element* sharp = document_->GetElementById("sharp");
    const bool held = sharp && sharp->IsPseudoClassSet("active");
    if (!held) {
        if (sharpness_dirty_) {
            sharpness_dirty_ = false;
            if (actions_.commit) actions_.commit();
        }
        if (Assign(sharpness_, s.sharpness)) dirty("sharpness");
    }
}

void View::AfterLayout()
{
    if (!document_) return;
    Rml::Element* seg = document_->GetElementById("seg");
    Rml::Element* hl = document_->GetElementById("hl");
    Rml::Element* glow = document_->GetElementById("hlglow");
    if (!seg || !hl) return;
    Rml::Element* chosen = nullptr;
    int index = 0;
    for (int i = 0; i < seg->GetNumChildren(); ++i) {
        Rml::Element* child = seg->GetChild(i);
        if (!child->IsClassSet("opt")) continue;
        if (index++ == level_) { chosen = child; break; }
    }
    const bool show = chosen != nullptr && enabled_;
    hl->SetProperty(Rml::PropertyId::Visibility, Rml::Property(show ? Rml::Style::Visibility::Visible : Rml::Style::Visibility::Hidden));
    if (glow) glow->SetProperty(Rml::PropertyId::Visibility, Rml::Property(show ? Rml::Style::Visibility::Visible : Rml::Style::Visibility::Hidden));
    if (!chosen) return;
    const float left = chosen->GetOffsetLeft(), width = chosen->GetOffsetWidth();
    const float top = chosen->GetOffsetTop(), height = chosen->GetOffsetHeight();
    if (left == hl_left_ && width == hl_width_) return;
    hl_left_ = left;
    hl_width_ = width;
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

bool View::SliderFocused() const
{
    if (!document_) return false;
    Rml::Element* slider = document_->GetElementById("sharp");
    for (Rml::Element* e = document_->GetFocusLeafNode(); e && slider; e = e->GetParentNode())
        if (e == slider) return true;
    return false;
}

bool View::ControlFocused() const
{
    return document_ && document_->GetFocusLeafNode() != document_;
}

} // namespace na::glass
