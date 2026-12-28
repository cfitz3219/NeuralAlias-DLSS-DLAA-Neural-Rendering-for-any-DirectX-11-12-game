// The glass menu's document and its behaviour: loads menu.rml into an RmlUi context, keeps its
// data in step with a Snapshot and turns clicks into Actions. No Direct3D or Windows here.
#pragma once

#include "glass_model.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Types.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <string>
#include <vector>

namespace Rml { class Context; class ElementDocument; class Element; }

namespace na::glass {

class View {
public:
    // `rml` is the text of menu.rml. Returns false with `error` set when the document does not load.
    bool Create(Rml::Context* context, const std::string& rml, std::string& error);
    void Destroy();
    // The menu was just opened: play the entrance from the start.
    void Opened();
    // Once per menu frame, before Context::Update.
    void Update(const Snapshot& snapshot, const Actions& actions);
    // After Context::Update: places the level highlight on the chosen level.
    void AfterLayout();
    // True from the press on "DLSS | FSR 3.1" until the strip is on its way back up.
    bool Swapping() const { return swap_wanted_ >= 0; }
    bool MoreOpen() const { return more_open_; }
    void SetMoreOpen(bool open);
    // True while something in the menu is still moving (the host keeps drawing either way; tests use it).
    bool Animating() const;
    // A control inside the menu has the keyboard/controller focus.
    bool ControlFocused() const;
    // The focus is on a slider (any of them: sharpening, Neural Rendering's two).
    bool SliderFocused() const;
    // Back one step (B on a controller, Escape on the keyboard): the LOD list, then the Debug menu
    // (back to the main cards), then More. The focus goes to the control that opened what was put
    // away. False: nothing was open, so Back closes the menu.
    bool Back();
    // A held on the focused slider: the stick or D-pad moves its value. The ring turns white, and
    // the value is saved once A is let go (as with a mouse drag), not at every step.
    void SetAdjusting(bool adjusting);
    bool Adjusting() const { return adjusting_; }
    // The menu's own pointer, for when the game hides the system one. Client pixels.
    void SetPointer(bool show, float x, float y);
    // The game's picture is blurred behind the glass this frame: the glass lets it through.
    void SetFrosted(bool frosted);

private:
    void FocusOn(const char* id);
    bool Holding(Rml::Element* slider) const; // dragged by the pointer, or moved from the controller
    bool adjusting_ = false;
    struct LevelRow { Rml::String name; bool offered = true; };
    Rml::Context* context_ = nullptr;
    Rml::ElementDocument* document_ = nullptr;
    Rml::DataModelHandle model_;
    Actions actions_{};
    int open_stage_ = 0; // 0 idle, 1 closed class state applied, waits one update before opening

    // Bound data
    bool enabled_ = true, fg_offered_ = false, fg_can_ = false, fg_x3_ = true, nr_offered_ = false, nr_can_ = false, nr_on_ = false, more_open_ = false, jitter_r2_ = false, lod_can_ = true;
    Rml::String careful_note_;
    bool native_dlss_ = false;
    bool loupe_available_ = false, loupe_open_ = false, loupe_ready_ = false, loupe_saving_ = false, loupe_split_ = false;
    Rml::String loupe_note_, stretch_note_, msaa_title_, msaa_help_, msaa_action_;
    bool msaa_passive_ = false, msaa_failed_ = false, msaa_report_ = false;
    bool stretch_offered_ = false, stretch_on_ = false;
    bool sharpness_offered_ = true, dlss_model_offered_ = true, fg_model_offered_ = true, fg_vsync_ = true, game_msaa_met_ = false, game_msaa_on_ = false;
    bool sharpness_held_ = false;
    Rml::String nr_note_, fg_note_;
    int lod_ = 100;
    Rml::String lod_word_, lod_text_, debug_note_, fg_model_note_;
    int dlss_model_ = 255;
    float dm_hl_[4] = {-1.f, -1.f};
    int fg_count_ = 0, fg_model_ = 0, nr_model_ = 0, nr_strength_ = 100, nr_paper_white_ = 200;
    bool frame_pacer_ = false;
    bool reflex_offered_ = false;
    int reflex_ = 1;
    Rml::String reflex_note_;
    float rf_hl_[4] = {-1.f, -1.f};
    int nr_style_ = 0, nr_style_count_ = 1;
    std::vector<int> nr_styles_; // 1, 2, 3 ...
    float ns_hl_[4] = {-1.f, -1.f};
    bool nr_hdr_ = false, nr_strength_dirty_ = false, nr_paper_white_dirty_ = false;
    struct DebugRow { int id = 0; Rml::String label, button; bool on = false, available = true; };
    Rml::Vector<DebugRow> debug_capture_, debug_diagnose_;
    bool debug_open_ = false;
    int word_flip_ = 0;
    struct LodOption { int x100 = 0; Rml::String text; };
    Rml::Vector<LodOption> lod_options_;
    bool lod_open_ = false;
    void SetLodText();
    void SetLodOpen(bool open);
    bool SyncDebug(Rml::Vector<DebugRow>& rows, const std::vector<DebugItem>& items);
    bool preparing_ = false, failed_ = false, engaged_ = false;
    int menu_edge_ = -1;
    int level_ = 0, sharpness_ = 49;
    Rml::String word_, game_, jitter_name_;
    Rml::Vector<LevelRow> levels_;
    bool sharpness_dirty_ = false;
    float level_hl_[4] = {-1, -1, -1, -1};
    float fg_hl_[4] = {-1, -1}, fm_hl_[4] = {-1, -1}, vs_hl_[4] = {-1, -1}, ga_hl_[4] = {-1, -1}, nm_hl_[4] = {-1, -1}, up_hl_[4] = {-1, -1};
    // DLSS | FSR 3.1: the family in use, what can be picked, and the swap in progress (core/upscaler_choice.hpp).
    bool upscaler_offered_ = false, dlss_offered_ = true, fsr_offered_ = false, fsr_ = false;
    int upscaler_ = 0;
    int swap_wanted_ = -1;      // the family asked for while the menu ducks under; -1: no swap
    double swap_asked_at_ = 0;  // seconds, the system interface's clock
    bool swap_told_ = false;    // the program has been told (once the strip is out of sight)
    void StepSwap(const Snapshot& snapshot);
    void ResetHighlights();
    void PlaceHighlight(const char* seg_id, const char* hl_id, const char* glow_id, int chosen_index, bool show_any, float cache[4]);
    void PlaceHover(); // the floating highlight follows the control under the pointer
    Rml::Element* hover_target_ = nullptr;
    float hover_box_[4] = {-1, -1, -1, -1};
    bool pointer_shown_ = false;
    bool frosted_ = false;
};

} // namespace na::glass
