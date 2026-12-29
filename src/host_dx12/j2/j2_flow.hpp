// P4-0b: moving-object motion for J2 (live DLAA) from NVIDIA hardware optical
// flow, on the between-lists route only.
//
// One frame, in GPU order on J2's queue:
//   game lists ... last scene list
//   PRE list (ours): copy the scene colour's subresource, encode it to BGRA8
//                    with ONE fixed transform (linear float: Reinhard + sRGB;
//                    UNORM: as stored), into an input ring slot. The encode is
//                    JITTER-STABILISED: texel q is sampled at q + jitter of its
//                    frame, so both images of a pair sit in the unjittered frame
//                    and DLAA's sub-pixel shake never reaches the engine (the team's
//                    idea B; the Anno post shimmer was the engine
//                    reading that shake on thin edges as 1-4 px motion).
//   Signal(ready)  -> NVOFA (its own engine) computes current -> previous flow
//                     and a per-block matching cost, then signals flow_done.
//                     Temporal hints are on only when the engine's previous job
//                     was the preceding pair of the same chain (idea A).
//   Wait(flow_done)   (GPU wait on J2's queue; the CPU never waits)
//   J2's DLAA list: depth copy, then RecordFusion (expand the grid depth-aware,
//                   subtract this pair's camera motion once (no jitter term: the
//                   images were stabilised), accept a residual only where the
//                   engine's cost, an image check and the previous pair agree),
//                   the arbiter (camera + accepted residual), DLSS
//   ... the rest of the game's batch
//
// Pairing: the previous image is used only when it is the frame J2's camera
// history pairs with (the last submitted DLAA frame), in the same size, format
// and route generation, with no cut, resize or reset in between. Otherwise the
// frame only encodes (so the next one can pair) and motion stays camera-only.
//
// Failure rules: every failure leaves DLAA running on camera motion. A failed
// NVOFA call enqueues no queue wait. A ticket that is not submitted is
// abandoned: the ready value is still signalled so the engine never waits
// forever, and the image is never used as a previous frame. A watchdog thread
// releases the queue (CPU-signals flow_done) and latches flow off if the engine
// stops answering. Ring slots are reused only after every GPU use has retired;
// a busy slot skips flow. Working sets are kept per picture (DLAA's whole picture and
// each level's small picture, three at most, each with its own engine session), so a
// change of mode finds its set ready; a set is made beside the game (Warm) and an old
// one is retired only after all its work completed (no CPU waits).
//
// Not covered here (deferred by the review): the inline route, MSAA colour.
#pragma once

#include <d3d12.h>
#include <cstdint>

// Forward declaration only: this header is included by the menu.
namespace na::motion::gpu { struct Inputs; }

namespace na::j2::flow {

using ExecuteFn = void(__stdcall*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

// Engine seam: NVOFA by default; tests inject a fake with the same contract
// (Execute waits on wait_fence >= wait_value, signals signal_fence = signal_value).
class Engine {
public:
    virtual ~Engine() = default;
    virtual bool Available(ID3D12Device* device, char* error, size_t cap) = 0;
    // After Available said no: true when this card can never have it (and not a failure in passing).
    virtual bool Never() const { return false; }
    virtual bool Init(ID3D12Device* device, uint32_t w, uint32_t h, uint32_t grid, uint32_t perf, bool cost) = 0;
    virtual bool CostEnabled() const = 0;
    virtual uint32_t OutWidth() const = 0;
    virtual uint32_t OutHeight() const = 0;
    virtual bool RegisterInput(ID3D12Resource* r, ID3D12Fence* f, uint64_t wait, uint64_t signal, void** out) = 0;
    virtual bool RegisterOutput(ID3D12Resource* r, ID3D12Fence* f, uint64_t wait, uint64_t signal, void** out) = 0;
    virtual bool RegisterCost(ID3D12Resource* r, ID3D12Fence* f, uint64_t wait, uint64_t signal, void** out) = 0;
    virtual bool Unregister(void* h) = 0;
    virtual uint32_t Outstanding() const = 0;
    // `hints`: the engine may use its previous result as temporal hints. True only when that
    // result was the immediately preceding pair of the same chain (prev image = that pair's
    // current image, same generation, nothing abandoned in between); false on the first pair
    // after a cut, gap, resize, restart, abandoned job or switch-on.
    virtual bool Execute(void* cur, void* prev, void* grid, void* cost, ID3D12Fence* wait_fence, uint64_t wait_value,
                         ID3D12Fence* signal_fence, uint64_t signal_value, bool hints) = 0;
    virtual bool Shutdown() = 0;
    virtual const char* LastError() const = 0;
};
void SetEngineForTests(Engine* engine); // nullptr = NVIDIA hardware optical flow
// The other working sets' engine sessions in a test (one per set after the first; DLAA's picture and each
// level's small picture keep a set of their own). SetEngineForTests clears them: a test engine alone is one set.
void SetMoreEnginesForTests(Engine* const* engines, uint32_t count);
void SetWatchdogMsForTests(uint32_t ms); // default 1000

// The host enables this for added DLAA. Test fixtures configure it directly.
void SetEnabled(bool on);
bool Enabled();
// Pair frames whose scene list is followed by more game lists in the same submission
// (the batch is then split there: the game's lists still run once, in order). On by
// default: Anno's batches always continue after the scene. Off: such frames stay camera-only.
void SetAllowSplit(bool on);
bool AllowSplit();

// A level's folded picture (core/fold_shading.hpp): the game shades in blocks of x by y pixels and one
// pixel of each block (pick) is the picture DLSS gets. Given a fold, the engine measures that small
// picture, read from the whole-size copy (the fold's own planes are made later, in the effects list):
// its grid is then in the small picture's pixels and covers twice the reach on the screen. Measured on
// the walking capture of 2026-12-10: NVIDIA on the small picture left 1.8 % of the picture unknown
// where the whole blocky picture left 7 to 34 %.
struct Fold {
    uint8_t x = 1, y = 1, pick_x = 0, pick_y = 0;
    bool On() const { return x > 1 || y > 1; }
    bool operator==(const Fold& o) const { return x == o.x && y == o.y && pick_x == o.pick_x && pick_y == o.pick_y; }
    bool operator!=(const Fold& o) const { return !(*this == o); }
};

struct Source {
    ID3D12Resource* color = nullptr; // the game's scene colour (not MSAA)
    uint32_t subresource = 0;
    uint32_t state = 0;              // its state where the pre list runs (restored after)
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // typed format of J2's colour copies
    uint32_t width = 0, height = 0;  // the subresource's size (J2's render size)
    uint64_t frame = 0;              // J2 frame of this image
    uint64_t previous_frame = 0;     // the frame J2's camera history pairs with (0 = none)
    uint32_t generation = 0;         // J2 route/history generation
    bool reset = false;              // cut, resize, resume or tracker restart: no pair
    bool allow_pair = true;          // false: the batch cannot be split here
    float jitter_px[2] = {0, 0};     // this frame's raster jitter (render pixels)
    uint32_t slot = 0;               // J2 ring slot (descriptor block)
    uint8_t block_x = 1, block_y = 1; // the block the picture was shaded in (a folded level): the encode averages one block
    Fold fold;                        // set: the engine measures the level's small picture instead (block_x/y then unused)
};

struct Ticket {
    bool valid = false;     // a pre list exists: Submit or Abandon it
    bool pair = false;      // the engine was given this pair; Submit makes the queue wait for it
    bool consumed = false;  // RecordFusion recorded tier-3 inputs from it, or TakeGrid handed the vectors on
    bool taken = false;     // TakeGrid: measured motion reads the vectors itself (no fusion counters for this frame)
    bool timed = false;     // TakeGrid was given the reading list: the pre list's start to that point is timed
    ID3D12CommandList* pre = nullptr;
    uint64_t ready_value = 0, flow_value = 0;
    uint32_t cur = 0, prev = 0, grid = 0, pre_slot = 0, slot = 0;
    uint32_t set = 0;       // working set (DLAA's, or a level's) the indices belong to
    uint32_t epoch = 0;     // that set's life the indices belong to
    float jitter_prev[2] = {0, 0};
    uint64_t frame = 0;
    uint32_t generation = 0;
    float jitter_cur[2] = {0, 0};
};

// The engine and its working set for this picture size and format are made on a thread of their own
// (the first set-up measured about a quarter second on the game's thread, 2026-11-28; another picture
// size, as a level that draws the world small brings, needs the set made again). True: Prepare will
// build nothing on the caller's thread (ready, or it cannot be had and Prepare says why). False: it
// is being made; do not call Prepare for this frame (the AMD search measures meanwhile) and ask again.
bool Warm(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t width, uint32_t height, DXGI_FORMAT format, Fold fold = {});

// Between-lists route, under J2's lock, before J2 records its own list. Never waits.
Ticket Prepare(ID3D12Device* device, ID3D12CommandQueue* queue, const Source& src);

struct Tier3 {
    ID3D12Resource* residual = nullptr; // RG32F, NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* mask = nullptr;     // R32F 0/1 (accepted), NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* valid = nullptr;    // R32F, NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* pair_observations = nullptr; // this pair's history write, RGBA16F
};
// In J2's DLAA list once `depth32` (R32F raw depth, J2's size) is NON_PIXEL_SHADER_RESOURCE.
// `camera` = J2's tier-2 arbiter inputs for this frame (same pair). True: *out is usable.
bool RecordFusion(ID3D12GraphicsCommandList* list, Ticket& t, ID3D12Resource* depth32,
                  const na::motion::gpu::Inputs& camera, Tier3* out);

// Measured motion (no camera): the engine's vectors for this ticket's pair, for compute_flow to
// expand and measure in J2's list in place of its own search. Marks the ticket consumed, so Submit
// makes the queue wait for the engine before J2's list. The grid rests in COMMON: the reader moves it
// to a readable state and back inside J2's list. `block`: render pixels per grid cell; `scale`: what
// the decoded S10.5 value is multiplied by to give render pixels (the engine's downscale).
// Whether the engine can measure a picture of this size and format now: switched on, offered by
// this machine's driver, not switched off after a failure, and its working set for this size is
// made. Asked after Warm said the set is ready, so a caller can leave the AMD search out.
bool Usable(uint32_t width, uint32_t height, DXGI_FORMAT format, Fold fold = {});

struct GridView { ID3D12Resource* grid = nullptr; uint32_t block = 0; float scale = 1.f; };
// With `timed_on` (the list that reads the grid), the time from this pair's pre list to that point is
// measured on the graphics queue (encode, the engine, the queue's wait for it): Stats::ms_last.
bool TakeGrid(Ticket& t, GridView* out, ID3D12GraphicsCommandList* timed_on = nullptr);

// The Referee's engine choice (core/referee_flow_ladder.hpp) holding NVIDIA's engine back: Prepare makes no
// ticket, Usable says no and Warm builds nothing while held; the AMD search measures. Not a failure: the
// engine and its set stay, and releasing it lets it measure again from the next pair.
void SetHeld(bool held, const char* why);
bool Held();

// Forwards `batch` (game lists, then t.pre right before J2's list at `ours`, then the
// rest). With a consumed pair: [0, ours) / Signal(ready) / Wait(flow_done) / [ours, n).
// Otherwise one call, then Signal(ready).
void Submit(ID3D12CommandQueue* queue, Ticket& t, ID3D12CommandList* const* batch, UINT count, UINT ours, ExecuteFn forward);
// A caller that owns its queue and submits its own list (the native DirectX 11 route): executes the
// ticket's pre list alone, lets the engine start, and, when the ticket's vectors were taken or
// fused, makes the queue wait for them. The caller then executes its list and calls Committed.
void SubmitPre(ID3D12CommandQueue* queue, Ticket& t);
// After the batch was forwarded and J2 signalled `j2_fence` = `value` behind its list.
void Committed(Ticket& t, ID3D12Fence* j2_fence, uint64_t value);
// The ticket's lists were not submitted (J2 forwarded the game's batch untouched).
void Abandon(ID3D12CommandQueue* queue, Ticket& t);
// Releases everything (device loss / J2 shutdown). The engine is torn down in the
// documented order; nvofapi64.dll stays loaded.
void Shutdown();
// The motion is measured on another device or queue from now on: lets go of what the old one had (the caller knows that
// the graphics card has finished it); made again at the next pair. False: a set is still being made, ask again later.
bool LeaveOthers(ID3D12Device* device, ID3D12CommandQueue* queue);

struct Stats {
    uint32_t enabled = 0, available = 0, active = 0, latched = 0, cost = 0;
    uint32_t cannot = 0;          // latched because this card or this PC cannot run it at all, at any start (otherwise: it stopped in this run)
    uint32_t width = 0, height = 0, engine_w = 0, engine_h = 0, grid = 0, perf = 0, downscale = 0;
    uint64_t pairs = 0, encode_only = 0, consumed = 0, abandoned = 0;
    uint64_t taken = 0;           // pairs whose vectors measured motion read (TakeGrid)
    uint64_t hinted = 0;          // pairs the engine ran with temporal hints (continuous chain)
    uint64_t skipped_busy = 0, skipped_split = 0, skipped_msaa = 0, skipped_reset = 0, skipped_resize = 0;
    uint64_t engine_failed = 0, watchdog_trips = 0;
    uint64_t stood_down = 0;      // the engine could not keep up once it had run: AMD measures for the rest of the run (no cycling)
    // Last read-back frame (pixels): accepted residual, and why others were not.
    uint64_t px_accepted = 0, px_invalid = 0, px_small = 0, px_cost = 0, px_offscreen = 0, px_image = 0; // px_image includes flat pixels
    uint64_t px_flicker = 0;      // passed every check but has no agreeing residual from the previous pair yet (jitter flicker)
    float mean_cost = 0;          // over pixels that reached the cost check
    float ms_last = 0, ms_avg = 0; // GPU time from the pre list's start to the end of fusion (or to the reading point, TakeGrid with a list)
    char reason[160] = {};
};
Stats GetStats();

} // namespace na::j2::flow
