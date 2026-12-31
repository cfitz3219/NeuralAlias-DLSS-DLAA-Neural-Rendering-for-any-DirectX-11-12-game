#pragma once
#include <d3d12.h>
#include <cstdint>
#include <memory>
#include <cstddef>
#include "core/camera_shadow_vote.hpp"
#include "host_dx12/diag/motion_origin.hpp"
namespace na::motion::gpu {struct Inputs;}
namespace na::j2::compute_flow {
enum class CameraLane { None, Dx11, Dx12 };
struct Frame {
    // slot is the caller's ring hint; private resources follow recording leases.
    uint64_t frame=0,previous=0;uint32_t generation=0,slot=0;bool reset=false,hdr=false;
    float jitter[2]{}; // nominal on input; Ticket.frame carries the calibrated encode shift
    float raster_jitter[2]{}; bool raster_sample=false;
    // Another engine's vectors for exactly this pair (NVIDIA's hardware flow, j2_flow.hpp TakeGrid):
    // R16G16_SINT S10.5, current -> previous, one cell per `engine_block` render pixels, value times
    // `engine_scale` = render pixels, resting in COMMON and finished before this list runs. With it
    // the AMD search does not run for this pair (its scene-change passes still do); without it, or
    // when this picture has no pair, nothing changes.
    ID3D12Resource* engine_grid=nullptr; uint32_t engine_block=0; float engine_scale=1.f;
    // The picture was shaded once per block of this many pixels (core/fold_shading.hpp). The encode
    // then averages over one block, so the block grid, which stays put on the screen while the sample
    // moves, is not read as movement.
    uint8_t block_x=1,block_y=1;
    // A stable block-shaded DLSS level can check for false background motion.
    // These give the size of a picture pixel in the full raster (1 for the
    // whole picture, the Fold block dimensions for its smaller picture).
    bool verify_stillness=false;
    bool rank_camera=false; // score generic viewport candidates against whole-picture evidence
    uint8_t picture_scale_x=1,picture_scale_y=1;
    // total only. Sampled measuring (a folded DLSS level on screen, nothing else needing the whole
    // field): the search still runs on the whole picture, but `measure` decides only the pixel (pick)
    // of each sample_x x sample_y block, at its own full-size position in Tier3::total / total_valid;
    // the other pixels of those textures are left as they were (stale). 1 x 1: every pixel.
    uint8_t sample_x=1,sample_y=1,sample_pick_x=0,sample_pick_y=0;
    bool raster_confirmed=false; // exact viewport writes reached this source recording; not a learned convention
    uint64_t source_generation=0;
    // false: only the M3 camera fit runs (the camera needs reconstructing but the user turned
    // the object-motion residual off); no residual, no tier 3.
    bool residual=true;
    bool camera_reconstruct=false; // the caller found the camera matrix carries no view (status only)
    // VARIANT: motion/measured-total
    // No camera for this recording. Nothing camera-derived is read: no matrices, no fit, no residual,
    // none of the residual gates and not the looseness slider (of the motion::gpu::Inputs passed to
    // Record only depth_clear is used, and that comes from how the game drew its depth). The pair's
    // motion is measured on the two pictures (flow_shaders.hpp `measure`, core/total_motion.hpp)
    // and handed on as TOTAL motion in Tier3::total / total_valid. `residual` is ignored.
    bool total=false;
    bool use_screen_fit=true; // local to this recording; direct measurements still run
    // total only: the newest frame already submitted with a DLSS reset (0 = none yet). A scene cut
    // measured on a later pair than that makes Record ask for a reset through Ticket::cut_reset.
    uint64_t last_reset_frame=0;
    CameraLane camera_lane = CameraLane::None;
    // The frame's found camera, also when it is not used (dropped by the Referee): the Referee scores it
    // against this pair (diag/camera_trust.hpp; VARIANT camera/kept-scoring-when-dropped). Not valid: no camera,
    // or the camera reported a cut. Read on the CPU only, when the pair retires.
    na::referee::ShadowCamera camera;
    uint64_t coverage_trial = 0; // draw experiment on this image, zero in ordinary play
};
// The working set a recording used, not held: a ticket kept until the next frame of its size (a level left, for as long as
// the game stays away from it) kept 200 to 350 MB of the card. The set itself outlives its recordings (compute_flow.cpp).
struct ContextRef {
    std::weak_ptr<void> held;
    explicit operator bool() const {return !held.expired();}
};
struct Ticket {ContextRef context;uint32_t image=0,previous=0,slot=0;Frame frame;bool pair=false;uint64_t colour_epoch=0;uint32_t colour_convention=0;
    // Frame::total: a scene cut was measured on a pair after Frame::last_reset_frame, read back
    // without waiting on the GPU: THIS frame must carry the DLSS reset (the caller sets it).
    bool cut_reset=false;
    // Why there is no pair (0 = there is one): 1 the caller asked for a new history, 2 no picture
    // yet, 3 the last picture is not the frame before, 4 another source generation, 5 the colour's
    // jitter convention was relearned, 6 the raster facts changed kind, 7 the last picture's
    // recording has not been submitted.
    uint8_t no_pair=0;
    uint8_t depth_encoding=0; // private raster alpha: 0 unavailable, 1 ordinary, 2 reversed
    uint8_t bindings_made=0; // descriptor heaps this recording had to create (SetKeepBindings)
    na::diag::MotionOrigin origin{};
};
// fix: the M3 camera correction buffer of this recording (camera_fit_gpu.hpp), or nullptr. The
// residual was derived against the corrected camera, so the arbiter must use the same fix.
struct Tier3 {ID3D12Resource *residual=nullptr,*valid=nullptr,*mask=nullptr,*fix=nullptr;
    // Frame::total only; null unless this recording measured a pair. TOTAL motion of the pair,
    // measured from the two pictures with no camera: v = p_previous - p_current in render pixels,
    // +x right, +y down, in the unjittered frame at raster pixel centres (the arbiter's convention
    // for a tier-1 supplier, to be passed with Tier1Source::Estimated; the same quantity as camera
    // + residual, never a residual). `total_valid` per pixel: 1 measured (moving by itself, or with
    // the screen, the pictures confirming it), 0.5 the screen's own motion where the pictures could
    // not measure (flat area, newly uncovered; core/screen_motion.hpp), 0 nothing known: there
    // `total` is 0 and that zero is not "still". The block search's raw vector is never handed on.
    // On a scene cut every pixel is 0 / 0.
    // RG32_FLOAT / R32_FLOAT, NON_PIXEL_SHADER_RESOURCE.
    ID3D12Resource *total=nullptr,*total_valid=nullptr;
    // Frame::total with the screen fit: the fitted screen motion `measure` followed for this pair
    // (flow_shaders.hpp fit_solve's model: RG32_FLOAT 8x1, texels 0..5 the eleven terms and the
    // nearness limit, 6.x valid; NON_PIXEL_SHADER_RESOURCE). Null when the fit did not run. The draw
    // replay compares its draws with it (core/replay_movers.hpp).
    ID3D12Resource *screen_model=nullptr;
    ID3D12Resource *pair_observations=nullptr; // this pair's completed history write (RGBA16F)
    ID3D12Resource *pair_current=nullptr,*pair_previous=nullptr; // with pair_observations: the two pictures it was found on (NON_PIXEL_SHADER_RESOURCE)
    ID3D12Resource *still_regions=nullptr; // 4x2 float4, two independent shift estimates per region
    ID3D12Resource *measured_decisions=nullptr; // measure's per-pixel decision code in .z
};
// Called inside J2's restorable inline scope, AFTER its colour/depth resolve.
// All inputs NPSR. No CPU waits; allocations/retirement reuse RecordingLease.
Ticket Record(ID3D12GraphicsCommandList*,ID3D12CommandQueue*,ID3D12Resource* color,ID3D12Resource* depth,
              const na::motion::gpu::Inputs&,const Frame&,Tier3&);
void Committed(const Ticket&); // only after J2's actual submission, never on record
// [diagnostics] keep_motion_bindings (on). Each recording slot keeps its passes' descriptor heaps for the next recording
// that takes the slot. A slot is taken only once its last recording can no longer read them. Off: made anew every time.
void SetKeepBindings(bool on);
// Frame::total, after DLSS, when the ticket has a pair. While a measured scene cut waits for its
// DLSS reset to be submitted, the temporal output still holds the old scene: on those frames
// `output` (UNORDERED_ACCESS) is overwritten with `colour` (NON_PIXEL_SHADER_RESOURCE, the picture
// DLSS was given). The decision is made on the GPU in execution order, with no CPU wait. May be
// recorded on another list than Record's, submitted after it on the same queue.
void RecordCutShow(ID3D12GraphicsCommandList*,const Ticket&,ID3D12Resource* colour,ID3D12Resource* output);
// The same for a frame whose DLSS runs later, at Present (the smaller window): what is kept with the frame's other
// inputs until then. It keeps nothing alive, and does nothing once its recording's descriptors belong to a newer one.
struct CutShow {std::weak_ptr<void> context;uint32_t slot=0;uint64_t record=0;};
CutShow CutShowOf(const Ticket&); // empty when the ticket has no measured pair
void RecordCutShow(ID3D12GraphicsCommandList*,const CutShow&,ID3D12Resource* colour,ID3D12Resource* output);
// Frame Generation: the same answer as one 32-bit word (1: this picture follows a cut its history was not reset for yet),
// copied into `into` (a buffer in COMMON or COPY_DEST) in execution order. False: nothing was measured, nothing recorded.
bool RecordCutWord(ID3D12GraphicsCommandList*,const CutShow&,ID3D12Resource* into);
// Acceptance looseness 0..100: 0 = the original Anno-run gates; higher values
// widen the image, temporal and depth-neighbour tests and let objects against clear depth (sky)
// through. Read at each Record.
void SetLoosen(uint32_t percent);
// VARIANT: flow/frame-candidates
// On by default. The block search's grid is reconsidered against the frame's own most common
// vectors before anything reads it (core/flow_candidates.hpp); off, the grid is used as the search
// left it. For the GPU fixtures' with/without comparison; no setting reaches it. Read at each Record.
void SetFrameCandidates(bool on);
// Variant flow/frame-candidates-for-nvidia (default on): the frame candidates also reconsider NVIDIA's grid.
void SetFrameCandidatesForNvidia(bool on);
// VARIANT: motion/screen-fit
// On by default. Frame::total only: the screen's own motion is fitted to the block centres the
// pictures can measure, and `measure` follows it where they cannot (core/screen_motion.hpp). Off,
// such pixels are not known (validity 0). For the GPU fixtures' with/without comparison; no setting
// reaches it. Read at each Record.
void SetScreenFit(bool on);
// VARIANT: motion/engine-answer-where-undecided
// On by default. Frame::total only: where the picture check is undecided, the engine's refined vector answers
// instead of the screen's motion when it explains the pictures clearly better (core/total_motion.hpp
// EngineAnswersUndecided); off, the screen's motion always answers there (the rule before 2026-12-10). For the
// replay's and the GPU fixtures' with/without comparison; no setting reaches it. Read at each Record.
void SetEngineAnswerWhereUndecided(bool on);
// VARIANT: motion/neighbour-motion
// On by default. Frame::total only: a place the pictures could not decide (it follows the screen's or its region's
// motion, or measured as moving with it) borrows the motion its neighbourhood measured on a wider two-scale check,
// as far as the engine's own vector there supports it.
// Off: the total field is measure's alone. For the replay's and the GPU fixtures' with/without comparison; no
// setting reaches it. Read at each Record.
void SetNeighbourMotion(bool on);
// VARIANT: motion/neighbour-two-grid
// Off by default: about +0.6 to 0.9 ms on an RTX 5070 Ti at 3440 x 1440 (with motion/neighbour-motion). The team revised maths (2026-12-10 22:31 PT): anchors also every 8 px,
// whose answer competes with the 16-pixel one on two patch sizes; the four surrounding anchors' own motion
// competes after that; all of it only as far as the place shows evidence of moving (core/neighbour_motion.hpp TwoGrid).
// Off: the single 16-pixel grid. WWII 184940: 4.08 % -> 3.87 % over 1 px. For the replay's with/without comparison; no setting reaches it. Read at each Record.
void SetNeighbourTwoGrid(bool on);
// VARIANT: motion/withheld-engine-recovery
// On by default, with motion/neighbour-motion. A place measure withheld (code 6: nothing it could vouch for) takes the engine's own
// vector when the two pictures agree with it clearly better than with no motion (16 places, at most 0.75 times the
// error) and its far end stays 12 px inside the picture.
// Off: withheld places stay as measure left them. For the replay's comparison; no setting reaches it.
void SetWithheldEngineRecovery(bool on);
// VARIANT: motion/screen-fit/block-centres
// On by default. The places the picture's motion is measured at lie at the centres of the blocks it was shaded in
// (core/screen_motion.hpp SampleShift). Off: at a pixel beside the centre, as before; a still picture at Quality or
// Performance then reads as sliding. For the replay's comparison; no setting reaches it. Read at each Record.
void SetBlockCentres(bool on);
// VARIANT: motion/region-confirmed-by-pictures
// On by default. A tile of the picture leaves the screen's motion for its own measured motion only when the two
// pictures confirm it: at least eight of its samples are each explained clearly better by the tile's motion than by
// the screen's, or the tile lies more than a pixel from the screen's motion and its samples are so as a whole
// (core/screen_motion.hpp Confirm). Off: the samples' vectors alone decide, as before; on a still
// picture shaded in blocks a tile or two a pair then jumps by half a pixel to a pixel for that pair.
// For the replay's comparison; no setting reaches it. Read at each Record.
void SetRegionConfirmed(bool on);
// VARIANT: motion/still-means-still
// On by default. Frame::total only: where the picture is the same as in the frame that had this frame's jitter
// sample (normally one cycle ago), nothing moved, and that is handed on (flow_shaders.hpp same_tiles, same_still).
// Off: the total field is handed on as measured. For the replay's comparison; no setting reaches it. Read at each Record.
void SetStillMeansStill(bool on);
// VARIANT: motion/flow-input-prefilter
// Off by default: with the neighbour motion it did not help on WWII (4.08 % -> 4.11 %, more misses on still scenery),
// because the neighbour motion then reads the filtered pictures too. The images the motion is measured on (NVIDIA's flow and the picture checks that read them) are a
// four-sample average half a pixel off the centre at twice the intensity, before the fixed tone curve (the team input
// study, 2026-12-10). The player's picture and the raw-grid colour are untouched. Off: today's images byte for byte.
// For the replay's with/without comparison; no setting reaches it. Read at each Record.
void SetFlowInputPrefilter(bool on);
struct Gates { float image_ratio, image_abs, texture_min, agree_px, agree_cos, consistency_px; uint32_t agree_min; bool sky; };
Gates GatesFor(uint32_t percent); // pure, for tests and the panel
void Reset(); // old contexts stay retained by their executable/GPU recordings
// The numbers logged with every scene cut the pictures confirmed (camera_cut verdict=reset_confirmed_by_pictures):
// the newest completed pair's screen fit (a pan fits the whole screen; a new scene does not) and the cut count.
int FormatCutNumbers(char* out, size_t n);
// Another picture size is coming (a folded DLSS level measures at its own size): its working
// resources and programs are built on a thread of their own, and Record takes them when a picture of
// that size arrives, keeping the present size's for the way back. No frame waits on it. Ready says
// whether Record would find that size without building anything.
void Prepare(ID3D12Device*,ID3D12CommandQueue*,unsigned w,unsigned h);
// The game has just been asked to draw at this size (a DLSS level was picked): what is measured with now is made for it
// too, while the game rebuilds itself, so its first pictures need not wait. Only where the card has room for both sizes.
void PrepareNext(unsigned w,unsigned h);
// The game's screen buffers have another size now. Where the card has no room for two sizes, the sets of the others go at
// once: what is made while the card is over its budget lies outside its memory, and stays slow long after there is room again.
void ScreenSizeChanged(unsigned w,unsigned h);
// Until the sets let go are really freed, at most this long.
void WaitFreed(unsigned ms);
bool Ready(unsigned w,unsigned h);
// The size a frame is about to measure at. False = it is being built on its own thread: leave this
// frame as the game drew it and ask again on the next. True = Record will not build on the game's thread
// (or only Record can say why it cannot be had).
bool Warm(ID3D12Device*,ID3D12CommandQueue*,unsigned w,unsigned h);
// The working set of this size is still wanted (it is not given back while asked for; one unused for a few
// seconds is). Builds nothing.
void Keep(unsigned w,unsigned h);
// Prepare is still building this size on its thread (false: built, failed, or never asked).
bool Building(unsigned w,unsigned h);
struct Stats {
    uint64_t recorded=0,submitted=0,pairs=0,busy=0,resets=0,accepted=0,total=0;
    uint64_t context_swaps=0,prepared=0,prepare_failed=0; // sizes taken from the kept contexts; built ahead by Prepare; failed there
    uint64_t attempts=0,submitted_pairs=0,waiting_history=0,unavailable=0,samples=0;
    uint64_t last_submitted_frame=0,sample_frame=0,submit_age_ms=0,sample_age_ms=0;
    uint64_t rejected_invalid=0,rejected_small=0,rejected_cost=0,rejected_offscreen=0,rejected_image=0,rejected_flicker=0; // flicker: passed every check, no agreeing previous pair yet
    uint32_t recording_slots=0,image_slots=0,images_busy_peak=0; // image_slots: kept pictures holding textures now; busy: kept pictures still in use (this one, the last, and frames in flight) when a recording picked one
    uint32_t loosen=0; // flow_loosen used by the latest recording
    // Kept pictures (motion/kept-pictures-return-when-the-gpu-is-done): given back after 5 s unneeded; recordings the
    // game ran a second time (early return then stops for the run); commits that arrived after their picture moved on.
    uint32_t images_given_back=0,lists_run_again=0,late_commits=0;
    uint32_t colour_jitter_convention=0;uint64_t colour_jitter_epoch=0,colour_jitter_changes=0;
    // Every completed pair's pixel counts summed (not one sample per 5 s): accepted, invalid,
    // small, cost, offscreen, image, flicker; and the pairs counted.
    uint64_t sum[7]{}; uint64_t sum_pairs=0;
    // Frame::total recordings (no camera): recordings asked for, pairs measured, and every completed
    // pair's pixel counts by the measure program's code (0 measured, moving by itself; 1 nothing
    // known; 2 not measurable, follows the screen's motion; 7 measured, moving with the screen, which
    // is exactly still when there is no model; 4 and 5, the search's vector handed on, are no longer
    // written; 3 and 6 are not used). Kept apart from `sum`: those count residuals against a camera.
    uint64_t total_frames=0,total_pairs=0,total_sum[8]{},total_sum_pairs=0;
    uint64_t refined_pairs=0; // VARIANT motion/residual-below-a-pixel: pairs with a camera whose residual was refined below a pixel
    uint64_t neighbour_pairs=0,neighbour_moved=0,neighbour_last_moved=0; // VARIANT motion/neighbour-motion: pairs it ran on, pixels it moved (all, last pair)
    uint64_t same_pairs=0;uint32_t same_tiles=0,same_still=0; // VARIANT motion/still-means-still: pairs held against the frame with the same sample; the last one's tiles, and those found still
    uint64_t engine_candidates=0; // of those, pairs the frame candidates reconsidered (flow/frame-candidates-for-nvidia)
    uint64_t engine_pairs=0; // pairs whose vectors came from the other engine (Frame::engine_grid) instead of the AMD search
    uint64_t sampled_pairs=0; // total pairs whose `measure` decided only the pixels a folded level keeps (Frame::sample_x)
    bool total_mode=false; // the latest recording was a Frame::total one (the last sample's counts are then the measure codes)
    // Scene cuts measured (AMD's whole-frame scene change on a total pair), the newest one's frame,
    // and resets asked for through Ticket::cut_reset.
    uint64_t total_cuts=0,total_cut_frame=0,total_cut_resets=0;
    // Recordings without a pair, by Ticket::no_pair's code (index 0 unused).
    uint64_t no_pair[8]{};
    // M3 camera fit (every completed pair): fits recorded, collected, accepted; the last collected
    // result (theta: translation x/y/z world units, rotation x/y/z rad; mean robust error before/after).
    uint64_t fit_recorded=0,fit_collected=0,fit_accepted=0;
    uint64_t jitter_fit_warnings=0; // diagnostic only, outside a coverage trial
    float fit_theta[6]{};float fit_e0=0,fit_e=0;uint32_t fit_n0=0,fit_n=0;bool fit_last_accepted=false;
    double fit_e0_sum=0,fit_e_sum=0; // summed over accepted fits (mean = sum / fit_accepted)
    // Rejections of fits that passed the flow test: by the jitter-delta hypothesis (counted in
    // fit_flow_rejected_jitter when the plain test alone would have accepted) and by the image check.
    bool camera_reconstruct=false;uint64_t reconstruct_frames=0;
    uint64_t fit_flow_passed=0,fit_rejected_jitter=0,fit_rejected_image=0,fit_only=0;
    uint64_t fit_depth_pairs=0,fit_rejected_depth=0,fit_depth_local_only=0;
    uint64_t far_pairs=0,edge_pairs=0,far_separated=0,edge_rejected=0,edge_restored=0;
    float fit_e_alt=0;uint32_t fit_photo_tested=0,fit_photo_better=0,fit_photo_worse=0,fit_photo_regions=0,fit_photo_good=0;float fit_photo_e_fit=0,fit_photo_e_cam=0;
    // VARIANT flow/frame-candidates (core/flow_candidates.hpp), over completed pairs: pairs the pass ran
    // on, pairs where a block took a candidate, blocks that had a candidate to compare, blocks that
    // took one. The newest completed pair: its frame, its candidates strongest first, packed as
    // flow_candidates.hpp Pack (support << 16 | key; 0 = none), and its two block counts.
    bool cand_on=false; // the latest recording ran the pass
    // VARIANT motion/screen-fit (core/screen_motion.hpp), over completed Frame::total pairs: pairs
    // the fit ran on, pairs with a model, and the pairs without one by reason (fewer confirmed samples
    // than the fit needs; a step could not be solved; fewer than half the samples agree with it).
    // The newest completed pair: its frame, the eleven terms, the nearest depth distance it answers
    // for, whether it is a model, its confirmed samples, those agreeing, their mean robust error
    // (pixels squared), and the steps solved.
    bool screen_on=false; // the latest Frame::total recording ran the fit
    uint64_t screen_pairs=0,screen_valid=0,screen_few=0,screen_unsolved=0,screen_disagree=0,screen_frame=0;
    float screen_theta[11]{},screen_nearness_limit=0,screen_samples=0,screen_agree=0,screen_energy=0;
    bool screen_last_valid=false,screen_last_unsolved=false;uint32_t screen_steps=0;
    // VARIANT motion/screen-fit/depth-layers: pairs whose samples' depths fell into two groups (each
    // then has its own fit; the numbers above are the far group's), and those whose near group has a
    // model. The newest pair: the depth distance that parts the groups (0: one group, because the
    // depths run on without an empty stretch or a side holds too few samples) and the near group's fit.
    uint64_t screen_split=0,screen_near_valid=0;
    float screen_split_nearness=0,screen_near_theta[11]{},screen_near_samples=0,screen_near_agree=0,screen_near_energy=0;
    bool screen_near_last_valid=false;uint32_t screen_near_steps=0;
    // "A guess only where the picture does not contradict it" (core/screen_motion.hpp): pairs on which a group's fit
    // was not a camera's movement (layers scrolling by themselves; every place then follows its own tile or nobody).
    // The newest pair, per group: that verdict, the tiles that contradict the fit, the tiles that speak for
    // themselves (both capped by their bit fields: 2047 and 4095).
    uint64_t screen_pairs_not_one=0;
    uint32_t screen_not_one=0,screen_tiles_out=0,screen_tiles_speak=0,screen_near_not_one=0,screen_near_tiles_out=0,screen_near_tiles_speak=0;
    // VARIANT motion/region-confirmed-by-pictures: tiles whose samples' vectors contradicted the fit while the two pictures
    // did not confirm it, so they follow the fit. The newest pair per group, and the sum over every pair.
    uint32_t screen_tiles_unconfirmed=0,screen_near_tiles_unconfirmed=0;uint64_t screen_unconfirmed_sum=0;
    uint64_t cand_pairs=0,cand_pairs_changed=0,cand_offered=0,cand_changed=0,cand_settled=0,cand_frame=0;
    uint32_t cand_top[8]{},cand_last_offered=0,cand_last_changed=0,cand_last_settled=0;
    double ms=0;char reason[160]{};
    uint32_t stabilized_format=0; // DXGI_FORMAT of the actual motion-history pictures, not the game's input
};
Stats GetStats();
// The result is explicitly a last completed PIXEL sample, with its age; it
// never substitutes an old percentage for evidence that frames still run.
void DescribeStats(const Stats&,char* text,size_t capacity);
}
