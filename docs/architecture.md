# How NeuralAlias works

A map of the program in plain words: what happens to a frame, who decides, which rules must never break, and what the
short names in the code mean. When this page and the code disagree, the code is right and this page needs a repair.

- [One frame, start to finish](#one-frame-start-to-finish)
- [The Referee](#the-referee)
- [The routes](#the-routes)
- [Quality and Performance](#quality-and-performance)
- [The installer](#the-installer)
- [Rules that must never break](#rules-that-must-never-break)
- [Where things are](#where-things-are)
- [Glossary](#glossary)

## One frame, start to finish

The program is one file, `dxgi.dll`, in the game's folder. Windows loads it with the game because every DirectX game asks
for a file of that name. It passes the game's calls on to Windows and listens in between.

```mermaid
flowchart TD
    A[Game draws its 3D scene] --> B[Watch: which picture is the scene, which is its depth]
    B --> C{Everything needed is there and belongs to this frame?}
    C -- no --> X[Leave the frame exactly as the game drew it, and log why]
    C -- yes --> D[Work out how each pixel moved since the last frame]
    D --> E[DLSS or FSR rebuilds the picture, then sharpening]
    E --> F[Put the result back where the game expects its scene]
    F --> G[Game adds its effects and HUD]
    X --> G
    G --> H[Presenter: Frame Generation if on, our menu, then the screen]
    H --> R[Referee samples what went in and what reached the screen]
    R -. better choices for the next frames .-> B
```

1. **Watch.** The program notes what the game draws and into which pictures. The picture that most of the 3D world is drawn
   into, together with a matching depth picture, is taken for the scene. It never looks at the game's name.
2. **Shift.** The scene is drawn a fraction of a pixel to the side, a different fraction each frame. DLSS needs these
   slightly different samples to rebuild fine edges. This is called jitter.
3. **Take the scene before the HUD.** On DirectX 11 this is just before the game first reads its finished scene. On
   DirectX 12 a small piece of work of ours goes in right after the game's last scene work.
4. **Measure motion.** DLSS must know where every pixel was one frame ago. The pictures themselves are compared (optical
   flow). A camera found in the game's data makes this better, but it is a bonus: without one, DLAA still runs.
5. **Rebuild.** DLSS or FSR gets the scene, its depth, the motion and the shift. The result is sharpened and put back, and
   the game carries on as if it had drawn it.
6. **Show.** The presenter adds generated pictures when Frame Generation is on, draws our menu, and shows the frame.

DLSS runs on DirectX 12 inside NeuralAlias. For a DirectX 11 game the pictures are shared with a DirectX 12 device of ours
and shared back. The game itself stays a DirectX 11 game.

## The Referee

The Referee is the part that checks whether the program's own choices were right, by looking at pictures and not by trusting
the game. A few times a second it takes small samples of what DLSS was given and of what reached the screen, and asks:

| Question | If the answer is no |
|---|---|
| Does the picture DLSS worked on look like the screen? | We may have picked a side picture, such as a shadow map. Another candidate can be tried. |
| Is the screen closer to DLSS's result than to the picture before it? | The game may be throwing our result away. |
| Does the motion explain how the picture changed? | The camera or the motion source is wrong. |
| Did the picture shift by the amount DLSS was told? | Some of the scene was drawn without the shift. |

How it decides:

- **Measure, try, compare, keep or take back.** A change is tried for a short time, compared with what was there, and stays
  only if the picture proves it better.
- **One experiment at a time.** The coordinator makes parts wait for each other, so no part judges another part's test. After
  a failed experiment the next wait gets longer.
- **A wrong camera is dropped, not obeyed.** It has to disagree with the pictures for a lasting stretch. A dropped camera is
  still scored and can come back. Pictures changed by our own experiments don't count as evidence.
- **The motion engine is chosen once per installed game.** NVIDIA's comes first. AMD's takes over if NVIDIA's cannot run,
  gives motion that too often fails the check against the pictures, or costs far more than AMD's does in a trial. The two
  never run together or take turns.
- **What worked is remembered** per game. Memory only changes what is tried first; it still has to prove itself.
- **A sample that does not match the screen is a hint, not a stop.** By itself it never switches DLAA off.

The decisions are in `src/core/referee*.hpp`. They contain no DirectX, so tests can run them on any computer.

## The routes

A route is a way into the game. The installer writes the choice into the settings file.

| Route | For | State |
|---|---|---|
| **Native DirectX 11** | DirectX 11 games. The game keeps its own DirectX 11 device. | What the installer uses |
| **DirectX 12** | DirectX 12 games, and games that offer both. | What the installer uses |
| DirectX 11 through DirectX 12 (`on12`) | The older way for DirectX 11: Windows translates the whole game to DirectX 12. | In the program, off |
| FSR and XeSS interception | Games with FSR or XeSS, replaced by DLSS. | In the program, off |
| 32-bit companion (`dlaa_remote`) | 32-bit games. A 64-bit helper runs DLSS for them. | Not in the download; the installer refuses 32-bit games |
| Vulkan (`src/host_vk`) | Vulkan games. | A separate file, off, not in the download |

DirectX 11 and DirectX 12 games need two different builds of `dxgi.dll`; see the
[release checklist](release-checklist.md).

## Quality and Performance

DLAA rebuilds the picture at full size. The two levels give DLSS a smaller picture, so the card has less to draw:

1. **Smaller window**, tried first. The game is told the screen is smaller, draws everything small, and DLSS enlarges the
   finished picture. `native_present/small_window.hpp` watches it and gives up when the game does not follow, stops
   responding, or is slower than DLAA.
2. **The Fold**, the fallback. The game keeps its full size, but its 3D scene is shaded in blocks of two pixels (Quality) or
   four (Performance). One pixel of each block goes to DLSS.

Asking for a level never quietly gives DLAA. Going from the first way to the second happens only after the full size is
back, so both are never on at once.

## The installer

The window (`installer/app`, `installer/ui`) finds games and shows what is possible. The work in the game's folder is done by
one script, `installer/engine/na-engine.ps1`. An install either finishes completely or is undone.

1. **Check, change nothing.** The game is closed. The files of the download match their SHA-256. The game and our program are
   both 64-bit. Nothing of ours or another add-on's is in the way.
2. **Write the record.** `%LOCALAPPDATA%\NeuralAlias\runs\<game>\manifest.json` lists every file that will be added and its
   fingerprint, before the first one is copied.
3. **Copy**, without ever overwriting.
4. **Check** every copied file. If anything fails after step 2, everything on the record is taken out again.

Uninstall reads that record. It stops without removing anything if the record names a file that cannot be ours, or if one of
our files was changed by somebody else. The settings file may change, because the menu saves into it. If the record is lost,
only files that are certainly ours are removed, and the log names what was left.

Once a day the installer asks GitHub for the newest release of this project. It shows a link if that release is really newer
than the installed build. It downloads nothing.

## Rules that must never break

Read these before changing anything. Most have an automatic test; see [tests/README.md](../tests/README.md).

**The picture**

1. **Fail safe.** If anything needed is missing or in doubt, the frame stays as the game drew it, and the log says why.
   What stopped after a failure starts again by one shared rule (`core/door.hpp`); no part keeps a "failed" flag of its own.
2. **Never use inputs that don't belong together.** Scene, depth, motion and shift must describe the same frame at the same
   size. Missing pictures, impossible sizes and numbers that aren't numbers are refused before DLSS sees them.
   Everything made for a picture carries that picture's number and is asked for by it (`core/picture_stamp.hpp`).
3. **Start the history over when the picture really starts over:** another scene, another size, a cut, a long gap. A gap of up
   to 4 frames keeps it. On DirectX 12 it is up to 32 while the same scene stays selected, because the last camera is still
   exactly the frame DLSS last used. Restarting without a reason is a fault too: it shows as a flicker.
   Who restarts DLSS says so once in `host_dx12/history.hpp`; Frame Generation, Neural Rendering and the Referee hear it there.
4. **Motion points from now to before.** A motion vector is the previous position minus the current one, in pixels, right and
   down positive, without the jitter.
5. **A camera is optional.** DLAA must run without one.
6. **DLSS on every frame.** A route that serves every second frame flickers.

**The game**

7. **Never act on another device.** Video players, overlays and our own work use DirectX in the same process. Only the game's
   own device counts. When the game itself moves to a new device or queue, DLAA follows (`core/source_follow.hpp`).
8. **Let go before a resize.** Everything we hold of the game's screen buffers is released before `ResizeBuffers`. One held
   buffer makes it fail, and the game may crash.
9. **Never make the game wait** for the graphics card or for first-time set-up inside its own calls. Slow set-up has its own
   thread.
10. **Put everything back.** Every DirectX setting we touch in the middle of a game's frame is restored.

**Every game**

11. **No game names in decisions.** Describe how a game behaves, and cover every game that behaves that way.
12. **DirectX 11 and DirectX 12 get the same features.**
13. **A repair for one game must not cost another.** When two kinds of game need different things, keep both as named variants
    and let a measurement choose.

**The player's computer**

14. **Only add, never overwrite.** Write it down first. Uninstall removes exactly what was added.
15. **Refuse games that have their own DLSS,** and folders where another add-on already sits.
16. **Anti-cheat gets a warning, never a block:** the player is told not to play online with NeuralAlias installed.
17. **Only offer a really newer release of this project, as a link.** Never download or replace anything by itself.
18. **Keep old settings files working.** Renaming a setting needs a step that reads the old name, and a test.

## Where things are

| Folder | What it holds |
|---|---|
| `src/core` | Decisions and maths without Windows. The easiest part to test. |
| `src/runtime` | The `dxgi.dll` front door: passes calls on and starts the rest. |
| `src/providers` | Finding the scene, the depth and the camera from what was watched on DirectX 12. |
| `src/host_dx12/observe` | Watching DirectX 12 games (`producers.cpp`, and one `producers_*.cpp` for each part of the work). |
| `src/host_dx12/native11` | Watching DirectX 11 games (`provider.cpp`, and one `provider_*.cpp` for each part of the work). |
| `src/host_dx12/j2` | DLAA for DirectX 12 games (`live_dlaa.cpp`, and one `live_dlaa_*.cpp` for each part of the work), plus motion, sharpening and the HUD parts. |
| `src/host_dx12/native_d3d11` | DLAA for DirectX 11 games. |
| `src/host_dx12/dlss`, `fsr316` | Talking to DLSS and to AMD FSR. |
| `src/host_dx12/nvof`, `ffx_flow` | The two motion engines: NVIDIA's and AMD's. |
| `src/host_dx12/overlay` | The menu and the presenter. |
| `src/host_dx12/fg`, `nr`, `latency` | Frame Generation, Neural Rendering, the frame pacer. |
| `src/host_dx12/capture`, `diag` | The Referee's samples, recordings, logs and crash notes. |
| `installer` | The installer window, its page and the install script. |
| `tests` | The automatic tests. |

The three watching and DLAA files above are split into parts that work closely together. Each part's first line says what it
does. What the parts share stands in one header, `producers_parts.hpp`, `provider_parts.hpp` or `live_dlaa_parts.hpp`, which
nobody else includes: the rest of the program uses `producers.hpp`, `input_provider.hpp` and `live_dlaa.hpp`.

## Glossary

**Words used everywhere**

| Name | Meaning |
|---|---|
| Abundance | The project's old working name. It survives in the build project, in `abundance::` and in the SDK folder's name. |
| Adapter | The piece that connects a finder to the host. Not a graphics card, except in lines about LUIDs. |
| Host | NeuralAlias itself, inside the game's process. |
| Native11 | The DirectX 11 route that leaves the game on DirectX 11. |
| J2 | DLAA for games without an upscaler. First the name of the DirectX 12 part; its settings section `[j2]` now serves both. |
| J1 | The step that adds the jitter to the scene. |
| Jitter, sample, phase | The sub-pixel shift of one frame, and its place in the repeating pattern. |
| R2, Halton | Two such patterns. R2 is the default. |
| Fold | Shading in blocks for Quality and Performance; see above. |
| Render-small | The game draws its scene smaller than the screen. |
| World small, `world_raster`, `scale/auto_scene` | An earlier way to draw only the 3D world small. Given up and never offered to the player; the code is still there. |
| Layer2 | An earlier experiment that changed the size of chosen DirectX 12 passes. Off. |
| Draw replay, object motion | Running chosen draws a second time to learn how single objects moved. |
| Hand-over | Passing the scene to DLSS and getting the result back. |
| Scene pick, selection | The scene and depth the program currently believes in. |
| Cut | The picture changed completely, so the history starts over. |
| Clear | An empty depth picture's starting value, meaning "nothing drawn here". |
| Proxy | A stand-in. `dxgi.dll` stands in for Windows' file; `dx11_proxy` stands in for a DirectX 11 game's swap chain. |
| Presenter | The part that owns what is shown, and when. |
| HUD-free picture | The scene without the interface, so Frame Generation doesn't smear text. |
| NGX | NVIDIA's interface for DLSS. |
| NVOFA | NVIDIA's optical flow hardware. |
| NVRHI, D3D12MA | Optional helper library for DirectX 12 work; memory manager for our own pictures. |
| Loupe, Looking Glass | The before/after comparison window. |
| VARIANT | A comment that marks one of several behaviours kept side by side for different kinds of game. |
| `*_v2`, `*_v3` in settings | A setting whose old value should no longer count, so it got a new name. |

**Route letters**

| Name | Meaning |
|---|---|
| Route A | The game has its own DLSS and we steer it. Taken out; the installer refuses these games. |
| Route B | The game has no DLSS and we add it. This is the product. |

**Work-order numbers.** Comments such as `C8a` or `A69` are numbers of past pieces of work. They are only labels, and new
code should not add any. The ones worth knowing:

| Name | Meaning |
|---|---|
| P4-0b, P4-0c | Motion of moving objects; AMD's motion engine. |
| P4-4 | The first attempts at real upscaling: read-only maps of a frame, render-small, Layer2. |
| C4 | Measuring how long DLSS takes on the graphics card. |
| C6 | The common way of handing a frame to DLSS, whichever route it came from. |
| C7, C7a, C7b | Noticing FSR and XeSS in a game; taking over FSR; taking over XeSS. |
| C8, C8a, C8b | Watching a DirectX 12 game: devices and queues, then every recorded command. |
| C9, C9b, C10 | Copying the game's data (camera numbers, depth) at the right moment. |
| C12 | Proving that numbers are a camera, because its exact inverse is there too. |
| C13 | Ranking which pictures look like the scene. |
| A17 | Watching NVIDIA's DLSS loader. |
| A20, A42, A44 | How the menu takes over mouse and keyboard. |
| A24, A26 | The queue that carries observations from the game's threads to ours. |
| A30 | The older menu's pages and Neural Rendering settings. |
| A36 | The order in which NVIDIA's motion engine must be shut down. |
| A45, A47 | Installing hooks as one step that can be undone, and cleaning up after a failure. |
| A48 to A51 | Handing DirectX 12 work to the finder, and stopping it safely. |
| A54 | Starting the program from `dxgi.dll`. |
| A55 | The status log. |
| A58 | Running the motion engine on a smaller picture. |
| A59, A62, A71 to A76 | Frame Generation and the presenter: pacing, waiting pictures, clean shutdown. |
| A60 | Telling HDR from ordinary pictures. |
| A63 | The number of pictures the game lets wait, and what Frame Generation adds to it. |
| A69 | The freeze watchdog: writes down where a frozen game is stuck. The mark that makes the next start careful is taken back when the game goes on. |
| M3 | Correcting a found camera by fitting it to the pictures. |
| S1, S2 | Render-small: the sizes the game is told, and mouse positions that fit them. |
| G2-, G3-, P3-R, H1-R and similar | Numbers of findings from past code reviews. The text beside them says what was corrected. |
