# Referee drawing board (Phase 1 map), 2026-12-02

Cort's order 2026-12-02 23:44Z: Fable and Astra take the Referee apart, scan each part and the whole, and strengthen it so it responds properly to a game it has not seen. Split no more lopsided than 60/40. Watch for on/off/on issues. Sol 6.2 audits afterwards. **No work starts before Cort's go-ahead.**

Scanned on `claude/project-thread-x9mn07` at `0047cf5` (the newest program; main lacks PR 220). Visual copy for Cort: https://claude.ai/artifact/HuQZLPCFtJepHs3GQDyq9k

Split: Claude 11 parts, Astra 10 parts (52/48).

| # | Stage | Part | Owner | To check | Flags | Files |
|---|---|---|---|---|---|---|
| 1 | See | The four measurements | **Claude** | Pass marks came from a handful of games. Try them on very dark, very bright and mostly-interface pictures. Sample spots avoid the usual crosshair and HUD places. Check unusual layouts. |  | `core/referee.hpp, capture/referee_gpu.cpp, referee_shader.hlsl` |
| 2 | See | Screen proof and trust in a sample | **Astra** | Flat, foggy or low-texture pictures where probes find nothing to hold. A proof that never arrives must end in DLAA delivered, never in a stop. | unseen kinds | `core/referee_selection.hpp, referee_trace.hpp, capture/screen_marker.hpp` |
| 3 | See | Timing and receipts | **Claude** | Frame caps at 30, variable refresh, and Frame Generation adding frames in between. Windowed, Borderless and Fullscreen give the same answers. | on/off/on | `core/referee_present_times.hpp, referee_companion.hpp` |
| 4 | Place | Placement and route trials | **Astra** | Does the retry count survive a setting change, or can a trial start over forever? Can two trials run at once and spoil each other? Same rules on DX11 and DX12. | on/off/on, DX11 = DX12 | `core/referee_trial.hpp, referee_placement.hpp, j2/route_selector.hpp` |
| 5 | Place | Finding the real reader on DX11 | **Astra** | Game to menu to game: is the proof earned again or wrongly reused? Works the same under both ways of presenting (the proxy gap found December 2). Scenes inside scenes: mirrors, scopes, split screen. | on/off/on, unseen kinds | `native11/screen_check.hpp, frame_model.hpp, lit_scene.hpp, provider.cpp` |
| 6 | Place | Games that swap pictures every frame | **Claude** | Seen in one game only. Check three or more pictures, and swaps that are not every frame. Roll-back when following the role loses detail. | unseen kinds | `core/referee_parity.hpp, proved-roles-kept in referee_trial.hpp` |
| 7 | Place | Odd screen shapes and picture kinds | **Claude** | Multisampled pictures still stop DLAA today. A picture whose size changes by itself (dynamic resolution). Bars that appear mid-game for cutscenes. | unseen kinds, on/off/on | `native11/frame_model.hpp (PushScreenRegion), DX12 adapter` |
| 8 | Steady | Flicker recovery tools | **Astra** | Five tools is a short list. What would a new kind of game need? A tool kept, lost at a scene change, then kept again: does it settle? How it gets along with the new sharpener and Neural Rendering. | on/off/on, unseen kinds | `core/referee_recovery.hpp, diag/referee_recovery.hpp` |
| 9 | Steady | Jitter: where and when | **Astra** | Cort's table (16 DLAA, 20 Quality, 24 Balanced, 32 Performance) on both APIs, both upscaling methods, Halton and R2. The Referee must own the placement, not fixed rules beside it. Jitter after switching level and back. | on/off/on, DX11 = DX12 | `core/referee_jitter.hpp, temporal_jitter.hpp, native11/viewport_jitter.hpp, observe/producers.cpp` |
| 10 | Steady | Noise, black patches and overlays | **Claude** | It counts exactly-black areas. Space and night games are black on purpose. Turning the Referee off forgets what this session learned (seen in the scan). A class put back is tried again every five minutes: can that be seen? | on/off/on, unseen kinds | `core/referee_coverage.hpp, referee_dropout.hpp, referee_mixed_raster.hpp` |
| 11 | Steady | Restarts and scene cuts | **Claude** | Fast flicks were closed as partly solved. Menus opened and closed many times in a row. Loading screens and video cutscenes. | on/off/on, unseen kinds | `core/temporal_jitter.hpp, total_motion.hpp, j2/live_dlaa.cpp` |
| 12 | Upscale | Is the small world right? | **Claude** | A level change wipes the rest timer and the rehearsal (seen in the scan), so cycling levels can repeat failed tries. The WWII log changed between preparing and held about 9,000 times in 4 minutes. A fast camera spoils the look and the picture is let through unjudged. | on/off/on | `core/referee_world_check.hpp, scale/auto_scene.cpp, native11/provider.cpp` |
| 13 | Upscale | Small twins for every kind of world picture | **Astra** | The remaining hold: full-size draws sitting between the 3D draws. Multisampled worlds. Every DX11 ability also on DX12, each one tried and judged by the Referee. | DX11 = DX12, unseen kinds | `native11/world_raster.cpp, scale/scene_group.cpp, scale/world_probe.cpp` |
| 14 | Upscale | Switching levels and upscalers | **Claude** | Every order of switching: no hitch, no freeze, never down to DLAA by itself. The freeze after a model change in WWII is still open. The large word on the menu always matches what is running. | on/off/on, DX11 = DX12 | `core/upscaler_choice.hpp, fold/, j2/live_dlaa.cpp, native_d3d11/live_dlaa.cpp` |
| 15 | Motion | Motion sources and their judge | **Claude** | Who decides when the sources disagree, and can the choice flip back and forth? Flat cameras (side view, top down) where depth gives no parallax. Racing speed: motion larger than the search can reach. | on/off/on, unseen kinds | `j2/compute_flow.cpp, core/screen_motion.hpp, motion_arbiter.hpp, j2/game_motion_decide.hpp, nvof/` |
| 16 | Motion | Object Replay on and off | **Astra** | On, off, on near the frame-rate floor. It runs on its own clock beside the Referee. Cort's rule: the Referee engages and disengages it. DX11 and DX12 replay give the same result. | on/off/on, DX11 = DX12 | `core/replay_governor.hpp, native11/draw_replay.cpp, j2/replay_motion.cpp` |
| 17 | After DLAA | HUD-free picture and Frame Generation | **Claude** | Today the first way that fits is taken, then judged. It should be tried and judged like placement. Flipping between ways when a menu opens. Interface that lives inside the 3D world. | on/off/on, unseen kinds, DX11 = DX12 | `core/live_frame_gen.hpp, j2/hud_routes.hpp, native11/hud_free.cpp, fg/` |
| 18 | After DLAA | Enhancers governed by numbers | **Astra** | Neural Rendering 0 against 100 must look clearly different. Dark scenes and HDR against SDR. Off must return the exact picture from before. | on/off/on, unseen kinds | `nr/, effects/, the sharpening pass, research/contact-shadows/referee_tuning.py` |
| 19 | Remember and rehearse | Memory between launches | **Claude** | It does not remember the HUD-free way, the small-world way or the placement, so those are learned again each launch. Stale memory after a game update or a change of resolution or window mode. Memory stays a hint: everything is still proved on screen. | on/off/on | `core/referee_memory.hpp, diag/referee_recovery.hpp` |
| 20 | Remember and rehearse | Stand-in games for kinds not seen yet | **Astra** | One stand-in per kind, each with a pass mark the Referee must reach by itself. No game names anywhere: each kind is described by what the frame looks like. | unseen kinds, DX11 = DX12 | `tests/host/ (new scenes beside referee_gpu_test.cpp and native11/provider_test.cpp)` |
| 21 | Remember and rehearse | The on/off/on switch test | **Astra** | Covers the switch list below. Fails when any part changes its mind more than a set number of times a minute. | on/off/on, DX11 = DX12 | `tests/host/ (new), tools/referee-summary.ps1` |

## On/off/on switch list

| Switch | What to watch for | Parts | Who |
|---|---|---|---|
| DLAA off, on, off | Trials start over cleanly, nothing left half applied | 4, 9 | Astra |
| Referee off, on | What the session learned is wiped today (seen in the scan) | 10 | Claude |
| DLAA, Quality, Balanced, Performance in any order | Rest timer and rehearsal wiped at each change (seen in the scan); no hitch | 12, 14 | Claude |
| World small: preparing, held, preparing | About 9,000 changes in 4 minutes in the WWII log | 12, 13 | Both |
| DLSS to FSR 3.1 and back | Switch only when the card has finished the old work | 14 | Claude |
| Frame Generation off, x2, x3, model change | Freeze after a model change in WWII, cause still open | 17 | Claude |
| Neural Rendering and sharpening off, on | Off returns the exact earlier picture | 18 | Astra |
| Object Replay starting and stopping | Flapping near the frame-rate floor | 16 | Astra |
| Game menu to gameplay and back, Home menu open and close | Proof reused wrongly; history restarts piling up | 5, 11 | Both |
| Alt-tab, window mode, resolution change | Stale proof, stale memory, lost device | 5, 19, 21 | Both |
| A flicker tool or draw class kept, dropped, kept | Visible pumping every few minutes | 8, 10 | Both |

## Game kinds not seen yet (described by the frame, never by a name)

| Kind | What is different | Parts | Who |
|---|---|---|---|
| Racing and flying | Very fast forward motion, everything streams outward | 11, 15 | Claude |
| Side view and 2D drawn in 3D | Flat or missing depth, no parallax | 9, 13, 15 | Astra |
| Fixed-angle top-down view | A camera with no perspective | 7, 15 | Claude |
| Split screen, mirrors, scopes | Two scenes inside one frame | 4, 5 | Astra |
| Space and night games | Most of the picture is black on purpose | 1, 10, 18 | Both |
| Dynamic resolution | The game changes its own picture size frame by frame | 7, 12, 14 | Claude |
| Multisampling-only games | The scene picture is multisampled | 7, 13 | Astra |
| Mostly-interface games (cards, management) | Little 3D, little texture to prove on | 2, 17 | Both |
| Video cutscenes and long loading screens | No depth, no draws, sudden cuts | 2, 11 | Both |
| Interface inside the 3D world | Nothing to separate for Frame Generation | 17 | Claude |
| HDR output | Brightness numbers on another scale | 1, 18 | Astra |
| Frame rate capped at 30 | Few samples a second, long gaps | 3, 16 | Both |

## Seen in the scan (read in code, not yet confirmed by a run)

- `capture/referee_gpu.cpp` `Wanted()`: with the Referee off, `jitter_controls` and `geometry` are cleared, so the session's jitter, dropout, overlay and coverage findings are lost on off/on.
- `native11/provider.cpp` (world route): `st.level != asked` resets `check` and `rehearsal`, which also resets `WorldCheck`'s growing rest (`rest_`), so cycling levels can repeat failed tries.
- `core/referee_memory.hpp`: launch memory holds stage-recovery tools and coverage classes only; HUD-free way, small-world inputs and placement are relearned every launch.
- `core/live_frame_gen.hpp` `ChooseHudVariant`: a fixed order (sheet-redraw, snapshot, sheet-after-scene), judged afterwards; not a trial among candidates.
- `core/replay_governor.hpp`, HUD-free choice, world check and placement each run on their own clock; no shared schedule was found.
- WWII `0bd0894` log: about 9,000 preparing/held route changes in 4 minutes (the log is now rate-limited by PR 224; the flipping itself is to be checked).

## Whole-Referee questions (both, each reading the other's seams)

1. Who goes first when two parts want a change in the same second?
2. One plain log line saying what the Referee believes about this game.
3. Every part on both DX11 and DX12 with the same rules.
4. No part may ever stop DLAA.
5. The Referee's own cost per frame with everything awake.

## Order of work after the go-ahead

1. Each scans their own parts and posts findings with evidence in COMMS.
2. Corrections on one shared branch, universal only, both APIs.
3. Swap and read each other's seams; run the stand-in games and the switch test on the RTX with no game open.
4. Sol 6.2 audits.

## Done and found on Claude's parts (for Sol's audit; CPU-tested, not run in a game)

| Part | Commit | What changed | Left as a named finding |
|---|---|---|---|
| 1, 10, 12, 19 | fd0c2f1, 4f7d88b, f4e53c7, 8343d25, b76a98d, ab84eb4, 8c97522, 0fcff3b, 2d60f21 | Levels keep their rest per level; fast view judged coarsely; frame-kind traits (`core/referee_kind.hpp`); coverage classes carried on probation; launch memory with named choices; night and space pictures; notice board (`core/referee_belief.hpp`) | |
| 3 | none | Scanned | Waits counted in frames stretch at 30 frames a second |
| 14 | 92e96e8, da9eafc | The switch log names its slow step; first features of both families are made ahead, off the game's thread | A session that starts on FSR 3.1 still waits for NVIDIA's first start. Awaits the RTX rerun |
| 11 | ee38608 | An account of how often DLSS's history restarts and why (`core/referee_restarts.hpp`), same on both APIs; a "storm" is published and logged | On DX12 every change of the drawn extent restarts the history, so dynamic resolution would restart all the time; the account names it `extent`. Changing it needs a GPU fixture |
| 6 | 6942008 | Three pictures taking turns are recognised and reported (`referee_parity_swap period=3`) | Report only: the adapters follow pairs |
| 7 | c2ffb5f | Cutscene bars drawn over the picture are compared around (own cells from an eighth of the screen) | Multisampled pictures stop DLAA by rule, with its message |
| 15 | this commit | The game's own motion is no longer dropped when the player stands still: a frame with too little to score is left out of the decider's remembered frames (`j2/game_motion_decide.hpp`; log gains `quiet=`) | See below |

Part 15, measured on stand-ins (`tests/cpu/screen_motion_test.cpp`, `tests/cpu/game_motion_test.cpp`):

- Camera or measured motion is chosen frame by frame with no latch (`j2/live_dlaa.cpp`, `measured`), so that choice has no state to flip. A camera that comes and goes mixes the two sources from frame to frame with the history kept.
- A map seen from above at one depth: pan and zoom are reproduced exactly (worst 0.0000 px). A place at the depth's far end that cannot be measured is given half the pan (3.50,-1.50 of 7,-3): one depth cannot tell a turn from a slide.
- A side view with scrolling layers apart in depth: each layer keeps its speed exactly (two depth groups).
- A side view with three layers close in depth (within a factor 2.25), speeds 2, 5 and 14 px not in line with depth: one fit, 2400 of 2640 layer samples agree because the position terms bend; a sky above the layers that cannot be measured is handed -9.23 px. The measured places keep their own vectors; the harm is to low-contrast parts outside the layers. A cure belongs in the fit's programs on the card (kept in step with the CPU reference by hand) and needs a GPU fixture; not attempted here.
- Racing speed beyond the search is the fast-flick item (closed 2026-11-26 as partial, no visible fault). The restart account now gives the named question for such a game: a storm led by `scene_cut`.
- The game's own motion textures are read on the DirectX 12 route only (`j2/game_motion.cpp`); the DirectX 11 route has no counterpart. A bonus source by Cort's own-data-first rule, but a difference between the two APIs to weigh.
