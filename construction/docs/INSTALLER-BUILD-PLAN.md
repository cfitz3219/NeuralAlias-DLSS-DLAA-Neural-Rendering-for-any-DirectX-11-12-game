# Desktop Installer: build-ready plan

Written 2026-11-20, at Cort's request: "add to the documentation and descriptions. How best to code and enable smooth function. Is there a free 3rd party program which would be useful to power it? I want the carousel to work smoothly as butter. I want the program to know everything it needs to know about the games in it. Don't build it but get it ready for building."

**Status: plan only. Nothing here is built, and nothing is to be built until Cort says go.**

This page builds on the approved design, [INSTALLER-CAROUSEL-DESIGN.md](INSTALLER-CAROUSEL-DESIGN.md) (2026-10-29), and the installer audit, [BROAD-NATIVE-DLSS-INSTALLER-AUDIT-20261031.md](BROAD-NATIVE-DLSS-INSTALLER-AUDIT-20261031.md) (finding F1). The build uses the approved Proposal 04 artwork carousel and includes Cort's GPU Detector and backend tabs. This page specifies the stack, game discovery, GPU checks, install transaction and build order.

A picture version of this plan, with a moving carousel sketch, is linked from the pull request.

---

## 1. The whole thing in one picture

```mermaid
flowchart LR
  subgraph PC["Cort's PC, already there"]
    L["Game launchers<br/>Steam, Epic, GOG, EA, Ubisoft, Xbox"]
    G["Game folders<br/>the exe and its files"]
    M["What each game remembers<br/>settings file, run logs, install receipt"]
    GC["GameCheck results"]
  end
  subgraph NEW["Desktop Installer (new)"]
    S["Scanner<br/>finds games, reads facts"]
    K["Game record<br/>one small file per game"]
    A["GPU detector<br/>Windows adapters and feature checks"]
    U["Window<br/>carousel, backend tabs, Go bar"]
  end
  subgraph OLD["Installer we already have"]
    T["Install / Uninstall / Save logs<br/>the same scripts the .cmd files run"]
  end
  C["Catalog in the repo<br/>what we have learned per game:<br/>route, final build, verdict, caveats"]
  L --> S
  G --> S
  M --> S
  GC --> S
  C --> S
  S --> K --> U
  A --> U
  U -- "Go" --> T --> G
```

In words: the scanner looks at the PC and writes one small record per game. The window only ever reads those records, so it opens instantly and never waits on a disk. A parallel GPU scan supplies the capability dialog and backend tabs. Pressing Go hands the game, backend and selected features to the existing install transaction. Nothing about a game is written into program code; it all arrives as data.

Three kinds of knowledge feed a game's record, and the record always says which kind a fact is:

| Kind | Where it comes from | How much we trust it |
|---|---|---|
| **Seen on disk** | The scanner reading the game's own files | A strong hint. Tells us what a game can do, not what it does. |
| **Seen running** | The logs our program wrote the last time the game ran | Fact. This is what actually happened. |
| **Confirmed by Cort** | GameCheck verdict, scorecard, final-builds table | The final word. Only this turns a game green. |

This is the same rule GameCheck already follows: unknown is not a pass.

---

## 2. What to build it with

### Recommendation

**Tauri 2 for the program, with the window written as an ordinary web page (HTML and CSS), drawn by WebView2.** All free.

Why this one:

1. **It reuses what Cort already approved.** The approved mockup is an HTML page and the Poise font already ships as web font files (`construction/design/poise/fonts/*.woff2`). With a web-page window, the approved design becomes the real window instead of being redrawn from scratch in another toolkit.
2. **Smoothness comes built in.** WebView2 is the Chromium engine that is already part of Windows 11. It moves and fades pictures on the graphics card, on its own track, separate from the program's other work. Tilted cards in depth, fading and blur are things it does natively. That is exactly what the carousel is.
3. **It reuses the game-finding code the design already pointed to.** Tauri's working half is written in Rust, the same language as the MIT-licensed [DLSS5oneclick](https://github.com/faisalkindi/DLSS5oneclick) library and game-folder inspection named in the approved design. That code can be studied or adapted directly, with its notice kept.
4. **Small and self-contained.** One program of roughly 10 MB. No runtime to install on Windows 11.
5. **Nothing new on Cort's PC to build it.** GitHub's build machines (which already build our program on every change) can build the installer too. Cort downloads the finished program. No new tools installed, and no compiling on the PC that has logged processor errors.

### What was weighed against it

| Option | Free? | Why not first choice |
|---|---|---|
| **egui** (what DLSS5oneclick uses) | Yes, MIT / Apache-2.0 | Great for plain panels. Tilted, blurred, fading cover art would all be hand-built, and the approved HTML design would be redrawn by hand. |
| **Dear ImGui** (already in our repo for the Home menu) | Yes, MIT | Same problem as egui, more so. Right tool for the in-game menu, wrong tool for an artwork carousel. |
| **Our own C++ window hosting WebView2** | Yes | The fallback. Same web-page window, same smoothness, stays in our existing C++ build. Loses the ready-made Rust game-finding code. Because the window is a web page either way, switching between this and Tauri later costs little. |
| **Electron** | Yes, MIT | Works, but ships a whole browser: around 150 MB and slower to open. Tauri gets the same result with the browser Windows already has. |
| **Qt** | Free under LGPL with conditions | Capable, but large, a new toolkit for everyone, and licence conditions to manage. |
| **WinUI 3 / WPF** | Yes, MIT | Capable. Brings a second programming language and none of the reuse above. |
| **Slint** | Free under GPL or a royalty-free licence with conditions | Good toolkit, licence terms add a decision we do not need. |

### The free building blocks

Licences below are as I know them today. **Each one is confirmed against the project's own licence file at Stage 0 before it is added**, and recorded in `third_party/README.md` the way the others are.

| Job | Building block | Licence | Notes |
|---|---|---|---|
| Program shell and window | **Tauri 2** | MIT or Apache-2.0 | |
| Drawing the window | **WebView2** (Microsoft) | Part of Windows 11; Microsoft's runtime terms | Not bundled, already present |
| Carousel motion | **None needed.** The browser's own transforms and the page's frame clock | | About 150 lines of our own page script. No animation library to start with. |
| Finding Steam games | `steamlocate` | MIT | Reads Steam's library list and each game's install record |
| Finding Epic, GOG, EA, Ubisoft, Xbox games | Adapted from DLSS5oneclick `library.rs` | MIT | Each launcher keeps a list on disk or in the Windows registry |
| Reading a game's exe (32 or 64-bit, which DirectX it asks for) | `goblin` or `pelite` | MIT | The same check `deploy-native11.ps1` already does for 32/64-bit, extended |
| Reading the Windows registry | `winreg` | MIT | For GOG and other launchers |
| Shrinking cover pictures for the cache | `image` | MIT or Apache-2.0 | |
| Font | **Poise** (adapted from Jost) | SIL OFL 1.1 | Already in `construction/design/poise/` |

### Cover art and game facts: where they come from

Order matters. The first source that has the answer wins, and the PC's own files come first so the program works with no internet.

| What | First choice | Then | Last resort |
|---|---|---|---|
| **Cover art** | The picture the launcher already saved on the PC. Checked on Cort's PC 2026-11-20: Steam keeps one folder per game id under `Steam\appcache\librarycache\`, each with an upright cover `library_600x900.jpg` (300 by 450 pixels as stored), a wide banner, a logo and a ready-blurred backdrop. Epic and GOG keep theirs too (not yet checked) | The launcher's public picture address for that game id | [SteamGridDB](https://www.steamgriddb.com) (free, needs a free personal key, community-made art), then a plain Poise title card |
| **Name, launcher id, install folder** | The launcher's own record on disk | | |
| **DirectX kind, 32/64-bit, DLSS and Frame Gen files, anti-cheat** | The game's own files (section 4) | Our run logs | |
| **Hints for games we have never run** | [PCGamingWiki](https://www.pcgamingwiki.com) (free to read; its text is CC BY-NC-SA, so we link and summarise, we do not copy) | | |

Two rules for anything from the internet: it is only ever a **hint** shown as "not tried yet", never a green light; and the program must work fully with the network unplugged. Sync is the only thing that goes online, and only when pressed.

**Cover art and release.** For Cort's own PC, using the launcher's saved covers is the launcher's normal use. If this program is ever shared publicly, it should fetch covers on the user's PC the same way and ship none of its own. That keeps other people's artwork out of our download.

---

## 3. How the carousel is made butter-smooth

Smooth means one thing: every time the monitor refreshes, a new picture is ready. At 144 refreshes a second that leaves about 7 thousandths of a second each time. The whole design below is about never doing anything slow inside that window.

### The seven rules

1. **Only move, turn and fade.** Cards change only their position, angle and transparency. The graphics card does those three without redrawing the picture. Nothing in the carousel ever changes size, layout or text while moving.
2. **One number runs the show.** The carousel has a single position, like a dial: 3.0 means game three is in front, 3.5 means halfway to game four. Each card's place, tilt, fade and stacking order is worked out from how far it is from that number. One number in, nine cards out. This is what makes drag, arrows, keyboard and mouse wheel all feel identical, as the approved design asks.
3. **A spring, not a timer.** Pressing an arrow moves the *target*. The position chases the target like a soft spring and settles in about a quarter of a second with no bounce. Press five times quickly and it simply glides further; nothing queues up and nothing snaps. Letting go of a drag carries on with the speed of your hand, then settles on the nearest game.
4. **Blur is prepared, never computed live.** Live blur is the one costly effect in the approved look. So each cover is saved twice in the cache: sharp, and already soft and dark. Side cards cross-fade between the two. Same look, no cost while moving.
5. **Pictures are ready before they are needed.** Covers are shrunk once to the exact size they are shown at, saved in the cache, and unpacked into graphics memory ahead of time for the games just out of view. A picture is never unpacked while the carousel is moving. A game with no art yet shows its name on a Poise card and swaps quietly when the art arrives.
6. **Eleven cards, however many games.** Nine are visible (the selected one and four each side, per the approved mockup) plus one spare each side. As the carousel turns, cards leaving one end are reused at the other. A library of 20 games and one of 2,000 cost the same.
7. **The window does nothing but draw.** Finding games, reading files, checking compatibility and installing all happen in the program's working half, in the background. The window is told when something changes. A slow disk can never make the carousel stutter.

### Smaller details that matter

- The frame clock follows the monitor, so 60, 144 and 240 Hz all work without settings. Motion is worked out from elapsed time, never from a count of frames.
- A click or key press starts motion on the very next frame. No waiting for a double-click or a previous move to finish.
- The Go bar's colour for a newly selected game appears as soon as the card lands, from the cached record. "Checking compatibility..." (design suggestion 6) shows only on a game's very first scan.
- The first and last game: stop softly at the ends, with a small give. This was left open in the approved design; it is a one-line change either way and is Cort's call when he sees it.
- Windows' "reduce motion" setting is honoured: cards change places with a quick fade instead.

### How we will know it is smooth (no eyeballing numbers)

The window has a built-in **smoothness log**. A test command spins the carousel through 100 games by itself and writes every frame's time to a file, with a plain summary line: monitor rate, slowest frame, how many frames were late, and what the program was doing during any late one. Cort never reads numbers off the screen; the log goes with the other results. The pass mark is in section 6.

---

## 3a. The approved look, written down (Proposal 04)

The original mockup file was lost from Cort's PC. On 2026-11-20 Cort supplied a picture of it ("The top part is the UI. The bottom is an explanation") and said of an earlier plain sketch: "it doesn't look how i want it. [...] Light reflections of the game art." He preferred the look of Proposal 04. This section records that look in words and numbers so it survives. The picture is in the repo at [`construction/design/installer/proposal-04.png`](../design/installer/proposal-04.png) (added at Cort's word, 2026-11-20), with copies in the project's shared files and on Cort's PC in `Documents\NeuralAlias-Installer-Design-SAVED`.

![Proposal 04](../design/installer/proposal-04.png) A working rebuild is on the picture page linked from the pull request.

**Top to bottom**

1. Header: "NeuralAlias" in Poise Light at the left; "Library" (underlined, current), "Components", "Settings" at the right; a hairline beneath.
2. Below the header, add the **FSR 3** / **DLSS** switch. Then show the centred Poise Light headline "Your games. Sharper and smoother." and the Proposal 04 subline "Bring DLSS, Neural Rendering and Frame Generation to your games."
3. At the right, above the carousel: the game count ("9 games") and a round Sync button with two circling arrows.
4. The carousel (below).
5. The selected game's name in Poise Light, and a small line: "Saved library information · DX12".
6. Two small square arrow buttons with a counter between them: "05 / 09".
7. The Go bar: 300 px wide, centred.
8. One box titled "Installation Options" holds the active tab’s three FSR 3 or four DLSS checkboxes. The selected count covers the active tab. See [the feature order and row treatments](INSTALLER-CAROUSEL-DESIGN.md#backend-tabs-and-feature-selection).
9. Footer hairline with small notes.

The first-run GPU Detector opens over this window and uses its existing palette. The [visual specification](INSTALLER-CAROUSEL-DESIGN.md#first-launch--gpu-detector) shows the exact columns, sizing, strikethroughs and GPU selector.

**Colours** (sampled from the picture)

| Use | Colour |
|---|---|
| Window background | `#111716` |
| Text | `#f2f2ea`, muted `#9ea8a1` |
| Go, ready | `#b7cf97` with dark text `#243022` |
| Go*, with caveats | `#e2c685` with dark text |
| Unable to Install* | `#b8645e` with white text |
| Nothing selected, on hover | `#7d877f` with white text |
| Explanation strip | paper `#edf0e8`, dark text |
| Selected cover's frame | cream `#f1efe4`, 3 px |
| DirectX ribbon | pale sage, dark text, across the top-left corner |

**The carousel, measured from the picture** (selected cover 220 by 328)

| Places from the middle | 0 | 1 | 2 | 3 | 4 |
|---|---|---|---|---|---|
| Distance from centre | 0 | 228 | 324 | 406 | 472 |
| Size | 100% | 90% | 76% | 63% | 52% |
| Turned toward the middle | 0° | 33° | 36° | 38° | 40° |
| Dimmed and softened | none | slight | more | more | most, fading out |

So there is breathing room beside the selected cover and the side stacks tighten and fade, as the handoff note said. Covers are centred on one line (no floor), each with a soft shadow, rounded corners and a fine light edge. Side covers and the arrows both move one game.

**The light on the art.** Covers look glossy: a soft band of light lies across each one and moves as the cover turns. To keep this free of cost while moving, the band is one ready-made strip per card that the graphics card only slides (rule 4 in section 3). The same goes for the dim, soft side covers.

**The action bar explanation** (the lower part of the Proposal 04 picture) is kept word for word: Ready: "The selected features can be installed." With caveats: "Hover or select * to read the specific caveats." Unavailable: "Explain which selection cannot work, and why." Nothing selected, hover: "'Please make a selection' appears above the bar." Also: "Compatibility follows selected features. While detection runs: 'Checking compatibility…' · Uninstalled overlay options remain visible, grayed out and labelled 'Not installed'." Sync: the first scan reports what it found; later scans stop silently.

---

## 4. What the program knows about each game

One record per game, kept as a small file in `%LOCALAPPDATA%\NeuralAlias\library\`. Every fact carries **where it came from** and **when**, so a guess can never pass for a fact.

### The record

| What it knows | How it finds out | Refreshed when |
|---|---|---|
| **Name and launcher** | Launcher's own record | Sync |
| **Install folder** | Launcher's own record | Sync |
| **The real game exe** | Launcher's record names it. Where a launcher exe starts the real game, the true one is learned from our own startup log after the first run | Sync, then after a run |
| **32-bit or 64-bit** | Read from the exe's header (the check our install script already does) | When the exe changes |
| **DirectX 9, 11, 12 or Vulkan** | Disk: which graphics files the exe asks for. Often more than one, so the record lists candidates. Fact: the API our program actually started on, from the startup log | Disk on Sync; fact after each run |
| **Game ships DLSS** | Disk: `nvngx_dlss.dll` present, with its version. Fact: run log shows the game calling it | Sync, then after a run |
| **Game ships Frame Gen** | Disk: `nvngx_dlssg.dll` and the Streamline files. Fact: run log | Same |
| **Other upscalers present** (FSR, XeSS) | Disk: their files | Sync |
| **Anti-cheat risk** | Disk: the well-known anti-cheat folders and files, matched from a signature list kept as data. Also notes when a game has a separate single-player exe with none | Sync |
| **Another add-on already in the way** | Disk: a `dxgi.dll` or similar in the game folder that is not ours (the install script already refuses to overwrite one) | Sync and again at Go |
| **Is the game running right now** | Asked at the moment Go is pressed | Live |
| **Our route** (A: game ships DLSS; B: we add it) | Worked out from the facts above | Whenever they change |
| **Which input provider** (DX12, native DX11, 32-bit with companion) | Worked out from API and 32/64-bit | Same |
| **What is installed now** | The install receipt our script already writes (`manifest.json`: build, files, 32/64), extended with the selected backend and feature IDs | After every install or uninstall |
| **Rendering GPU seen and feature routes exercised** | Runtime device identity, API, driver, feature and status in our own logs | After each run. Invalidate the match on adapter, driver, exe or build changes. |
| **Final build for this game** | The catalog (below) | When the catalog changes |
| **Verdict and numbers** (stable or not, DLAA frames, fps) | GameCheck's saved results | After each imported run |
| **Known caveats** (for example, the game's own temporal AA cannot be turned off) | The catalog | When the catalog changes |
| **Settings the game remembers** | Not copied. The record only points at the game's own `NeuralAliasHost.ini` | Never duplicated |

A change check keeps this fast: the scanner looks at a file's size and date first and only re-reads the file when those have moved.

### The catalog: what we have learned, as data

The scanner covers what can be seen. What we have *learned* (route, final build, caveats) lives in one place in the repo, as data files, and travels with the installer:

- **It is built from what already exists**, not typed again: `growth/cases/*.json` (game, route, API, provider), `growth/floors/`, GameCheck's results, and the "Final builds per game" table in MASTER-PLAN.md made machine-readable. The table stays the page people read; the data file is generated beside it.
- **A game is matched to its catalog entry by launcher id and exe fingerprint, which are data.** Program code never contains a game's name. A check in CI, in the spirit of `construction/scripts/check_variants.py`, fails the build if a game name or exe name appears in the installer's code.
- **A game with no catalog entry still works.** It shows what the scanner saw, a yellow "not tried yet", and installs as a first-contact run. That is Cort's generality test, built into the front door: a new game needs no new code and no new catalog entry to be tried.

### How the Go bar picks its colour

The colour answers "for the boxes ticked right now", as design suggestion 3 asks.

| Colour | Shown when | Hover / asterisk text comes from |
|---|---|---|
| **Green, Go** | Confirmed by Cort for the ticked features on this game's final build | "Ready to install" plus the build |
| **Yellow, Go\*** | Should work but not confirmed; or works with a known caveat; or never tried | The caveats in the catalog, or "Not tried yet on this game" |
| **Red, Unable to Install\*** | Something on disk rules it out: an anti-cheat that blocks add-ons, an API we have no provider for, a feature with no working route | The exact fact and where it was seen |
| **Gray** | Nothing ticked ("Please make a selection"), or the game is running ("Close the game first") | |

A checkbox for a feature with no route on this game is shown grayed with its reason, so the bar never has to turn the whole game red over one feature.

### Sync

Sync re-reads the launchers and game folders in the background, as approved in the v4 mockup: the arrows spin, and it reports only what it added ("2 new games"). It never blocks the carousel and can be cancelled. Without Sync the program still opens straight from the cache.

## 4a. GPU Detector and backend eligibility

### Offline hardware scan

Run DXGI enumeration in the Tauri Rust worker as soon as Library opens, alongside its game scan. Use `IDXGIFactory6::EnumAdapterByGpuPreference` in high-performance order and `IDXGIAdapter4::GetDesc3` for name, vendor/device/subsystem IDs, adapter LUID, memory and software flags. Reuse the enumeration pattern in `src/app/main.cpp` and the device-to-adapter lookup in `src/host_dx12/overlay/overlay.cpp`. Skip Basic Render/WARP and other software adapters. If DXGI 1.6 is unavailable, use `EnumAdapters1` and the available descriptor fields. An enumeration failure says **GPU detection unavailable** with **Retry**. Leave Go gated pending a result and keep the Library usable.

Use the exact driver-reported name. Get dedicated memory from DXGI and treat unified-memory adapters as shared-memory devices. Never add shared system memory to the VRAM label. Use the LUID to match adapters within a running session. Reconcile across boots with a stable Windows device-instance ID where available. If matching is ambiguous, ask the user to choose the adapter again. Store dismissed first-run state and capability evidence locally, keyed by adapter, driver and feature-manifest revision. Recheck on startup, adapter or driver changes and before Go. Reopen the popup on first successful detection. After dismissal, if the GPU or driver changes, refresh in the background and show a quiet **GPU changed · View compatibility** link instead of interrupting the carousel. The installer works offline. [Microsoft DXGI enumeration](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_6/nf-dxgi1_6-idxgifactory6-enumadapterbygpupreference) · [DXGI adapter fields](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_6/ns-dxgi1_6-dxgi_adapter_desc3)

On a hybrid PC, use the selected game's last observed rendering adapter when the evidence still matches. Otherwise use the explicitly chosen adapter for the assessment, if set, or the first hardware adapter in Windows' high-performance order. Label the unverified choice **Expected game GPU**. Resolve tab and Go availability against that game's expected adapter. The popup can inspect either adapter on a hybrid PC and uses the name of the adapter being shown. An explicit selector choice updates the Library's expected GPU for games whose renderer has yet to be seen. An Intel iGPU driving the display cannot hide a detected RTX card that renders the game. When the running game's D3D device identifies a different adapter, the runtime rechecks every selected feature on that device before enabling it and reports the mismatch. No automatic backend switch or GPU reassignment.

### Vendor eligibility matrix

The matrix seeds hardware eligibility. Use vendor/device IDs, the shipped SDK's adapter-specific feature queries, and driver results. Model-name strings are presentation. Unknown IDs and failed queries stay unknown with reasons. For NVIDIA, reuse NGX capability checks for the DLAA/Super Resolution route and use the applicable feature-specific check for Frame Generation and Neural Rendering when their runtimes are available. Any explicit driver/runtime rejection takes precedence over the table. Ordinary Frame Generation is the row shown here. [NVIDIA hardware support](https://www.nvidia.com/en-us/geforce/technologies/dlss/#hardware) · [NVIDIA DLSS 5 FAQ](https://www.nvidia.com/en-us/geforce/forums/geforce-graphics-cards/5/583738/dlss-5-faq/)

| Detected GPU | DLAA | DLSS upscaling | NVIDIA Frame Generation | DLSS 5 Neural Rendering |
|---|---|---|---|---|
| GeForce RTX 50 series | Supported | Supported | Supported | Supported |
| GeForce RTX 40 series | Supported | Supported | Supported | Unavailable |
| GeForce RTX 30 or 20 series | Supported | Supported | Unavailable | Unavailable |
| GeForce GTX, AMD Radeon, Intel or other confirmed non-RTX | Unavailable | Unavailable | Unavailable | Unavailable |
| Unknown or other RTX model | Check feature | Check feature | Check feature | Check feature |

FSR 3 is cross-vendor. Use the same temporal upscaler eligibility for AA at native resolution and upscaling. Frame Generation has its own separate qualification. AMD currently lists Radeon RX 590 as the floor for upscaling and RX 5000 as the floor for Frame Generation. Its GPUOpen guidance lists GeForce GTX 10 as an upscaling baseline and recommends its GeForce RTX 20 class or newer for Frame Generation. Use RTX 20 as the default NVIDIA qualification floor for FSR Frame Generation. An older GPU requires explicit project qualification. [AMD Radeon requirements](https://www.amd.com/en/products/graphics/technologies/fidelityfx/super-resolution.html) · [AMD cross-vendor guidance](https://gpuopen.com/news/fsr3-announce/) · [FSR 3 Native AA](https://gpuopen.com/fidelityfx-super-resolution-3/)

| Detected GPU | FSR 3 AA and Upscaling | FSR 3 Frame Generation |
|---|---|---|
| Radeon RX 5000 series and newer supported desktop families | Baseline met | Baseline met |
| Radeon RX 590 | Baseline met | Below current AMD minimum |
| GeForce RTX 20 series and newer supported families | Baseline met | Recommended floor met |
| GeForce GTX 10/16 series | Baseline met | Needs explicit qualification |
| Intel Arc, Intel UHD, Radeon iGPU or other unlisted adapter | Per-adapter API and FSR upscaler probe | Separate FG probe and explicit qualification |

A baseline establishes eligibility for a probe. Require a feature-specific D3D/device/SDK result from the shipped backend for enablement, including FSR API and shader support on that adapter. The 2026-11-27 hardware fixture ran FSR 3.1.4 Native AA and upscaling on Cort's UHD 770. That evidence allows a test target. Frame Generation, the shipping installer build, live title support and playable performance on that iGPU each require their own evidence. See [WORKLOG](../WORKLOG.md#november-29-pacific---plan-the-desktop-installer-gpu-detector).

### Decisions shown to the user

| Scope | Result and display |
|---|---|
| **GPU and driver** | Supported, unsupported or needs verification per feature. Strike a known block, with the reason. A confirmed non-RTX adapter locks DLSS. Keep an uncertain tab visible while evidence is gathered. Lock either backend only when every feature in it is conclusively blocked by GPU/driver. |
| **Current NeuralAlias build** | Read the package manifest's shipped feature IDs, qualified routes and their requirements. Show **Unavailable in this build** for absent or disabled features, even on vendor-supported hardware. A tab can still be browsed when the build offers no installable feature there. |
| **Selected game** | Apply the existing catalog and GameCheck evidence for the selected backend, feature and API. Handle hardware/build blocks before **Already in game** or game caveats. A new game with an eligible route stays yellow. Existing game and safety preflight blocks still take priority over Go. |

### Wiring and acceptance

- Keep one decision result with a reason per feature. The popup and game card read the same result. Go resubmits the current backend and checked feature IDs for validation. Check adapter and driver freshness, offered package features, compatibility and existing preflight rules before changing files. If an option became invalid after selection, stop and explain which option changed. Require a fresh selection before another Go.
- Continue using the shared manifest transaction. Resolve only the checked IDs for the active provider and their package dependencies. Preserve the prior install on a failed switch and record the successfully installed backend and options in the receipt. Old receipts with no provider are displayed as legacy installs. Change and rollback keep using the existing ownership records. Runtime validates against the actual device before enabling any requested feature.
- Stage 2 verifies adapter labels, dedicated/shared memory, software filtering, retry and driver-change invalidation, with RTX+Intel, Radeon and older GTX examples. Stage 3 verifies the first-launch popup and all seven rows, column order, keyboard and touch reasons, and the locked DLSS slider. Stage 4 verifies the policy matrix, per-feature build and game reasons, an RTX 3060 Ti showing DLAA/DLSS eligible while striking both NVIDIA Frame Generation and Neural Rendering, plus AMD/Intel and unknown-adapter cases. Stage 5 verifies a forged or stale request is refused before writes, correct provider files are selected, switching failure preserves the previous install, and a real game adapter mismatch disables the unsupported effect.
- Planning estimate for the added UI and installer work is **2–4 engineering days** once the package manifest and desktop scaffold exist, including the adapter/probe wiring and acceptance checks. Backend delivery and qualifying additional GPUs or games are separate rendering work. No attendance is needed for the design or fixture work. A later UI review on Cort's hybrid PC should take about 10–15 minutes.

---

## 5. How it uses the installer we already have

**The Desktop Installer installs nothing by itself.** It is a front door. Go runs the same install script that the numbered `.cmd` files in each package run today.

| Button | What actually runs | Already exists? |
|---|---|---|
| **Go** | The install script's Deploy, with the game's folder, exe and label passed in | Yes: `construction/tools/deploy-native11.ps1` already takes the game as a parameter ("the game is a parameter, never code"); `construction/scripts/consolidated-install.ps1` does Install / Rollback / Status / Results / Validate |
| **Uninstall** | Rollback | Yes |
| **Save logs** | Results | Yes, the same folder GameCheck imports |
| **Status on the card** | Reads the receipt the script wrote | Yes |

What this keeps, for free: the script refuses to overwrite a game's own files, records exactly what it added, removes exactly that, checks every file's fingerprint before use, refuses a 32-bit program on a 64-bit game, and writes the build hash where Cort can confirm it. None of that is rewritten.

What has to change in the existing scripts, and no more:

1. **One script for both routes.** Today DX12 packages carry their own `deploy.ps1` and native DX11 uses `deploy-native11.ps1`. The installer audit (F1) already asks for one parameterised transaction and one release manifest. That work is the foundation for this program and is worth doing even without the window.
2. **A machine-readable answer.** The script adds one line of structured result (worked, or the exact reason it stopped) so the window can show the same message the log has.
3. **Backend and feature choice as parameters.** Pass the active backend and its checked feature IDs to the script. The manifest and transaction enforce the selection and dependencies, with preflight and runtime checks from [section 4a](#4a-gpu-detector-and-backend-eligibility).

**Where builds live.** Each game currently has its own final build. The installer keeps builds in one store on the PC, one folder per build hash with the existing `package.json` (file fingerprints) inside, and installs the build the catalog names for that game. When one build is final for every game, the store simply holds one. The NVIDIA DLSS file is taken from the SDK folder already on Cort's PC, as packages do today; it is never committed.

**Per-game memory stays where it is.** The program in the game already remembers its settings per game in `NeuralAliasHost.ini`, and run logs and receipts already sit under `%LOCALAPPDATA%\NeuralAlias\runs\`. The Desktop Installer reads those. It does not keep a second copy of any setting, so there is never a question of which copy is right. Every in-game setting stays live in the Home menu with no restart; the Desktop Installer adds no setting that needs one.

**One program.** The Desktop Installer is a separate, small program, like GameCheck: never loaded by a game, and the game program runs without it. It always installs the one NeuralAlias program, whichever game and API. The numbered `.cmd` files keep working beside it, so a test package never depends on the window.

**In-game menu.** Per the approved design, features that were not installed stay visible in the Home menu, grayed, labelled "Not installed". The install receipt already says what was installed; the Home menu reads that. One small change, in the stage that wires Go.

---

## 6. Build order, and what "done" means at each step

Each stage ends in something Cort can see or a log he can hand over. No stage starts until the one before it passes. All of it lands on the shared code line through short branches, per the no-sprawl rule.

| Stage | What is built | Done when |
|---|---|---|
| **0. Settle the choices** | Nothing built. Cort says yes or no to Tauri plus a web-page window. The v4 mockup is put into the repo (see open items). Licences confirmed. The record and catalog fields are agreed. | Cort's go; mockup in `construction/design/installer/`; one licence table |
| **1. One install script for any game** | The existing transactions folded into one script with the game as a parameter, a structured result line and backend/feature parameters (audit finding F1). No window. | For each game with a final build, the new script leaves the game folder identical to today's package, and uninstall restores it exactly. Checked by fingerprints in a log. Plus the four items of section 8a: automatic DirectX choice on every install, one set of safety checks, one home for receipts, and a game offering both DirectX 11 and 12 proven to work on each from one install. |
| **2. The scanner, as a command with no window** | Finds games across the launchers and writes the records and a plain report. Enumerates Windows GPUs and probes capability on the worker. | On Cort's PC the report lists every installed game with the right folder, every game exe in it, 32/64-bit, DirectX candidates and DLSS/Frame Gen files, flags a game found twice or in a folder that no longer exists, and says why for anything it skipped. The no-game-names check passes in CI. |
| **3. The carousel, looking only** | The window with real covers, the approved layout, arrows, drag, keys and type-to-find (section 8b), plus the first-launch GPU popup and backend tabs. Go does nothing yet. | The smoothness log from a 100-game spin on Cort's monitor shows **no late frames**, and Cort, seeing it, says it is smooth and matches the mockup. |
| **4. The Go bar tells the truth** | GPU/driver results and the current package manifest join game records, the catalog and GameCheck to drive tab locks, bar states and per-feature reasons. Still installs nothing. | Every game on the scorecard shows the colour and reason the scorecard gives. A game we have never tried shows yellow "not tried yet", never green. |
| **5. Go installs** | Go, Uninstall and Save logs call the Stage 1 script. Go applies the checked features of the selected backend. An installed game shows its installed state with Play and Uninstall (section 8b). Home menu shows "Not installed" for unticked features. | Installing from the window gives the same result as the package's `.cmd` for the same build; the game starts with the Home menu showing; Uninstall leaves the game folder as it was. |
| **6. Sync and the round trip** | Sync button; after a play session, saved logs flow into GameCheck and the card's verdict updates. | A new game installed on the PC appears after one Sync. A game never seen before (the Pharaoh test) can be tried from the window with no new code. |
| **7. One download** | The window, the scanner, the script and the build store packed as a single download built by CI. | Cort installs it once from one file, and the hash shown in the window matches the one in the install log. |

Stages 1 and 2 need no window and help today's test packages by themselves, so they are safe to do first whenever Cort gives the word.

**Suggested split of the work:** one owner for the design and for reviewing the window against it; one for the scanner, the window and the catalog generator; one for the single install script, the build store and the merge.

---

## 7. Open items

1. **The original Proposal 04 file is still missing** from `Documents\NeuralAlias-Installer-Proposal-v4\` on Cort's PC (checked 2026-11-20) and was never in the repo. Cort supplied a picture of it the same day; section 3a records the look from that picture. **If the HTML file turns up, commit it to `construction/design/installer/`** so Stage 3 can start from it instead of a rebuild.
2. **Stack choice** is Cort's: Tauri plus web page (recommended) or the C++ fallback.
3. **Wraparound at the ends**, checkbox defaults and exact timing stay Cort's calls on seeing Stage 3, as the approved design left them.
4. **Sharing beyond Cort's PC** raises two questions that do not block building: where the NVIDIA DLSS file comes from on someone else's PC, and signing the program so Windows does not warn. Both wait until a public release is on the table.
5. **Route B today is DLAA only**, with added upscaling held off by the master switch. The DLSS checkbox and the Go bar reflect whatever the master switch allows at the time; the window never promises more than the build delivers.

---

## 8. Outside notes checked against the code (2026-11-20)

Cort passed on eight outside notes and asked: evaluate, and fix where they are right. Each note was checked against what the code and install scripts on `main` actually do. Four exposed real gaps and the plan is changed for them. Two are already covered. Two do not fit this project's rules.

| # | The note | Verdict | What the code shows | Change to the plan |
|---|---|---|---|---|
| 1 | "Go" is ambiguous; show Install, then Launch / Uninstall | **Partly right** | The plan had Uninstall and Save logs but never said what the window shows once a game is installed. | "Go" stays (Cort's word, the approved design). The installed state is now defined: 8b. |
| 2 | Do not gray out "Already in game"; offer to overwrite the game's DLSS file | **Not for now** | On games that ship DLSS our install is add-only: it never replaces the game's `nvngx_dlss.dll` or Streamline files and refuses if a file is already there. What a power user wants from an "upgrade" (DLSS preset, DLAA mode, Neural Rendering) is already offered in the Home menu on those games. | None. "Already in game" stays as approved. Replacing a game's own NVIDIA file is a separate feature and Cort's call if he ever wants it. |
| 3 | Add a gear with DLSS preset and 16x AF before launch | **Does not fit our rules** | Preset, picture mode, sharpness and Neural Rendering are chosen in the Home menu and apply live. Cort's rules: one control per setting, never a duplicate; every setting live. Anisotropic filtering is being made automatic with no control (PR 188). | None for the installer. One thing found on the way, for the menu owners: the Frame Generation preset (A/B/C) still needs a game restart, which conflicts with the no-restart rule. |
| 4 | A carousel is tedious with 100+ games | **Right** | The plan made a big library cheap to draw, not easy to search. | Type-to-find and ordering added: 8b. |
| 5 | Dual DirectX 11/12 games: the installer cannot know which the user will pick | **Right about the risk, wrong about the mechanism** | We install one file (`dxgi.dll`), not a `d3d11.dll` or `d3d12.dll`. That one file contains both paths and can choose by itself at the game's first frame. But only the combined installer switches that on (`graphics_api=auto`). The native DirectX 11 install script pins DirectX 11, so if the user later switches the game to DirectX 12 the program silently does nothing. Automatic choice has only been proven in tests, never in a real game that offers both. | Stage 1 requirement added: 8a. |
| 6 | Show the install path; open folder; locate manually | **Right** | The record held the folder but the window never showed it. | Added: 8b. |
| 7 | Scan for ReShade, Special K and others before installing | **Mostly already there, but uneven** | Every script refuses to install over a file it does not recognise, and refuses while the game is running. But the checks differ by script: the 32/64-bit check exists only in the native DirectX 11 script, and nothing names what was found. Our file cannot hand over to another add-on, so refusing is the right answer. | Stage 1 requirement added: 8a. |
| 8 | Keep a per-game state file in `%LOCALAPPDATA%` | **Already planned, and more needed than the note knew** | The plan's per-game record covers this. The check found the real problem underneath: install receipts are kept in four different places today, two of them inside the package folder in Documents. Delete that package folder and the receipt needed for a clean uninstall goes with it. | Stage 1 requirement added: 8a. |

### 8a. Added to Stage 1 (the one install script)

1. **The program always chooses DirectX 11 or 12 by itself.** Every install switches automatic choice on, whichever game and route. Proven before Stage 1 is done on one real game that offers both (Anno 1800 is the candidate): install once, start it on DirectX 11, then on DirectX 12, and the log shows the program working on each. Where a game uses a different exe for each API, the install covers all of them.
2. **One set of safety checks for every install.** 32/64-bit match, game not running, game exe present, and no unrecognised add-on in the way, done the same way on both routes. When something is in the way, the message names the file and, where a signature list kept as data recognises it, what it is. The window shows that as the red bar's reason before Go is pressed, and the script checks again at the moment of install.
3. **One home for receipts.** Every install's receipt and any backup go under `%LOCALAPPDATA%\NeuralAlias\`, never inside a package folder, so cleaning up Documents can never strand an installed game. Existing receipts are read where they are and moved on the next install.
4. **The exe fingerprint is used, not just written down.** It is recorded today and never read back. The record uses it to notice a game update and to match a game to its catalog entry.

### 8b. Added to the window

Proposals for Cort, since the look is his. None changes Proposal 04's layout. Cort said "Implement what you approve of" (2026-11-20 11:50Z), so all four are now shown working in the sketch page (type a name, folder line with Locate manually, Installed / Play / Uninstall, remembered ticks). The real window is still not built.

- **Installed state.** A game with our program installed shows a small "Installed · build" line under its name. The bar reads **Play**, and a quiet **Uninstall** sits beside the arrows. Ticking a different set of features turns the bar back into **Go** to apply the change. Play starts the game the way the package's `00-PLAY` file does today.
- **Where the game is.** The small line under the name ("Saved library information · DX12") also carries the folder. Clicking it opens the folder. **Locate manually** is offered there, and automatically when the folder no longer exists or the same game is found in two places.
- **Finding a game in a big library.** Start typing and the carousel glides to the first match, with the typed letters shown above it. Games are ordered installed first, then most recently played. A dense list view behind the Library tab is left as Cort's choice once he sees Stage 3.
- **Remembered ticks.** The boxes ticked for a game are kept in its record per backend, so each tab restores that game's last selection.

---

## 9. The glass installer: Cort's decisions, 2026-11-26 to 2026-12-03

Still plan only; the installer is parked. Where this section and anything above differ, **this section wins**. The mockups and pictures are in [`construction/design/installer/glass/`](../design/installer/glass/): open `installer-latest.html` in a browser (works offline). Earlier steps are kept beside it: `installer-glass-match-20261202.html` and `installer-webview2-20261126.html`.

**Look (decided)**
- WebView2 window, frameless, Poise everywhere, the light 26 px NeuralAlias wordmark, nothing under about 14.5 px.
- Dressed in the glass Home menu's materials: frosted glass, lit top edge, light sweep, the window rises in 1 s. The glass, glow and highlights take their colour from the chosen game's cover. Round shapes stay where the old mockup had them.
- A to Z strip above the covers for big libraries; typing a letter jumps too.

**The bar (decided 2026-12-03)**
- It says only **Install** (NeuralAlias is not in the game folder) or **Uninstall** (it is). Uninstall is an outlined soft-coral bar, and pressing it asks "Uninstall NeuralAlias from <game>?" with Cancel and Uninstall.
- The bar keeps its meaning colour: green Install, yellow Install with a caveat, red Unable to Install. The game's colour no longer goes on the bar, because a gold cover made Install look like a caveat and a red cover made it look like a refusal (`install-bar-colour-meaning.png`).
- Gray with "Please make a selection" when nothing is chosen.
- Red is for: the game's own anti-aliasing cannot be turned off (named, e.g. "(TAA)"), another add-on already uses our file in the folder (named), Xbox app games in a protected folder (proposal). Anti-cheat found on disk is a yellow warning, not red.
- Nothing under the game's name: DirectX is on the cover, and an installed game has an Installed badge on its cover. No folder line. Section 8b's "Installed · build" line, Play bar and folder line are replaced by this.
- Knowing what is installed: our install receipt, plus our file's signature in the game folder, so games installed by today's test packages are found too.

**What is installed**
- Two switches, **DLSS** and **FSR 3.1**, either, both or one, never part by part. Small text under each lists its parts. A GPU check strikes through parts the card cannot run ("Unavailable on your GPU"); if no DLSS part can run, the DLSS switch is grayed.

**First-open notes (decided)**: a glass popup the first time the installer opens, three lines only, with OK (shows again next time) and Don't Show Me Again:
1. Turn off all anti-aliasing in the game's own settings.
2. Games that require anti-cheat are not supported.
3. Install the latest driver for your graphics card.

While installing, "Disable all in-game anti-aliasing." is revealed as the bar fills.

**Proposed 2026-12-03, Cort said "Looks great"; shown in `installer-latest.html`**
- Choices above Install: the switches sit above the bar, so you pick and then press Install. While a game is installed the switches are locked; uninstall and install again to change them (`2-choices-above-no-asterisk.png`).
- No asterisk: any caveat or refusal is one short line under the bar, in the bar's colour, always visible.
- Missing screens (`3-missing-screens.png`): Windows permission as the first install step ("Choose Yes on the Windows prompt"; if Windows says No, nothing is changed); install failed (the failed step marked, one sentence on why and what to do, folder put back, Try again / Save a report / Back to library); Xbox app game; first scan listing each launcher as it is searched; no games found (Scan again, Add a game folder).
- Driver note: read the driver version and show note 3 only when the driver is too old.

## 10. Report a Bug (Cort, 2026-12-03)

Only **Library** sits at the top of the window. **REPORT A BUG** is a small all-capitals link in the bottom-right corner; it opens a popup (`4-report-a-bug.png`, `installer-latest.html`). While any popup is open (Report a Bug, Before you start, the Uninstall question), nothing behind it can be clicked or reached with the keyboard until it is closed.

- The popup holds only: **What happened?** (required; Send report stays gray until something is written), **Your email (optional)**, and Cancel / Send report. No explanation lines (Cort, 2026-12-03).
- Sent automatically and not listed in the popup: NeuralAlias logs from the last 6 hours (Cort 2026-12-03), the graphics card and driver version, and the NeuralAlias build in each game. The Windows user name is removed from the logs before sending.
- After sending: "Thank you! Feedback is always appreciated." with a report number (for example NA-4F7K) and Close.

**How it reaches Cort (decided 2026-12-03):** the program emails the report itself through Gmail, with the logs zipped and attached and the subject starting with the codeword **[NA-BUG]** plus the report number. Cort's decision (2026-12-03 09:52Z): send from Cort's own Gmail account, risk understood. Gmail no longer accepts an account's normal password from a program, so the program uses a Google **app password** made for that account (needs 2-Step Verification; it can be revoked on its own at any time without changing the account password). The app password is supplied at build time and never committed to this repository. Keep attachments under Gmail's 25 MB limit; one report per player every few minutes. Reports are delivered to that same address.

**Reading them:** a daily scheduled check reads Cort's Gmail for subjects starting with [NA-BUG], saves the logs to the project's files and posts one summary in the project. Set up when the installer ships, since nothing sends reports before then.
