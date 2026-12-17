// Route A runtime settings: the single source the ini, the menu and the NGX
// override layer all agree on. Every field is a std::atomic so cross-thread
// reads are tear-free without locks on the hot path.
//
// Model (A19): the menu mirrors a game's DLSS page. `enabled` is the master
// switch (OFF = the game's own DLSS settings apply, NeuralAlias passes
// everything through). `dlss_mode` selects the render scale NVIDIA defines
// for each quality mode; NeuralAlias answers the engine's optimal-settings
// query with that size. Future features (frame generation, neural
// rendering) add their own fields here and their own menu sections.
//
// A30 (proposal S-001, additive) added a text preference under [overlay];
// A44 replaced it with `text_bold` (0 standard, 1 bold) and added the
// remembered window placement (win_x/y/w/h). A sharpness field is
// deliberately NOT added until a backend exists.
#pragma once

#include <atomic>
#include <cstdint>

namespace na::settings {

inline constexpr uint32_t kDefaultSharpenSlider = 49;
inline constexpr uint32_t kMaxSharpenStrength = 150;
inline constexpr uint32_t kDefaultJ2CaptureFrames = 12;
inline constexpr uint32_t kLongJ2CaptureFrames = 30;
inline constexpr uint32_t SharpenSliderFromLegacy(uint32_t old_percent) {
    return old_percent >= 75 ? 100 : (old_percent * 4 + 1) / 3;
}
inline constexpr uint32_t SharpenStrength(uint32_t percent, bool reduced = false) {
    if (percent > 100) percent = 100;
    // Round half steps to even. Every surviving old slider setting maps
    // back to its exact (even) shader strength after profile migration.
    uint32_t strength = percent * 3 / 2;
    if ((percent % 2) && (strength % 2)) ++strength;
    return reduced ? strength / 2 : strength;
}

// The existing Vulkan shader uses this curve. The new DirectX filter uses the extended curve below.
inline constexpr uint32_t ClarityDetailStrength(uint32_t strength) {
    if (strength > kMaxSharpenStrength) strength = kMaxSharpenStrength;
    const uint32_t slider = (2 * strength + 1) / 3;
    const uint32_t steps = slider * 15;
    const uint32_t rounded_down = steps / 8;
    const uint32_t remainder = steps % 8;
    return rounded_down + (remainder > 4 || (remainder == 4 && rounded_down % 2));
}
static_assert(ClarityDetailStrength(0) == 0);
static_assert(ClarityDetailStrength(SharpenStrength(75)) == 141);
static_assert(ClarityDetailStrength(SharpenStrength(100)) == 188);

// Recover the nearest dial position after the Referee's reduction and extend
// the earlier detail curve to 130% (15/8 * 13/10 = 39/16). Round to even.
inline constexpr uint32_t SharpenDetailStrength(uint32_t strength) {
    if (strength > kMaxSharpenStrength) strength = kMaxSharpenStrength;
    const uint32_t slider = (2 * strength + 1) / 3;
    const uint32_t steps = slider * 39;
    const uint32_t rounded_down = steps / 16, remainder = steps % 16;
    return rounded_down + (remainder > 8 || (remainder == 8 && rounded_down % 2));
}
static_assert(SharpenDetailStrength(0) == 0);
static_assert(SharpenDetailStrength(SharpenStrength(49)) == 119);
static_assert(SharpenDetailStrength(SharpenStrength(50)) == 122);
static_assert(SharpenDetailStrength(SharpenStrength(100)) == 244);

// Live DLAA keeps the former slider at its 50% setting for all game profiles.
inline constexpr uint32_t kObjectFlowLoosen = 50;

enum class DlssMode : uint32_t {
    DLAA = 0,         // 100% â€” render at output resolution
    Quality = 1,      // 66.7%
    Balanced = 2,     // 58%
    Performance = 3,  // 50%
    UltraPerformance = 4, // 33.3%
    Count = 5
};

// NVIDIA's published per-mode scale factors.
inline float ScaleForMode(DlssMode m)
{
    switch (m) {
    case DlssMode::DLAA: return 1.0f;
    case DlssMode::Quality: return 0.66666667f;
    case DlssMode::Balanced: return 0.58f;
    case DlssMode::Performance: return 0.5f;
    case DlssMode::UltraPerformance: return 0.33333334f;
    default: return 1.0f;
    }
}
inline const char* NameForMode(DlssMode m)
{
    switch (m) {
    case DlssMode::DLAA: return "DLAA";
    case DlssMode::Quality: return "Quality";
    case DlssMode::Balanced: return "Balanced";
    case DlssMode::Performance: return "Performance";
    case DlssMode::UltraPerformance: return "Ultra Performance";
    default: return "?";
    }
}

// "LOD Bias" left on automatic (any value above 0 reads as automatic).
constexpr int32_t kTextureDetailAuto = 1;
struct Settings {
    std::atomic<uint32_t> enabled{1};   // master switch (NeuralAlias controls DLSS)
    std::atomic<uint32_t> dlss_mode{0}; // DlssMode
    std::atomic<uint32_t> follow_game_resolution{0}; // preserve engine render size/PQ; override presets only
    std::atomic<int32_t> preset{-1};    // -1 = let NVIDIA choose; 1..13 = A..M
    std::atomic<int32_t> rr_preset{0};  // Ray Reconstruction: 0 = let NVIDIA choose; 4 D, 5 E, 6 F (its only usable presets)
    std::atomic<uint32_t> overlay_open{0};
    std::atomic<uint32_t> text_bold{0}; // A44: 0 standard weight, 1 bold (replaces text_size)
    std::atomic<uint32_t> fill_screen{0}; // render-small: keep the game windowed but borderless over the whole monitor (opt-in since the virtual screen makes borderless and fullscreen work directly)
    // A44: remembered menu window placement in client pixels (0 = default).
    std::atomic<int32_t> win_x{0}, win_y{0}, win_w{0}, win_h{0};
    // Neural Rendering (A30, [nr] section). Off by default; percentages 0..100.
    std::atomic<uint32_t> nr_enabled{0};
    std::atomic<uint32_t> nr_intensity{100};
    std::atomic<uint32_t> j2_color_contrast{1};
    std::atomic<uint32_t> j2_sharpness{kDefaultSharpenSlider}; // menu 0..100 = shader strength 0..150
    std::atomic<uint32_t> j2_debug_jitter{0}; // session only, normal declaration at launch
    // Render-small HUD: 0 = the HUD goes through DLSS with the scene; 1..100 = HUD pixels are
    // kept out of DLSS and upscaled by NIS at this sharpness. [j2] hud_nis.
    std::atomic<uint32_t> j2_hud_nis{50};
    std::atomic<uint32_t> j2_upscaler{0}; // the upscaler family asked for: 0 DLSS, 1 FSR 3.1 (core/upscaler_choice.hpp); [j2] upscaler; live (More: DLSS | FSR 3.1, no restart)
    // VARIANT: dlss/see-through-mask (j2/see_through.hpp): 1 on (default), 0 off; [j2] see_through; live (Debug menu).
    std::atomic<uint32_t> j2_see_through{1};
    std::atomic<uint32_t> j2_jitter_r2{1}; // jitter sequence: 1 R2, 0 Halton 2,3; [j2] jitter_sequence_v2; live (Debug menu)
    // Fold the shading, live test (core/fold_shading.hpp): 0 DLAA, 1 Quality (2x1 blocks), 2 Performance
    // (2x2 blocks). Menu only and never saved: every launch starts on DLAA.
    std::atomic<uint32_t> j2_fold_mode{0};
    // The level that is on screen now (same values as j2_fold_mode: 0 DLAA, 1 Quality, 2 Performance,
    // 3 Balanced), written by the route that delivers it. Not saved. The LOD bias follows it.
    std::atomic<uint32_t> j2_level_shown{0};
    // Anisotropic filtering on the game's world textures, no menu control:
    // hidden [j2] anisotropic_filter = -1 automatic (default), 0 off (the game's own), 16 forced.
    // Re-read live when either ini changes (PollHiddenSettings). Rule: core/anisotropic_auto.hpp.
    std::atomic<int32_t> af_mode{-1};
    // J2 texture detail in effect at full resolution, x 100: a mirror of the choice below, written at
    // game start and when the menu changes it. The old [j2] mip_bias key no longer chooses anything.
    std::atomic<int32_t> j2_mip_bias_x100{-100};
    // The menu's "Texture mip bias" choice ([j2] texture_detail): kTextureDetailAuto = the automatic
    // total (-1.00 at full resolution), otherwise the chosen total x 100 (0 = the game's own, -50,
    // -158, -200, -225). Live; remembered per game.
    std::atomic<int32_t> j2_texture_detail_x100{kTextureDetailAuto};
    std::atomic<bool> j2_inline{false}; // legacy [j2] inline=1: same as route=inline (diagnostic override)
    std::atomic<uint32_t> j2_route{0};  // [j2] route: 0 auto (default), 1 between, 2 inline (diagnostic overrides)
    // J2 evidence capture ([j2] per game): frames per capture, hotkey (virtual-key code),
    // and an optional automatic capture N seconds after start (0 = only on request).
    std::atomic<uint32_t> j2_capture_frames{kDefaultJ2CaptureFrames};
    std::atomic<uint32_t> j2_capture_key{0x77}; // F8
    std::atomic<uint32_t> j2_capture_after_s{0};
    std::atomic<uint32_t> j2_capture_auto{0};        // automatic capture sessions per run (0 = off)
    std::atomic<uint32_t> j2_capture_cooldown_s{20}; // seconds between automatic captures
    std::atomic<uint32_t> j2_scale_mode{0}; // P4-4 slider route: DlssMode the game renders at ([j2] scale_mode; 0 = DLAA)
    // Remembered jitter conventions (na::jitter::Convention; 0 = not learned yet), per game in the
    // user ini ([j2] jitter_conv_flow / jitter_conv_final): the calibration starts from them.
    std::atomic<uint32_t> j2_jitter_conv_flow{0}, j2_jitter_conv_final{0};
    // [j2] jitter_shift: the colour DLSS gets is resampled by the declared jitter so the picture
    // does not shake (1 = on, -1 = on with the opposite sign, 0 = off). The tester 2026-11-04.
    std::atomic<int32_t> j2_jitter_shift{1};
    // [j2] viewport_jitter: real sub-pixel samples. The game's scene draws (live scene depth bound,
    // depth test on) get viewports moved by the jitter, and DLSS is told exactly that value; the
    // camera-matrix write and jitter_shift are bypassed while on (1 = on, -1 = on, declared with
    // the opposite sign, 0 = off: the camera-matrix route). The tester 2026-11-04. Loading the ini
    // turns it on unless the ini says otherwise; without a Load (tests) the camera-matrix route stays.
    std::atomic<int32_t> j2_viewport_jitter{0};
    // VARIANT: jitter/ramp-after-restart: frames over which the jitter comes back after a DLSS history restart
    // (core/temporal_jitter.hpp RestartJitterScale); 0 = jitter/full-after-restart. Hidden: [j2] restart_ramp.
    std::atomic<uint32_t> j2_restart_ramp{8};
    // VARIANT: camera/optional
    // [j2] camera: what the scene camera is to DLAA on the native DX11 route (2026-11-16, the tester:
    // "eliminate the dependency"). 1 = used when found (default): a frame without one still gets DLAA,
    // with motion measured from the picture. 0 = never looked for: nothing camera-related runs.
    // 2 = required: a frame without a camera is left alone (the behaviour before this setting).
    // Live, saved per game.
    std::atomic<int32_t> j2_camera{1};
    // Draw replay: per-object motion from the game's own draws replayed with
    // stream output, fed as engine motion. No menu entry and not saved
    //: the effective switch, written by the automatic control below.
    std::atomic<uint32_t> j2_draw_replay{0};
    // 1: draw replay switches itself (diag/replay_auto.hpp writes j2_draw_replay once a second). Set by
    // Load from [j2] object_replay = auto (default) | 0 | 1; 0 here leaves j2_draw_replay as stored.
    std::atomic<uint32_t> j2_object_replay_auto{0};
    // Expanded vertices draw replay may run again per frame ([j2] replay_vertex_budget, 0 = no budget).
    // 3 million a frame cost about 10 ms on an RTX 5070 Ti at 3440x1440.
    std::atomic<uint32_t> j2_replay_budget{1000000};
    // VARIANT: replay/movers-first ([j2] replay_movers, 1 = on): within the budget, draws known to move
    // by themselves are replayed first and the rest are tried in turn (core/replay_movers.hpp).
    // 0 = the budget's hashed sample alone.
    std::atomic<uint32_t> j2_replay_movers{1};
    // The world drawn small is tried first at Quality and Performance (1, default again since 2026-12-17), on
    // DX11 and DX12 alike, now that a level keeps it only when every frame is all small (world/all-or-nothing)
    // and it was timed faster than the shaders method (world/speed-trial); the verdict is remembered per game
    // (core/referee_world_verdict.hpp). The Fold stays the fallback everywhere. 0 = shelved: the levels are
    // shown by the shaders method (the Fold) only.
    std::atomic<uint32_t> world_small_offered{1};
    // TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
    // How Quality and Performance are made, picked in the menu to compare by eye. 0 Automatic (the rules
    // above), 1 the world drawn small, kept (no timing trial, nothing remembered or ended for the game), 2 the
    // Fold only (as world_small_offered = 0). Live, never saved: every launch starts on Automatic.
    std::atomic<uint32_t> world_method{0};
    // VARIANT: flow/nvidia-on-block-shaded-levels
    // 1 (default since 2026-12-11): with no camera in use, Quality and Performance in the shaders method are
    // measured on the WHOLE picture, by NVIDIA's engine (its blocks averaged in the engine's encode, only the
    // kept pixels decided); where NVIDIA's engine cannot run, the AMD search measures the whole picture and
    // stays. 0: the AMD search measures the whole picture. Why the whole picture: The tester's WWII run of
    // 2026-12-10 11:27 PM PT (camera dropped, Performance) replayed on the RTX card: places off by more than
    // a pixel after DLSS were 9.5 % and 5.2 % measured on the small picture (worse than no motion at all,
    // 7.8 %) and 4.6 % and 3.2 % measured on the whole picture. The tester 2026-12-11 12:01 AM PT: "I'd prefer
    // optical flow at full screen and live with the cost."
    std::atomic<uint32_t> flow_nvidia_on_levels{1};
    // Per-game diagnostics: 1 keeps offsets, 2 tightens a supported fit, 4 aligns a slow fit to the image.
    std::atomic<uint32_t> motion_fraction{7};
    // VARIANT: flow/small-picture-at-levels
    // 0 (default): see above. 1: the earlier way, kept: a level's motion is measured on its own small
    // (folded) picture, by NVIDIA's engine on the small picture (flow/nvidia-on-the-small-picture) or the AMD
    // search there. Cheaper (about 2 ms of GPU at Performance); its vectors are coarser than the output grid.
    std::atomic<uint32_t> flow_small_picture_at_levels{0};
    // VARIANT: flow/engine-ladder
    // 1 (default): the Referee decides once per game install which optical flow engine measures (the tester
    // 2026-12-10 2:39 PM PT; core/referee_flow_ladder.hpp, diag/flow_ladder.hpp). 0: NVIDIA's engine wherever
    // it can run, as before (the fixtures, which prove each engine by itself, set 0).
    std::atomic<uint32_t> flow_engine_ladder{1};
    // VARIANT: camera/disagreement-lasts-in-time (with camera/kept-scoring-when-dropped)
    // 1: the Referee drops a found camera only after the pictures have
    // contradicted it without a break for a second, keeps scoring a dropped camera against the pictures' own
    // movement and takes it back once it has agreed for two seconds, after a holding time that doubles with each
    // drop (core/referee_camera_trust.hpp). 0: the rule before, kept: 12 of the newest 16 speaking pairs against
    // drop it at once, and only a new scene brings it back. Read when a camera source is first judged.
    std::atomic<uint32_t> camera_trust_in_time{1};
    // Effective runtime state, set when the host selects its rendering route.
    std::atomic<uint32_t> referee_enabled{0};
    // Per-game diagnostic controls. A fresh run can isolate one motion change
    // without changing the model, sampling, camera provider or other settings.
    static constexpr uint32_t kCameraDepth=1, kFarLayers=2, kDepthEdges=4;
    static constexpr uint32_t kMotionChecks=kCameraDepth | kFarLayers | kDepthEdges;
    std::atomic<uint32_t> motion_checks{kMotionChecks};
    std::atomic<bool> motion_trace{false};
    std::atomic<bool> motion_repeat{true}; // independent of camera and depth checks
    // Frames between two looks the Referee takes at the world drawn small because a new reader of a full-size
    // picture was met while live (world/all-or-nothing); [diagnostics] world_relook_gap, tests shorten it.
    std::atomic<uint32_t> world_relook_gap{3600};
    std::atomic<uint32_t> referee_every_ms{500}; // [referee] every_ms: one pair of frames this often
    std::atomic<uint32_t> referee_log_s{5};      // [referee] log_seconds: one `referee` line this often
    std::atomic<uint32_t> j2_preset{255};    // [j2] preset_v2. Automatic (255) uses K for DLAA/Quality and M for Balanced/Performance. 0 = NVIDIA default.
    std::atomic<uint32_t> nr_structure{100};
    std::atomic<uint32_t> nr_tone{0};
    std::atomic<uint32_t> nr_skin{100};
    std::atomic<uint32_t> nr_paper_white{200}; // nits, HDR chains only
    std::atomic<uint32_t> nr_model{0};         // 0 newer model (NVIDIA default: faster, subtler), 1 original model (stronger, slower)
    std::atomic<uint32_t> nr_hdr_mode{0};      // 0 auto (swap chain colour space), 1 force HDR10, 2 force SDR
    // A52: live hardware optical flow ([motion] section). Experimental, off by default.
    std::atomic<uint32_t> motion_enabled{0};
    std::atomic<uint32_t> motion_grid{4};      // 1, 2 or 4 (NVOFA grid)
    std::atomic<uint32_t> motion_perf{5};      // 5 best, 10 medium, 20 fast
    std::atomic<uint32_t> motion_downscale{2}; // A58: engine input = display / downscale (1, 2 or 4); 2 â‰ˆ 4x cheaper
    // A59: Frame Generation ([fg] section). Off by default.
    //  mode: 0 Fixed (always `multiplier`), 1 Dynamic (up to `multiplier`,
    //        chosen every frame to reach `target_fps`, or the display's
    //        refresh rate when target_fps is 0).
    //  multiplier: 2..6 (frames shown per rendered frame).
    std::atomic<int32_t> reflex_mode{1}; // 0 Off, 1 On (default), 2 On + Boost; engine adapter supplies timings
    std::atomic<uint32_t> fg_enabled{0};
    std::atomic<uint32_t> fg_mode{1};
    std::atomic<uint32_t> fg_profile_override{0}; // per-deployment opt-in
    std::atomic<uint32_t> fg_preset{1}; // NVIDIA driver-profile request: A=1 (default), B=2, C=3; restart after change
    std::atomic<uint32_t> fg_multiplier{2};
    // Route B "Frame Gen Models": 0 = not chosen (NVIDIA's own default model), 2 = Quality
    // (NVIDIA's model B), 3 = Fast (NVIDIA's model C). Remembered per game; applied live, no restart.
    std::atomic<uint32_t> fg_model{0};
    std::atomic<uint32_t> fg_target_fps{0};
    // Route B live x2: The still-area steadying on the generated picture (fg/steady_pass.hpp).
    // 1 On (default), 0 Off. Remembered per game under [fg_steady_games] <game key>; applies live.
    std::atomic<uint32_t> fg_steady{1};
    // VARIANT: hudpaste/moves-with-scene (1, default) | hudpaste/screen-fixed (0): x2 places interface that
    // moves with the scene (map names) at each generated picture's time (fg/hud_move.hpp). Hidden: [fg] hud_move.
    std::atomic<uint32_t> fg_hud_move{1};
    // A69: the freeze watchdog switched Frame Generation off at this time
    // (seconds since 1970, 0 = never). Shown in the menu until FG is re-enabled.
    std::atomic<uint32_t> fg_frozen_at{0};
    // The GAME's own frame generation (Streamline DLSS-G), [native_fg] section:
    // requests applied to the game's slDLSSGSetOptions by the SL boundary.
    //  mode: 0 the game's setting (default, no change), 1 Off, 2 On, 3 Dynamic
    //  frames: generated frames per real frame (1 = 2x ... 5 = 6x); 0 = the game's
    std::atomic<uint32_t> native_fg_mode{0};
    std::atomic<uint32_t> native_fg_frames{0};
    std::atomic<uint32_t> nr_style{0}; // user choice under More, zero-based
};

Settings& Get();
// Both smaller render targets and block shading use the same per-level totals.
// NVIDIA DLSS SR guide 3.5 gives log2(render width / output width) - 1 at zero
// native bias and epsilon. Standard Quality gives -1.58 and Performance -2.00.
// NeuralAlias deliberately uses -2.25 for Performance and -2.00 for Balanced.
// A nonzero target replaces the game's sampler bias. Zero keeps the original.
constexpr int32_t LevelLodBiasX100(uint32_t level) { return level == 1 ? -158 : level == 3 ? -200 : level == 2 ? -225 : -100; }
inline int32_t LodBiasX100(const Settings& s, uint32_t level)
{
    const int32_t c = s.j2_texture_detail_x100.load(std::memory_order_relaxed);
    return c > 0 ? LevelLodBiasX100(level) : (c < -300 ? -300 : c); // a hand-picked total: 0 to -3.00
}
// For the level on screen now.
inline int32_t LodBiasX100(const Settings& s) { return LodBiasX100(s, s.j2_level_shown.load(std::memory_order_relaxed)); }
inline float LodBias(const Settings& s) { return static_cast<float>(LodBiasX100(s)) / 100.0f; }
// At full resolution (DLAA).
inline int32_t DlaaMipBiasX100(const Settings& s) { return LodBiasX100(s, 0); }
inline float DlaaMipBias(const Settings& s) { return static_cast<float>(DlaaMipBiasX100(s)) / 100.0f; }

// TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
// The menu's "Upscaling method (test)": see world_method above.
inline constexpr uint32_t kWorldMethodAutomatic = 0, kWorldMethodDrawnSmall = 1, kWorldMethodFold = 2;
inline uint32_t WorldMethod() { const uint32_t m = Get().world_method.load(std::memory_order_relaxed); return m <= kWorldMethodFold ? m : kWorldMethodAutomatic; }
// The world drawn small is tried at all: offered, and the Fold is not picked by hand.
inline bool WorldSmallOffered() { return Get().world_small_offered.load(std::memory_order_relaxed) && WorldMethod() != kWorldMethodFold; }

// Consolidation build policy. Keep saved modes and experimental code available
// for future builds, but gate production activation before installing hooks.
inline constexpr bool AddedUpscalingAllowed() { return false; }
enum class NrWriteSource : uint32_t { DefaultIni=1, UserIni=2, Overlay=3, SafeStartup=4 };
struct NrWrite {
    uint64_t sequence=0, tick_ms=0;
    uint32_t thread=0, before=0, after=0;
    NrWriteSource source=NrWriteSource::DefaultIni;
    uint32_t input_flags=0; // observed: mouse-release1, pad-A2, Enter4, Space8; not inferred intent
};
struct NrWriteHistory { NrWrite entries[16]{}; uint32_t count=0; };
// Runtime NR-setting writers use this for a bounded in-memory receipt. No
// file I/O here; the existing status worker emits the records later.
void SetNrEnabled(bool enabled,NrWriteSource source,uint32_t input_flags=0);
NrWriteHistory GetNrWrites();

// Deploy-time defaults ini (beside the proxy DLL; may be read-only).
void SetIniPath(const wchar_t* path);
void ConfigureReferee(bool added_dlaa, bool gpu_checks);
// Where user changes are saved: %LOCALAPPDATA%\NeuralAlias\NeuralAliasSL.ini
const wchar_t* UserIniPath();
// Route B live Frame Generation: remember the Off / x2 choice for THIS game (the executable name)
// under [fg_games] in the user ini, instead of the shared [fg] keys other games use. Applies the
// saved choice now (Fixed mode, count from the saved multiplier; safe start keeps it off).
void BindFrameGenerationToGame(const wchar_t* game);
const wchar_t* FrameGenerationGameKey(); // empty when not bound
void Load();  // defaults ini, then user ini overrides when present
// Event log: emits one "setting" event per changed persisted field since the last call.
void WatchChanges(const char* source = nullptr);
// Hidden [j2] anisotropic_filter from one ini: false when the key is absent.
bool ReadAnisotropicFilter(const wchar_t* ini, int32_t* mode);
// af_mode -> the shared AF detector (core/anisotropic_auto.hpp).
void ApplyAnisotropicMode();
// Re-reads hidden ini settings when an ini file changed (at most once a second); true on a change.
bool PollHiddenSettings();
// One line with every effective J2/DLSS value and where it came from (user / game / builtin).
const char* EffectiveSummary();
// Settings -> user ini (only our keys). Returns false when any write failed;
// the menu then says the choice is active for this session but not saved.
bool Save();
// Production dispatch is queued to the existing init/control worker after
// renderer authority. Standalone hosts/tests retain synchronous Save().
using SaveDispatcher=bool(*)();
void DeferForRenderer(SaveDispatcher dispatcher);
bool BeginRendererSession(bool journal_allowed=true); // worker only; returns shared-persistence ownership
void PublishRendererReady();
bool EffectsReady();
// A transient capture override, independent of the user's saved effect choices.
bool ComparisonBaseline();
void SetComparisonBaseline(bool active);
bool CanPersist();
bool SaveFromWorker();
void SetSavePending();
void FlushSessionFailure();
// Result of most recent Save():0 never,1 saved,2 failed/read-only,3 queued.
uint32_t LastSaveResult();
// Startup/exit worker calls only. No settings file is rewritten by safe start.
void BeginSession(const wchar_t* marker_path=nullptr);
void EndSession(uint32_t exit_code);
void MarkSessionFailed(const char* reason);
bool SafeStart();
const char* SafeStartReason();
bool SafeProfileRestoreRequired();

} // namespace na::settings
