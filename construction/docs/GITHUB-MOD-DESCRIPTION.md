> **Purpose:** Approved description for the NeuralAlias GitHub page and mod download pages.
>
> **Release status:** Written for the completed product. AMD FSR integration and the single-download package are release targets; check the actual release before publishing.

# NeuralAlias: Bringing DLAA Into the Game

Getting NVIDIA DLAA and advanced upscaling working in a game that was never built for them is no small feat. Games keep their rendering data inside their own pipelines, and every engine handles it differently. NeuralAlias was built to reach into that process, find what it needs, and bring these technologies into games without the developers having to build them in themselves. That is an ambitious piece of engineering, and we’re proud of it.

DLAA uses AI to smooth jagged edges while working at the game’s native resolution. To do that well, it needs more than a finished picture: it needs to know where things are and how they move from one frame to the next. NeuralAlias looks for the scene image, depth, and motion information inside the rendering process, and works to reconstruct missing information when it can.

At the center is **the Referee**, our proprietary decision-making system. It watches how a game renders, evaluates the scene information NeuralAlias gathers, and helps get the right inputs to NVIDIA DLSS or AMD FSR. It helps determine the right moment and place to run the reconstruction, then guides the enhanced image back into the game’s rendering pipeline. The Referee can compare the result with what actually reaches your screen and adapt its choices. The goal is for the enhancement to work as though it belongs in the game from the start.

One particularly important piece is **jitter**. Despite the name, this is not a screen shake. It means shifting the game’s sampling position by a tiny fraction of a pixel from frame to frame and telling DLAA exactly what changed. That gives DLAA more information to work with as it combines frames, helping it produce smoother edges and more stable fine detail.

After DLAA, NeuralAlias can apply our own modified version of AMD’s **sharpening sharpening** as a finishing pass. We added our own adjustments, including depth-aware handling around edges, and give players control over the strength. The goal is to bring back clarity without turning the whole picture into an oversharpened mess.

Another advantage is simplicity. Many graphics enhancement mods rely on ReShade or other external tools, and DLSS5OneClick’s standard setup uses ReShade. NeuralAlias doesn’t require ReShade or any separate third-party downloads. Everything you need comes in one package, so you can install it and get to playing without hunting down extra software.

DLSS5OneClick takes a different approach. In games without built-in DLSS, its feeder can work from an already-rendered image, using depth and estimated motion, with its normal DLAA feed running without rendered subpixel jitter. It can also use a game’s native DLSS when available, so it would be unfair to say it simply pastes an effect over every game. And DLSS 5 neural rendering—which focuses on lighting and material appearance—is a different feature from DLAA. NeuralAlias gives DLAA a deeper connection to the rendering process, creating a stronger foundation for a clean, stable image—especially when it comes to fine details and motion.

When motion, depth, jitter, exposure, or the placement of an effect is incomplete or incorrect, players can encounter:

- **Shimmering and flickering:** fences, wires, foliage, distant details, or shadows seem to sparkle or dance.
- **Ghosting and trails:** moving characters, vehicles, or objects leave faint afterimages.
- **Smearing and warping:** details stretch or appear to ripple during movement.
- **Crawling or disappearing detail:** thin lines and textures seem to shift, break up, or pop in and out.
- **Softness and lost detail:** the image looks blurry, especially around motion and fine geometry.
- **Halos or doubled edges:** outlines around objects look bright, distorted, or duplicated.
- **Unstable lighting and reflections:** highlights, water, shadows, or particles can pulse or appear to boil.
- **Brightness and color problems:** incorrect exposure information can contribute to banding or delayed brightness changes.
- **HUD and text artifacts:** interface elements can blur or distort if they are processed with the scene.

These are possible symptoms, not a promise that every game using OneClick will show them. They can also occur with NeuralAlias or other reconstruction methods when the inputs or placement are not right.

NeuralAlias brings DLAA and upscaling to games that did not originally have them, and that is something worth celebrating. It is not perfect: different games can still expose visual problems or need their own fixes and patches. But building a system that works with a game’s rendering process, supplies meaningful data, and adapts through the Referee is a big step toward making these technologies available where they were never intended to run.

## Sources

1. [NVIDIA DLSS Programming Guide](https://github.com/NVIDIA/DLSS/blob/main/doc/DLSS_Programming_Guide_Release.pdf)
2. [DLSS5OneClick project](https://github.com/faisalkindi/DLSS5oneclick)
3. [DLSS5-Feeder project](https://github.com/jlrouzies-fr/DLSS5-Feeder)
4. [NVIDIA: DLSS 5 with 3D-Guided Neural Rendering](https://developer.nvidia.com/blog/whats-new-for-game-developers-dlss-5-with-3d-guided-neural-rendering-nvidia-ace-updates-and-new-rtx-kit-capabilities/)
5. [AMD FidelityFX Super Resolution 1.2: sharpening](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-spatial/)
