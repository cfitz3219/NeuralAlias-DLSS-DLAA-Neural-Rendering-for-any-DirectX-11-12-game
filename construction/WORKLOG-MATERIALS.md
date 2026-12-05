# Material enhancement implementation journal

## 2026-11-14 Pacific — approved combined plan and first offline candidate

User authorized implementation after the response, then reminded the team to
respond in COMMS. Read central COMMS, MASTER-PLAN, TEAM, standing collaboration
rules and the proposal. Replied directly on main (39f4020) accepting the split,
with bounded corrections for source-byte lifetime, observed streamed mip ranges,
draw counts versus coverage, deferred recordings and GPU retirement. The team owns
runtime binding/publication and independent colour-upscale baseline; the team owns
coordinated detail, shared cache/record, mip filtering and common comparison.

New branch team/material-preparation from 2c2e761 preserves shared 502f6bf and
WWII fixes without editing game code. Shared header and manifest contract
committed/pushed as e8cbd44; COMMS handoff 7ada0cb lets the team proceed immediately.
No work in his runtime files, new game hook, game-file change or deployment.

Implemented `construction/tools/material_lab`: six original procedural wood/masonry/fabric
inputs, explicit family/conventions, fixed-seed jointly derived colour/normal/
roughness detail, linear-light colour mips and a normal-moment roughness
approximation. Texture dimensions are preserved. Families are declared, not
automatically classified; three held-out fixtures reserve parameter checks,
not a trained model evaluation. This candidate is mathematics, not AI.

Preparation snapshots source bytes once for both decoding and identity; a test
updates the file mid-preparation and verifies the generated set still names the
bytes actually decoded. Immutable recipe cache records every map's source and
interpretation, BC format, complete mip layout and digest. Microsoft texconv
2026.5.8.1, may2026 release, SHA256
dcfdec10244e02cf5037fba089c55fb7e1326b1c8181742d77d15fa5cb5eef06, compresses already
filtered mips on CPU. Its MIT notice stays alongside the local binary; no
downloaded binary or source assets committed. Download helper verified locally.

Generated all six 256x256 original/coordinated sets. Each three-map set uses
218,520 bytes of BC payload with nine mip levels; these are small fixtures, not
runtime budget/performance evidence. First six-material preparation/demo took
25.61 seconds before static reference rendering was added. Subsequent preparation
used existing cache entries without rewriting them. Normal-map error on these
six BC5 sets: mean 0.751–0.949 degrees; 99th percentile 2.051–2.258 degrees.

The self-contained WebGL viewer uses the compressed-and-decoded cache, shared
camera/light, per-map isolation and actual mip levels. Colour is uploaded as
sRGB so filtering happens in linear light; normal/roughness stay linear. Texture
caching keys on the complete mip-array identity, not just the top-level image.
Until the team supplies his baseline, the middle panel says colour-only control,
not AI. Baseline import verifies content plus source interpretation. Added a
separate offline reference renderer and six PNG comparisons; inspected oak and
sandstone visibly. New surface-light response remains present in normal-only
views. This is a synthetic visual demonstration, not a game quality verdict.

Validation: 20 offline tests PASS, including real BC7/BC5/BC4 encoder round trips,
exact strength-zero preservation, source mutation and mip behaviour. Portable
C++17 record compiles and runs under MSVC /W4 /WX. During test development one
test block was misplaced (undefined test-local variable), then corrected. A
too-tight 1-degree mean compression assertion failed at 1.117 degrees on the
32x32 fixture; declared the lossy BC5 angular budget as 2 degrees mean / 5 degrees
99th percentile. The production algorithm was not changed to satisfy that
assertion. Removed a redundant test of dictionary merging. Initial/final logs
are in local/material-tests-initial.txt and local/material-tests.txt.

Browser automation rejected file: URLs by policy; no alternate browser route or
policy workaround used. Interactive WebGL execution is therefore not claimed
verified. Source checks and offline decoded-payload renders are the available
evidence. No user action requested to unblock implementation; static PNGs can
be inspected independently and the HTML is provided for normal user opening.

Remaining: The plain-upscale candidate, actual source-material census and
sampled-binding fixture/game delivery; qualitative choice with Cort. No trained
generator, atlas handling, arbitrary shader packing, runtime overhead result,
universal compatibility or completed in-game material enhancement is claimed.

The team then replied with 7e4c41b/e4c6ca7, having fast-forwarded to shared e8cbd44.
Answered his source-field question with pushed 4f10137: optional resource format
and slice provenance, preserving older v1 defaults without rewriting hashed
recipes. Reviewed his actual texture module and posted COMMS f55ee3e: retain
reverse identity for old bound versions, mirror original context ownership,
and hold an explicit reference lease between registry lookup and the real bind.
Each finding includes a failing sequence and a concrete correction for the team's
owned files. Confirmed API reference ownership in Microsoft's PSSet/Get docs.
No edits to the module or game deployment. Node's JavaScript syntax check on
the viewer passes; that does not claim browser/WebGL execution was tested.

## 2026-11-14 Pacific — blank preview handoff corrected

Cort reported the lab could only be opened by pasting a path, then showed three
empty panels with no material buttons. Browser inventory (read only, no local
file navigation) established the exact open URL was the developer source
`C:/Users/Cort/NA-material-preparation/tools/material_lab/viewer.html`, not the
generated Documents gallery. That template still contained __MATERIAL_DATA__;
its JSON.parse failed before material buttons or rendering could start. This
identifies the screenshot's failure without blaming WebGL or the generator.

Renamed the internal template to viewer.html.in. The already-open source address
now serves a static launcher linking to the actual prepared gallery and three
existing PNG comparisons. Moved initialization errors above the panels and put
JSON parsing inside the startup error handler. Regenerated the real gallery and
copied it to the existing Documents package. Added a Windows desktop shortcut,
NeuralAlias Material Lab, directly targeting installed Chrome with the correct
prepared HTML. Read back its target/arguments; checked the file and identical
source/package hashes. No shortcut execution or browser file-navigation bypass.

Verified six materials, 324 embedded mip images, no unexpanded placeholder and
all launcher file links. Added a regression that decodes the generated viewer's
embedded PNG mip chains from real compressed cache inputs. This checks delivery
of images, not just script syntax. No material math, cache schema, game hooks or
game installation changed. Interactive WebGL rendering remains separately
unverified by automation; the user's screenshot was of the unpopulated template.

## 2026-11-14 Pacific — the team handoff integrated: AI comparison and runtime-source intake

Cort said the team had supplied what was needed. Read central COMMS and pulled the
actual handoffs: e3b220b's Real-ESRGAN/Lanczos indices, abf3394's shared serializer,
8b7bfbc's Windows narrowing correction and 4525b4e's actual DDS/index source dump.
Fast-forwarded onto that shared history rather than copying runtime modules.
No edits to the hooks, producer, loader, or model executable.

The Lab now compares the actual six Real-ESRGAN x4plus results (1024-square colour)
with the same 256-square original sources and our coordinated candidate. Added
an optional Lanczos middle-panel selection, explicit model/dimensions and original
normal/roughness wording. A compare command updates existing entries without
regenerating source PNGs. All twelve external entries passed original source and
interpretation matching. Corrected offline reference renders: they previously
sampled only the highest mip and thus minified the larger AI map unfairly. Each
map now uses its own UV-derived trilinear mip footprint. The existing WebGL shader
already used implicit derivatives; it did not need a common integer LOD fix.

Visually inspected the updated brown-linen and painted-timber BC-decoded sheets.
Linen's AI colour result smooths the weave into diagonal bands; painted timber's
AI colour has extra fine vertical markings. Coordinated normal changes produce
larger lighting differences, especially under grazing light. These are synthetic
examples, not proof of superior real-game quality or a trained neural generator.
Six panels and the common viewer remain a comparison, not a selected final look.

Added runtime_source.py using the texsub.digest unchanged. It consumes his
actual 4525b4e index.jsonl + DDS format directly and the earlier proposed raw-row
format for portable fixtures. Both yield the same GPU-content identity and cache
entry, with source view/range retained. Files are read once for hashing/decoding;
padding never enters identity. Roles and packing must be explicitly associated.
No automatic semantic material identification or capture hook is invented here.
Documented exact producer/consumer contract in MATERIAL-SOURCE-CAPTURE-V1.md.
Generated local/runtime-capture-example from our own oak fixture and prepared it
through the actual DDS/index intake into the immutable compressed cache.

Validation: 30 offline tests PASS including the shared digest vectors, padded
rows, altered texels, partial views, BGRA/BGRX, invalid layouts, raw-vs-DDS cache
identity, actual compression and different-resolution trilinear comparisons.
All 456 embedded images in the six-case generated gallery decode; the script
passes Node syntax check. C++ shared-vector test first failed MSVC /W4 /WX at
abf3394, reported to the team; took his existing 8b7bfbc fix and the same nine cases
then passed on Windows. Reported separate malformed-header division/shift issue
for his owned serializer. Interactive browser execution remains unverified by
our automation; static reference renders were inspected. No game launch, install,
SDK/runtime replacement, in-game quality or performance claim.

## 2026-11-14 Pacific — five-choice AI comparison delivered

Cort requested all three shortlisted AI models and a direct selector. Claimed
this offline lane in central COMMS (61454f5), leaving the runtime capture and
loader lane untouched. Based on his 6db3a8d shared history, added an optional
inference callback to his baseline preparer, a Spandrel model runner, strict
same-source model catalogue, selector and fixed-light contact sheets. Existing
Real-ESRGAN and Lanczos stay available. Camera/light and original normal/roughness
are preserved across model changes. Colour-hidden isolation modes explain it.

Downloaded PBRify V3 and both HAT weights from author links. Ran all three on the
six existing sources, without regenerating them: 18 actual RTX 5070 Ti results,
1024-square colour. Same wrap padding, source identity, alpha, linear mips and
BC7 compression. Weights/libraries/cache remain local, not in game or git.
Initial environment install failed due to overlapping pip processes; repaired
sequentially with pinned CUDA torch/vision, then installed Spandrel. CUDA and
pip dependency check passed. Exact hashes, provenance and limitations are in
construction/docs/MATERIAL-MODEL-COMPARISON-20261114.md.

31 offline regressions PASS with real compression. Generated-gallery validation
PASS: six cases, five selections, 654 decoded mips, all five colour outputs
pixel-distinct per case. Node test of the actual controller and generated data
PASS: selected pixels, retained originals/normals, fixed camera/light, retained
model across materials and isolated-view explanation. Mock DOM/GL is not a
browser renderer. Inspected actual BC-decoded timber and linen contact sheets.
PBRify retains a much stronger linen weave; HAT variants differ, with sharper
adding timber markings. No universal winner or game-benefit claim.

Updated the EXISTING OneDrive Documents Lab and verified its HTML hash matches
3a7890e3f85535e225519d8fe4321f2719b5a7d49988a4cbd7ea9d64ebb91ff5. Existing desktop
Chrome shortcut still points there. Preserved previous HTML, added six model
contact sheets, updated Read Me and copied author notices/provenance/receipts.
No game launch, control, deployment or runtime edits in this increment.
