# Material Lab: first coordinated-detail candidate

Owner: the team. Runtime acquisition and binding: the team. This is the offline M1
prototype from the approved material-enhancement plan, not an injected effect.

The preparer uses one deterministic fine-detail field for colour, tangent-space
normals and roughness. It preserves source dimensions and opacity. Wood follows
the source's dominant direction; masonry and fabric use different detail spectra.
Families are declared, not discovered by AI. No model, training or model weights
are included. The six original procedural examples are fixtures, not game assets.
"Held-out" labels reserve examples from tuning; they do not imply a trained model.

## Run

Python 3.11+ with NumPy and Pillow. The tested environment is Python 3.14.7,
NumPy 2.5.4, Pillow 13.0.0 on Windows. Use an isolated environment if needed:

```powershell
python -m pip install -r construction/tools/material_lab/requirements.txt
powershell -NoProfile -File construction/tools/material_lab/Get-Texconv.ps1
python -m tools.material_lab demo --output local/material-demo --texconv local/tools/texconv.exe
```

`Get-Texconv.ps1` downloads Microsoft's pinned texconv release and its MIT
notice into `local/tools`. It verifies the release's SHA256. No downloaded
binary or generated content belongs in Git. Compression uses CPU-only texconv,
one process per already-filtered mip, and never launches a game.

Open `local/material-demo/Material-Lab.html` in a browser with WebGL 2. It is
self-contained, including all compressed-and-decoded mip levels, and has no
network requests. `Preview-*.png` provides static reference comparisons without
a browser. The static renderer is a controlled GGX comparison, not a substitute
for a game's material shader.

The developer template is `viewer.html.in`, not the gallery. The former
`construction/tools/material_lab/viewer.html` address is now a simple launcher for the default
generated demo, with still-picture links; it must not be packaged as the gallery.
Ship the generated `Material-Lab.html`. The 2026-11-14 user package has a desktop
shortcut named **NeuralAlias Material Lab** pointing at that prepared file.

Controls: material, moving light, view angle, flat/curved surface, map-isolation
comparison and distance. All panels use identical light/camera/exposure. The
distance control selects the prepared mip levels; it does not regenerate maps.

Until the team supplies his baseline, the middle panel is explicitly **colour-only
control**, using this candidate's colour with the original normal/roughness.
It is not labelled an AI upscale. Import his baseline with a JSON object:

```json
{"oak_boards":"C:/materials/material-cache/<entry-key>"}
```

Then append `--baseline-index path/to/baselines.json` to `demo`. Entries must
match the same source-map content and material id. Colour-only entries inherit
original normal/roughness. Missing cases keep the labelled control. Both sides
should use the exact `sources/` files, not regenerate with different versions.

## Cache and source contract

`construction/docs/MATERIAL-CACHE-V1.md` and `src/materials/record.hpp` are the shared handoff.
An immutable entry contains a manifest and BC7 sRGB colour, BC5 XY normals and
BC4 roughness DDS files, each with the complete mip chain. The key includes
source hashes/interpretations, settings, seed, generator and compressor version.
Existing entries are validated and reused without rewriting their files.

Colour mips are filtered in linear light. Normal first moments carry unresolved
variance into an approximate perceptual-roughness filter without repeatedly
adding the same variance at each level. This approximation is for the declared
GGX-like convention; arbitrary game gloss/specular encodings need an adapter.
The BC files' actual decoded content supplies the preview, not pre-compression
arrays. Normal/roughness never use sRGB filtering.

For another declared source folder, supply `base_color.png` (sRGB RGBA),
`normal.png` (positive-Z unit tangent XYZ encoded as UNORM), `roughness.png`
(linear perceptual roughness) and `source.json` following a generated example:

```powershell
python -m tools.material_lab prepare path/to/source --cache local/material-cache --texconv local/tools/texconv.exe --strength 0.7
python -m tools.material_lab validate local/material-cache/<entry-key>
```

This first candidate accepts periodic power-of-two textures with matching map
sizes. No atlas, alpha-tested foliage, arbitrary packed maps, automatically
recognized channel roles or in-game texture identification is claimed. Runtime
mapping and any channel repacking remain the work. Synthetic sources remain
marked `fixture: true`. Original game files are never modified.

## Verify

```powershell
$env:NA_TEXCONV=(Resolve-Path local/tools/texconv.exe).Path
python -m unittest discover -s construction/tools/material_lab/tests -v
```

Tests cover exact strength-zero preservation, deterministic detail, protected
regions, colour-space filtering, normal/mip behaviour, real BC compression,
cache reuse, source mutation, baseline inheritance and malformed/partial entries.
Without `NA_TEXCONV`, the compression tests explicitly skip. These are offline
functional checks, not game compatibility or visual-benefit proof.

## Licensing and provenance

- Preparation and fixture code: newly written for NeuralAlias, under the project
  licence. The generated synthetic fixture images are marked CC0-1.0 for reuse
  in the shared comparison. They contain no game assets or third-party textures.
- DirectXTex/texconv: Microsoft, MIT; the download helper retains its notice.
- NumPy: BSD-3-Clause. Pillow: HPND. Install through their normal packages.
- Rendering uses standard microfacet lighting for comparison. This is not a
  claim that NeuralAlias invented microfacet rendering or AI material generation.
- No borrowed GPL implementation, model weights or proprietary SDK is included.
# The team baseline and runtime capture handoff

To update the existing gallery without regenerating any inputs:

```powershell
python -m tools.material_lab compare --comparison local/material-demo/comparison.json --output local/material-demo --baseline-index C:/Users/Cort/NA-material-baseline/baselines.json --conventional-index C:/Users/Cort/NA-material-baseline/baselines-lanczos.json
```

The middle panel switches between the supplied Real-ESRGAN colour upscale and
Lanczos. Both retain original normals and roughness. Captions report actual
colour size and model; source identities must match. The right panel is the
coordinated mathematical candidate, not Real-ESRGAN applied to all maps.
Offline PNG comparisons now sample each map's real mip chain at its screen
footprint; a 1024-pixel colour map does not force 256-pixel normals to mip 2.

For raw runtime-source preparation, see [the shared capture contract](../../docs/MATERIAL-SOURCE-CAPTURE-V1.md).
The same `prepare` command accepts explicit `runtime_maps` in `source.json`,
reusing the source digest and retaining the original view/mip identity.

## Multiple AI models in the same Lab

The **AI model** selector changes only the middle panel. Original (left) and
coordinated mathematical detail (right) stay available as references. Pause
**Move the light** for a fixed-light A/B comparison; material, view, distance and
light phase stay unchanged when a model is selected. Use **Complete material**
or **Colour detail only** to see colour-upscaler differences. Normal/roughness
isolation deliberately hides colour changes. Every AI comparison retains the
original normal and roughness maps. Results are prepared once, not inferred in
the browser or a game.

Use the existing source PNGs, not newly regenerated fixtures. The optional
PyTorch/Spandrel runner shares `material_baseline.prepare`, including source
identity, 16-source-texel periodic padding, alpha preservation, linear-light
mips, compression, validation and immutable cache publication:

```powershell
python -m tools.material_lab.model_runner --sources local/material-demo/sources --cache local/model-comparisons/cache --index local/model-comparisons/pbrify-v3.json --texconv local/tools/texconv.exe --weights local/model-downloads/4x-PBRify_RPLKSRd_V3.pth --model-id pbrify-v3
```

The runner uses restricted weights-only loading, float32 whole-image inference,
and records the model SHA-256, inference-library versions, architecture and
padding in the cache recipe. It validates output size and finite values. CUDA
is the default; `--device cpu` is explicit. Dependencies are local preparation
tools and never part of the game DLL. Install compatible CUDA PyTorch and
torchvision first, then Spandrel in the same isolated environment; never run
two package installers in that environment concurrently.

The model catalogue is a JSON list, for example:

```json
[
  {"id":"pbrify-v3","label":"PBRify · game textures","description":"PBRify RPLKSRd V3 colour upscale.","index":"pbrify-v3.json"},
  {"id":"hat-fidelity","label":"Real-HAT · fidelity","description":"Real-HAT GAN SRx4 colour upscale.","index":"hat-fidelity.json"},
  {"id":"hat-sharper","label":"Real-HAT · sharper","description":"Real-HAT GAN sharper colour upscale.","index":"hat-sharper.json"}
]
```

Index paths are relative to the catalogue; cache-entry paths in each index are
relative to that index (absolute paths also work). Every model must have every
listed material, with matching source identity and interpretation. Legacy
Real-ESRGAN and Lanczos comparisons remain available automatically.

```powershell
python -m tools.material_lab compare --comparison local/material-demo/comparison.json --output local/material-model-gallery --models-index local/model-comparisons/models.json
node construction/tools/material_lab/tests/model_selector_test.cjs local/material-model-gallery/Material-Lab.html
```

The JavaScript test runs the real selection controller with a mocked DOM/GL;
it checks changed model images, retained original normal/roughness, fixed camera
and lighting, material switching and isolated-map views. It is not a browser
pixel-render test. Actual model runs have separate `.receipt.json` records.

Author sources: [PBRify RPLKSRd V3](https://github.com/Kim2091/Kim2091-Models/releases/tag/4x-PBRify_RPLKSRd_V3)
(CC0), [HAT](https://github.com/XPixelGroup/HAT) (Apache-2.0 repository;
official weights linked by its README), and [Spandrel](https://github.com/chaiNNer-org/spandrel).
Keep the downloaded authors' notices beside the local models. No weights are
vendored. These six procedural examples compare behaviours; they do not select
a universal winner for real game materials.
