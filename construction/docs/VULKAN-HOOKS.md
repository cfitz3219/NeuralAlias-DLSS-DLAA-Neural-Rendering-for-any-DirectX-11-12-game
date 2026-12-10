# Vulkan hooks

The Vulkan twin of the DX11 hooks (src/host_dx12/native11). It is a Vulkan layer,
`VK_LAYER_NEURALALIAS_host` (`NeuralAliasVulkan.dll` + `NeuralAliasVulkan.json`),
that "listens" to a Vulkan game and decides where DLSS goes. It uses the same rules
as DX11, in the same code: `host_dx12/native11/frame_model.hpp` (scene depth, scene colour,
camera block, DLSS point) and `host_dx12/native11/camera_pick.hpp` (ViewProjection + inverse).

Nothing here knows any game. Every rule is about what the game *does*.

## December 8 audit update

Read the [PR 255 control-by-control audit](VULKAN-PR255-AUDIT.md) for the later Windows RTX verification, model restrictions, installer changes and remaining gaps. The dated account below describes the original branch. The current Vulkan package leaves frame generation disabled, offers K and J, defaults Auto to K, and uses an executable-specific configuration file. The 2026-12-07 model choices and readiness statements below are historical.

## State (2026-12-07)

Brought onto `main` from the November draft and made to build against today's shared
frame model. It is a separate file that no DX11/DX12 package loads, and it stays passive
unless a game's ini turns it on.

- Proven: the synthetic Vulkan game passes under the layer on a CPU Vulkan driver (eight modes).
- First real game (a 64-bit Vulkan game on an RTX card): scene, depth and camera found, real
  DLSS delivered, but about 1 frame in 16 got none (seen as flicker). Cause: the point was
  recognised by its position in its command buffer, and that game cuts its command buffers
  in different places every frame. The point is now recognised by what uses the picture
  next (`cuts` test). Seen in that game: 5 frames without DLSS in 12,400, all at scene changes.
- The Home menu (see "The Home menu"): the DX11/DX12 menu's own page on the game's Vulkan
  picture. Live: DLAA's power switch, NeuralAlias Sharpening, DLSS Model, NVIDIA Reflex, the
  Debug menu (captures, jitter pattern, NVIDIA's DLSS indicator). Proven in the `menu` test;
  the Windows mouse/keyboard part and Reflex have not run in a game yet.
- Quality / Performance by the first method, the world drawn small, and where that
  cannot hold by the second method, shaders (see "Levels").
  Jitter goes through the game's viewports as on DX (R2, 16/20/32 positions). LOD Bias is
  live and follows the level. Proven in the `levels` and `fold` tests; none of it has run in
  a game yet, and shading in blocks itself has never run at all (the test driver cannot).
- Not there yet, so NOT at parity with DX11/DX12: Frame Generation, FSR 3.1, Neural Rendering, the Loupe and Split screen,
  the Referee, optical-flow motion (camera motion from depth only).
- 64-bit games only.

## Why DLSS runs inside the game here

A 32-bit DX11 game hands its picture to the 64-bit companion and gets it back. That cannot
work for Vulkan. A Vulkan game records the scene and the tonemap into **one command
buffer** and submits it in one go, so there is no moment between them when
another process could take the picture. The layer instead records DLSS into the
game's own command buffer, at the right spot, through NVIDIA's Vulkan DLSS (NGX
Vulkan), with the same presets and flags as the DX11/DX12 program (`host_vk/frame_record.hpp`).
NGX is given the *next* layer's function pointers, so its commands never come back
through our hooks.

## How it is loaded

`construction/scripts/deploy-vulkan.ps1 -GameExe <game.exe>`:

- copies the layer and `nvngx_dlss.dll` to `%LOCALAPPDATA%\NeuralAlias\vulkan\layer`
  (nothing goes into the game folder except the ini);
- registers it for this Windows user as an implicit layer
  (`HKCU\Software\Khronos\Vulkan\ImplicitLayers`);
- writes `NeuralAliasHost.ini` beside the game's exe.

Every Vulkan program then loads the layer, but it stays passive unless the ini
beside that program's exe turns it on. When it is off, the layer returns the
driver's own functions, so nothing of ours sits in the way. Setting the environment
variable `DISABLE_NEURALALIAS_VK=1` keeps the loader from loading the layer at all.
`-Action Rollback` removes the files, the registration and the ini.

```ini
[vulkan]
enabled=1        ; turn the layer on for this game
jitter=0         ; 1 = inject sub-pixel camera jitter (and mip bias); off for the first run
mip_bias=-1.0    ; added to new mip-mapped samplers when jitter=1
preset=12        ; DLSS preset (12 = L, same as DX11)
copy_test=0      ; 1 = no DLSS, a copy instead (checks the plumbing only)
log=             ; default %LOCALAPPDATA%\NeuralAlias\vulkan\NeuralAliasVulkan-<pid>.log
```

## What happens each frame

| Step | Rule | Where |
|---|---|---|
| Device | The first device that makes a swap chain. | `CreateSwapchainKHR_h` |
| Images | Each render target gets a "kind" (format, size, samples, mips, layers, attachment use). Engines rotate 2–3 copies of the scene target, and all copies share one kind, so the selection holds steady. When DLSS runs, it works on the copy actually being drawn. Colour targets get copy access and depth targets get sampling access at creation (only where the format allows it). | `CreateImage_h` |
| Scene depth / colour | Same as DX11 (ReShade's depth rule, then the colour drawn most with it), on the kinds. | `frame_model.hpp` |
| Camera | The vertex-stage uniform buffer, or the vertex push constants, bound for the most scene draws. Per-object blocks are left out, same as DX11. Their bytes are read at `vkQueueSubmit`, from the game's mapped memory or from the staging buffer it copied in. | `CameraNow` |
| A "read" | What Vulkan makes a game say before it reads a colour target: a barrier that makes colour writes visible to reads, a render pass that ends with the image in a read layout, or a copy, blit or resolve from it. | `OnRead` |
| DLSS point | The first read of the scene colour after its last scene draw. A command buffer is recorded before anyone knows where it sits in the frame, so the read is recognised from what is around it. Six *keys* are computed for every read (key 0: its position in its command buffer; keys 1 to 5: what uses the picture next, by handle or by kind, alone or with the pass and pipeline before it). Each frame the host checks which keys named the point and no earlier read, and uses the one that keeps being right. DLSS is recorded right before the thing that uses the picture (the next pass, copy or compute step, or the end of the command buffer), at the first match, once per frame at most. | `PointChooser`, `ResolveReads` |
| Recording DLSS | Copy the colour out. Build camera motion from depth (`shaders/camera_motion.comp`, the Vulkan twin of the arbiter's tier 2). Run DLSS. Write the result back. Put the colour and depth back in the layouts they were in, and rebind the game's compute pipeline, sets and push constants. | `RecordInsert` |
| At submit | Command buffers are replayed into the model in GPU order, the same way as DX11 deferred lists. The camera-motion matrix is composed in double, exactly as for DX11, and written into this frame's slot before the GPU runs it. | `Replay` |
| Clip space | Both kinds are handled: Vulkan's own (+Y down, positive viewport) and D3D-style (negative viewport height). Motion vectors and jitter are checked in both. | `y_down` |
| Jitter (optional) | Written into the game's camera block in mapped memory at submit, before the GPU can see it. Only the camera whose aspect matches the screen gets it. Mip bias goes on new mip-mapped samplers. DLSS is told a jitter only when the camera block can really be rewritten. If the scene is submitted before the post-processing is recorded, the scene gets the sample the next DLSS insertion will use. Any frame where the two still differ is counted as "jitter mismatch" in the log. | `InjectJitter` |
| Secondary command buffers | Draws inside them take the primary's targets at `vkCmdExecuteCommands`. DLSS is never placed inside a secondary. | `Replay` |

## Threads and locks

Games record command buffers and update descriptors from many threads at once,
so the hooks on those paths are kept off shared locks:

- Recording state is per command buffer, found through a per-thread cache.
- The device lookup on every call uses a per-thread cache too (no lock unless a
  device or instance was just created or destroyed).
- Descriptor sets live in 64 separately locked shards. An update or a bind locks
  only its set's shard. Updates that write no uniform buffer (images, samplers,
  storage buffers: most of them) take no lock at all.
- A bind reuses per-thread scratch space, so it allocates no memory.
- The frame model itself is only touched at `vkQueueSubmit`. `vkBeginCommandBuffer`
  reads the current selection without a lock (it is published at each present).
- The layer never calls `vkDeviceWaitIdle` during play. On a resize, the old
  images are kept and freed 8 frames later, because command buffers made with them
  may still be waiting to run. NGX is started when the swap chain is made, not
  in the middle of a frame.

The layer's added cost per call fell by about a third with this (local bench on
lavapipe, 1 and 4 threads, about 300 ns down to about 200 ns per call).

## The log

One file per run. It records the device, the swap chain, the selection, where the
camera was found, the layer's own resources, every skip reason (logged once each
time it changes), and a summary line every 60 frames for the first 600 frames,
then every 600 frames. The summary has: draws, scene draws, colour reads, the key
in use and whether it is armed, then inserted, delivered, refused, no-camera, failed, missed,
contradictions, not-unique, camera share, jitter writes and jitter mismatch (should
stay 0).

`why:` lines say why a frame got no DLSS (or was about to get two), with every read of
the scene colour in that frame: its command buffer, what used the picture next, and
which keys knew it. `point:` lines say which key is in use, each change of key, how
often each key was right lately, and each second match that was left alone.

## Levels: Quality, Performance

The menu's level buttons are live: DLAA, Quality, Performance (two levels only since
2026-12-09; Balanced was taken out of the menu). Levels are numbered as on DX (0 DLAA,
1 Quality, 2 Performance), with the same sizes (0.667, 0.5). The number 3 still means
Balanced inside the layer, but nothing can ask for it: a `level=3` kept by an earlier
build is read as Quality.

**Jitter.** As on DX (`native11/viewport_jitter.hpp`, the same functions): the frame's sample
moves the viewports of the draws into the scene depth that test depth; a viewport covering the
whole picture is widened by half a pixel each side first. The game's camera block is never
written. DLSS is told the same sample; the camera tracker gets the matrix as rasterised. R2 by
default, Halton from the Debug menu; 16 positions at DLAA, 20 / 32 at Quality / Performance. A draw with a fixed viewport, or with no depth test, keeps the game's grid (counted).

**The world drawn small** (DX: `native11/provider.cpp`, "The world drawn small"). A world pass
is a render pass whose depth is the scene's depth or whose first colour is the scene's colour.
While a level is on screen each such pass is begun on small pictures of the layer's instead
(a "twin" of each picture the pass draws into, a framebuffer of twins for the same render
pass), with its area, viewports, scissors and clear rectangles scaled. A pass that keeps what
was there is seeded from the game's full-size picture when the twin is not this frame's. The
game's own picture is given the layout the pass would have left it in and marked as waiting.
Before anything else touches a waiting picture (another pass, a compute dispatch, a copy, a
blit, a resolve, a clear, secondary lists, the end of the command buffer, a barrier to a read
layout) it is caught up from its twin, stretched. At the DLSS point DLSS takes the twins of
colour and depth at the small size and writes the game's full-size colour.

A level is first rehearsed beside the picture on screen (status "Preparing"): its pictures are
made and every world pass is judged; after three frames that could be drawn small whole it
goes on screen ("Upscaled"). If a frame meets something that cannot be drawn small, the world
goes back to full size, the log says why, and the level rests before it is tried again (600
frames, four times longer after each failure). What holds it today, each named in the log:
world passes drawn with dynamic rendering, through secondary command lists, with several
subpasses or an imageless framebuffer; pictures of another size; multisampled or layered
pictures; a format the card cannot stretch (depth needs blit to depth); a pipeline with fixed
viewports or scissors; more than 8 catch-ups in a frame. Where it is held the second method takes
over; the world drawn small is still tried again after each rest and takes over when it holds.

**The second method: shaders** (DX: the Fold, `core/fold_shading.hpp`, the same numbers). The
picture stays at full size; the scene's draws are shaded once per block of pixels, 2x1 at
Quality and 2x2 at Performance, and DLSS is given one pixel of each block (half the width, or
half of both). Menu word: "Upscaled" (the menu names no method, Cort 2026-12-09).
- *Blocks.* `VK_KHR_fragment_shading_rate`, the pipeline rate. The layer asks for the extension
  at device creation (when the card has it and the game did not ask itself), adds the rate to
  every graphics pipeline's dynamic state, and sets it per draw: blocks for a scene draw while
  the method is on, one per pixel for everything else (`SyncBlockRate`; DX sets the rate before
  each scene draw the same way). Left alone: pipelines that carry a rate of their own, and
  pipeline libraries.
- *Kept pixel.* A compute pass (`shaders/fold.comp`) copies the last pixel of every block of
  the colour and the depth into the pictures DLSS is given.
- *Jitter.* The scene's sample is the block's width times the sample plus the kept pixel's
  centring; DLSS is told the sample itself (`KeptPixelCentring`, `DeclaredJitter`).
- *Balanced* is not in the menu. The layer's earlier handling of it under this method
  (Quality's blocks at once, Quality after 300 pictures) is still in the code but can no
  longer be reached.
- *Where it cannot run*, each named in the log: the driver cannot shade in blocks; the scene's
  colour cannot be read pixel by pixel. Then the level stays picked, DLAA stays on screen, and
  the word says so.
- The ini key `fold_without_rate=1` is for tests only: everything of the method runs on a
  driver that cannot shade in blocks (nothing is saved).

**LOD Bias.** The total is the level's (-1 / -1.58 / -2 / -2.25) or the number picked in the
menu, which holds until the level changes. DX swaps samplers at bind time; Vulkan fixes a
sampler's bias when it is made and names samplers inside descriptor sets, so: each texture
sampler of the game's (the DX rule, `sampler_policy.hpp WantsBias`: no comparison, anisotropic
or linear and tiling, with mip levels) gets a twin whose bias is the total; whatever the game
writes into a set (plain writes, update templates, push descriptors) is written with the twin;
a set that still holds samplers written for an older total is bound through the layer's own
copy of it, and the game's later writes go to the copy too. The game's own sets are never
rewritten behind its back. A new total takes force once it has held for 8 pictures (a dragged
slider does not remake samplers at each step). Left behind and counted in the `lod:` log line:
samplers fixed into a set layout, update-after-bind sets, sets with inline data, sets with a
size picked at allocation. Unlike DX, samplers bound after the DLSS point are not told apart.

## The Home menu

`src/host_vk/menu`. One menu for every API: the page (`src/host_dx12/overlay/glass/menu.rml`),
its behaviour (`glass_view`), the Poise font and the rule that colours follow the game are the
DX menu's own files, unchanged. Written for Vulkan:

- `glass_vk_renderer`: the DX menu's drawing part, call for call, in Vulkan (same shader maths
  in `menu/shaders`, frosted glass from the game's picture, HDR10 / scRGB / sRGB screens).
- `vk_menu`: runs inside the layer's `vkQueuePresentKHR`, on the queue the game presents on
  (the game holds that queue for the call). It draws onto the picture being shown with its own
  command buffer: that draw waits for what the present was to wait for, and the present waits
  for the draw. Four drawing slots; if none is free the menu frame is skipped and counted, the
  game is never made to wait. The swap chain is asked for copy access for the frosted glass;
  where the surface refuses, the swap chain is made exactly as the game asked and the glass is plain.
- `vk_menu_input_win`: Home opens and closes (polled, so raw-input games work). While open, the
  game's window procedure and its other input paths (raw input, key state, cursor position,
  DirectInput, XInput) show the game no input: the DX overlay's recipe. The DLL pins itself
  once those detours are in, because the Vulkan loader would otherwise unload it at exit.

The whole page is shown so it reads the same as on DX11/DX12. What Vulkan cannot do yet is
greyed out: the page's own greyed look where it has one, and for the rest two classes the
Vulkan host sets (`na`, `vkna`) with a few style lines added to the page's text at load. The
strip is 82em for every API (`menu.rml`), and on screens narrower than that the whole menu is
drawn smaller (`na::glass::FitScale`, used by the DX overlay and by Vulkan). Ctrl+Delete+Home
shows and puts away Loupe and Split screen, as on DX (greyed out here).

Live on Vulkan, each read where it is used every frame, so nothing needs a restart:

- **NeuralAlias Sharpening**: `shaders/sharpen.comp` is the DX pass
  (`host_dx12/j2/sharpen_edge_shader.inc`) line for line, with the same twelve numbers from the
  same slider mapping (`settings::SharpenStrength`, `ClarityDetailStrength`). It runs on the
  picture DLSS made, inside the same insertion, before the picture goes back to the game.
  Default 67. If its pipeline cannot be made, DLAA goes on without it and the log says why.
- **DLSS Model**: Automatic (L for DLAA), L, M, K, J. DLSS is made again with the model on the
  next frame, with its history reset.
- **NVIDIA Reflex** (Off / On / On + Boost): `VK_NV_low_latency2`, the DX design
  (`host_dx12/latency/present_timed.hpp`). The layer adds the extension and timeline
  semaphores to the device and makes the swap chain for low latency; if the device or swap
  chain cannot be made that way they are made the game's way and Reflex is greyed out with the
  reason. Markers go around the game's Present and the driver's wait runs right after it,
  never longer than 0.1 s. A game with its own Reflex keeps its timing; only its mode is set.
  The note shows the driver's measured delay per switch position. Cannot run on lavapipe: only
  a run on an NVIDIA card proves it.
- **Debug menu**: "DLAA frames, in and out" (8), "40 frames as shown" and "Debug folder for a
  report" save under `%LOCALAPPDATA%\NeuralAlias\captures\<time>-vulkan-<kind>` (.bmp to look
  at, .raw for float pictures, `meta.txt`); a background thread writes the files; the five
  newest Vulkan capture folders are kept. Jitter pattern (R2, the default, or Halton) and
  NVIDIA's DLSS indicator work as on DX. The view, the smear test and GPU breadcrumbs are
  greyed out (the first two as on DX11; breadcrumbs are a Direct3D 12 tool).
- **LOD Bias** shows the total but cannot be picked: a Vulkan sampler cannot be changed once
  made, so a live change means re-writing every texture binding of the running game. Its own step.

Choices are kept per game program in `%LOCALAPPDATA%\NeuralAlias\vulkan\settings\<exe>.ini`
(never the ini the installer wrote) and read back at start. The power switch is not kept.

The power switch is live: off means the DLSS spot is still found each frame but nothing is
recorded there and no jitter goes into the camera (the picture is the game's own); on again is
immediate, with DLSS's history reset. Mip bias on samplers the game
already made stays while off.

Log: `menu:` lines (swap chain and whether its picture can be read, opened/closed and how,
start time, what was switched, frames drawn and skipped while open, why a frame was not drawn).

## Tests

`vk_layer_synthetic_game_*` runs on Linux CI on Mesa lavapipe, a CPU Vulkan driver.
A small Vulkan game runs under the real layer: a shadow pass, an RGBA16F scene with
D32 depth, a camera block with the ViewProjection at byte 64, per-object blocks
with dynamic offsets, a mid-scene copy, the tonemap read, a HUD and a present.
The copy test swaps red and blue, so the test can see which read got the
processed picture.

- `plain`: checks the selection, the camera at byte 64, DLSS before the tonemap
  and not at the mid-scene copy, that draws are counted once, a resize, and the log.
- `jitter`: checks that the game's camera block is left untouched, that the picture
  moves by exactly the jitter DLSS is told (measured on the picture), and the mip bias.
- `motion`: the camera moves; the camera motion vectors are within 0.001 px of
  the true motion.
- `flip`: the same with a D3D-style projection and a negative viewport.
- `dynamic`: Vulkan 1.3 dynamic rendering, with half the scene drawn from a
  secondary command buffer.
- `cuts`: the frame is spread over one to nine command buffers; the cut points, the
  number of passes and the number of mid-scene reads change every frame, and the
  picture is used a second time in the same way after the point. DLSS must run in
  every frame, once, at the point. (With the position key alone: 12 of 40 frames.)
- `menu`: at 2580x1080 the menu is opened on the game's picture; checks it is drawn in full
  with frosted glass and colours that follow the picture, which controls are live and which
  greyed out, the power switch off and on (the game's own picture, then the processed one),
  More and Close Menu, and a resize with the menu open.
  Saves pictures (`menu-*.ppm`) beside the log.

- `levels`: at 1280x720 Quality, Performance and DLAA again are picked in the menu, which
  has those three entries and no fourth.
  For each: the level on screen, DLSS given the level's size on every frame, both scene passes
  drawn small, the mid-scene copy still reading the scene at full size, the jitter cycle, and
  the LOD Bias measured on the picture (a texture whose mip level N holds N/8), once through a
  set written at the start and once through a set written every frame by a template.

- `fold`: the same game drawn with dynamic rendering, which the first method does not take
  yet, so the levels are shown by the shaders method (`fold_without_rate=1`: the test driver
  cannot shade in blocks). Quality and Performance: the level and the word on screen, DLSS
  given half the width (and half the height at Performance) on every frame, the scene's draws
  counted as the ones shaded in blocks, LOD measured on the picture. The run starts from a kept
  `level=3` (Balanced): it is read and shown as Quality, and DLAA can be picked from it.

With `NA_VK_TEST_VALIDATION=1` the test also runs the Khronos validation layer,
synchronization checks included, *below* our layer, so it checks the commands we
add too. It reports nothing about the layer's commands. (Its remaining messages
are the test game's own leaks at exit and a render-pass dependency in the test.)
The NGX Vulkan code is compile-checked on the Windows SDK CI job. It has not run
on an RTX GPU yet.

## Not done yet (honest list)

- The world drawn small for dynamic rendering, secondary lists, several subpasses and
  imageless framebuffers (the shaders method covers those meanwhile); the Referee's picture check.
- Shading in blocks has not run on any card: the test driver lacks it. The test proves the
  rest of the shaders method, not the saving.
- The menu's Windows input part has not run in a game. The menu's power switch is not saved.
  No menu when the game presents on a queue that cannot draw (logged).
- DLSS's reset on a camera cut lands one frame late, because DLSS is recorded
  before the frame's camera is known (the camera motion itself is not late).
- MSAA scene colour and depth are refused with a reason.
- Not handled yet: descriptor buffers (`VK_EXT_descriptor_buffer`), push
  descriptors, and buffer device addresses (cameras read through a pointer).
  A game that uses only these for its camera gets "no camera".
- Scene targets made before the layer saw them (layer loaded late) lack copy
  access, so they are refused with a reason.
- A game that rotates more than 16 depth buffers is refused.
