# FSR 3.1.6 handoff for Fable

Cort requested Native AA, Quality, Balanced, Performance and x2 frame generation for non-NVIDIA hardware on the x64 DX11 and DX12 game paths. Local source branch `astra/fsr316-fable` starts at Fable's glass-menu revision `eccacaf1`. Cort reserved the project build and installation for a later step. The source patch and signed AMD files accompany this handoff.

The player-facing control is **Frame Generation** with **On** and **Off** on both APIs. Use this wording in the menu, tooltips and player instructions. The frame counts below describe engineering checks.

## Apply and package

Use the local branch on the shared repository, or apply the included cumulative `NeuralAlias-FSR316.patch` to the base above with `git apply --index --3way NeuralAlias-FSR316.patch`. If your branch has advanced, retain newer host changes around the reconstruction call, FG submission signal, and glass menu.

When a build is authorized, set the CMake cache path `NA_FSR316_RUNTIME_DIR` to the extracted `fsr316` folder. The packaging target stages the two AMD effect DLLs and their license under `fsr316/` beside the x64 host. Preserve that folder in the package. The existing per-game Route B profile supplies scene discovery and grading settings. For a package offering these modes, its relevant existing settings are:

```ini
[host]
graphics_api=auto
[route_a]
enabled=0
[observe]
producers=1
[j2]
enabled=1
camera=0
[fg]
live=1
[present]
dx11_proxy=1
```

Use these keys within the existing profile. Set `camera=0` explicitly for measured motion. The live x2 presenter needs the DX11 proxy at swap-chain creation. Its normal world-resolution path supports combining reconstruction and x2. The separate legacy render-small/presenter route has its existing exclusion for live x2. A reduced mode still requires a usable smaller scene or the project's qualified shading-reduction fallback. The menu distinguishes the mode actually delivered.

## Provider and frame ownership

* The effects device's adapter LUID selects the implementation. Hardware adapters outside NVIDIA use FSR when supported. NVIDIA retains its existing NGX path. Software adapters retain existing test behavior.
* AMD SDK 2.4.0 includes several versions. Each effect DLL is loaded from the host's private directory. Each create queries that effect on the actual device, requires its bundled 3.1.6 entry, chains the returned 64-bit ID through `ffxOverrideVersion`, and queries the resulting context again. A wrong or missing provider never falls through to a default create. Look for `fsr316` log entries with type, actual version, ID and adapter LUID. The ML provider and AMD swap-chain replacement are absent from the selection path.
* The DX12 scene path and the native DX11 bridge use the shared reconstruction entry point. Native AA supplies equal input/output sizes. Upscaling supplies the observed render region and its display-size destination. The backend takes the host's jitter, signed motion scales, depth direction, scene reset and optional reactive mask. The existing sharpening pass owns final sharpening. Reconstruction contexts reuse the host's per-view fence and submission retirement. Missing or incompatible input planes skip the affected frame.
* On both paths the present queue receives submitted depth and motion. FG configures AMD for manual presentation, records PrepareV2 and requests one intermediate output. Live Route B supplies a HUD-free frame and composes the HUD afterward. A reset or gap seeds history before another generated frame can be shown. The context records the presenter's actual submission fence before a size/queue change can release it.
* Perspective data comes from the tracked view-projection when it can be recovered. The camera-free path uses finite projection defaults of 0.1 and 1000 scene units and a 60-degree vertical field of view. HDR uses the output's luminance range when reported, with 0–1000 nits as the fallback. These approximations need game footage, particularly for orthographic maps and HDR. The synthetic pixel runs below used SDR.
* The staged Windows effect libraries are x64. The existing x64 companion may serve reconstruction for a 32-bit DX11 game. In-process x2 in a 32-bit host is outside this handoff's qualified scope.

## Motion inputs on DX11 and DX12

Keep `[j2] camera=0` on both APIs. NeuralAlias assembles the motion texture per pixel and passes it to reconstruction and to the live Frame Generation path.

| Game API | First source when qualified | Remaining pixels |
| --- | --- | --- |
| Native DX11 | Draw Replay compares projected vertex positions from matching game draws. NeuralAlias rasterizes those vectors into its own motion texture. | Motion estimated from rendered frame pairs. |
| DX12 | A game-rendered motion texture verified against the scene. When no game texture is selected, eligible Draw Replay can supply geometry-derived vectors. | Motion estimated from rendered frame pairs. |

Direct discovery and validation of a game-rendered motion texture is currently implemented in the DX12 scene path. Native DX11 builds its own vectors on the same-adapter effects device. For image-based estimates, use AMD optical flow with FSR. With DLSS, prefer NVIDIA Optical Flow on compatible pairs and use AMD as the fallback. Check the `flow_engine` event and measured-flow counters. The pinned FSR Frame Generation provider computes its own AMD optical flow, and DLSS Frame Generation uses the NVIDIA runtime's internal implementation.

## Qualification

The modified NeuralAlias DLL was never built, installed or launched. MSVC syntax-only mode checked the affected backend, both scene routes, presenter and menus with and without NVIDIA support. Independent isolated hardware fixtures exercised the published AMD DLLs. Fixture GPU waits and readbacks run outside game callbacks.

On Cort's UHD 770 each mode received 12 synthetic frames of a 64-pixel-wide object moving eight display pixels per real frame at 320 × 180 output. The first two frames were excluded from the maximum centre-error measurement. The check also required a visible object of the expected approximate width. Native DX12 used upload and readback buffers. Native DX11 wrote the input textures, DX12 executed on the same adapter, and DX11 read the shared output back. Both routes queried the version of each created context.

| Mode | Render size | Native DX12 max centre error | DX11 shared-texture max centre error |
| --- | --- | ---: | ---: |
| Native AA | 320 × 180 | 0 px | 0 px |
| Quality | 213 × 120 | 1 px | 1 px |
| Balanced | 188 × 106 | 1 px | 1 px |
| Performance | 160 × 90 | 0 px | 0 px |
| x2 | 320 × 180 | 0 px from the midpoint | 0 px from the midpoint |

An existing Intel DX12 zone-plate fixture separately completed 48 real frames per mode for 720p Native AA, 720p-to-1080p Quality and 360p-to-720p Performance. Its historical fixture omits exposure and reports that SDK diagnostic. The new host enables AMD automatic exposure when it has no exposure texture. The UHD 770 and RTX 5070 Ti both returned `f5a5ca1e00c01006` for the created AA/upscale context and `f600000000c01006` for FG. The RTX check created and verified contexts, while the pixel results above are from Intel.

For Fable's first project qualification, capture one x64 DX11 and one x64 DX12 live scene. Check the log's actual provider IDs, the delivered render/output sizes, motion and jitter during a pan, real/generated presentation order, and one HUD element through a cut, pause and resize. Record real-frame time and displayed cadence separately. Live game image quality, pacing, additional adapters including Radeon, and 32-bit games remain unmeasured.

For motion-provider qualification, check an FSR pan and a DLSS pan on both APIs with `camera=0`. Use a scene with a moving object to confirm that eligible Draw Replay contributes vectors and that the arbiter fills uncovered pixels from measured motion. On DX12, check the `game_motion` log if a game texture is selected. Test an inline DX12 recording or a folded scene for AMD fallback. The vendor fixture does not exercise the host's motion selection.

### Source review follow-up

The presenter budgets AMD's own Frame Generation allocation at the current output size. A pinned provider query on UHD 770 returned 101.9 MiB at 1920 × 1080, 238.3 MiB at 3440 × 1440, and 396.4 MiB at 3840 × 2160 for SDR RGBA8. Those figures cover the AMD effect. The presenter adds its own texture allowance.

AMD now receives the motion preparation pass's output when that pass succeeds. It keeps the original motion as a fallback. The presenter skips the NVIDIA veto buffer operations on AMD and still observes GPU completion before presentation. A failed AMD dispatch keeps its reason. Cycling Frame Generation Off and On can replace the failed context once its last submission finishes. For the first host run, check thin edges during slow pans and check recovery through a quick toggle and resize. The isolated pixel fixture covers the AMD runtime and the API bridge. It does not exercise NeuralAlias's motion preparation or recovery state.

## Upstream files

The six interface headers retain AMD's notices. The two effect DLLs are unmodified signed files from AMD SDK tag `v2.4.0`, commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`. The official license is included in `third_party/fsr316/LICENSE.md` and the runtime folder.

| File under AMD's signedbin directory | SHA-256 |
| --- | --- |
| amd_fidelityfx_upscaler_dx12.dll | AAD4FCCCCB29084A655F9A4F9F613BD22C8C03FB4A0F8840148CC6543B4CCACE |
| amd_fidelityfx_framegeneration_dx12.dll | E6843252F58B0341A0D80F6A20BC0D840643EE95BC48C22CAC08745344577BB6 |

[AMD SDK source at the pinned revision](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX) · [Provider override](https://gpuopen.com/manuals/fsr_sdk/getting-started/ffx-api/) · [AMD frame generation API](https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation-api/)
