# Installer game library and feature selection

Recorded by Astra, 2026-10-29, from Cort's design request and the following discussion.

**Status: design recorded only. Implementation is deferred at Cort's explicit request.**
This document does not authorize a UI build, installer changes, game deployment, or a new review cycle. No implementation duration is committed; documenting this requires no user attendance.

## Cort's requirements

### Upright artwork carousel

- Display the game library as artwork cards standing upright.
- The selected game's card faces the viewer directly.
- Cards to its left have their faces angled toward the right. Cards to its right have their faces angled toward the left.
- The arrangement exposes the artwork of games behind the foreground cards, down to roughly three or four cards back on each side.
- Cards farther back become more faded/darker, emphasizing depth and the selected game.
- Place two navigation arrows beneath the artwork: one left and one right.
- Pressing an arrow moves the artwork to the next game. Cards should smoothly shuffle across into their new positions, like swiping on a phone, rather than jump abruptly.

### First launch · GPU Detector

Once the first hardware scan finishes, show a centered **GPU detected** dialog over the Library. Use the same Poise typography and dark sage palette as Proposal 04. Place the GPU's exact driver-reported model on its own line below the title, followed by dedicated graphics memory when available, such as **AMD Radeon RX 7800 XT · 16 GB** or **NVIDIA GeForce RTX 3060 Ti**. Use **Integrated graphics · Shared memory** for an iGPU such as Intel UHD Graphics 770. Under the model, say **Check which features this GPU can use. Availability also depends on your game and NeuralAlias build.**

Below the statement, show two equal-width columns. Set **AMD FSR 3** on the left and **NVIDIA DLSS** on the right in bold Poise, about 19 px against 14 px feature rows. Keep the four rows aligned at the top and leave the last AMD cell empty. Every GPU shows the full list in this order. For example, the hardware view for an RTX 3060 Ti reads:

| **AMD FSR 3** | **NVIDIA DLSS** |
|---|---|
| AA | DLAA |
| Upscaling | DLSS |
| Frame Generation | ~~Frame Generation~~ · Requires RTX 40 or newer |
| | ~~DLSS 5 Neural Rendering~~ · Requires RTX 50 in the current support matrix |

**AA** means FSR Native AA. A whole feature name receives a strike when it is unavailable. Put the reason beside it or on a short second line with readable contrast. Apply the same visual treatment to a hardware-supported feature missing from the shipped build, with **Unavailable in this build** as the reason. A probe still running or an adapter not yet qualified gets **Checking** or **Needs verification**, with no unsupported claim. The example shows the hardware result. Use the status text for build and probe results as well. On an AMD, Intel, or GeForce GTX adapter, strike all four NVIDIA rows and show **Requires an NVIDIA RTX GPU**.

Use a single primary **Continue** button. Focus moves into the dialog and returns to the backend switch on dismissal, including Escape. Put **GPU compatibility** in Settings to reopen the same dialog and recheck. If there are multiple hardware adapters, a **GPU** selector inside the dialog shows each detected model and updates both columns immediately. It changes the GPU being assessed. The game ultimately chooses its rendering adapter.

### Backend tabs and feature selection

Place a compact **FSR 3** / **DLSS** segmented control immediately beneath the existing top navigation, above the carousel. Use the Proposal 04 sage fill for the active segment and a narrow focus outline. Tabs keep their labels and order for every GPU. The slider moves only when the requested tab is available. If the game’s expected GPU is AMD, Intel or GeForce GTX, the slider stays on **FSR 3**. **DLSS** stays visible with a lock and **Requires an NVIDIA RTX GPU** available through focus, pointer or tap. Use the last usable tab when reopening the Library. On first launch prefer DLSS when it has a confirmed option, otherwise choose FSR 3. If the preferred tab is blocked, select the other when possible. If both tabs are locked, the Library remains browsable and Go explains the block.

The existing **Installation Options** area shows the active tab's feature checkboxes in the same order as the popup. Remember checked items separately for each game and tab. Keep the active game's artwork and selection when switching. Gray a blocked row and show whether the GPU, driver, build or game is the reason. Keep the existing **Already in game** state for a working native feature. For a blocked native feature, show the blocking reason first. It can still say the game includes the feature in its details.

**Go** applies the checked options on the visible tab for the selected game. Use the approved green **Go**, yellow **Go***, red **Unable to Install*** and no-selection feedback. The asterisk names the exact reason for that feature. After installation **Play** reflects the installed profile. Switching tabs alone leaves it in place. Applying a different tab's checked options requires a single explicit Go with a summary of what changes, using the same install transaction.

### Large installation action bar

When a game is selected, show a large bar-shaped button whose colour communicates whether it works with NeuralAlias:

| Compatibility | Colour | Button text | Pointer-hover behaviour |
|---|---|---|---|
| Works | Green | **Go** | Normal installation action when at least one feature is checked. |
| Cannot work | Red | **Unable to Install*** | Display why the GPU, build or game blocks the requested feature. |
| Works with caveats | Yellow | **Go*** | Display the applicable caveats. |

If no feature checkbox is selected, the green Go bar turns gray when the pointer moves over it, and a popup says **Please make a selection**. Preserve this requested hover behaviour; do not silently replace it with a different design.

### In-game overlay

- The overlay remains largely the same as the existing overlay.
- Options for components not selected for installation remain visible but grayed out.
- Those unselected components are not installed.

## Astra's suggestions, recorded separately

These were proposed in response to Cort's design. They are documented for the future build, not represented as requirements originally specified by Cort.

1. **Animate both movement and rotation.** Side cards slide and rotate toward the front-facing position while the previous selection moves aside. This implements the intended phone-swipe feel.
2. **Additional navigation:** support dragging/swiping and keyboard left/right arrows using the same animation as the buttons.
3. **Selection-aware compatibility:** compute the action-bar state for the selected features, not just a single permanent game-wide label. For example, DLSS and Neural Rendering might work while Frame Gen lacks a working route. Selecting Frame Gen should explain that particular limitation rather than implying the whole game is incompatible.
4. **No-selection action:** clicking Go with nothing selected does nothing and explains **Please make a selection**. Apply this protection to a yellow Go as well; the user's explicit green hover appearance remains as described above.
5. **Persistent explanations:** make the asterisk clickable so caveats and refusal reasons can be read without holding the pointer still and can be accessed on a touchscreen.
6. **Checking state:** while compatibility is being determined, show **Checking compatibility…**, rather than prematurely declaring the game unsupported.
7. **Overlay labels:** label grayed-out features **Not installed**, distinguishing that condition from an installed feature that is temporarily unavailable.
8. **Shared dependencies:** install the selected features and the shared components they require; this does not mean installing every optional effect.
9. **Supported-state explanation:** a green Go may explain that it is ready to install the selected features.

The intended interaction is to acknowledge the first GPU check, choose a backend and game, check the desired features, then press Go.

## Related installer suggestions from the preceding research

Retain Cort's visual concept. The following are reuse candidates, not approved dependencies or implementation work:

- Study/reuse the game-library discovery in [DLSS5oneclick library.rs](https://github.com/faisalkindi/DLSS5oneclick/blob/main/src/library.rs), including launcher libraries, artwork and executable hints.
- Study its [game-folder inspection](https://github.com/faisalkindi/DLSS5oneclick/blob/main/src/game.rs) for executable architecture and installed-component detection.
- Adapt its [plain-language log diagnostics approach](https://github.com/faisalkindi/DLSS5oneclick/blob/main/src/diagnose.rs) to NeuralAlias's own runtime evidence.
- Use consistent typography, spacing, panel colours and status colours; its [theme implementation](https://github.com/faisalkindi/DLSS5oneclick/blob/main/src/theme.rs) is a reference, not a replacement for Cort's artwork-carousel concept.
- Keep routine controls simple, with advanced controls tucked away. Suggested main actions were **Install, Configure, Diagnose and Restore**; the install action can use Cort's **Go** label.
- Show actual runtime status alongside the installed version, so files being installed is not presented as proof an effect is running.
- The installer repository's own code is [MIT-licensed](https://github.com/faisalkindi/DLSS5oneclick/blob/main/LICENSE); preserve required notices if reused. Downloaded components retain their separate licenses. Its Rust/egui desktop UI is distinct from the ReShade/RenoDX or OptiScaler in-game overlays it installs.

## Details deliberately left for the future implementation

No decision has been made about checkbox defaults, carousel wraparound at the first/last game, exact artwork dimensions, animation timing, or whether to use Rust/egui. The precise evidence used to determine feature compatibility also remains an implementation decision. These are not reasons to expand this design into another rendering project.

No code, mockup, installer, or game change is part of this documentation task.

## Build readiness (added 2026-11-20)

At Cort's request the build-ready plan now sits beside this design in [INSTALLER-BUILD-PLAN.md](../construction/docs/INSTALLER-BUILD-PLAN.md): what to build it with, how the carousel is kept smooth, what the program knows about each game, how it uses the existing install scripts, and the build order with a definition of done per stage. The [GPU Detector build details](INSTALLER-BUILD-PLAN.md#4a-gpu-detector-and-backend-eligibility) give the support matrix, adapter checks and installer contract for the first-launch dialog and tabs. Implementation remains at the planning stage.
