#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace neural_alias {
// Independent sampling math, applied by the verified Alien camera adapter.
// The adapter owns sequence advancement/reset and must select the main scene camera.
struct JitterSample { double x_pixels, y_pixels; };

// Applies equally to a scene prepass and its color draws. Once an adapter
// proves the scene has resolved, the game's subsequent composition stays
// on its original raster grid.
constexpr bool SceneDrawTakesJitter(bool active, uint64_t bound_depth, uint64_t scene_depth,
                                    bool tests_depth, bool after_resolve)
{
    return active && scene_depth && bound_depth == scene_depth && tests_depth && !after_resolve;
}
// VARIANT: jitter/shader-depth-readers
// A scene can write a depth-like layer as colour with its depth-tested draws and compare against
// that layer later in its mesh shaders, with the hardware depth test off (Three Kingdoms terrain,
// 2026-11-21: road and ground patches painted black on the samples that moved the layer furthest).
// Those readers are scene geometry on the layer's raster grid: they take the frame's full sample,
// like the draws that wrote the layer. Each field is a fact the host observed for this one draw;
// nothing here names a game, a format or a resource.
struct ShaderDepthReader {
    bool active = false;            // a sample is in force for this draw's frame
    bool tests_depth = false;       // hardware depth test on: the ordinary rule already decides
    bool scene_depth_bound = false; // the scene's depth buffer is the bound depth
    bool layer_took_sample = false; // a full-size depth-like colour layer was written by sampled, depth-tested scene draws
    bool reads_layer = false;       // this draw's pixel shader has that layer bound
    bool writes_layer = false;      // ... and must not be writing it
    bool mesh = false;              // more vertices than a full-screen pass
    bool several_targets = false;   // a material pass, not a composite into one picture
    bool scene_viewport = false;    // one viewport covering the whole scene target
};
constexpr bool ShaderDepthReaderTakesJitter(const ShaderDepthReader& r)
{
    return r.active && !r.tests_depth && r.scene_depth_bound && r.layer_took_sample && r.reads_layer &&
           !r.writes_layer && r.mesh && r.several_targets && r.scene_viewport;
}
// Why a candidate reader (depth test off, scene depth bound, a mesh) kept the game's own viewport.
enum class ShaderDepthRefusal : uint8_t { None, NoLayer, NotRead, WritesLayer, OneTarget, Viewport, Count };
constexpr ShaderDepthRefusal ShaderDepthReaderRefusal(const ShaderDepthReader& r)
{
    if (!r.layer_took_sample) return ShaderDepthRefusal::NoLayer;
    if (!r.several_targets) return ShaderDepthRefusal::OneTarget;
    if (!r.scene_viewport) return ShaderDepthRefusal::Viewport;
    if (r.writes_layer) return ShaderDepthRefusal::WritesLayer;
    if (!r.reads_layer) return ShaderDepthRefusal::NotRead;
    return ShaderDepthRefusal::None;
}
// VARIANT: referee/sample-locked-dropout
// The Referee's reaction to pixels that go exactly black on some samples and come back on others
// (core/referee_dropout.hpp): while it asks, every scene mesh the fixed rules above left on the
// game's own grid takes the frame's full sample too, whatever it reads and wherever it draws. The
// Referee keeps the move only if the dropouts stop on the samples that produced them, and takes it
// back otherwise. A full-screen pass is never moved, and nothing moves once the scene is handed over
// (the hosts clear the sample or prove the resolve there, as for every other scene draw).
struct StillMesh {
    bool asked = false;             // the Referee asks for the move on this scene
    bool active = false;            // a sample is in force for this draw's frame
    bool tests_depth = false;       // hardware depth test on: the ordinary rule already decides
    bool scene_depth_bound = false; // the scene's depth buffer is the bound depth
    bool mesh = false;              // more vertices than a full-screen pass
    bool scene_viewport = false;    // one viewport covering the whole scene target
};
constexpr bool StillMeshTakesJitter(const StillMesh& m)
{
    return m.asked && m.active && !m.tests_depth && m.scene_depth_bound && m.mesh && m.scene_viewport;
}
// VARIANT: jitter/scene-overlays (default) | jitter/depth-tested-only (the earlier rule)
// A mesh drawn into the scene's own colour picture while the frame's sample is in force, through the
// scene viewport with the scene depth bound, is scene content even with the hardware depth test off:
// map overlays, lines, decals and labels laid over the terrain (Hearts of Iron IV, 2026-11-27: rails
// and border bands drawn this way stayed on the game's grid, wobbled by the jitter under DLAA and
// smeared at Quality and Performance). It takes the frame's full sample like the depth-tested draws.
// Full-screen passes, other targets and anything after the scene is handed over are not scene
// overlays and keep the game's grid. The earlier rule (depth-tested draws only) is chosen again by
// the Referee's dropout watch when pixels drop out on the samples after the move (the hosts log the
// variant in force with the reason).
// VARIANT: jitter/small-scene-overlays (2026-12-27)
// A draw of two triangles or fewer is not a full-screen pass for that alone: an arrow head, a marker or a sprite laid
// over the terrain is one too, and left on the game's grid it steps against the shifted scene with every sample (Hearts of
// Iron IV: 14 such draws a picture, together under a thirtieth of the screen). What a full-screen pass does and they do
// not is read a picture of the frame pixel for pixel; moving it would shift that picture. So the few-cornered draw counts as
// a mesh (`mesh` below) when its pixel shader has no picture of the frame bound: a texture the frame can draw or copy into, of
// the scene's size (up to 63 rows or columns of padding) or a half, a quarter, an eighth or a sixteenth of it. A copy of the
// scene needs no render-target flag; what it cannot have is a chain of smaller levels or contents fixed when it was made. A fade over the whole screen that reads none is
// moved too, and looks the same: the widened viewport still covers every edge. In doubt it stays still, as before.
constexpr bool IsFramePicture(bool written, uint32_t w, uint32_t h, uint32_t scene_w, uint32_t scene_h)
{
    if (!written || !w || !h || !scene_w || !scene_h) return false;
    if (w >= scene_w && w - scene_w < 64 && h >= scene_h && h - scene_h < 64) return true;
    for (uint32_t part = 1; part <= 16; part *= 2)
        if ((w == scene_w / part || w == (scene_w + part - 1) / part) && (h == scene_h / part || h == (scene_h + part - 1) / part)) return true;
    return false;
}
struct SceneOverlay {
    // VARIANT: jitter/depth-tested-only when `enabled` is false (the Referee's overlay watch chose it)
    bool enabled = true;            // jitter/scene-overlays in force (false: jitter/depth-tested-only)
    bool active = false;            // a sample is in force for this draw's frame
    bool tests_depth = false;       // hardware depth test on: the ordinary rule already decides
    bool scene_depth_bound = false; // the scene's depth buffer is the bound depth
    bool scene_colour = false;      // the scene's own colour picture is a bound target
    bool mesh = false;              // more vertices than a full-screen pass, or few and no picture of the frame read
    bool scene_viewport = false;    // one viewport covering the whole scene target
    bool after_handover = false;    // the scene was already handed to DLSS (or proven resolved)
    // VARIANT: jitter/stationary-source-readers (2026-11-26): the mesh's pixel shader reads a depth-like
    // layer written THIS frame on the game's own grid (by draws that did not take the sample), or a proven exact
    // copy of one. Its exact texel lookups only agree with that grid: it stays on it, or it reads the wrong texel
    // (black on every sample in the fixture). A mesh reading a layer written on the sample's grid is the
    // shader-depth rule's; a mesh reading no such layer (the rails) takes the sample.
    bool reads_stationary_layer = false;
};
constexpr bool SceneOverlayTakesJitter(const SceneOverlay& o)
{
    return o.enabled && o.active && !o.tests_depth && o.scene_depth_bound && o.scene_colour && o.mesh && o.scene_viewport &&
           !o.after_handover && !o.reads_stationary_layer;
}
// VARIANT: jitter/ramp-after-restart (default, [j2] restart_ramp frames) | jitter/full-after-restart (0)
// After DLSS's history restarts, its first frames show the jittered input almost as it is: the wobble of the
// jitter itself, "like jitter viewed straight on" (the tester, Hearts of Iron IV 2026-11-27, 104 restarts in a run, 25 in
// two minutes). The frames after a restart therefore start with no offset and take the jitter back in steps:
// frame k after the restart (k = 1 the first frame accumulated on the new history) gets k / ramp of the sample.
// The restart frame itself was already drawn with its sample.
constexpr float RestartJitterScale(uint32_t frames_since_restart, uint32_t ramp)
{
    if (!ramp || frames_since_restart > ramp) return 1.f;
    return frames_since_restart <= 1 ? 0.f : float(frames_since_restart - 1) / float(ramp);
}
// The overlay owns this session-only transform. NVIDIA's F9/F10 hotkeys
// have no reported state we can reliably return to zero.
struct JitterDiagnostic {
    struct Scale { float x, y; };
    struct Configuration { float x, y; const char* name; };
    inline static constexpr Configuration scales[] = {
        {1, 1, "Normal jitter"},
        {.5f, .5f, "Half both ways"},
        {.5f, -.5f, "Half both ways. Flip up/down."},
        {-.5f, .5f, "Half both ways. Flip left/right."},
        {-.5f, -.5f, "Half both ways. Flip both."},
        {2, 2, "Double both ways"},
        {2, -2, "Double both ways. Flip up/down."},
        {-2, 2, "Double both ways. Flip left/right."},
        {-2, -2, "Double both ways. Flip both."},
        {1, -1, "Flip up/down only"},
        {-1, 1, "Flip left/right only"},
        {-1, -1, "Flip both directions"},
        {.5f, 1, "Half sideways only"}, {1, .5f, "Half up/down only"},
        {-.5f, 1, "Half and flip sideways only"}, {1, -.5f, "Half and flip up/down only"},
        {2, 1, "Double sideways only"}, {1, 2, "Double up/down only"},
        {-2, 1, "Double and flip sideways only"}, {1, -2, "Double and flip up/down only"}
    };
    static constexpr uint32_t count = sizeof(scales) / sizeof(scales[0]);
    uint32_t value = 0; // first count = normal axes, next count = swapped
    constexpr uint32_t Config() const { return value % count; }
    constexpr bool Swapped() const { return value >= count; }
    constexpr uint32_t WithConfig(uint32_t config) const { return (Swapped() ? count : 0) + config % count; }
    constexpr uint32_t ToggleAxes() const { return Config() + (Swapped() ? 0 : count); }
    constexpr Scale Declared(float x, float y) const {
        const auto scale = scales[Config()];
        const float sx = x * scale.x, sy = y * scale.y;
        return Swapped() ? Scale{sy, sx} : Scale{sx, sy};
    }
};
enum class JitterMode : uint8_t { Unset, Unshifted, Shifted };

// A recorded frame can still carry the previous setting. The history changes
// mode only on an evaluated frame whose raster agrees with the new request.
constexpr JitterMode JitterHistoryForFrame(JitterMode previous, bool requested, bool raster_shifted,
                                          JitterDiagnostic diagnostic = {}) {
    if (requested != raster_shifted) return previous;
    // Each declared transform has its own shifted history on this view.
    return raster_shifted ? static_cast<JitterMode>(static_cast<unsigned>(JitterMode::Shifted) + diagnostic.value)
                          : JitterMode::Unshifted;
}
constexpr bool JitterHistoryChanged(JitterMode previous, JitterMode next) {
    return previous != JitterMode::Unset && next != JitterMode::Unset && previous != next;
}
inline double radical_inverse(uint32_t index, uint32_t base) {
    double result=0, weight=1;
    while(index) { weight/=base; result+=double(index%base)*weight; index/=base; }
    return result;
}
inline JitterSample temporal_jitter(uint32_t phase, uint32_t period) {
    if(period<2 || period>4096) throw std::invalid_argument("jitter period must be 2..4096");
    const uint32_t index=phase%period+1;
    return {radical_inverse(index,2)-0.5,radical_inverse(index,3)-0.5};
}
// Martin Roberts' R2 low-discrepancy sequence (plastic constant), on the same cycle as
// temporal_jitter (index wraps at period, so every consumer that assumes a repeating
// pattern keeps working): x = frac(0.5 + n*a1) - 0.5, y = frac(0.5 + n*a2) - 0.5.
inline constexpr double r2_step_x=0.7548776662466927, r2_step_y=0.5698402909980532;
inline JitterSample temporal_jitter_r2(uint32_t phase, uint32_t period) {
    if(period<2 || period>4096) throw std::invalid_argument("jitter period must be 2..4096");
    const double n=double(phase%period+1);
    const auto frac=[](double v){ return v-double(static_cast<int64_t>(v)); };
    return {frac(0.5+n*r2_step_x)-0.5,frac(0.5+n*r2_step_y)-0.5};
}
// VARIANT: jitter/r2-uneven-steps
// Every step of plain R2 moves the sample by the same amount (modulo one pixel). A detail finer than the
// sampling grid (roof tiles, a fence, a far grid) then seems to slide by the same small amount every
// frame: steady, believable movement. Two motion measurements in a row agree on it, and DLSS can keep
// following it on a still picture for as long as the cycle repeats. Visiting the SAME points in another
// order removes that: no step is taken twice in a row, and for no fine pattern do more than about a third
// of the successive steps look alike (plain R2: up to all of them), so the slide contradicts itself at
// once. The set of points, their average and the cycle length do not change, and any four to eight frames in a row still cover the
// pixel as evenly as Halton's do. Indexed by phase; each entry is the R2 phase shown there.
// R2's even step also has a use: it meets every spot of the pixel at the most regular rhythm there is, which
// keeps points smaller than a pixel (stars) calm where nothing follows the slide. Measured in paused scenes
// on 2026-12-22, r2_even_steps keeps it for:
//   DLAA (16 positions or fewer): one sample a pixel resolves the detail; model L's stars 15 % against 27 %.
//   FSR: never kept following the slide; its stars flicker more with uneven steps.
//   DLSS model L below Performance's cycle: never locked on (model M did: 75 % of a still roof kept moving, 0 %
//   with uneven steps); its stars at Quality 14 % against 21 %. At Performance uneven steps are better for it too.
inline constexpr uint32_t r2_model_l=12; // NVIDIA's number for the DLSS model L
inline bool r2_even_steps(uint32_t period, bool fsr, uint32_t dlss_model) {
    return period <= 16 || fsr || (dlss_model == r2_model_l && period < 32);
}
// For the log: which sequence a frame's sample comes from.
inline const char* jitter_sequence_name(bool r2, uint32_t period, bool fsr, uint32_t dlss_model) {
    return !r2 ? "Halton" : r2_even_steps(period, fsr, dlss_model) ? "R2" : "R2-uneven-steps";
}
inline constexpr uint8_t r2_order_20[20]={12,13,4,14,3,10,18,0,8,1,7,19,9,15,16,5,17,11,2,6};
inline constexpr uint8_t r2_order_24[24]={11,2,12,1,9,19,20,13,5,7,23,22,15,0,21,4,10,6,8,16,14,18,3,17};
inline constexpr uint8_t r2_order_32[32]={23,13,28,29,11,10,25,19,21,8,6,14,7,20,26,22,16,9,3,1,15,2,12,30,4,17,27,31,0,18,24,5};
inline uint32_t r2_uneven_phase(uint32_t phase, uint32_t period) {
    if (!period) return phase;
    phase %= period;
    if (period == 20) return r2_order_20[phase];
    if (period == 24) return r2_order_24[phase];
    // 32 positions and any other cycle (a picture drawn below half size, a hand-set Vulkan cycle): runs of
    // 32 points, each in the 32-point order; a shorter last run takes that order's entries that exist in it.
    const uint32_t run = phase - phase % 32, length = period - run < 32 ? period - run : 32;
    uint32_t left = phase - run;
    for (const uint8_t point : r2_order_32)
        if (point < length && !left--) return run + point;
    return phase;
}
// The first 16 R2 samples average (-0.08354, -0.03136) pixels. For DLAA,
// shift the origin so phases i and 15-i cancel. Wrap Y half a turn from X
// for better vertical coverage. The points and the cycle length stay fixed.
// `dlss_model`: NVIDIA's number of the model picked by hand (10 J .. 13 M); any other value, the level's own.
inline JitterSample scene_jitter(uint32_t phase, uint32_t period, bool r2, bool fsr, uint32_t dlss_model = 0) {
    if (!r2) return temporal_jitter(phase, period);
    if (!r2_even_steps(period, fsr, dlss_model)) phase = r2_uneven_phase(phase, period);
    if (fsr || period != 16) return temporal_jitter_r2(phase, period);
    const double n = double(phase % period) - 7.5;
    const auto wrap = [](double v) { return v - std::floor(v + 0.5); };
    return {wrap(n * r2_step_x), wrap(n * r2_step_y + 0.5)};
}
// Explicit convention: row-major storage, column-vector multiplication, D3D viewport.
// Pixel X points right and pixel Y down. Translate clip X/Y by W so displacement
// is constant after perspective division. Preserve clip Z/W, including reverse-Z.
// Caller must start from an UNJITTERED matrix, not apply this repeatedly to a result.
inline std::array<double,16> jitter_projection(const std::array<double,16>& unjittered,
    JitterSample sample,uint32_t width,uint32_t height) {
    if(!width || !height) throw std::invalid_argument("zero render extent");
    auto result=unjittered;
    const double dx=2*sample.x_pixels/double(width),dy=-2*sample.y_pixels/double(height);
    for(unsigned col=0;col<4;++col) {
        result[col]+=dx*unjittered[12+col];
        result[4+col]+=dy*unjittered[12+col];
    }
    return result;
}
} // namespace neural_alias
