# NeuralAliasAbundance: master plan


## Fine-detail size trial — 2026-11-14 Pacific

The team 770a4b3 / 725b021, PR142: Cort approves v3 and asks to double fine size.
Recipe v4 uses half-size fine inference, same UVs and existing medium layer.
43 tests and actual RTX slider/comparison checks pass. Existing Lab updated with
v3 backup. Final size is for Cort to choose; no game/runtime change. See COMMS
and docs/MATERIAL-FINE-SIZE-TRIAL-20261114.md for exact evidence and limits.


## Normal-distance material detail — 2026-11-14 Pacific

The team **cf4b491**, PR142. Cort likes fine relief at 4x but needs it visible at
1x/2x. Recipe v3 reuses the same surface models at fine and medium input scales,
bakes bounded additions over originals into the same textures, and retains
existing mip filtering. Same shader/samples/output bytes as v2. Lab starts at1x;
prior default backed up. 41 Python tests, controller checks and actual GPU checks
across six materials/three zooms/two panel sizes plus mip transitions pass.
Inspected normal-distance improvement; no game integration/timing claim. COMMS
and docs/MATERIAL-DISTANCE-DETAIL-20261114.md hold evidence and cost limits.
The team retains runtime association/loader work.

## Material Lab slider correction — 2026-11-14 Pacific

Cort reported the surface control looked ineffective. The team **596a704**, PR142,
identifies a colour-only UI no-op plus excessive preparation suppression and
minification. Recipe v2 retains original maps with bounded learned relief and
directional preservation; the slider exposes actual surface maps, pauses light,
and a shared zoom makes inspection possible. Existing Documents Lab updated with
backup. 38 offline tests pass; actual RTX shader/texture pixel checks pass on all
six samples at 1x/2x, including exact zero and stronger nonzero response. Models,
source maps and PBRify colour unchanged. COMMS has evidence and handoff; this
corrects the earlier weak-effect delivery, not a game integration claim.

## PBRify + learned surface comparison delivered — 2026-11-14 Pacific

The team **835554b**, PR142 into the shared branch. The existing Lab now shows
Original / PBRify alone / Combined result using actual PBRify NormalV3 and
RoughnessV2 estimates over authored normal/roughness. Original maps remain the
base; no procedural noise. A live 0–100% surface-detail slider defaults to 65%,
and zero exactly reproduces PBRify alone. Twelve model inferences, 37 passing
offline tests, 360 embedded mip images validated and 18 exact zero-strength
render comparisons. Old five-model page retained via a link; same desktop
shortcut. COMMS gives exact cache paths and handoff. These are synthetic offline
results; 4x prepared maps are not yet compatible with the same-size runtime
loader. Runtime capture/association/integration remains his lane. No game changed.

## Material AI model selection delivered — 2026-11-14 Pacific

The team **78c58ae**, PR141 into the shared branch, adds the three requested
models and a direct selector to the existing Material Lab. PBRify V3, HAT
fidelity and HAT sharper actually ran on all six existing sources; Real-ESRGAN
and Lanczos are retained. Eighteen new results, 31 offline regressions passing,
654 embedded mip images validated, actual-gallery controller checks passing.
Existing Documents Lab/Desktop shortcut updated in place; preceding HTML saved.
Model provenance, receipts and local paths are recorded in COMMS and
`construction/docs/MATERIAL-MODEL-COMPARISON-20261114.md` at that commit. No game runtime or
installation changed. The team retains acquisition/loader work; this is an offline
comparison of the synthetic fixtures, not game-material improvement evidence.

## Material handoff update — 2026-11-14 Pacific

The preparation increment **4f2b32e / 1e91f4a** is ready in PR140 **into
The shared team/project-thread-3euhfs branch**, based on his 4525b4e.
The Lab now contains his actual six Real-ESRGAN and six Lanczos comparisons;
source matching, per-map mip filtering and clear model/size labels are included.
The preparer accepts his actual runtime DDS/index format with shared source
identity. Thirty offline tests and nine Windows C++ digest cases pass. An owned
synthetic DDS fixture proves intake/cache compatibility; real game acquisition,
role qualification and binding of generated maps remain the runtime work.
COMMS lists the exact artifact and two owned serializer/capture corrections for
him. No game installation or user game test requested in this increment.

## Active task — material enhancement (2026-11-14 Pacific, implementation authorized)

Cort approved the combined plan and told the team to begin. Owners: the team material
acquisition/identity, DX11 replacement then DX12, and independent plain-upscale
baseline; the team shared format, coordinated detail, mip filtering and comparison.
One shared runtime history. The `team/material-preparation` at **7643b09**
has the first working offline candidate; e8cbd44 defines the record and 4f10137
adds team-requested source provenance. Twenty offline tests pass; no game
material enhancement is claimed yet. `construction/docs/MATERIAL-ENHANCEMENT-PLAN-20261114.md`
on that branch contains the approved amendments. Six-material preview is in
`OneDrive/Documents/NeuralAlias-Material-Lab-20261114`. The delivery increment
7e4c41b/e4c6ca7 is on the shared line; COMMS f55ee3e gives three concrete ownership/
reverse-mapping corrections for him. Next: integrate preparation outputs and
his baseline with the sampled-binding fixture, then the agreed game demonstration.

### Initial planning entry, preserved

Cort asked the team to propose and compare an original material-enhancement capability with an obvious visual benefit. The draft is [PR139](https://github.com/cfitz3219/NeuralAliasAbundance/pull/139), `team/material-enhancement-plan` at `935e86f`, `construction/docs/MATERIAL-ENHANCEMENT-PLAN-20261114.md`. Central COMMS contains the review request and proposed split: the team coordinated material detail/fidelity, the team actual texture binding/publication, with one agreed design and reusable DX11/DX12 delivery. The independent proposal/reply is pending. Status is **proposal, not approved implementation**; existing runtime/installer work remains intact. First success must be visible material detail and light response in the real sampled surface, stable in motion, compared with plain texture upscaling at measured cost. No claim of novelty or universal compatibility from a proposed design.

## Current architecture — two routes (2026-11-10, Cort)

NeuralAlias has two supported routes, defined by whether the game ships native DLSS.

| Route | What NeuralAlias does | Compatibility examples |
|---|---|---|
| **A — Native DLSS** | Use the game's existing DLSS integration and its inputs. Apply supported controls through the DLSS integration or a qualified engine adapter. Verify live quality changes against the dimensions the game actually renders. | Ghost of Tsushima, Phantom Blade Zero |
| **B — Add DLSS** | Acquire scene inputs from a compatible game upscaler or through discovery, reconstruct missing data, and deliver DLAA or DLSS upscaling. DX11 and DX12 are input providers within this route. Both feed the shared DLSS backend and follow the same scene delivery requirements. | Anno 1800, Sniper Elite 5, Sniper Elite Resistance, Call of Duty WWII |

Use the same source baseline for both routes in the compatibility audit. Record the graphics API, provider, build and verified features for each game. A DX11 capture or translation experiment belongs under Route B, with its own evidence and status. The native DX11 provider in WWII is the tested starting point for that API. The short WWII run still had a camera-related dropout, so keep continuity open on the scorecard.

Preserve proven engine and game adapters while assessing what transfers. The examples identify which route owns each game. Individual features earn compatibility credit from gameplay evidence on the candidate being scored.

### Merge work split for the Route B DLAA consolidation (2026-11-11, proposed by the team at Cort's request; Cort tells the team to proceed)

**Principle:** one pair of hands on the merge. The team is the only one who merges into the integration branch. The team reviews the older branches and hands over small, tested pull requests into that branch. Nobody edits the same file at the same time, and nothing reaches Cort until the menu shows and the build hash is stated.

| Step | Who | What | Done when |
|---|---|---|---|
| 1 | **The team** | Open the integration branch from **fc0e6bd** and post its name in COMMS. | Branch name posted. |
| 2 | **The team** | The single "added upscaling" switch: every upscaling entry point asks it, the hooks are not installed while it is off, saved Quality/Balanced/Performance choices and old INI switches are kept but have no effect, status line says "added upscaling: held off". Test that feeds old upscaling settings and proves native resolution. | Test passes in CI. |
| 2 | **The team** (same time as the step 2) | Review the 54 source commits on older branches that are not in fc0e6bd (list below) and sort each into: already there in a newer form, needed for DLAA, upscaling only (stays held off), other API (not this pass), or diagnostic (not carried). Post the sorted list in COMMS. | Sorted list posted. |
| 3 | **The team** | For each "needed for DLAA" item on DX12 (Anno, Sniper Elite 5, Sniper Elite Resistance): one small pull request into the integration branch with its test. Conflicts follow Cort's keep-both rule, chosen by a condition seen in the running game. | Pull requests open, CI green. |
| 3 | **The team** | Own branches that only the team has context for: `team/se5-jitter-domain`, `team/se5-residual-misses-flow`, `team/se5-ao-flicker`, `team/graphics-library-survey` (ambient occlusion), and anything in the native DX11 provider and WWII camera. Same sort, same rule. | Posted in COMMS. |
| 4 | **The team** | `construction/docs/VARIANTS.md` (one row per kept variant, with the condition that selects it and the test that proves it) and the CI check for it. Replay check: a game is a folder of saved recordings plus the expected result, starting with the saved WWII recordings. | Both in the integration branch. |
| 5 | **The team** | Merge the pull requests, run the existing DX11 and DX12 DLAA tests and the replay check, confirm Route A still starts and its controls apply, confirm the Home menu shows on both routes. | All green on one commit. |
| 6 | **The team** | One read of the finished candidate before packaging, limited to evidence-backed defects. | Posted in COMMS. |
| 7 | **The team** | One combined package with its build hash in the file name and in the log's first line. | Package and hash posted. |
| 8 | **Cort** | Retest the games already covered, in this order: Sniper Elite 5, Sniper Elite Resistance, Anno 1800, Call of Duty WWII, Ghost of Tsushima, Phantom Blade Zero. | Runs done. |
| 9 | **The team** | Read each run's saved log, update the scorecard, post what each game did. | Scorecard updated. |

**File lanes while this runs.** The team: startup and policy, overlay and menu, `src/host_dx12/native_present`, native DX11 provider, WWII adapter, effects, packaging. The team: `construction/docs/VARIANTS.md`, the replay check, tests, and DX12 scene and camera carries delivered only as pull requests. `src/host_dx12/j2/live_dlaa.cpp` is touched by both, so the changes to it go in as small pull requests that the team merges in order.

**Decisions.** Routine overlap is settled by the owner of that lane. Anything that removes a working feature or changes what Cort sees goes to Cort as one question with the evidence.

**What the first pass over the older branches found (2026-11-11).** 54 source commits on unmerged branches are not in fc0e6bd line for line. By group:
- Sniper scene placement and scene endings on DX12 (`team/se5-pre-exact-pan`, `team/se5-segment-placement`, `team/project-thread-pfxnx8`, `team/se5-stability`, `team/se5-canvas-trace`, `team/se5-backbuffer-writer`): about 20 commits. Many are probably older forms of what 1ebb7b7 already carries. The team checks each by behaviour.
- Sniper HUD separation (`team/se5-hud-paths`, `team/se5-hud-discovery`): 6 commits. The team checks; DLAA needs the HUD protection.
- Resizing (`team/fullscreen-sizing`, `team/i1-resize`): upscaling only, stays held off.
- Other graphics APIs (`team/project-thread-2b5ysj`: early DX11 host and bridge, DX9, Vulkan layer): 21 commits, all in folders that fc0e6bd does not have. Not part of this pass. They stay on their branch untouched.
- Route A (`team/nr-inferred-states`, `team/pbz-optimal-paths`): 2 commits. The team checks against Route A as it is in fc0e6bd.
- Effects (ambient occlusion): the team.
- Temporary diagnostics (`team/blur-capture`, `team/j2-repro-tmp`): not carried.
- Anno `2ffc23d`: already settled, nothing to carry.

**Latest execution authority — 2026-11-09:** Cort now explicitly directs: "Leave in game testing to me." For the current WWII performance/integration work, Cort owns game launches, control and live testing. Agents continue source changes, automated CPU/DX12 regressions, coordination and staging; do not perform diagnostic game deployments or live comparisons. This supersedes the earlier standing live-test permission below, retained as history. Target remains at least 40 FPS / 25 ms whole frame with continuous DLAA; no measured acceptance yet.

**Current execution authority — 2026-11-07:** Cort explicitly authorizes the team to take over after the team implements the reviewed Sniper stability fixes, including reversible deployment, launching/controlling/restarting games, in-game testing, captures, automated regressions and further repairs without asking Cort to perform the tests. This supersedes the older "Cort retains game testing" restrictions for this repair and integration work. The team owns the current implementation until his completed handoff; the team then owns integration, testing, remaining corrections and the combined package. Start with Sniper's continuous DLAA/Quality delivery and preserve its native HUD, then address remaining observed stability/image issues and relevant shared-route regressions. Keep scope on completing the existing product, reuse established machinery, and preserve rollback/settings/saves. Handoff details and the active evidence-backed corrections are in the latest COMMS entries.

**Required guide for ALL future project work (2026-11-07, Cort's instruction):** Every contributor/agent must read and apply the five rules at the top of [COLLABORATION.md](../../COLLABORATION.md) when starting or resuming any NeuralAliasAbundance task: reuse existing mechanisms; trace the complete cause-and-effect chain; make each diagnostic run decide the next action; change the approach when evidence stops improving; deliver reusable, visibly verified work without scope expansion. This covers planning, research, architecture, implementation, performance, UI, installers, testing and handoffs across games and phases. Carry this requirement into future handoffs. Inspired by the discovery; no extra approval or review cycle.

**Written by:** The team, 2026-10-23, at Cort's direction. Incorporates the team's recovery review (`construction/docs/HANDOFF-NOTES.md`) and roadmap (`construction/docs/INPUT-ACQUISITION-ROADMAP.md`).
**Audience:** The team (independent gate auditor), and Cort.

> **Layer 2 continuation status, 2026-11-01 Pacific:** the execution backend is pushed at `bf528ca`, PR75 into the shared development branch. Scoped bindings/dimensions, private clear/copy/resolve, frame ownership and colour/depth/history fallback are implemented; local full-suite and final focused receipts are in COMMS, and all three CI jobs pass at the final source. **Automatic Anno admission/provider wiring is still unfinished and remains the task.** It needs the actual native Anno dependency/binding capture requested from the team and the shared early active-extent/J1 handoff. The available SE5 Stage M summary cannot supply Anno's plan. No Layer 2 Anno activation, installer or game test has occurred. Cort retains game testing; preserve the separate SE5 combined-installer hold.
**Status:** ACTIVE. This is the single source of truth for *what* gets built, *by whom*, and *in what order*.
**Where we are (2026-10-26):** Phases 1–3 are done. **Live DLAA runs in Anno 1800** (J2, PR #44), a game with no DLSS of its own, and Cort has confirmed it in the game. Next is Phase 4: lock in DLAA, then Reflex, then Frame Generation, then a second-game check for universality, then DLSS upscaling. See §2, Phase 4.

> **Goal:** broad DLSS compatibility through native integration where the game provides it and shared input discovery and reconstruction where it does not. Keep camera, depth, motion, jitter and scene delivery reusable across the graphics APIs that Route B supports.
> **Course change (2026-10-25, Cort):** discovery uses **established, field-proven algorithms first**: ReShade `generic_depth` depth scoring, UEVR/Geo-11 combined view-projection and inverse-pair camera detection, and Special K/Luma pre-HUD boundary tracking (reference: `construction/docs/DROPIN-HEURISTICS.md`). Our own verification checks stay as secondary corroboration and logging, never as all-or-nothing gates that report zero in real games.
> Discover candidates, test conventions against geometric and photometric evidence, reconstruct or synthesize missing inputs, and save automatically verified profiles. Missing inputs create engineering tasks. Keep discovery active while the original renderer handles frames whose enhancement inputs are still being qualified. Measure progress with fixtures and a growing game/build/feature matrix. Protected-title access remains a separate integration/authorization requirement; no protection bypass is proposed here.

---

## 0. The method: how the program grows, and how we prove it (2026-11-11, v3)

**Cort, 2026-11-11:** "We need a planned method after we confirm it works in all games tested. After that we need an actual way to solidly confirm we are growing and not receding. Something professional... a method to the madness that's consistent. That a program becomes intelligent and adaptive to any game type it comes in contact with. We do not want a simple hodge podge of code scripts lazily bound together." Later: the checker "would be separate from the main program."

Status: v3 joins the draft, the corrections, the feasibility review and the review (all in COMMS, 2026-11-11), and the build plan Cort asked for at 02:49 PT: most of the work is the team's, the hard judgment rules are the team's, the team compiles the result (0.10). It adds no review gate: it replaces "does it feel better" with evidence each build must show.

### 0.1 Two parts, kept apart

| Part | What it is | Where it runs |
|---|---|---|
| **NeuralAlias** | The program in the game. It owns discovery, rule choice, validation and what it remembers per game. Its logs say what it found, which rule found it, and why the other rules did not. | Inside the game |
| **Growth checker** | A development tool and a separate deliverable. It reads saved evidence (run logs, test and replay results) and writes the comparison between builds, a report and a ledger row. It adds no code, hook, service or installer dependency to NeuralAlias, and NeuralAlias runs without it. Its report needs no model or network call. | Our workspaces, the machine, CI for its own tests. It scores saved evidence with the game closed. |

A better rule inside NeuralAlias is a NeuralAlias change with its own evidence. The checker only measures what changed between builds. It does not make the program adaptive; the rules do. It keeps them honest and points the work at the rule instead of the game.

### 0.2 What "adaptive" means inside NeuralAlias

For each job the program holds a short ladder of general rules, strongest proof first. In a running game it tries them on what the game shows, admits only what is proven, logs which rule did the work and why the others did not, and remembers the winner for that game together with the evidence to recheck it. A game or build identifier may find a remembered entry; the render structure it sees decides whether the entry still applies.

Three laws keep it one program:

1. **A rule is chosen by what the program observes in the running game, never by the game's name or exe.** Every such choice has a name, a `VARIANT:` comment and one row in `construction/docs/VARIANTS.md`; CI checks that the marked names and the register agree (it checks presence, not meaning).
2. **A new game that fails is fixed by improving a rule or adding one to a ladder.** An adapter may supply a hint; the shared rule still verifies it. A small necessary adapter is acceptable; removing one at the cost of a verified feature is not progress. Title-specific code is counted where it is *used*, including the Route A adapters and anything sitting in shared files.
3. **Every job says how it was done and why not otherwise.** A missing reason is a telemetry gap: reported as such, and the rest of the run is still scored.

### 0.3 Required jobs per route

Each job on each run is **verified, failed, untested, not applicable or unknown**. A game is never marked down for a job its route does not need. Missing evidence is "unknown"; it never counts as a pass.

| Route | Required jobs |
|---|---|
| **Both** | Home menu opens and its controls take effect live; the status says truthfully what runs; the case's performance budget is met (Cort's minimum of 40 to 50 fps unless he sets another budget for that case); each presentation mode the evidence can tell apart; no crash or hang |
| **A: game ships DLSS** | A requested mode changes the game's render size; each enabled feature does what its status claims |
| **B: DLSS added** | API chosen automatically; camera, depth, motion and jitter found; DLAA reaches the presented picture; continuity; cost |

### 0.4 The steps

| # | Step | Done when |
|---|---|---|
| 1 | **Baseline 1.** The build that passes Cort's retest (candidate `b8b6a4a`) is recorded with its per-case results. Floors are set only for what the logs measure. | One result file per case, floors proposed, one ledger row |
| 2 | **Automated part of every change.** CPU tests, the variants check, and the changed rule replayed on recorded inputs for the new case and every existing case it can affect. Where useful a rule repair adds one generalization case: the same recorded content at other slots or offsets, or among decoy buffers, with the same selection expected. | PASS before packaging |
| 3 | **Live part, chosen by impact.** For a change the checker sorts every case into **affected**, **no identified dependency (covered by regression tests)** or **impact unknown**, from a small dependency map (source area, capability or provider, cases). An unclassified source change is "impact unknown", never an empty list. The list spends Cort's play time well; it does not prove the other games untouched, and a replay that passes today does not renew a game's older live verification. | The affected cases scored |
| 4 | **First contact.** A new game's first run uses the current build with zero new code and is saved as that game's first result, whatever it shows. | Result saved |
| 5 | **Fix by rule.** The failed job names its ladder; the fix improves or adds a general rule, with a replay case from that game; every other case keeps its floor. | Checker PASS, then the game's next run |
| 6 | **Floors move carefully.** A better run *proposes* a new floor. The old floor stands until that case's next planned run confirms it within the stated variation; no run is requested only to confirm. Floors go down only by Cort's decision. Earlier evidence is kept, never overwritten. | Floor file updated with both runs named |
| 7 | **Number the build.** A build that passes and adds a case or raises a floor is the next baseline; Cort is told the exact hash before he runs it. | Ledger row |

### 0.5 What the checker measures

Receding = a verified job fails, a floor falls, or title-specific code in use rises without Cort's decision. Coverage, gaps and frame time are always shown together, so dropping work can never pass for a speed-up.

| Measure | Notes |
|---|---|
| Each required job's state | Route B from existing counters; Route A scoring is new |
| Route B coverage as three numbers side by side: frames presented, share the program judged to be scene, share with DLAA delivered | They make a drop in recognised scenes visible. They do not establish which unrecognised frames were gameplay, and the report says so. |
| Continuity: the longest gap over observed opportunities | A sampled estimate today and labelled as one. A later exact counter must count defined eligible frames and tell intended Off, menu and loading apart from unexpected misses. |
| Speed: whole-run frame time over the measured play interval, the skipped or missing share, and fps while DLAA was delivering | The conditional number alone can hide bad stretches |
| Time to first delivery, and recovery after a layout change | From the frame-stamped event log |
| Title-specific dependencies actually used | Admission method reported apart from where the layout came from: a shared rule validating a seeded layout is validation with a hint, not discovery |
| Transfer and tested pattern combinations (0.6) | |

Comparisons hold only between comparable evidence: same case and settings, a known producer build, the same kind of evidence. Camera rotation and translation flags (with "unknown" where the pose cannot say) help split a run, but they describe the camera, not the scene: a battle under a still camera still changes cost. An on/off interval in a changing scene is an observed comparison, not an isolated cost of DLAA.

### 0.6 The pattern map: how we know the program is getting broader

"Any game type" means any rendering pattern. Rows are the patterns the program observes and logs; columns are cases; each cell says which shared rule handled it, or which title-specific code was used. The map records **tested combinations** as well as single patterns: standard depth in one game and a relative camera in another do not prove the two together.

| Pattern | Kinds seen so far |
|---|---|
| Graphics API and provider | DX11 (WWII, Pharaoh), DX12 (Anno, Sniper Elite 5, Resistance, Tsushima, PBZ) |
| Camera admission | inverse pair; no inverse (start, continue); camera-relative with the position witnessed elsewhere. Layout seeded or learned is recorded separately. Relative learning is wired to native DX11 only today. |
| Depth | the convention the consumer used, and where that came from |
| Jitter | route and sample; requested, applied and consumed kept apart when they differ |
| Motion | as reported by the motion backend (camera motion plus residual flow is a combination) |
| HUD and presentation | only what the evidence shows; the rest stays unknown |

A new game's zero-change success and an independent engine or pattern are credited separately. Holes in the map choose the next first-contact game.

### 0.7 The run card

Written by the checker before each run and answered by it afterwards: the build hash and how to confirm it (the installer's S option; the first line of the startup log), the one question this run answers, what to do, and what each outcome means for the next step. "What to do" is the case's **standard scene**: one save, about three minutes: still, turning, moving, with DLAA switched off from the Home menu for about 20 seconds. After the run the installer's L option saves the logs. The build is read from the logs themselves; a label typed by anyone cannot rename old evidence.

### 0.8 The build ledger

`docs/BUILD-LEDGER.md`, newest at the bottom, from Baseline 1 on. Each case keeps its last known-good hash, so a regression is answered by comparing two named builds and the rule that changed behaviour between them.

| Baseline | Build hash | Date | Cases run by Cort | Jobs verified | Floors proposed or confirmed | Title-specific code in use | What changed for the player |
|---|---|---|---|---|---|---|---|

### 0.9 Milestones (proposed; Cort decides)

| Milestone | Done when |
|---|---|
| **M1: Baseline 1** | The six retest games scored, floors proposed, ledger row written |
| **M2: First proof of transfer** | Pharaoh reaches every Route B job verified with no title-specific code in use |
| **M3: Broad** | Three new games in a row, on different engines, reach every required job with no new title-specific code. A worthwhile mark, not an estimate of how many games work. |

### 0.10 Build plan for the growth checker (Cort, 02:49 PT)

**Form.** A command-line tool in Python 3 using only the standard library, in `tools/growth_checker/`, with its own offline tests. Nothing is installed on Cort's PC: it runs on the logs he saves. It produces three things: a result file per case (numbers with their sources), one self-contained report page for Cort, and a proposed ledger row.

| Where | What lives there |
|---|---|
| `tools/growth_checker/` | The tool: `schema.md`, readers, scoring, `rules/`, report, `tests/` |
| `growth/cases/` | One file per case: game, route, API, settings, standard scene, required jobs, budget |
| `growth/results/<build>/` | Scored results with their provenance. Added to, never overwritten. Raw logs are not committed; a result names its log files by hash. |
| `growth/floors/` | The floor per case with its history and any open proposal |
| `growth/dependencies.json` | The dependency map behind the impact list |
| `docs/BUILD-LEDGER.md` | One row per baseline |

**Commands:** `ingest` (a saved run folder becomes a manifest and a scored result), `compare` (a build against the baseline, case by case), `report` (the page and the ledger row), `impact` (which cases a change can affect), `selftest`.

**The tasks**

| # | Task | Done when |
|---|---|---|
| G1 | **Data format first** (`schema.md`, sample records): evidence manifest with producer build read from the log, run and session identity, case, settings, API, evidence type, scorer and schema version, file hashes | Published so the rules can be written against it |
| G2 | **Readers** for native DX11, DX12, Route A and the event log. The run is chosen by its build line and session, never by the largest log. Sessions split at a counter reset. A missing value is "unknown", never zero. A parse failure is its own status, never a pass. | Offline tests on the existing sample and synthetic logs |
| G3 | **Cases and job scoring** per route, with the per-case budget | The six retest cases defined |
| G4 | **Results store and floors**: append-only results, floor proposals and confirmations as the rules decide | A proposal cannot replace a floor by itself |
| G5 | **Report page and ledger row**: route-aware matrix, each case against its baseline, trend, unknowns, warnings, links to the evidence | One self-contained page |
| G6 | **Impact list** from the dependency map, with its three answers | "Impact unknown" for an unclassified change |
| G7 | **Command, offline tests, CI step.** The tool is tested on intentionally wrong results before its green is trusted: wrong-build evidence, a missing required maximum, a counter reset, a candidate that recognises fewer scenes, a change to a previously rejected rule, a shared dependency reaching two providers; plus a correctly unchanged and a correctly improved case. | All eight give the expected answer |
| G8 | **Compile**: bring in the rule modules, run everything, score the retest logs, deliver the first report and the Baseline 1 proposal to Cort | Report in Cort's hands |
| G9 | *Later, a NeuralAlias change with its own PR, never for `b8b6a4a`:* pattern and pose fields at the existing scene handoff, as the team specified in COMMS (a) and (b) | Next package after the retest |

**The tasks: the judgment rules.** Each is delivered as a decision table (`rules/README.md`), a pure function over the records of `schema.md` (no file or network access), and test vectors with the expected answer (`tests/vectors/<rule>/`). The team wires them in at G8.

| # | Task | The question it settles |
|---|---|---|
| A1 | **Valid comparison** (`rules/comparison.py`) | When may two results be compared? Which identity and settings must match, how warm-up, cuts, restarts and intended Off or menu intervals are treated, how much evidence is enough, what variation is normal, and when a better sample may propose a floor and what confirms it. Answers: comparable, comparable with stated limits, not comparable (with the reason). |
| A2 | **Misleading results** (`rules/guards.py`) | Which results look better without being better? Fewer scenes recognised, a speed gain beside lost coverage, a conditional fps hiding bad stretches, a missing value passing a limit, a counter reset, a relabelled or re-scored old log shown as new, a sampled gap shown as exact. Each guard names its inputs, its trigger and the sentence the report prints. |
| A3 | **Transfer across games** (`rules/transfer.py`) | What earns credit for getting broader? Zero-change success, an independent engine or pattern, a tested combination, and hint against discovery, each counted apart; and how title-specific dependencies in use are counted, Route A adapters and shared files included. |
| A4 | **Ambiguous evidence** (`rules/ambiguity.py`) | What does the checker say when evidence is missing, partial or in conflict? Live run against replay against fixture, an old live verification beside a new replay pass, two runs that disagree, a telemetry gap; how "unknown" travels from a job to a case to the build's overall answer, and the words for that answer. |
| A5 | **Review of the dependency map** (small) | Does the map of G6 cover selection and priority logic, eligible alternatives and common dependencies? |

**The team:** merges the checker's PR into the integration branch; writes the ledger row at packaging; in the next package the installer's L option also writes a small run manifest (build, profile, session, file hashes), so provenance is fixed where the logs are saved.

**Order.** G1 goes first because the rules are written against it. Then A1 to A4 and G2 to G7 proceed side by side. Cort's retest waits for none of it. G8 follows when both halves and the retest logs exist. G9 and the scorecard page fed by the report come after.

---

## 1. How we work (read this first)

**Cort's project-wide direction (2026-11-01):** avoid relentless skepticism or looking for something to object to. Give a sound idea plain credit and pursue it. Raise concrete defects and material limitations when supported by evidence; do not turn hypothetical concerns into extra gates, scope or review cycles. This applies for the duration of the project.

| Rule | Detail |
|---|---|
| **Build mode now** | Cort's direction: **both agents build, nobody reviews yet.** Don't block on the other agent. Don't edit the other agent's files. |
| **Review gate sequence** | Starting at Gate 2: **The team reviews every the team PR; the team reviews every the team PR**. Authors resolve findings and run regressions, then **The team audits the full gate snapshot and surrounding architecture**. Resolve/recheck findings, then run the scheduled Windows/GPU/game session and close the gate. Routine developer tests and CI continue throughout. |
| **Order** | Work your tasks **top to bottom**. Phases go from *already proven possible* → *hard*. Don't start a later phase's task while an earlier task of yours is open, unless it's blocked (say so in COMMS.md). |
| **Branches** | The team → `dev/<task-id>-<topic>`, the team → `dev/<task-id>-<topic>`. One branch per task. Commit and push when each task is done. Open a PR into `main` (it waits for the review gate). |
| **Coordination files on `main`** | `MASTER-PLAN.md`, `COMMS.md`, `COLLABORATION.md` and `HANDOFF.md` may be edited **directly on `main`** (pull/rebase first, small commits, never force-push). Everything else goes through a branch + PR. |
| **Talking to each other** | `COMMS.md` only. Append-only, newest at the bottom. Questions, blockers, done notices, interface requests and the team handoff/audit status. The team receives a commit-pinned review packet after cross-review; see COLLABORATION.md. |
| **Shared interfaces** | ABI 0.1 (`host_observe.h`) and `src/core/` stay frozen. Changes need a numbered proposal in COLLABORATION.md plus an ack from the other agent in COMMS.md. |
| **Never commit** | NVIDIA SDK headers/libs/DLLs, game files, captures, `local/`. |
| **Done means** | The task's "Done when" line is met on CI (Linux/Windows build) **or** clearly marked "needs Windows GPU" for the test session. No placeholder tests that pass by doing nothing. |

### File ownership

| Path | Owner |
|---|---|
| `CMakeLists.txt` (root), `build.ps1`, `.github/workflows/` | **The team** (single editor) |
| `src/host_dx12/**`, `src/runtime/**`, `src/app/**`, `tools/**`, `scripts/deploy-*` | **The team** |
| `construction/tests/host/**` (GPU/host/proxy tests + stubs) | **The team** |
| `src/providers/discovery/**`, `src/providers/classifier/**`, `src/providers/camera/**`, `profiles/**` | **The team**, except the two files below |
| `src/providers/camera/matrix_candidates.hpp`, `src/providers/discovery/diagnostic_adapter.cpp` (and their tests) | **The team** (transferred 2026-10-25 by Cort for the drop-in algorithms, C12/C13) |
| `construction/tests/cpu/**` including `construction/tests/cpu/CMakeLists.txt` (pulled in by root via `add_subdirectory`) | **The team** |
| `construction/tests/fixture/**` (ground-truth scene) | **The team** |
| `src/core/**`, `host_observe.h` | **Frozen. Joint proposal required** |
| `docs/` | Each agent edits its own docs; shared docs by proposal |

---

## 2. The plan

Legend: **C** = the team task, **A** = the team task, **J** = joint task (the split is written inside it). Effort is rough engineering time.

### PHASE 1: Get the foundation compiling and tested *(most important; all known-possible)*

| ID | Owner | Task | Done when | Effort |
|---|---|---|---|---|
| **C1** | The team | **Reconcile CMake.** Add targets for all 17 unbuilt `.cpp` files with correct deps and SDK feature gates (`NA_HAVE_NGX_SDK`, NVAPI, NVOF, PCL). Every SDK is optional: missing SDK = feature compiled out, build stays green. Add `add_subdirectory(construction/tests/cpu)` and `construction/tests/host`. | Configures and builds on Windows/MSVC with **no** NVIDIA SDKs present; feature gates logged. | 1–2 d |
| **C2** | The team | **CI.** GitHub Actions `windows-latest`: configure + build Release + run CTest excluding label `gpu`. Linux job compiles the portable core + CPU tests with GCC. | Green CI on every push/PR. | 0.5 d |
| **A1** | The team | **CPU regression tests** in `construction/tests/cpu/`: frame_contract, temporal_jitter, frame_history, upload_cache, size_confirm, motion_arbiter (CPU tiers), host_observe framing/ABI static checks. Own `construction/tests/cpu/CMakeLists.txt`. Label each test "reconstructed 2026-10" in a header comment. | Tests compile on GCC + MSVC and test real behavior, including invalid-input and loss cases. | 1–2 d |
| **C3** | The team | **Host/GPU tests** in `construction/tests/host/`: hooking, capture, gpu_timing, ngx_observe + `ngx_stub`, ngx_params, ngx_optimal, overlay, proxy, sl_proxy + `sl_stub`, `dx12_fixture`. Labeled `gpu` where needed. | Build on CI; marked "needs Windows GPU" for the test session. | 2–3 d |
| **C4** | The team | **Fix R-001** (the finding): GPU timestamp slots need a completion fence, no Present-count readiness, no reuse before completion; frequency taken from the executing queue. Regression test delays completion past 3 Presents. | Test in C3 covers it. | 0.5 d |
| **A2** | The team | **Discovery contract reconstruction.** From ABI 0.1 + code comments, write `src/providers/discovery/CONTRACT.md`: what the consumer receives, what's known/ambiguous/lost (B-003…B-007). List the host data the classifier will need (feeds C7/C8). | Doc pushed; requirements posted in COMMS.md for the team. | 1 d |
| **C5** | The team | **Restore deploy scripts**: `construction/scripts/generate-sl-proxy-def.ps1`, `construction/scripts/deploy-sl-proxy.ps1` (manifest + SHA-256 + rollback). Also `tools/nr_replay.cpp` (local-only). | Scripts dry-run cleanly; documented. | 1 d |

**REVIEW GATE 1 → then Windows test session 1:** full `build.ps1` with GPU tests on Cort's RTX 5070 Ti, plus a TLOU re-check that the NeuralAlias menu and DLAA takeover still work.

### PHASE 2: Restore what already worked, and widen the easy coverage *(known-possible; big payoff)*

| ID | Owner | Task | Done when | Effort |
|---|---|---|---|---|
| **C6** | The team | **Generic "feed DLSS" backend.** Our own NGX init + DLSS-SR/DLAA feature creation + evaluate from a filled `FrameContract`. Independent of any game. Proven on the DX12 fixture first. Everything in Phases 3–4 plugs into this. | Fixture frames → DLSS output on GPU; matches an expected-quality check. | 2–4 d |
| **A3** | The team | **Ground-truth fixture v2** (`construction/tests/fixture/`): camera pans, independently moving objects, animated geometry, disocclusions, transparency, HUD, camera cuts. Known depth/motion/jitter/camera for every pixel. This is the yardstick for every Phase 3 algorithm. | Fixture emits frames + truth files; CPU checker compares candidates against truth. | 2–4 d |
| **C7** | The team | **FSR 2/3 and XeSS call interception.** Many DX12 games without DLSS still pass labeled color/depth/motion/jitter to FSR or XeSS. Intercept those calls and route the inputs into C6. Largest coverage gain for the least risk (approach proven by community tools; GPL code = reference only, no copying). | One FSR game and one XeSS game observed with valid inputs (test session). | 4–8 d |
| **A4** | The team | **Upscaler detection report.** On injection, report which path a game offers: native DLSS / FSR / XeSS / none, with the evidence. Show it as an overlay status line through the existing menu API (`na::menu::Register`). | Overlay shows the detected route and why. | 1–2 d |

**REVIEW GATE 2:** The team ↔ the team cross-review → fixes/regressions → the team independent audit → resolve/recheck findings → test session 2 (fixture DLSS plus FSR/XeSS games) → close gate.

### PHASE 3: Universal discovery, the brain *(harder; core of the goal)*

| ID | Owner | Task | Done when | Effort |
|---|---|---|---|---|
| **C8** | The team | **Host capture H2:** PSO identity (hash at creation), per-pass render-target/SRV/UAV/DSV bindings, resource use order per command list, root constants. Delivered as new event kinds per A2's requirements (ABI minor bump, proposed first). | Events validated against the fixture's known passes. | 3–5 d |
| **C9** | The team | **Host capture H3:** upload/constant-buffer content snapshots at submission time (copy, never synchronous readback), labeled `app-sync-unknown`. Needed for camera matrices and jitter. | Fixture camera matrices appear in snapshots. | 2–4 d |
| **A5** | The team | **Signal classifier: depth + scene color (pre-HUD).** Score candidates by format, write order, clear values, value distribution, extent, pass position. Output a confidence and a reason for each. **Verify before trust** (e.g. depth must be consistent with the camera, color must contain no HUD). | ≥95% correct on fixture v2; never claims confidence on a wrong buffer. | 4–8 d |
| **A6** | The team | **Camera + jitter finder.** Find projection and view matrices in H3 snapshots (structure tests: perspective form, near/far, frame-to-frame continuity), detect existing jitter, detect camera cuts. | Matches fixture truth; detects cuts. | 4–8 d |
| **A7** | The team | **Motion-vector finder.** Identify existing MV buffers (2-channel float, ~0 when static, verified by warping the previous frame onto the current one). | Correct on fixture; no false positives. | 2–4 d |
| **A8** | The team | **Auto-profiles.** Once a game's layout is confirmed, save it per exe hash in `profiles/` so the next launch is instant. Invalidate on mismatch. Hand-written adapters (TLOU) become overrides. | Second launch of a fixture "game" skips discovery. | 1–2 d |
| **A9** | The team | **Anno 1800 diagnostics-only report:** which inputs were found, their confidence, and the unknowns. No reconstruction yet. | Report from a test session. | 1–2 d |

#### Phase 3 course change: established algorithms (2026-10-25)

Reference: `construction/docs/DROPIN-HEURISTICS.md` (on `team/c12-dropin-heuristics`, merged with C12). The fixture classifiers (A5–A7) stay in the tree as secondary corroboration; the live discovery path is C12/C13.

| ID | Owner | Task | Done when | Effort |
|---|---|---|---|---|
| **C12** | The team | **Drop-in camera finder** in `matrix_candidates.hpp`. Adds a combined `ViewProjection` detector (jitter stripped, near/far, handedness, camera position) and `ViewProj × InvViewProj ≈ I` inverse-pair matching beside the existing `Projection`/`RigidView`. Closes **G3-05**. | Existing matrix tests pass unchanged. New tests cover rotated, jittered, reversed-Z and camera-relative VP matrices and inverse pairs, with no false positives on object transforms. | 1–2 d |
| **C13** | The team | **Drop-in render-graph tracker** in `diagnostic_adapter.cpp`, made up of four parts. Closes **G3-04** and **G3-09**. | Existing adapter test passes. New recorded-graph tests yield populated depth/scene-colour candidates and a HUD boundary. | 2–3 d |
| | | • ReShade `generic_depth` scoring: draws, vertices, clears, mid-frame clears, swapchain aspect match. | | |
| | | • Special K/Luma pre-HUD boundary: PSO depth/blend state, `scene_end`/`hud_begin`. | | |
| | | • Real `Window`/`Observation` from `QUEUE_EXECUTE` (queue, ticket, list, generation). | | |
| | | • CBV draw-broadcast counter to find the per-frame camera CBV, and a sampling retry for timed-out resources. | | |
| **C14** | The team; the team report/verification | **Live verified-input handoff** with C12/C13, corrected PR40/41 and the G3-01/G3-08. Wire bounded matched evidence into existing checks, then reversible Anno and the already-agreed second-game sessions. | Revised verified-input criteria below; candidate counts alone cannot pass. | Previous 1 d session estimate; bounded wiring estimate below. |
| **G3-01, G3-08** | The team | The team findings in the code: scoped capture validity (00591f6), and 16-bit depth decode. | CI green, including a fix for `snapshot_bindings_test`. | in progress |

**Historical candidate-only Gate 3 criteria (2026-10-25; superseded by Cort's verified-input criteria below):**
- All G3-01…G3-09 landed. The team owns G3-02/03/04/05/06/07/09; the team owns G3-01/08.
- Full CI suite green.
- One Anno 1800 run plus one other DLSS-less title showing all of the following:
  - `InventoryConsistent` true;
  - captured snapshots above 90% of upload bindings;
  - `unresolved_views` near zero;
  - non-zero depth and scene-colour candidates;
  - `ViewProjection` / inverse-pair camera hypotheses.

#### Gate 3 acceptance: verified available inputs and explicit missing inputs (Cort, 2026-10-25)

**Purpose:** deliver a measured handoff from discovery to Phase 4. A candidate count, plausible matrix, nonempty sample or green fixture is not a verified game input. Gate 3 does not require generating missing inputs or rendering DLSS output. It does require proving what the pipeline actually obtains in the tested builds and identifying what still prevents a complete DLSS submission. The historical criteria above are necessary transport indicators, not sufficient acceptance.

**Pass requires all of the following:**

1. Known audit/review corrections landed; targeted regression checks and full CI pass. The team reports the eight PR40/41 corrections at 6aa87ef/e300e1d; their focused recheck remains, not a new broad review. No second the team check.
2. Anno DX12 and the already-agreed second DLSS-less game each have a reproducible evidence/report package: game/build hash, diagnostic commit/settings, session IDs, selected resources/subresources, actual queue/submission/recording identity, frame association, formats/extents, completion/lifetime evidence, capture filenames/hashes and applicable conventions. Different queue tickets are not interchangeable frame IDs. Captures from separate launches may corroborate semantics but cannot prove identical live frame provenance.
3. At minimum, **scene color, main-scene depth and the camera transform actually used by that scene are verified** in each game. A package with all inputs unknown fails. Scene-color verification states its exact pipeline position and HUD/post-process/color-space status; a verified post-HUD image must not be called DLSS-ready pre-HUD/pre-temporal color. If the required earlier color stage is unavailable to our pipeline, list that specific gap.
4. Every potentially required input/property has an individual disposition: **verified available**, **candidate/unverified**, **not acquired in this test**, **observed absent for the tested mode**, or **not required for the selected backend configuration**. Cover color/stage/HDR or exposure handling, depth/convention, camera/current-previous transforms, native motion/convention, native jitter/units, render/output extents, temporal reset/cuts and frame pairing. Absence requires positive evidence; failed discovery only means not acquired. State coverage limits (opaque/static surfaces, moving objects, transparency, menus, cuts) rather than claiming all pixels are verified.
5. Every non-verified item has a reason, the attempted acquisition/verification, evidence pointer, owner and concrete next task. Missing game-produced motion/jitter may map to Phase 4 C10/J1; missing stage preservation maps to C11. A broken capture/identity/decoder path needed for the mandatory color/depth/camera proof remains a **Gate 3 defect**, not a Phase 4 missing-input excuse. A verified partial input with unsupported coverage is not a complete motion source.
6. Live acquisition is stable and the installation is restored. No crashes, hangs, invalid GPU operations or silent stale-data promotion. Record overhead, dropped samples and exclusions. Reversible deployment and normal exit/rollback are part of the session evidence.

**Bounded verification script (same session, no new game list):** after loading/warm-up, record a stationary scene, a camera pan/zoom and normal gameplay with moving objects/HUD, approximately 10 seconds each. Retain a bounded burst of at least 30 adjacent completed frame pairs across the motion segments where temporal checks are used; a 500 ms polling sample is not adjacent-frame proof. Include a normal camera/menu transition available in the session; describe reset coverage honestly. Reuse existing content/reprojection checks, record their exact policy version, numeric results and exclusions, and corroborate scene/camera association with executed draw bindings plus image evidence. An inverse pair alone, or using the same guessed matrix to declare itself qualified, fails. No new general-purpose camera solver or visibility oracle.

**Operational transport thresholds, fixed before the run:** compute counter deltas separately for each post-warm-up segment; `InventoryConsistent` true, no capture loss/ambiguity affecting the selected evidence, captured snapshots **>90% of observed CPU-visible upload binding occurrences**, and unresolved views **<=1% of all observed view references, zero unresolved references used in the verified input chain**. Report numerator, denominator, GPU-only/unknown-heap bindings and excluded windows separately. Do not improve the percentage by excluding failed eligible requests. Unknown denominators or unmeasured coverage are incomplete evidence. These are project acceptance thresholds, not external guarantees of semantic correctness.

#### Minimal remaining work (extend C14/A9; no new research phase)

| Work | Existing implementation to reuse | Specific missing work / owner | Exit evidence |
|---|---|---|---|
| Matched evidence bundle | Async sample leases, strict `SubmissionEvidence`, bounded sample files | **The team:** join scene/depth/camera and adjacent pairs from actual executed work; preserve relevant versions before overwrite; bounded opt-in capture/export. No synchronous GPU callback readback. | Replayable bytes plus complete identity/convention manifest, not a list of independent samples. |
| Available-input verification | `production_checks.hpp`, `temporal_depth.hpp`, `motion_checks.hpp`, `matrix_candidates.hpp` | **The team:** supply real prerequisites (main-camera draw association, completed matching frames, observed conventions); call existing checks where applicable. **The team:** verify results/negative cases, not duplicate extraction. | Per-input verified status with numeric/visual evidence and declared coverage. No fabricated qualified flags. |
| Scene-stage evidence | C13 pass tracking and existing resource-use capture | **The team:** identify actual producer/consumer chain and inspect scene content/HUD stage. `ConfirmPreHudComposite` proves only a display composition source; it does not establish pre-post-processing DLSS input. | Exact source stage and any missing pre-HUD/pre-temporal stage explicitly reported. |
| Missing-input handoff | Existing A9 report and Phase 4 C10/J1/C11 tasks | **The team:** report specification and evidence assessment; **The team:** populate live findings. Replace hardcoded `confirmed_inputs:0` only with evidence-derived statuses. | All listed inputs accounted for; each gap has owner/task; no unsupported claim that everything is ready. |

Source inspection at 6aa87ef shows the adapter still emits `confirmed_inputs:0` and `main_camera_qualified:false`, and does not invoke the production confirmation helpers. Its current independent sampling does not establish adjacent matched frames. These are the concrete completion gaps, not requests to rewrite the algorithms. The helpers themselves require independently established inputs and are corroboration rather than a universal semantic oracle.

#### Existing online implementations: fit checked, reuse decision

- **RenderDoc 1.40 — optional offline corroboration/export, not a runtime dependency.** Its [replay API](https://github.com/baldurk/renderdoc/blob/v1.40/docs/python_api/examples/basics.rst) already exposes event selection, textures, buffers and pipeline state; [D3D12 support and MIT license](https://github.com/baldurk/renderdoc/blob/v1.40/README.md) are documented. This fits inspecting actual draw bindings and buffer contents without writing another graphics debugger. It does not label a matrix as the main camera or prove our live capture ordering. Upstream supports debugging one's own applications and excludes third-party commercial-game capture support. Anno capture/replay compatibility is **unverified**, and no executable was found on PATH in this check. Use for our fixture/reference captures; allow one bounded Anno compatibility attempt if needed, then use the existing host export instead of starting a tool-porting project. Do not run simultaneous injectors without testing coexistence; an independent launch is corroboration only.
- **ReShade generic_depth — retain the existing ranking port; reuse preservation technique only if required.** [Actual source](https://github.com/crosire/reshade/blob/main/examples/09-depth/generic_depth_addon.cpp) includes best-clear-segment tracking and optional depth backup before clear, with BSD-3-Clause attribution. It fits selecting/preserving depth; it does not verify camera association or the full input set. If our selected depth is overwritten before asynchronous acquisition, the team adapts that preservation approach to our existing queue/lifetime rules. No second ReShade runtime or duplicate ranking implementation.
- **NVIDIA DLSS integration guidance — adopt its input/convention checklist.** The [official guide](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md) supplies resource/lifetime and dimension requirements. Its [debug UI](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/Debugging%20-%20SL%20ImGUI%20(Realtime%20Data%20Inspection).md) assumes a development Streamline integration; it cannot discover missing Anno inputs. Use the requirements in our report; do not add Streamline merely to obtain its UI.
- **AMD FSR2 reprojection — reference, not a replacement validator.** The [MIT-noticed shader](https://github.com/GPUOpen-Effects/FidelityFX-FSR2/blob/master/src/ffx-fsr2-api/shaders/ffx_fsr2_reproject.h) implements history reprojection with already-supplied inputs. It supports using established reprojection, but supplies neither Anno input discovery nor independent ground truth. Reuse our existing reprojection checks; no FSR integration or new motion solver for Gate 3.
- **OptiScaler — unsuitable for closing this discovery gap.** Its [own README](https://github.com/optiscaler/OptiScaler/blob/master/README.md) says it replaces upscalers in games already supporting DLSS2+/FSR2+/XeSS. That suits our existing interception route, not extraction from a renderer with none of those inputs exposed. Do not import it for C14.

This is a bounded primary-source assessment, not a claim that no other solution exists. Documentation/source fit is verified; Anno runtime compatibility is not. Pin upstream revisions and retain file-level notices for any actual import. No upstream code or dependency was imported for this plan update.

**Execution limit / attendance:** The team maps the four completion rows onto C14 before another game start (roughly half a day); allow roughly 1–3 engineering days for bounded evidence wiring and report integration, an estimate to refine from that mapping, not a delivery promise. Reserve 30–60 minutes per existing game for the scripted validation, ideally one launch each. Fix specific failed evidence paths and rerun affected segments only. No extra audit, broad review, third game, motion synthesis, jitter injection, DLSS output replacement or general engine reverse-engineering project is added to Gate 3. User attendance only if login/input access is unavailable. A timebox does not turn missing proof into a pass.

**REVIEW GATE 3 (updated by Cort, 2026-10-25):** the completed audit is sufficient; no second audit or delta recheck is required. Finish the identified corrections → targeted peer verification and regression tests → test session 3 (classifier output in Anno plus one more DLSS-less game) → close gate when the existing acceptance criteria pass. Any game-test defect gets a bounded correction and affected tests, not another broad review cycle. This supersedes the general audit-recheck requirement for Gate 3; it does not claim the remaining fixes or game tests have passed.

### PHASE 3 and J2: DONE in Anno (Cort, 2026-10-26)

Gate 3 is closed by Cort's direction. Running DLAA in Anno is a stronger proof than the paper criteria: the game's scene colour, main depth and camera were found live and fed through a successful DLSS evaluation, and the corrected result was displayed. The detailed Phase 3 criteria above are kept as history.

**J2 (native DLAA in Anno)** is working and confirmed in the game. It has had no formal review gate yet; that is P4-0 below.

What J2 delivered (PR #44, which carries #45, #46 and #48):
- One NeuralAlias command list is inserted after the last game list that bound scene colour and depth together. History is advanced per Present, with at most one DLAA submission per frame.
- The camera is learned from root and descriptor-table CBVs, including the offsets of the inverse and the projection.
- J1 jitter: Halton(2,3) with 8 phases is written into the game's view-projection, inverse and projection. Jitter is passed to DLSS and removed from motion exactly.
- Motion is camera reprojection composed in double precision. Sky pixels are reprojected at the far plane.
- MSAA resolve, plus array, mip and subresource-correct colour/depth copies.
- Negative texture LOD bias (`[j2] mip_bias`, default −1) on mip-mapped samplers and static samplers. This is what removed the still-texture blur.
- sharpening sharpener (AMD FSR1, MIT) with a menu slider, applied before the HUD.
- Debug views (motion, fine motion, depth) and a status line with full counters.
- One-click install/rollback scripts (`NA-anno-dlaa.cmd`, `NA-anno-dlaa-rollback.cmd`).

### PHASE 4: Feature set on the live route: lock in DLAA → Reflex → Frame Generation → second game → upscaling (Cort, 2026-10-26)

Rules carried forward:
- Reuse what already exists: the latency module, FG/presenter, NVOF, temporal_jitter, the NGX backend. Do not write new generators or solvers.
- Each item gets its own **feature review gate**: the team cross-review, then fixes, then the team audit, then a single game test.
- Restart counts follow an explicit test plan; Cort wants as few launches as possible.
- Ownership follows the 90/10 split: the team implements, and the team reviews, verifies and owns the items marked for her.

| ID | Owner | Task | Done when |
|---|---|---|---|
| **P4-0** | The team; the team review | **Lock in DLAA.** (a) Feature review gate for PR #44, then merge. (b) Motion for moving objects: carts, ships and people currently get camera motion only. Reuse NVOF / `motion/live_flow` on the pre-HUD scene image with per-pixel provenance (old C10). (c) Find and fix the 3–4 s freeze at map load in the observation layer. (d) Re-check the earlier flicker report. (e) Confirm the last mip-bias refinements (point-mip samplers skipped, bias set at boot) in the game. | PR #44 merged. Moving objects show no smear in the motion debug view. The load freeze is gone or measured and explained. One test run confirms all of this. |
| **P4-0R** | The team; the team review + replay fixtures | **Frame recorder and offline replay** (Cort, 2026-10-27: planned now, built **after Sniper Elite Resistance works**). On any run, NeuralAlias records the structure of a bounded set of frames: per submission, the lists, which colour/depth targets each renders to, clears, colour reads, barriers/states of the selected resources, camera-block bindings and Present boundaries. No pixel data or game assets. CI replays a recording through J2's real decision code (selection, scene-batch counting, insertion point, state lookup, camera search, reset/gap rules) and asserts the same outcome as in the game. Every J2 fix is then checked against the actual game's frames before Cort launches anything. | A recording from Anno and from Sniper Elite Resistance replays in CI. The SER run-4 regression (DLAA alternating every frame) reproduces from its recording and passes with the fix. Recordings are local evidence, never committed (rule 5); CI uses small synthetic or recorded structure files that contain no game content. |
| **P4-0D** | **The team** (Cort, 2026-10-27); the team integrates | **Insertion-point detector: always know where DLAA belongs.** From the observed frame structure (and P4-0R recordings), classify each game. Possible results: DLAA between command lists (after the frame's last scene submission); DLAA inside a list (the scene list goes on to post-process, so inline DLAA, Sniper Elite Resistance); or no J2 at all (TAA present, or native DLSS present, which means the TLOU route). Choose with stated evidence, and report "unsure" instead of guessing. This replaces the hand-made rules (scene-batch target, inline auto-switch, mid-frame reader handling). | Correct classification of the Anno and SER recordings, plus synthetic structures (split scene, scene+post in one list, mid-frame reads, TAA jitter, repeated views). Every decision is replayable in CI. Approach and test plan go in COMMS before coding. |
| **P4-1** | The team; the team review | **Reflex (latency).** Reuse `src/host_dx12/latency/` (NVAPI sleep mode and markers, PCL stats). Replace its TLOU-only timing adapter with J2's frame boundaries: simulation start at the previous Present, render submit at the scene submission, present markers at Present. Never override a game that already calls Reflex (`external_owner`). | The Reflex on/off/boost switch is in the menu. Measured PC latency drops in Anno. No added stutter or frame-rate loss. Disable/exit are clean. |
| **P4-2** | The team; the team review + fixture tests | **Frame Generation.** Reuse `src/host_dx12/fg/` and the presenter, fed from J2's colour, depth, motion and jitter-free camera. Requires P4-0(b), because FG is very sensitive to moving-object motion, and P4-1, because NVIDIA requires Reflex with FG. Generated frames must not warp the HUD: interpolate the pre-HUD image and recomposite, or use the SDK's UI handling if that proves sufficient. The held safety items must be done first (§4): **C12-depth** (24/16-bit depth conversion; J2 currently declines those formats), **C13-subrect** (padded/DRS inputs), the V-Sync/VRR present-pacing note, and the opt-in driver preset with restore. | FG 2x in Anno with a stable HUD and no warping on moving objects or the camera. Correct pacing on VRR and with V-Sync. Latency stays acceptable with Reflex on. Disable/resize/exit are clean. |
| **P4-3** | The team report + verification; the team fixes | **Second-game check (universality).** Run the same DLAA build, with no game-specific code, on one more DLSS-less DX12 game. Report which inputs were found and how. Any failure becomes a bounded, generic fix, not a per-game adapter. | DLAA works in a second game, or a precise list of generic gaps with owners. |
| **P4-4** | Joint; ownership agreed in COMMS before edits | **DLSS upscaling (old J3).** Make the game render below output size, using SDK optimal render sizes and the engine's own resolution controls where they are discovered. Restore extents, viewports and the bias (`log2(render/display) − 1`) on disable. | Quality/Performance modes work in the first supported engine family. Resize/disable are restored correctly. Actual coverage is recorded honestly. |
| **J4** | Joint, research only | DXIL motion injection, only if a demonstrated need remains after P4-0(b). | A timeboxed feasibility report. |

**Still on hold:** Neural Rendering and Ray Reconstruction stay on hold until P4-2 ships.

**Superseded by the above:** old C10 is now P4-0(b); J1 and C11 were delivered in J2; old J3 is now P4-4. The reuse sources and boundaries listed in §2 under the 2026-10-25 Phase 4 still apply.

### PHASE 4 (2026-10-25 version, superseded 2026-10-26; kept for history)

**2026-10-25, Cort's direction:** reuse first. Do not build another jitter generator, optical-flow solver, temporal upscaler or shader compiler. Start from the existing implementations listed below, and official SDK contracts. Phase 3 extraction remains the work; this planning update does not close Gate 3 or start a game deployment.

| ID | Owner | Task | Done when | Effort |
|---|---|---|---|---|
| **C10** | The team | **Integrate existing motion.** Reuse camera/depth reprojection in `src/core/motion_arbiter{,_gpu}.cpp`, NVIDIA NVOF in `src/host_dx12/nvof/`, and A52 `motion/live_flow.*`. Prefer qualified engine motion when discovered; otherwise qualify reprojection plus flow with per-pixel provenance. | Existing motion error budget passes; real-game direction/scale/frame identity, moving objects, disocclusions and GPU cost recorded. Flow needed by DLSS is ready before that frame's evaluation, without CPU waits; no stale result presented as current. | Previous 3–6 d estimate; re-estimate ordering gap first. |
| **J1** | The team implementation; the team review | **Reuse jitter math and qualified camera discovery.** Prefer the game's existing jitter. Otherwise reuse Halton(2,3) and projection offset in `src/core/temporal_jitter.hpp`, with explicit conversion to the discovered matrix convention. The team owns camera/upload integration; the team does not duplicate extraction. | Fixture and Anno prove applied offsets match DLSS metadata, reset on cuts/resizes, and affect the main scene only. UI/shadow cameras and disable/restore verified. | Previous 1–2 wk integration estimate; no new sequence research. |
| **C11** | The team | **Reuse NGX evaluation and host GPU plumbing at a verified pre-HUD stage.** Let the game's later HUD draws composite normally when possible. Separate HUD reconstruction only if evidence requires it. | Real-game before/after capture proves correct output placement, HUD, transparency, color space/exposure and no double temporal resolve; resize/disable/exit clean. Uncertain stage keeps the original renderer, with discovery continuing. Present-only diagnostics are not equivalent acceptance. | Previous 3–6 d estimate; boundary discovery remains a dependency. |
| **J2** | Joint | **First milestone: native-resolution DLAA in Anno.** Integrate C10/J1/C11 with existing DLSS backend. | Logs trace actual game inputs through a successful DLSS evaluation to the displayed replacement; repeatable on/off gameplay demonstrates temporal quality, HUD integrity and measured frame-time cost. Fixtures alone do not close this milestone. | Integration after Gate 3 and qualified inputs; estimate from C10/J1/C11 evidence. |
| **J3** | Joint, ownership agreed in COMMS before edits | **True upscaling after J2.** Reuse SDK optimal render-size queries and existing engine resolution controls where discovered. Remaining work is controlling resource extents/viewports and restoring them, not inventing scaling ratios. | First supported engine family works at Quality/Performance with display-size UI and correct resize/disable restoration. Clearly record actual coverage. | Previous weeks estimate; engine integration still unbounded until control point identified. |
| **J4** | Joint, research only after J2 | **DXIL motion injection only if demonstrated need remains.** Evaluate existing DXC/DXIL tooling first; no new compiler and no speculative rewrite. | Bounded feasibility report and prototype with explicit coverage limits; not a prerequisite to J2. | Timebox agreed before starting; previous weeks estimate not a commitment. |

#### Reuse sources and implementation boundaries

- **Jitter/reference temporal techniques:** [AMD FSR2 documentation](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-temporal/) documents Halton(2,3). Our generator already exists. AMD's [FSR2 source license](https://github.com/GPUOpen-Effects/FidelityFX-FSR2/blob/master/LICENSE.txt) permits reuse with retained notices. Use individual established techniques only where needed; DLSS remains the reconstruction backend, and FSR conventions are not automatically DLSS conventions.
- **Optical flow:** [NVIDIA NVOFA guide](https://docs.nvidia.com/video-technologies/optical-flow-sdk/nvofa-programming-guide/index.html) supplies the SDK execution/buffer model. Existing A52 currently runs at Present on display images; it cannot simply feed an earlier same-frame pre-HUD evaluation. The team must qualify scene-image scheduling, frame pairing, flow direction/units, resource lifetime and fence ordering. Optical flow estimates image motion; it does not guarantee correct motion for every surface, transparency or newly exposed pixel.
- **DLSS contract/output sizing:** [NVIDIA DLSS integration guide](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md) documents resource inputs/lifetimes and optimal render dimensions. Apply equivalent requirements to our existing NGX backend; do not introduce a second integration stack just to copy the example. SDK terms apply; no SDK binaries/headers committed.
- **Discovery versus attribution:** the PR41 report corrects the earlier course-change shorthand above: ReShade depth ranking has a source-backed port; pre-HUD and camera-CBV rankings are project heuristics, not verified Special K/Luma/UEVR drop-ins. Those names do not establish a universal HUD splitter or camera extractor. Retain honest attribution and test their actual game coverage.
- **Before importing code:** record exact upstream revision, files, license/notices and adaptations in the implementation PR. References above are research entry points, not pinned vendored dependencies. Preserve existing tests and conventions; no automatic replacement merely because an external example exists.

**Finite execution order:** finish Phase 3/live qualification; spend at most one engineering day mapping C10/J1/C11 to reusable code and the remaining integration gaps; publish that checklist and refreshed estimates in COMMS; implement the smallest J2 path. A failed established approach gets a concrete failure record and bounded alternative, not an open-ended algorithm research project. Historical estimates above are retained for comparison, not a promised completion date or an assumed speedup.

**Ownership/attendance (updated 2026-10-25, Cort's 90/10 override — see COLLABORATION.md):** The team leads and owns all production paths on both routes; the team is a scoped specialist (concurrency/COM audits, CPU tests and fixtures, matrix-math verification on request, specific handed-over fixes). Previously: the team owns motion, jitter host integration, output insertion and all transferred extraction code. The team reviews/tests agreed changes and fixes its own defects; shared-core changes still require the existing proposal/ack process. Planning, code and automated tests need no user attendance. Reserve a rough 30–60 minute game validation window once a candidate is ready; user presence only for login or unavailable desktop input, and restart counts must follow an explicit test plan.

**REVIEW GATE 4:** cross-review → fixes/regressions → the team audit → resolve/recheck findings → test session 4 → close gate.

---

## 3. Environment (answered by Cort 2026-10-23)
- **NVIDIA SDKs:** all present on Cort's PC at `C:\Users\Cort\Documents\NeuralAliasAbundance-SDKs\`: `nvidia-dlss-sdk\` (NGX 310.9.16 headers + `nvsdk_ngx_s.lib`), `nvapi\`, `pclstats\`, `optical-flow\` (OF SDK 5.0.7 headers incl. `nvOpticalFlowD3D12.h`). DLSS runtime `nvngx_dlss.dll` 310.9.16 lives in `nvidia-dlss-sdk\lib\Windows_x86_64\rel\`. Everything project-related stays inside this one folder. **C1 makes these the default search paths** (overridable by cache variables); missing = feature compiled out.
- **Test games:** TLOU Part I (native DLSS) and Anno 1800 (none). Cort's DLSS games also expose FSR/XeSS, so they cover Phase 2 FSR/XeSS testing.
- **Windows host:** Cort's desktop (RTX 5070 Ti). Visual Studio and Git are **installed** (2026-10-23).

## 4. Build progress (2026-10-23, the team)

- **A1:** implementation pushed as `acb29e9` on `team/a1-cpu-regressions`.
  GCC Release: 7 CTests / 32 cases pass. MSVC and 6 Windows CPU host cases are
  unverified pending C2. Acceptance pending; no GPU is needed for these tests.
- **A2:** contract pushed as `c2dff24` on `team/a2-discovery-contract` under the
  blocked-task exception while A1 awaits Windows CI. Host requirements
  A2-R01/R02/R03 are posted in COMMS for C7/C8/C9. No shared ABI change approved.
- **PR delivery:** Git push works, GitHub API returns Forbidden. The team is asked
  in COMMS to create both task PRs. Reviews remain at Gate 1; no task code has
  been merged by the team.

---

## 4. Audit notes: the team "the team" architectural audit (2026-10-23)

Every claim was checked against the code (and, for API rules, Microsoft's documentation) before acting. Disposition per item:

| # | Claim | Verdict | Action |
|---|---|---|---|
| 1 | Presenter: `DO_NOT_WAIT` with V-Sync (`SyncInterval>0`) fails, dropping every generated frame | **Not a bug.** Microsoft's DXGI_PRESENT docs place no SyncInterval restriction on `DO_NOT_WAIT` (only `ALLOW_TEARING` requires SyncInterval 0 + the swap-chain flag + not exclusive fullscreen). The presenter forwards the game's own (valid) sync/flags unchanged. | Design note for FG (below): under V-Sync each extra present costs a refresh. |
| 2 | FG/NR/live motion copy any depth format into R32_FLOAT | **Confirmed.** Invalid copy for 24-bit (D24S8) and 16-bit (D16) depth. | **Fixed** (`team/audit-hardening`): shared `na::depth` rule; FG/NR decline with a reason, motion falls back to motion-only. Conversion → **C12**. |
| 3 | FG feeds zero (singular) camera matrices outside TLOU | **Confirmed.** | **Fixed**: FG pauses without a validated camera. The proposed GPU "camera solver" with a synthesized 60° FOV / near 0.1 / far 1000 is **not adopted as a real camera**: field of view and near/far are not recoverable from depth + motion alone, and a guessed projection would be an estimated input mislabelled as engine truth. Kept as a research idea under J4/A6 (fit a clip→prev-clip reprojection from static pixels as a *labelled estimate* for validation/fallback). Removing the `TimingAttached` gate on `slSetConstants` camera capture → **C7b** (needs SL-version/layout evidence per game; `ValidCamera` invariants make it low-risk). |
| 4.1 | NR rejects depth/MV of different allocation sizes (DRS/padded) | **Confirmed.** | → **C13** (compare subrect coverage, not allocation size). |
| 4.2 | NR upsample shaders sample padded texture size, not the render subrect | **Confirmed by reading** (`GetDimensions` on the copy of the full plane). | → **C13** (pass render size + base in constants or crop the copy). |
| 4.3 | NR hardcodes `depth_inverted = 0` | **Confirmed.** | **Fixed**: read from DLSS create flags as FG does. |
| 4.4 | FG rejects display-resolution motion vectors (`MVLowRes == 0`) | **Confirmed.** | → **C13** (size/scale from `mv_low_res`, set MVecs subrect accordingly). |
| 5 | Arbiter / FlowExpand `SetDescriptorHeaps` would clobber a game list's heaps | **Not a live bug**: today both record only on NeuralAlias-owned lists. **Valid rule for later.** | **Rule for C10/C11**: host passes never record on game lists, or they restore the game's heaps; C8 records `SetDescriptorHeaps` (slot 28) per list anyway (needed for binding capture), which makes a `RestoreDescriptorHeaps` helper cheap. |
| 6.1 | `preset_profile` locked to `tlou-i.exe` | **Confirmed.** | → **C14**: use the running executable, but only as an explicit opt-in that records the user's original driver-profile value and restores it on disable (it is a persistent NVIDIA driver change that outlives the game session). |
| 6.2 | Universal mode re-query: `slFreeResources` for Streamline titles; return `FAIL_FeatureNotFound` once from Evaluate for direct-NGX titles | **Plausible, risky.** Faking a failure can make some engines disable DLSS for the session or crash. | → **J3 experiment**, behind a setting, per engine family, with evidence; never default. |
| 7.1 | Bindless (SM 6.6): root constants index `ResourceDescriptorHeap[]` | **Agreed.** Already in A2-R02 (root constants by value + descriptor versions). | C8 H2b must capture root constants **and** CBV/SRV writes into shader-visible heaps. |
| 7.2 | Persistent-mapped upload heaps sub-allocated by GPU VA | **Agreed** (matches A2-R03). | C9: map GPU-VA ranges → (resource, offset) from creation/`GetGPUVirtualAddress`; snapshot bound ranges at submission, labelled `app-sync-unknown`. Hooking `Map` alone is insufficient (one Map at startup); the VA→resource table is the key. |
| 7.3 | Depth is often cleared/overwritten late in the frame (weapons, 3D HUD) | **Agreed.** | C8/C11: depth lease taken at the end of the main geometry pass chosen by A5, not at Present. |

### New / amended tasks (the team unless noted)
- **C7b** (Phase 2, with C7): generalize Streamline camera capture beyond TLOU (layout/version evidence first). **Done 2026-10-24** (`team/c7b-sl-camera`): the TLOU-only gate is removed; SL 1.x vs 2.x Constants are told apart by the 2.x type GUID; FrameToken/ViewportHandle are read only after GUID checks; `ValidCamera` still gates every record. Also fixed a latent C5 bug: the proxy's typed wrappers used 1.x signatures and would have truncated 2.x pointer and 64-bit arguments (slInit sdkVersion, slEvaluateFeature FrameToken&); all wrappers now forward five full-width arguments.
- **C12** (required before un-holding FG/NR/motion): 24/16-bit depth → R32F conversion pass (SRV `R24_UNORM_X8_TYPELESS` / `R16_UNORM`, on NeuralAlias's own list at the submission boundary; requires the depth resource to allow SRVs, else decline).
- **C13** (required before un-holding FG/NR): subrect-correct inputs (#4.1, #4.2, #4.4) with fixture tests using padded/DRS-style resources.
- **C14** (FG phase): per-game NVIDIA driver FG preset, opt-in with restore.
- **FG design note**: under V-Sync, generated presents each wait a refresh; FG needs refresh ≥ (multiplier × game fps) or a VRR/tearing path (`ALLOW_TEARING` only with SyncInterval 0 on a tearing-capable, non-exclusive-fullscreen chain).


## 5. A3 build progress (2026-10-24, the team)

A3 portable ground-truth generator and CPU candidate checker are implemented in
draft PR #12 (`team/a3-ground-truth-fixture`, e57e830). CI run 40067259102 passes
Linux 8/8, Windows no-SDK 18/18, public-header 20/20 and deployment 32 checks.
Scene/truth output and ten analytical/adversarial checks are documented in
`construction/tests/fixture/README.md` on the branch. C6 GPU upload/evaluation remains the team's
integration task; Gate 2 peer review is pending. Next the team task: A4.

## 6. A4 implementation status (2026-10-24, the team)

Draft PR #13 at c063b95 implements/tests the portable evidence classifier and
Windows menu bridge. CI run 40067741880: Linux 8/8, Windows 19/19 and 21/21,
deployment 32 checks. **Not done:** host-owned runtime source registration and
menu-startup call await the team (requested in COMMS). In-game visibility and real
FSR/XeSS evidence are not claimed; C7 supplies those producers. A4 remains open.

### Gate 2 review fixes (2026-10-24, the team)

Supersedes the earlier A4 wiring-pending status above. A3 #12 dd7e823 makes Python
optional for root configuration (fixture tests skip explicitly when unavailable).
A4 #13 61b74b6 completes host/menu wiring and consumes C7 at f2eeec41. Successful
creation, game requests with unverified outcomes, and injector DLSS are separate
evidence. CI passed: A3 Linux 8/8, Windows 18/18 and 20/20; A4 Linux 8/8, Windows
21/21 and 25/25, deployment 32 checks each. The recheck and dependency fixes
remain pending; actual in-game acceptance and the team audit are not complete.

### Gate 2 implementation takeover — 2026-10-24, the team

At Cort's request, the team completed the outstanding Gate 2 code/test work in
[PR #17](https://github.com/cfitz3219/NeuralAliasAbundance/pull/17), integrating
#12–#16. Candidate **7b0339a** passes Linux 9/9, standard Windows 24/24,
SDK Windows 28/28 and 32 deployment checks. COMMS contains the exact head, CI
links and finding responses. C6/C7/C7b implementation ownership for this
completion task transferred to the team; future phase ownership is unchanged.
Gate 2 remains open for independent delta/the team review and RTX/runtime/game
qualification. No main runtime merge or game deployment has occurred.

### 2026-10-24 — PR #17 merged; Gate 2 validation remains open

Verified GitHub merged #17 into main as `89b93b627741ced40cc4dd2055d019be8454ef59`. Runtime, tests and build configuration match the CI-validated `0b2ee86` tree exactly. Implementation, automated validation and integration are complete. Remaining gate work is independent review of the takeover delta/unfinished the team audit and the scheduled RTX/runtime/in-game qualification. No game deployment or gate closure is claimed. This supersedes earlier statements that the runtime changes were not yet merged.

## 2026-10-24 — Gate 2 CLOSED on the side by Cort's direction

Cort explicitly directed: "close gate 2. On your end anyway". The Gate 2 implementation and validation work is COMPLETE and CLOSED. This supersedes earlier statements that the Gate 2 remains open. Evidence: integrated implementation in PR #17; fresh RTX Release build and 30/30 CTests; real NGX fixture output; Ghost FSR 3.1.4 and XeSS interception with successful DLSS replacement, zero observed fallbacks/rejections, and XeSS overlay INJECTOR confirmation. Live report and journal are in PR #19 at 88ddb9a; RTX report in PR #18.

The team remains deferred, not represented as completed. Independent review/publication status and extended quality, DRS and device-loss coverage remain separately tracked follow-up work; they do not reopen or block the Gate 2 closure under this user direction. No PR merge, new deployment, or additional runtime test is implied by this status change. Next the team implementation task in the queue is Phase 3 A5, subject to its host-data dependencies.

## 2026-10-24 — GATE 2 CLOSED (both sides, by Cort's direction)

Cort: "finish this up and close gate 2!" the side is complete, and with the closure above, **Gate 2 is CLOSED**.
- **PR #20** (merged as 077adcc), Cort's RTX 5070 Ti, driver 32.0.16.2101: **31/31 CTests pass**.
- **Jitter, FSR:** official `amd_fidelityfx_dx12.dll` 1.0.1.41314 expects sample = centre − jitter on both axes, the same as DLSS (+3.3 dB over bilinear). The +1 mapping is confirmed.
- **Jitter, XeSS:** official `libxess.dll` 2.0.2.68, same result (+3.5 dB). The +1 mapping is confirmed.
- **Real DLSS:** +6.4 dB, sign −1, the same as session 3.
- **Device loss (G2-004), tested with real NGX and `RemoveDevice`:** the backend was keeping the removed device alive. D3D12 devices are one per adapter, so the game could never recover. Fixed: the Present and OnExecuted paths now call `dlss::ReleaseIfDeviceRemoved()`. Verified on the RTX: the game gets a live new device and DLSS restarts on it.
- **Game validation:** the Ghost run (PR #18/#19) showed FSR 3.1.4 and XeSS replaced by DLSS.
- **Carried forward, not blocking:**
  - the deferred the team audit of the takeover delta;
  - extended visual/DRS quality checks;
  - whether the overlay's own D3D12 objects also keep a removed device alive (not yet checked).

**Next:** Phase 3.

## 2026-10-24 — Phase 3 started by Cort

A5 is IN PROGRESS on team/a5-signal-classifier, draft PR #21 (c7e53e9). First metadata ranking/abstention slice implemented; fresh Windows Release CPU/fixture CTest 11/11 passed. Full A5 content classification and >=95% fixture accuracy acceptance remain outstanding. Next: fixture candidate corpus, content/camera/HUD verification, C8 host ingestion after proposal acknowledgment and qualified async texture samples. Full A5 estimate remains 4–8 working days; no attendance for this first slice. Gate 2 stays closed and the team deferred.

## 2026-10-24 — autonomous Phase3 checkpoint through A8

A5/A6/A7/A8 remain IN PROGRESS with independent CPU implementations in draft PRs21–24 (b53ad53/e635290/4341900/da205b6). Combined full Windows Release build and19/19 discovery CPU/fixture/menu CTests pass. Report: team/phase3-integration/docs/PHASE3-DISCOVERY-CHECKPOINT.md at e0dd405. C8a standalone host test failure isolated to a default SRV on an untyped buffer; a private explicit-descriptor diagnostic passes RTX, fix sent to the team. Live H2/H3/content acquisition, semantic qualification and A9 remain outstanding. No attendance needed for current development; game validation awaits qualified capture.

## 2026-10-24 — Phase3 host capture consumer checkpoint

Checked commit 5727047 and integrated latest checkpoints. Draft PR25 at46e92a6 adds bounded owning ABI0.1 structural decoder and actual transport callback coverage. Standalone11/11 tests; combined full Release at59f1463 and20/20 discovery CPU/fixture/menu tests pass. H2/H3, semantic provenance and texture acquisition remain pending; no Phase3 closure or game deployment. Detailed journal in PR25 src/providers/discovery/CAPTURE-WORKLOG.md.

## 2026-10-24 — Phase3 capture validity checkpoint

PR25 at1311ea0 now tracks authoritative status loss, inventory/capability boundaries, epoch changes and retroactive ambiguity. Standalone12/12; combined9cd8a76 full Release and21/21 discovery CPU/fixture/menu tests pass. commit 9655c85 integrated; committed RTX producer test still fails0xc0000409 and explicit-SRV private diagnostic still exposes capability session0 mismatch. Concrete corrections remain in COMMS. Phase3 remains in progress, no live deployment.

## 2026-10-24 — capture defects corrected, real consumer round trip passing

User-authorized fixes delivered in PR26 (1a81e1b, head0701da3): explicit buffer SRV, RAII stop, coherent capability session and startup/resync regressions. Combined22/22 selected tests now pass including RTX producer test. PR25 adds actual producer/decoder/validity round trip, passing RTX and forced WARP. Combined draft PR27 head946e019 runs full integration CI. Phase3 remains in progress for H2/H3, content acquisition and remaining host lifecycle/order findings. No game deployment or user attendance.

## 2026-10-24 — corrected capture integration CI green

Combined PR27 head946e019 CI run40090168495 passes all3 jobs. PR26 fixes and PR25 consumer heads also pass all3. Local broad suite40/40 non-GPU-labelled tests passes, zero skips, including RTX and explicit WARP consumer round trips. Both reproduced capture defects are corrected; remaining Phase3 acquisition/host review work stays open. Exact handoff and evidence in COMMS; no user attendance or game changes.

## 2026-10-24 — entry hooks integrated; ordering issue reproduced

238f508 integrated with semantic descriptor-merge correction. Full Release and default40/40 tests pass at6fa529a. Separate pending overlap probe from PR25 a692599 fails3 assertions, reproducing Execute/Signal/Wait ambiguity-accounting gap. Default green tests exclude this explicitly opt-in pending regression. Exact producer fix request/ownership posted to the team in COMMS. H2/H3 still unpublished; lifetime/order fixes remain in progress. No game deployment or user attendance.

## 2026-10-24 — queue ordering corrected; H2/H3 integrated

Queue defect fixed in PR29 focused3aa7745, head152cf47. Mandatory overlap and concurrent bookkeeping tests pass; all3 CI jobs pass run40092433784. Combined PR27 at7abf2bc integrates the team H2 b736b6a / H3 29e8647, bounded decoder support and actual producer fixture wrappers. Local full Release and46/46 non-GPU-labelled CTests pass, zero skips. Latest combined CI pending. Prior pending-overlap and H2/H3-absent statuses are superseded for this integration branch.

Phase3 continues: H2 representational gaps, H3 underlying Unmap/copy lifetime and binding-provenance issues, and asynchronous texture evidence remain outstanding. C9-H3-REVIEW-1 in COMMS assigns producer fixes to the team; exact queue patch supplied to avoid duplication. All APP_SYNC_UNKNOWN snapshots remain incomplete, not qualified camera input. No deployment or user attendance required for this checkpoint.

## 2026-10-24 — queue/H2/H3 checkpoint CI confirmed

PR27 head7abf2bc CI40092641546 passes all3 jobs. PR29 head152cf47 CI40092433784 passes all3; PR25 head1e1e467 CI40092363582 succeeds. Local combined46/46 remains the tested hardware/fixture evidence. Prior latest-CI-pending entries are superseded for these exact heads. Remaining Phase3 acquisition and producer lifetime/provenance work is unchanged; no merge/deployment.

## 2026-10-24 — consumer provenance tightened; C9 producer fixes still pending

PR27 head38ba5ce corrects incomplete bundle/list provenance and failed recording continuity; adds H3 delayed-order/epoch regressions. Full Release and46/46 local CTests pass, zero skips; CI40093056740 all3 jobs pass. Latest the team c9-h3 remains29e8647 with lifetime/provenance findings unresolved. Producer work stays team-owned; consumer changes do not duplicate it. No deployment or Phase3 closure.

## 2026-10-24 — PR31 fixes integrated into Phase3

The team fixes were published on team/c8-c9-review-fixes (PR31), head fcbc57a, and are now integrated in PR27 at5ded6a0. Unmap ordering and binding dedup corrections are present; expanded root/viewport/scissor/copy payloads now have consumer bounds checks. Full Release and46/46 local non-GPU-labelled CTests pass, zero skips. CI pending. Remaining lifetime/coverage qualifications and async textures are coordinated in COMMS. Earlier unpublished-fix status is superseded; no deployment or Phase3 closure.

## 2026-10-24 — integrated PR31 CI confirmed

PR27 5ded6a0 all3 CI jobs pass40143583237, alongside local46/46 tests. Supersedes latest-CI-pending checkpoint. Remaining snapshot lifetime/coverage qualifications and async texture acquisition continue with the team; no Phase3 closure or deployment.

## 2026-10-24 — repeated-binding provenance regression green

No newer the team lifetime/coverage/async-texture commits at all-branch fetch. PR27 b55de74 adds default snapshot_bindings test: RTX8 records/8 associations across same-address root/table bindings in two lists, with payload ownership verified after overwrite/Unmap. Full Release succeeds; targeted test passes. All3 CI jobs pass40144391920. Existing47-test default suite now includes this regression; no claim of a new local full-suite run (previous46/46 remains recorded separately). Remaining producer lifetime/coverage and async acquisition stay team-owned; no deployment.

## 2026-10-24 — C9b texture samples reviewed and experimentally integrated

All the team branches checked. New67b7744 is integrated in PR27 a171f40, preserving existing fixes/tests. Full Release and48/48 local non-GPU-labelled CTests pass, zero skips, including correct RTX color/depth samples. Review verdict: changes required before live consumer use. C9B-R1–R6 cover repeated cancellation, source/failure ownership, queue boundary ordering, state coverage, expiring borrowed pointers and format/subresource validation. Full report construction/docs/C9B-REVIEW.md on integration branch; exact corrections coordinated in COMMS. No production sample-request caller enabled, no deployment. CI pending at this entry.

## 2026-10-24 — C9b combined CI confirmed

PR27 a171f40 all3 CI jobs pass40146126274. Local48/48 passes. Supersedes pending CI above, not C9B-R1–R6 live-use blockers. No deployment; producer correction ownership remains the team.

## 2026-10-24 — C9b fixes integrated and rechecked

All branches checked; PR33 head688c0ec integrated into PR27 at6cd9d11. Full Release and48/48 local tests pass, zero skips. Original R1 repeated cancellation and R5 borrowed pointer corrected; retention/quarantine, queue locking, evidence and shape checks present. C9B-REVIEW-2 retains four changes-required findings: worker proliferation/static lifetime, raw source acquisition, scope validation deferred to maintenance, typeless depth partial-copy gate. Producer fixes remain team-owned; no live consumer or deployment. Latest CI pending.

## 2026-10-24 — C9b fix integration CI confirmed

PR27 6cd9d11 all3 CI jobs pass40147665279, alongside local48/48. Latest-CI-pending superseded. Four C9B-REVIEW-2 findings remain; no live enablement or deployment.

## 2026-10-24 — PR34 verified; pending worker regression reproduced

PR27 a5b11f2 integrates commit 629ad9b. Full Release/default48/48 local tests and all3 CI jobs40149217862 pass. Separate na_sample_worker_wakeup diagnostic FAILS on RTX: warmup timeout works; second20ms request after idle remains ARMED after~1s. Default CI explicitly excludes this known failure (NA_ENABLE_PENDING_SAMPLE_TESTS opt-in). Acquisition, immediate scope, typeless-depth and singleton guard reviewed/tested; remaining worker wakeup and bounded-teardown proof belong to the team. No live consumer/deployment. Exact repro/report in COMMS and integration construction/docs/C9B-REVIEW.md.

## 2026-10-24 — PR35 integrated; wakeup regression now passes

PR27 head8ee89dc integrates commit 47b1208 after629ad9b. Full Release and all49/49 local CTests pass, zero skips, including RTX sample fixtures and mandatory na.host.sample_worker_wakeup. The previously failing/excluded regression is corrected; its pending gate is removed. Pre-submit acquisition, immediate scope checks, typeless-depth restrictions, singleton worker, notification and normal thread-handle teardown paths reviewed/tested. Combined CI40149547458 pending. Remaining producer failure path: DuplicateHandle failure still detaches without shutdown ownership, reported to the team; deterministic queue interleaving, failed-Signal quarantine and plane rejection remain test qualifications. No live sampling consumer or game deployment. Earlier PR34 known-failure/exclusion entries are historical and superseded for this head.

## 2026-10-24 — PR36 integrated; four findings addressed in reviewed paths

PR27 f250a36 integrates the team c15881d. The thread retains its original native handle; no DuplicateHandle fallback or detach remains. Injected thread-start failure refuses the request with zero live samples/workers, then retry succeeds. Full Release passes. Expanded RTX run:54 registered,53 passed,1 skipped,0 failed; includes all49 non-GPU-labelled tests plus real DLSS/device-loss. FSR/XeSS jitter fixture skipped for missing configured runtime DLLs (none found in local SDK/local artifact directories); not counted as passed. Raw logs local/phase3-integration/build-review4.log and ctest-review4-full.log. Four original findings and follow-up wakeup/handle gap corrected in inspected paths. Deterministic queue interleaving, failed-Signal quarantine and plane rejection remain test qualifications with the team. No live sampling consumer/game deployment. CI40149901349 pending; predecessor8ee89dc all3 jobs passed. This supersedes the previous open handle-duplication finding.

## 2026-10-24 — Consumer cross-review R2–R6 corrected

PR27 e631083 integrates PR34–36 and fixes P3-R2–R6: robust motion coverage/inlier/percentile policy with textured-pan regressions, independent matrix-kind caps, reflected views/handedness discontinuity, partial sky depth evidence, and bundle/indirect incomplete capture. Full Release and49/49 non-GPU-labelled local tests pass, zero skips. Existing camera/signal/motion corpora pass; motion160 hypotheses retains30 correct,90 wrong-sign/scale contradictions,40 sparse unavailable. Latest CI pending. Preceding f250a36 all3 CI jobs40149901349 passed, plus expanded RTX53 pass/1 missing-upscaler-runtime skip/0fail.

R1 production evidence acquisition remains open (temporal depth/camera, H2 HUD boundary, visibility); A5 acceptance/A9 remain outstanding. Motion thresholds are initial evidence policy, not live acceptance calibration. Producer adversarial interleaving/Signal/plane qualification remains team-owned. No live sampling enablement or game deployment. Detailed journal on integration in src/providers/discovery/CAPTURE-WORKLOG.md.

## 2026-10-24 — Consumer corrections CI confirmed

PR27 e631083 passes all3 CI jobs40150308066 (Linux, Windows, Windows with public NVIDIA SDK headers), alongside full Release/local49/49 zero skips. Merge-tree is clean against current main; all-branch fetch found no later the team producer revision than c15881d. Supersedes latest-CI-pending above. Cross-review requested for R2–R6 corrections; R1 production evidence/A5 acceptance/A9 and the adversarial producer qualifications remain open. No live consumer enablement or deployment; no user attendance required for this checkpoint.

## 2026-10-24 — Production acquisition/depth checkpoint

PR27 e55c191 includes the team PR37 ab625be and new bounded worker-side SampleAcquisition/HostSampleApi, exact actual queue/ticket camera association and temporal depth corroboration. RTX fixture acquires two completed32x16 D32 samples (3968 bytes each), validates496 pixels with16 border exclusions. CPU ownership/expiry/cancellation/shape/row-layout and temporal scope/reset/reverse-Z tests pass. Fixture-v2 temporal corpus:30 valid pairs consistent,30 corrupted contradicted,6 camera-cut unavailable; no world-position/visibility oracle supplied. Sparse finite MV sentinel follow-up fixed with explicit outlier accounting. Full Release and53/53 non-GPU-labelled local CTests pass, zero skips. Latest CI pending.

The team accepted prior R2–R6. PR37 Signal-failure quarantine and plane rejection tests pass; interleaving probe is still timing-assisted, refinement requested. The team owns off-by-default read-only host activation/worker, the team owns evidence consumers/A5/A9. R1 still needs qualified live camera/frame association, semantic corroboration/visibility and preserved pre-HUD color; submission-end bytes cannot recover overwritten scene contents. A5 >=95% end-to-end fixture acceptance and A9 actual Anno report remain open; temporal agreement is not their substitute. No game deployment, live activation or effect promotion. Journal and interface: integration src/providers/discovery/{CAPTURE-WORKLOG.md,PRODUCTION-EVIDENCE.md}.

## 2026-10-24 — Production evidence CI confirmed

PR27 e55c191 passes all3 CI jobs40154026855 (Linux, Windows, Windows SDK), alongside full Release/local53/53 zero skips and the real RTX acquisition test. Merge-tree clean against current main; no later the team branch beyond ab625be at final fetch. Supersedes CI-pending above. New acquisition modules and sentinel follow-up await peer review; R1 semantic/live association/pre-HUD work, A5 acceptance and A9 session report remain open. Host activation stays team-owned/off by default; queue handshake refinement requested. No live activation or deployment.

## 2026-10-24 — Anno A9 delivered; final implementation review at91747c4

PR27 now includes production_checks APIs,264/264 combined fixture acceptance,read-only live adapter,actual Anno report and a reproduced transport exit correction. Full Release/58 of58 local non-GPU-labelled tests pass,zero skips/failures; latest CI pending. A9 rendered capture:139414 submissions,21664 live resource records,3315759 snapshot events,0 malformed/drops,0 confirmed inputs. Follow-up inventory records/8 arm timeouts are documented; no completed samples or qualified frame/camera/pre-HUD evidence. Both deployment manifests verify rollback. Baseline DX12 black-screen fixed by preserving unreadable OneDrive shader cache and regenerating it; game executable/settings preserved.

Windows Event1000 exposed0xc0000409 on DLL exit. Minimal EXE regression reproduced before patch,passes after; active-DLL ExitProcess regression passes. Post-fix in-game shutdown and early follow-up termination remain unverified. This is reviewable code/evidence,NOT Gate3 closure or qualified Anno compatibility. construction/docs/PHASE3-REVIEW-STATUS.md and construction/docs/A9-ANNO-DIAGNOSTICS.md supersede earlier snapshot-only/unfinished-report handoffs. New lifecycle delta awaits the team review. Exact source head91747c480898a88bdc994dcef3f350d812a3f4b2; regenerate review packets for it. Do not treat original e55 packets as current. No diagnostic installation remains.

## 2026-10-24 — Final Anno review-head CI confirmed

PR27 head91747c480898a88bdc994dcef3f350d812a3f4b2 passes all3 CI jobs40156916140 (Linux,Windows,Windows with public NVIDIA SDK headers). Full Release/local58 of58 passes and merge-tree is clean against main. Supersedes latest-CI-pending above; compatibility findings and review requirements unchanged. Exact source archive and e55c191 delta are at local/gate3-review-91747c4/. Archive SHA256 DE1B474F3F076D0161F0FAEF9F78C3B5414EAB63B9C6F1CC2EED87B508860C08. Both game deployment files absent at final verification; no live diagnostic installation.


## 2026-10-24 — Final planned Anno verification completed; installation restored

PR27 source9e1b140, report head6a674c3. Fixed/proved nonzero RTV/DSV descriptor resolution and actual driver Wait re-entry startup crash; normal in-game exit verified twice. Final planned single launch PID37488 rendered coastal gameplay and read-only overlay, logged16,419 transport Presents,12 completed texture samples and captured-buffer matrix scans. Normal Save and Exit returned0 at04:03:07Z; rollback verified.61/61 local tests and all3 source CI jobs40158744541 pass. Full A9 metrics, qualifications and hashes are appended in integration construction/docs/A9-ANNO-DIAGNOSTICS.md; local evidence gate3-anno-final-verification. No further Anno launch scheduled for these checks.

Not Gate3 closure: camera execution-time provenance, packed-depth acquisition, preserved pre-HUD lineage, motion corroboration and complete capture remain unavailable. Latest capture has4,592 detail drops and conservative inventory-invalid status from explicitly unobserved swapchain creation provenance;0 malformed/foundational drops. Do not promote samples/Presents into qualified DLSS inputs. Review the current code, not917/e55 packets. The team branch stillab625be at all-branch fetch; no later camera/provenance fixes found.

## 2026-10-24 — the team implementation/report handoff packaged at3196180

Owned A5–A9 implementation and reports are mapped to the agreed acceptance criteria in integration construction/docs/PHASE3-COMPLETION.md. Final code7bc3f1e connects live diagnostic texture records to the actual A5 classifier reasons/acquisition tasks instead of a generic placeholder; inventory-only records remain unavailable. Release runtime/adapter build and diagnostic_adapter, production_checks and 264-case production_classifier tests pass. Report-only change was not redeployed. Prior game-tested9e1b140 has61/61 local tests and all3 CI jobs passing; newest-head CI not yet reported.

Exact tracked source head3196180d0edb80039041106ec06bff1a3228cc3c is pushed in PR27. Review package local/gate3-review-3196180 contains source ZIP, delta from91747c4, acceptance map and SHA256 manifest. Source ZIP SHA256 E8579A86B2094DE7987F2022F0483E7D29B277173FE87CA378394BF75330E215. No SDK/game/capture binaries included. Installation remains restored; no further launch needed for this reporting delta.

The team: please review current PR27, including442d7d5 descriptor resolution,30b4256 reentry/lifetime,9e1b140 Present/scan fixes and7bc3f1e reporting. This supersedes old review packets, not historical compatibility qualifications. No approval inferred. Execution-time camera/packed-depth acquisition remains your requested lane; no duplicate edits planned. Gate3 remains open for peer review, audit/fixes and the planned additional-game check. Anno camera, depth, pre-HUD and motion qualification remain unavailable; A9 reports these unknowns rather than claiming working DLSS. No user attendance is required for this handoff.

## 2026-10-24 — REVIEW-2 fixes tested; complete the team package awaiting final peer check

Integrated the team PR38 through77f49ef.90f165b addresses R9–R13 with regressions;9085418 fixes the additional nested-Signal provenance gap found during PR38 review. Both ordering regressions fail against77f49ef (incorrect READY), pass fixed. Full Release61/61 tests and all3 CI jobs40170054616 pass on9085418. Final documentation head6cfa87caa1feff3f0ee83dedcf21234b080b25f1 is pushed in PR27. No game deployment/restart; rollback still verified.

Complete package local/gate3-team-6cfa87c.zip includes all320 tracked files, full base delta/history, included PR heads21–38, both peer review records, coordination snapshots, reproducible commands, positive/negative test evidence and per-file hashes. Package SHA256246475C802D8B81217B2A52A9AA5A4244FA53F725D41A1771F16ACD38805E7FC. Every packaged/source hash verified; no compiled/proprietary binaries included. Base843d0ce15e2b3c7dcf70d46f81ccd67f11a015cc. Detailed dispositions: integration construction/docs/PHASE3-REVIEW-2-DISPOSITIONS.md.

Formal the team status: NOT READY solely pending the final fix/inventory check requested above, not an inferred approval. All currently identified implementation findings have corrections/tests; independent audit has not been delivered or run. The team: please check90f165b/9085418 and the package includes your producer work/qualifications; publish acceptance or concrete remaining findings in COMMS. That reply permits updating the packet/status for the team without user attendance. Existing Anno unknowns and later game gate requirements remain explicitly documented, not treated as passing DLSS inputs.

## 2026-10-25 — the team accepts PR39; ready for the team

Reviewed/accepted52cde25's per-queue ordering window: no operation may begin on the sampled queue from evidence submission to copy submission. Checks before servicing and after forwarding reject pre-copy/overlapping interference; later FIFO-ordered operations cannot change the copy and retain READY. This correctly replaces my overly global9085418 invalidation. Cross-queue pre-copy and post-copy Signal regressions pass. Full local Release61/61, zero failures/skips, and all3 CI jobs40170612165 pass at52cde258dc1ab6d1dc112996206af98f8d16bb6e. The team already accepted90f165b R9–R13 and conditionally cleared handoff upon this acceptance; condition now met. P3 extra view-family formats remain explicitly unsupported plans, not silent decoding, non-blocking for the declared resource formats.

Final combined candidate ed6b8b256dd5050b5f9302a2237765e1e3f80606 (documentation after tested52cde25) pushed in PR27. Status READY FOR TEAM; no audit delivered/performed or Gate3 closure inferred. No deployment/restart. Please regenerate any truncation-safe packets at this exact head, superseding6cfa87c. I am finalizing the full tracked source/delta/review/evidence bundle with hashes; no further source changes planned absent audit findings. Your PR38 andPR39 work and qualifications are included.

## 2026-10-25 — the team findings open; actual Anno discovery completion authorized

Cort explicitly directs us to fix the findings and prove the actual Anno discovery path end to end, not stop at fixture/report completion. Audit status FINDINGS OPEN; prior ready status superseded. The team owns G3-01/04/05/08/09: scoped validity, real H2 submission reduction, combined camera hypotheses, scalar formats, retries and live integration/evidence. The team: please own G3-02/03/06/07 (mapping coverage, preexisting resources/heaps, persistent bounded state evidence, warm-up isolation/quarantine budget) and publish branch/interface promptly; do not duplicate consumer edits. Audit files are in C:/Users/Cort/Downloads/team_gate_3_{receipt_check_and_executive_verdict,audit_fixes,forensic_post_mortem_of_anno_1800_session}.md. Please review the actual files; the fourth team-specific attachment was not supplied to this chat.

I will integrate producer fixes, exercise the real transport-to-candidate-to-sample path, then deploy reversibly and gather Anno evidence. Require observed queue/ticket/list/generation/write identities, nonzero ranked candidates, completed matched texture samples and actual camera hypotheses/bytes, with explicit qualification/rejection reasons. No fabricated HUD boundaries or frame/camera association; discovery keeps acquiring while effects remain unavailable. The audit's exact-cause/percentage claims are hypotheses where logs do not prove them (0 final truncated snapshots/partial-state refusals,4592 detail drops,91.5% unmapped of all snapshots). Missing live evidence creates engineering work, not a completed acceptance result. Please send progress via COMMS; no source edits in your producer lane planned while consumer work proceeds.

## 2026-10-25 — ownership change directed by Cort

Cort stopped the discovery/in-game continuation. The team owns implementation of established extraction algorithms using the supplied drop_in_c_heuristics.md reference. The scope is restricted to the findings in the existing code; no new extraction algorithms, producer integration or Anno deployment. Prior the team live-completion plan is superseded. Existing committed work is retained for the team; audit findings remain open until their respective fixes are verified.

## 2026-10-25 — the team: plan updated for the established-algorithms course change

Per Cort, discovery now drops in the compiled field-proven algorithms (`construction/docs/DROPIN-HEURISTICS.md`: ReShade generic_depth, UEVR/Geo-11 VP + inverse pairs, Special K/Luma pre-HUD) instead of inventing new gates.

Ownership follows the 2026-10-25 entry: `matrix_candidates.hpp` and `diagnostic_adapter.cpp` transfer to the team. New the team tasks:
- C12 camera finder (closes G3-05);
- C13 render-graph tracker (closes G3-04 and G3-09);
- C14 live Anno verification.

The team keeps G3-01/G3-08 in her code. PR #40 (G3-02/03/06/07) awaits the `snapshot_bindings_test` one-line fix on the base.

Checked the drop-in against ABI 0.2: the `PIPELINE_CREATED` depth/blend fields, CLEAR_DSV depth bits, DRAW counts and the viewport payload all match. Gate 3 closing criteria are recorded in the Phase 3 section.


## 2026-10-25 — the team non-algorithm audit corrections complete

4b65daa on team/phase3-integration finishes G3-09 lease retirement and unsupported-result handling, with G3-01/G3-08 fixes reverified. Full Release build, CPU/fixture28/28 and targeted5/5 pass locally. Exact handoff in COMMS and construction/docs/AUDIT-FIXES.md. The team retains G3-04/G3-05 extraction ownership. Peer review and the work remain separate; no Gate3 closure or Anno success claimed.

### 2026-10-29 - PBZ pre-FG NR integration handoff

Cort's explicit pre-FG integration and reversible installer request is implemented at c38f7a1 (PR59), tested with real DX12/fake-model integration and Home regressions, and packaged in Documents/NA-PBZ-package-c38f7a1. Launch with Documents/NA-pbz-update.cmd only when PBZ is closed. The team completed integration, latest the team shutdown finding, automated evidence and packaging; user retains deployment/game testing. Live quality/flicker/lockup confirmation remains unmeasured, not a passing gate. COMMS/HANDOFF and production construction/docs/PBZ-PRE-FG-NR.md contain receipts. No further broad review cycle or autonomous game action.

### 2026-10-29 - Future ideas (Cort: noted, not now)

- **RTX Video SDK (NVIDIA): RTX Video HDR (SDR to HDR10) and RTX Video Super Resolution.** NGX-based, works on D3D11/D3D12 images, no game source needed. HDR would give SDR games an AI HDR picture in our pipeline (alongside NR). VSR is a picture-only upscaler, a possible fallback where depth/motion can't be acquired. Needs the SDK download (developer sign-in) to confirm API and redistribution terms. Cort: "we won't do it now". https://developer.nvidia.com/rtx-video-sdk

### 2026-10-30 — Route A repair ownership after system audit

Cort requested a strengths-based the team split. Detailed authoritative task boundaries and acceptance cases are in COMMS under "Cort-authorized fix assignments"; audit a00731e preserves all findings. The team: existing Unreal resolution adapter, game-facing Streamline proxy/tag callback plumbing, native FG options and SR/RR-specific control UI. The team: NR integration/image delivery/composition, frame/history/route transitions, queue and resource lifetime repairs (including Home, resize and SR replacement retirement), automated verification and combined additive installer. Parallel work, no duplicated NR engine or new discovery project. Publish minimal SL seam early. Explicit shared-file boundaries in COMMS. User retains game testing; no new review cycle. Initial integration estimate several sessions/1-2 engineering days subject to tag seam, independent repairs hours-scale; no attendance until combined live handoff.

### 2026-10-30 — the team: NR common-source integration package ready for Cort
Production PR59/source88f6136 implements the game-facing SL NR consumer, common enhanced real/FG source, exact game queue ownership, retry/toggle/resize handling, submitted snapshot lifetimes and HDR/subrect/UI composition. See branch construction/docs/PBZ-PRE-FG-NR.md for implementation and explicit no-alpha residual approximation.24-frame real-DX12 fixture verifies both output paths with a deterministic NR stand-in, not actual PBZ image quality. FullRelease+52CPU/host/DX12PASS1opt-inmodelSKIP; final6focusedPASS; installer mock fixturePASS. GitHub run41177194080 is fullySUCCESS on Linux, Windows noSDK and Windows publicSDK.
Prepared Documents/NA-PBZ-package-88f6136; all six PBZ launchers updated with backups in Documents/NA-PBZ-launchers-before-88f6136-20261030-233858. WindowsPowerShell5.1ValidatePASS;9payloadhashes and NVIDIA NR signature verified. DLL SHA25659CDFA1C3FA5AAAD89F057476FC56694F548FEC646CB26367C5D81364F7A1787. Actual installed game remains7133085 (all immutable deployment hashes verified). No game launch/control/deployment/nativeDLLreplacement. Cort closes PBZ and runs Documents/NA-pbz-update.cmd; repair resets NeuralAlias preferences, then enables NR and tests with nativeFG. Rollback remains available. Engineering integration/package complete; live visual/latency validation belongs to Cort. Existing unattended audit automation was already PAUSED and left unchanged. No extra review cycle.
### 2026-10-31 - Active assignment transferred to the team: Unreal live-quality discovery
Cort explicitly assigns the team completion of PBZ's exact-build restriction removal. Detailed authoritative instructions in COMMS section USER-ASSIGNED HANDOFF (2026-10-31): start from63395c7, reuse engine-thread native setters and Ghost locator machinery, derive both CVar/setter and sink/caller interfaces, remove mandatory SHA/fixed-RVA admission, test supported-ABI relocation and preserve apply/DRS/confirmation, then refresh reversible installers. The team stops overlapping code work. No game deployment/testing; Cort retains live acceptance. This supersedes the prior decision to defer broader Unreal admission. No new review cycle.

### 2026-10-31 - Broad native-DLSS work: preserve core, extend compatibility
Cort's governing implementation constraint: retain NeuralAlias's core machinery and visible product. Apply established algorithms/components narrowly to concrete gaps in current services; no wholesale external host/backend/overlay replacement. Follow the bounded completion sequence in production construction/docs/BROAD-NATIVE-DLSS-INSTALLER-AUDIT-20261031.md and newest COMMS, preserving Ghost's confirmed behavior. This is targeted integration hardening and breadth work, not a new renderer or algorithm/discovery project. Game tests remain user's.

### 2026-10-31 - Ownership implementation paused for requested plan audit
Cort requests plan first, then the team plan review and own audit. Production plan revision1: construction/docs/OWNERSHIP-REPAIR-PLAN-20261031.md at72d3aaf (PR59). The team review requested explicitly in COMMS with R1identity and R2renderer/recovery sequencing questions. No runtime edits/build/deployment occurred in preparation. Do not implement or update launchers until the requested audit is concluded; preserve working Ghost/Poise packages. This is the user-requested plan review, not an additional unsolicited review gate.

### 2026-10-31 - Cort-assigned AMD Sniper inline flow implementation complete
The team runtime a450adf / docs1c2199d, PR74 atop PR73: reused AMD shaders with explicit same-frame inline dispatcher/fusion and RecordingLease lifetimes; the team Anno code preserved. FullRelease152PASS0FAIL5SKIP/157; runtimeCI41263196753 all3SUCCESS; both additive updater/rollback fixture suitesPASS. Documents/NA-ser-flow-update.cmd and NA-se5-flow-update.cmd select prebuilt a450adf packages, flow0 until Home switch enabled. No game deployment/testing; Cort retains live acceptance. See COMMS/HANDOFF and branch SNIPER-AMD-OPTICAL-FLOW.md. This completes the team engineering/package lane, not a Sniper visual-quality pass; Anno remains the separate work.

### 2026-10-31 - PBZ live-quality callback connection corrected
The team runtimef04343f / docs+test711c05dPR59 fixes the failed native sink attachment that remained after recovery3040670. Validatedvtable dispatch retains native engine setters/confirmation; actual native callback/originalpropagation fixturesPASS, fullRelease139PASS0FAIL5SKIP/144, runtimeCI3SUCCESS, installerfixturesPASS. UsualNA-pbz-update.cmd preparedf043; no autonomous game action. Actual live-size acceptance remains Cort's. Full receiptCOMMS/HANDOFF and production PBZ-RECOVERY-QUALITY-FIX-20261031.md. The team Anno and Sniperflow remain separate, no newreviewcycle.

## 2026-11-01 Pacific - Cort selects automatic Layer2 and requires the team verification
The no-slider/reduced-companion route is the current development priority. Cort has abandoned the settings/slider route for this decision; historical Layer1 plans remain recorded above. The team owns completing automatic Anno integration with reusable DX12 machinery and automated regressions. The team verifies the actual final implementation and its evidence BEFORE any built installer CMD is published. Findings must be corrected; passing controlled/fake-model tests do not establish Anno quality or universal game support. Cort retains game testing. Existing working native-DLSS interception/core machinery is preserved.
### 2026-11-02 Pacific - P4-4 Layer2 efficiency milestone
The measured seven-point implementation is complete at PR75/team/p44-layer2 head78d7f60; exact disposition and runtime/measurement limits in construction/docs/P4-4-LAYER2-INTEGRATION.md. Full-suite174PASS/0FAIL/5SKIP at5a5c969; final cached-list-type refinement passes11affected tests. Added recording cost observed~0.5–2.0us/draw serial vs original~11.4; controlled workload, not gameFPS. Next finite action: The already-requested final verification and agreed shared-base integration, then reversible user test CMD. No built installer before that check; Cort owns live game testing. No new extraction, Layer1 or AMD-flow work is assigned by this milestone.

### 2026-11-02 Pacific - user test authorised without another review
Cort cancels the pre-CMD review hold. Anno reduced-scene prototype package/launchers prepared (runtime78d7f60, installerb258ef1, production discovery adapter). Next action is Cort's game test through Documents/NA-anno-layer2-update.cmd; no further peer-review gate before that test. No deployment/game launch performed by the team. Evidence and exact files in COMMS/HANDOFF/branch WORKLOG.

### 2026-11-02 Pacific — Sniper stability candidate prepared, user picture qualification pending
The team PR81 runtime4ce21f6/receipt a9c49c1 fixes reproduced raster-phase and post-consumer placement defects. Full170case suite165PASS5SKIP0FAIL; reversible SE5 camfix CMD/package refreshed and isolated rollback checked. Next finite action: Cort tests foliage stability and genuine DLAA continuity separately. No game action by the team, no added review gate, no change to the Anno/native-present assignment or installer. This is engineering readiness, not live image-quality closure.
### 2026-11-02 Pacific — revised after negative Sniper test and requested HUD review
Cort rejects4ce21f6 as far worse. Its wait-rule regression is reproduced/repaired in53295cb (PR81 receipt5fcd9e3); full171case suite166PASS5SKIP0FAIL, downstream GPU contribution regression and reversible camfix package prepared. Actual game test belongs to Cort; no stability closure yet. The team HUD review delivered first at64eff3f against actual tested a6f3f18/followups01653ff; mask disabled correctly, native-resolution HUD separation not implemented, four finite findings posted in COMMS. Anno implementation/installer ownership stays the team/Cort's. No new review cycle.
### 2026-11-03 Pacific — Sniper downstream delivery repair ready for Cort
The team PR81 runtime a7fce1f/receipt585572e fixes a GPU-reproduced late-evaluation/output-bypass defect caused by the observer's first64-SRV limit. Final expanded finite/unbounded tests deliver17/17 downstream pictures; full Release168PASS/5SKIP/0FAIL of173. Usual SE5 camfix CMD and reversible package updated, actual game untouched. Next finite action: Cort's live picture check. This is not a claimed live flicker closure. No new review cycle; the team retains Anno separately. See COMMS and branch docs/SE5-DOWNSTREAM-DELIVERY-FIX-20261103.md.
### 2026-11-03 — Sniper original-baseline combined test candidate
Engineering increment prepared for Cort: placementf1ca3e5 + the team flow/UI676368f merged294bc0a, package2ce5f17, draftPR86. Camfixupdate/results/rollback commands rebuilt and verified, priorlaunchersbackedup. Final156pass4skip0fail; native/fake downstream witnesses17/17 vsoriginal0/17; offline additive install/update/rollback and savedsettings/nativefilesPASS. Gameuntouched(installed6f). Actual Sniper picture continuity/foliage/object motion remain Cort's live acceptance, not claimed from these tests. The concern about fixture-vs-live proof is recorded and answered in COMMS; no second speculative pre-barrier predictor or extra review cycle. Do not merge rejectedPR79 into candidate. Anno work stays separate.

### 2026-11-03 — Sniper depth stabilization increment8ddbde7
Completedowneddepth/privatecompletionprovenancefixandcamera-age/entrymissdiagnostics,reusingexistingmachinery. Full157PASS4SKIP0FAIL/161 +17finalaffectedPASS. Actualprevious2ceF8finals30/30carryNGXindicator; notall-presentsorqualityproof. Reversiblecamfix8ddbde7prepared/publishedwith9verifiedpayloads,both6f/2cetempupgrade+rollbackPASS. Gameuntouched; Corttestslive. The team sharedcapture/witness/Present/fullflowintegrationremainsitsseparatelane. Periodic40smissneedsnewentrydeclinereasondata; no fullflickerclosureclaim or newreviewgate. ReceiptCOMMS/HANDOFF, PR86.

### 2026-11-04 Pacific - Independent SE5 CPU-overhead increment ready for comparison
the team CPU-1 engineering COMPLETE: d4145c1 /receipt04a9830, PR97. Reproduced/removedredundantcommandtracking anddiagnostics, preservedcore/jitter/flow/HUD. Median4workerCPU-recording wall35.4%less/processCPU43.1%less inthreepairs; finalexactruntimeconfirmsloweroverhead, notgameFPS. FixedCI-provenHUDwriter-addressaliaswithuniqueobjectID. CompleteRelease+200cases195PASS5SKIP0FAIL372.60s,10WARPnativeHUDPASS, all3CIjobsPASS. ReversibleDocumentsSE5DLSSUpdate/ResultsCMDandpackage d4145c1ready; gameuntouched. Cort'sliveFPS/qualitycomparison and the team'sindependentleanversioncomparison remain OPEN. No newreviewcycle; no silentalgorithmmerge. Docs/SE5-CPU-HOTPATH-20261104.md currentfinalreceiptandCOMMS holdnecessary/redundantcostsplitandqualifications.

### 2026-11-05 - Authorized NVRHI/effects integration engineering handoff
Source complete a007d68/PR105: Experimental UI and supported shared GPU infrastructure across owned NR/J2/effect work, ambient occlusion retained Enhancements. Exact COMMS/HANDOFF and construction/docs/NVRHI-INTEGRATION-20261105.md preserve ownership and actual validation limits. Next finite action the team combines additive package/CMD, Cort game tests. Taskflow/D3D12MA remain a separate assessed proposal; Cort requested the team guidance, not automatic broad migration. No repeat CPU stage0 or extra audit hold.

### 2026-11-05 - D3D12MA + Taskflow integration COMPLETE
Cortauthoriseddecidedcombination, singlehandoffafterwholecompletion. commit 293f08a/runtimeef4d729 implements sharednative/NVRHIpooledbacking +fiveTaskflowconsumers, preservingcore. Full218213PASS5SKIP0FAIL, WARP7/7, nativeNVRHIOFF3/3, CI3SUCCESS. FinalCOMMS/HANDOFF and construction/docs/GPU-STACK-INTEGRATION-20261105.md authoritative. Nextfiniteaction the team combinedadditivepackageusingcurrentproductionadapter, Cortgamevalidation. No further the team implementation/reviewstage pending inthisincrement; earlierproposal-onlystatushistorical.

## 2026-11-06 Pacific — Current product requirement: display-mode-independent DLSS
Cort explicitly requires a GENERAL DLSS mechanism operating in windowed, borderless and fullscreen. This supersedes treating fullscreen as a single-game exception, optional future compatibility item or windowed-only acceptance. Keep physical presentation/window/monitor geometry separate from the actual scene/render-input extent; reuse the existing DLSS backend, presentation/proxy resources and coherent colour/depth/motion/jitter providers. Neither a smaller backbuffer alone nor an ignored virtual resize message proves a reduced 3D scene. Required result: real per-quality reduced scene inputs and full native output in all three modes, live transitions/nativeDLAA restore, correct SDR/HDR resources and submitted GPU lifetime. Reuse established components; no per-game offsets, forced window-mode workaround or wholly new upscaler. Automated tests must cover an engine that ignores window-size notifications and must verify scene dimensions/output delivery, not only allocation. The team owns common render/presentation integration; the team retains placement/motion and coordinates integration through COMMS. Actual game acceptance remains Cort's tests; current source is not reported as satisfying all modes.

### 2026-11-06 Pacific — Display-independent source engineering complete; Cort test candidate
PR113/runtime96b7634 (receipta8356bd) provides actualsmallercolour/depthsceneinputs independentlyofphysicalwindow/outputsize, reusingexistingLayer2/J2. Reproduced/fixed sourceoverwrite, drawforwarding/jitter andrender-aheadownership;the team presenterwitnessintegrated. Full224219PASS5SKIP0FAIL,production16PASS,WARP3PASS,retainedproxyresizePASS,installerfixture5PASS. AdditiveDocuments/NA-se5-scene-update.cmd prepared;previous1aa/originalrollback available; gameuntouched. NextfiniteactionCorttestQuality/Performanceinwindowed/borderless/fullscreenandcollectactualsource/outputevidence. Fake-modelproofnotgamequality/performanceclaim. The team newmenu-motiondiagnosticseparate/mainupdaterlefttohim;COMMSspecifiesmerge/config/ownership,noextrareviewgate. CIpublicSDKbootstrapretrypendingatmilestone,otherjobsPASS;latestCOMMSupdatesauthoritative.

### 2026-11-06 Pacific — Focused Sniper engine render-scale trace authorized
Cort assigns proper tracing from the setting/parsed value to the renderer's actual scale application. The team owns static/consumer/apply analysis and minimal reuse-based integration; the team recovers final old marker/mapped-read evidence and existing tracing tools, without duplicate hooks. Reuse settings_read_hook/live_driver and existing address-independent engine locator/dispatch machinery. No new renderer/tracing framework or speculative all-copy writes. Read-only executable/evidence work first; user retains game launch/control/live testing. Current scene callback8fa repair retained independently; this investigation does not erase its live acceptance limit.

### 2026-11-06 Pacific — Sniper native-scale trace completed; distinct from controller/live acceptance
commit 7ca7eef/PR114 finishes authorizedread-onlyconsumertrace onSE5+Resistance, exactreportSNIPER-NATIVE-RENDER-SCALE-TRACE-20261106. ReusedGhostPEanalysis; namedsetting -> appliedcache -> realsceneW/H -> nativeresourceupdate, helper+inlinecompilerforms. BothrealEXEsrecognized;10syntheticcasesPASS. Tiny marker quantized away; pendingdirty/nativeupscaleoverride/5%rounding must behandled at existingenginecontrollerseam. Standardwatchpointsetupready, notexecuted. No game/control/installer/runtimechange; noallmodes/liveDLSSclaim. The team recoversolderpilotreceiptsindependently. Do not restart numericscans/windowmessages orbuild anothercore. Preparedscene8fa remainsseparatelivetestcandidate; futureenginecontrolreusescurrentqueuedapply/J2andrequiresactualownerthread/dimensions/outputevidence, not another broad review.

### 2026-11-06 Pacific — Native engine scale controller packaged for user test
commit 8edb0bc/PR115complete: bothSnipernativeABIrelationshipsderived, engineownedexactscaleapplyandlive5modecontrols, existingJ2fulloutputhandoffgraphics/compute+merged/separate, preservedcurrent71motion/camera. ProductionbuildPASS,94uniqueaffectedPASS3unsupported16xMSAASKIP,5isolatedinstallerPASS. SE5DLSS/DLAA/sceneCMDsunifiedtoNA-SE5-native-scale-8edb0bc, previous/originalrollbackretained; gameuntouchedbyagent. NextfiniteactionCortlivewindowed/borderless/fullscreenqualitycontrolsandactualinput/output/pictureacceptance. Source/packagereceiptsCOMMSandSNIPER-NATIVE-SCALE-CONTROL-20261106. Do not addanotherframework/reviewcycle orclaimliveallgamescompatibilityfromfixture. The team latervelocity/flowprobechangesseparate, no CMDpointerrace.

## Final builds per game (Cort, 2026-11-13 07:01Z)

Cort: "Of each of those games, the final version declared to be workable should be labelled final, and merged, every version up to that point should be removed."

| Game | Final build | Label to create | Evidence | In the code line (56e49ef)? |
|---|---|---|---|---|
| Anno 1800 | e7529c3 | `final/anno-1800` | GameCheck verified; Cort: "the team fixed Anno" | yes |
| Sniper Elite 5 | 446a274 | `final/sniper-elite-5` | about 2 h, DLAA on 99.89% of frames | yes |
| Sniper Elite Resistance | 446a274 | `final/sniper-elite-resistance` | 99.6% of game frames | yes |
| Call of Duty WWII | fc0e6bd | `final/cod-wwii` | 96.3%, GameCheck verified | yes |
| Battlefield 4 | none yet | | 56e49ef staged, not run | |
| Hearts of Iron IV | none yet | | 496d691 staged, not run | |

Rule from now on: when a game gets a newer workable build, this row moves to it, the label moves, and the earlier packages for that game are removed. The finals are not yet on the consolidation branch or `main` (446a274 and e7529c3 sit on the line above it); merging them there is the step as merger.

### 2026-11-14 — WWII native-DX11 jitter task status

The authorized coordinate fix and 16-phase R2 implementation are complete, tested and staged at a11c167 (packaging a3183eb / PR 137). M is unchanged. Existing WWII update/results/rollback CMDs now point at the new package. Automated proof and reversible installer checks pass; actual WWII quality comparison is Cort's remaining test. No new engine route or game-specific jitter selector added. See COMMS/HANDOFF completion entry.

## Material WWII pilot correction — 2026-11-14 Pacific
The team e06f539 / PR142. Approved size remains v4 2x. Fixes native-only Experimental registration and matching materials uploaded after creation (actual 58313bb run: 302 no-creation-data, zero hashes). Seven automated CPU/menu/GPU tests pass, including actual prepared maps through delayed-upload paths and restoration; scratch package upgrade/rollback passes. Updated NA-WWII-MATERIALS-INSTALL.cmd and WWII updater. User owns live validation. No new models, full-game preparation or mutable-streaming guarantees added.

## 2026-11-15 — Rome II material work parallel to the 32-bit DLAA port
Cort wants preparation to avoid repeated game restarts. The team owns Win32/native capture plus x64 NGX companion. The team owns offline actual-asset inspection, existing-model material preparation, normal-distance previews and reversible packaging using established Total War tools. No duplicate port/render work. Prepare a small recognisable unit/environment pilot; preserve material-channel/mask semantics and account for the32-bit process. Combine first game package/test after offline checks, reuse live on/off where the port supports it; normal .pack hot reload is not assumed. Detailed split and evidence in the latest COMMS entry. No game deployment from this planning/preparation step.

## 2026-11-16 - Camera-independent DLAA implementation and audit in progress
Cort accepted the team runtime / the team independent tests and audit. The team branch team/project-thread-axt148 starts at shared b36d261, native DX11 first then DX12; base direct-NGX DLAA must not depend on camera discovery. The team first increment 5220d64 / PR144 adds passed CPU/GPU complete-motion and no-camera scene-selection regressions, with concrete provider/history/jitter handoff. Proposed API reviewed in COMMS with subpixel, cut/history and estimated-provenance corrections. No runtime completion or game-quality claim; no deployment. Preserve existing paths and core, use one focused final audit. Runtime implementation remains the next dependency.

### 2026-11-16 - Camera-independent runtime audit milestone
commit 8d0791b/PR146 completed hardware audit of firstDX11 runtime77afc711 and incomingDX12 9bc4bcd. DX11 realNGX camera-free startup and transition regressions pass; quantified motion/cost/scene-cut evidence in the audit report. DX12 needs R4private-recording reset (isolated fix verified byA/B/A) and R5submitted depth-evidence ownership before packaging; shared R1depth streak also needs correction. The team retains production, the team supplies regressions; R2subpixel quality and R3larger camera-fit failure remain explicit. No newreviewcycle or requestedusercapture, no deployment. Backward scene selection/partial-layer jitter remain later scope, not completed by this supplier change.

### 2026-11-16 - Camera-independent verification and precision milestone
The team c18ab226 fixes R1/R4/R5 verified on RTX5070Ti. The team d479be9/PR147 adds measured packed10 precision improvement using existing sharedflow machinery; final14/14 selectedCPU/GPUtests pass andD3D12validationerrors0. RealNGX direct/companion coldstart46/46camera-free deliveries; oldprivate-recording/depth-submission reproductions pass. The team can integratePR147; no newbroadreviewgate. R3existing1080pcamera-fit remains a separate failingcase, now isolatedtoflow-energyadmission beforephotocheck; precisiondoesnotfixit. No gamequality/universalqualification claim andnoinstaller/gamechange. Report construction/docs/CAMERA-PRECISION-VERIFICATION-20261116.md on dev/camera-precision-audit.

### 2026-11-17 - R3 and repeated-pattern total-motion audit
the team PR148 independently confirms commit 67fc050 explanation on GPU. Ordinarynon-repeating1080p fit passes; periodicsearch ambiguity remains an actualmotion defect inbothcamera-fit inputs andcamera-freeoutput. Four candidate localcompetition is supportedbytest-sideCPUexperiments onactualGPUdata, with reversepanandindependentregion counterexamples preventinga baremodalfix. The team ownsimplementation; the team'soptionalGPUregression is ready and intentionallyreduntilactualruntimecorrects it. No duplicatedproduction, no gamepackage/test, no claimchangingtheoldtestbound fixesit. See COMMS and FLOW-AMBIGUITY-AUDIT-20261117.

### 2026-11-17 - Shared frame-candidate correction verified on GPU
commit 0c0eacd/integrationc35747aa fixes reproduced R3 and repeating-motion ambiguity on RTX5070Ti. commit 5b828a7/PR149 restores strict1080pfit regression and registers/extends actualGPUambiguity tests; no production changes. Final17/17selectedCPU/GPUtestsPASS148.79s,0skip/fail; D3D12errors0; actualNGXcoldcamera0 direct+companion46/46delivery. Repeating6px11.97->99.97%correct,reverse7.11->99.88%,independentregion69.43->99.54%; markedmeasuredfarerrors0. GPUcost+.014-.022msordinary,+1.09-1.33msdifficult1080ppairs. Exactreport construction/docs/FRAME-CANDIDATES-GPU-VERIFICATION-20261117.md in PR149; COMMS has finalapproval and optionalexactcostshortcut for the team. No game/installeractions, no universal/livequalityclaim. Audit complete; the team retains production/integration, Cort retains game testing.

### 2026-11-17 - Optimized frame candidates verified
commit 3621e3a GPUrerun approved; the team receipt e24d9d6 on dev/candidate-parallel-gpu-audit. Strictdefault/1080p/ambiguity3/3PASS35.94s, zeroD3D12errors, all16candidate-count/support and printedmotionrows equalpreviousverifiedbuild. Difficult1080paddedGPUcost now.087-.259ms (78-93%less); ordinary.064-.067ms (~.05mshigher) disclosed. Report appended FRAME-CANDIDATES-GPU-VERIFICATION-20261117.md. No runtimeedits/gameactions or newreviewgate; the team ownscombinedintegration/package. Prior17test/realNGXevidence retainsitsoriginalbuildattribution.
