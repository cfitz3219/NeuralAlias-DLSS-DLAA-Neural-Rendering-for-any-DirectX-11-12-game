# Which games were tried, and what NeuralAlias costs

The README has the short table. This page holds the details behind it. Rules for this page:

- A row needs a person who played the real game. Our own test programs never count as a game.
- "Not recorded" means that nobody wrote it down; "not measured" means that nobody measured it. Never fill a gap with a guess.
- One row per game and build. When a repair is confirmed, add a row and leave the old one.
- No names of players or testers.

Every row so far is a 64-bit game without a DLSS of its own, with DLSS added by NeuralAlias. The number under each game is its
Steam number. **The graphics driver was not recorded for any row.** The public beta is build `d5ba565`, 0.9.0.

## Games

| Game | API | Graphics card | Resolution | What was on | Result | Known issues | Date | Build |
|---|---|---|---|---|---|---|---|---|
| Anno 1800<br>916440 | Not recorded | Not recorded | Not recorded | DLAA | Works | None recorded | December 2026 | `d5ba565` |
| Call of Duty: WWII, campaign<br>476600 | DX11 | RTX 5070 Ti | 3440x1440 | DLAA, Performance | DLAA clear | Shaking at Performance | 2026-12-12 | `ee1f21c`, before the beta |
| Call of Duty: WWII, campaign<br>476600 | DX11 | RTX 5070 Ti | 3440x1440 | DLAA, Quality, Performance | Works | Quality and Performance hardly faster than DLAA | 2026-12-17 | `38cd406` |
| Call of Duty: WWII, campaign<br>476600 | DX11 | RTX 5070 Ti | 3440x1440, 165 Hz | Frame Generation x2 and x3, Performance | Works | x3 shows no more pictures than x2 with V-Sync on: the screen is the limit | 2026-12-19 | `180d598` |
| Crusader Kings III<br>1158310 | DX11 | RTX 5070 Ti | 3440x1440 | DLAA | Works | Shimmer on fine detail, seen on a later test build | December 2026 | `d5ba565` |
| Hearts of Iron IV<br>394360 | DX11 | RTX 5070 Ti | 3440x1440 | DLAA, Performance | Works | Costs a lot of speed (below); parts of the map ripple | 2026-12-23 | `1c0b3b0` |
| Stellaris<br>281990 | DX11 | RTX 5070 Ti | 2752x1152, stretched by Windows | DLAA, Quality, Performance, FSR | Not confirmed | Darker bright spots, twinkling lights; nearly white with FSR | 2026-12-20 | `6ce9a18` |
| Sniper Elite: Resistance<br>2169200 | DX12 | RTX 5070 Ti | Not recorded | DLAA, Quality, Frame Generation | DLAA works | 20 to 30 s of black at the start; shimmer on tiled roofs; Frame Generation did not start | 2026-12-22 | `bd1208e` |
| Sniper Elite 4<br>312660 | DX12 | Not recorded | Not recorded | DLAA | Works | Not recorded | Not recorded | A test build |
| Sniper Elite 5<br>1029690 | DX12 | Not recorded | Not recorded | DLAA | Works | Not recorded | November 2026 | A test build |
| Total War: Three Kingdoms<br>779340 | DX11 | Not recorded | Not recorded | DLAA | Works | Not recorded | November 2026 | A test build |
| Total War: Pharaoh Dynasties<br>2951630 | DX11 | Not recorded | Not recorded | DLAA | Works | Not recorded | November 2026 | A test build |
| Atomfall<br>801800 | DX12 | RTX 5090 | 2560x1440, 360 Hz | DLAA, Frame Generation | DLAA works | Frame Generation does nothing | 2026-12-22 | `d5ba565` |
| Tyrant's Realm<br>2259260 | DX11 | RTX 5090 | 2560x1440, 360 Hz | Frame Generation, exclusive full screen | Froze | Froze after 0.3 to 5 s, three times out of three | 2026-12-22 | `d5ba565` |
| Dolls Nest<br>1839430 | DX11 | RTX 5090 | 2560x1440, 360 Hz | DLAA | Flickers | DLAA ran on about every second picture | 2026-12-22 | `d5ba565` |
| GRIME II<br>2529790 | DX11 | RTX 5090 | 2560x1440, 360 Hz | - | Does not start | Hangs at its first picture | 2026-12-22 | `d5ba565` |
| Volkolak<br>2499040 | DX11 | RTX 5090 | 2560x1440, 360 Hz | - | Does not start | Hangs at its first picture | 2026-12-22 | `d5ba565` |
| 2nd EVE<br>3516780 | DX12 | RTX 5090 | 2560x1440, 360 Hz | DLAA | DLSS never comes on | NeuralAlias misses most of what the game draws; cause not found | 2026-12-22 | `d5ba565` |
| Resident Evil 3<br>952060 | DX12 (offers both) | RTX 4070 | Not recorded | - | Black screen | The installer picked the DX11 program for a game that was running DX12 | 2026-12-16 | `d5ba565` |
| OPUS: Prism Peak<br>1947910 | DX11 | RTX 4070 | Not recorded | - | Does not start | Hangs at its first picture | 2026-12-16 | `d5ba565` |

Repairs are written for the Atomfall, GRIME II, Volkolak, OPUS and Resident Evil 3 faults and for part of the Dolls Nest one.
None has been confirmed in those games, so their rows stay as they are.

## What it costs

### Whole frame rate, in real games

The same spot, with NeuralAlias on and then switched off in its own menu. All on an RTX 5070 Ti at 3440x1440.
"Switched off" is not the same as "not installed": in Hearts of Iron IV the switched-off program still took 2.3 to 4.4 ms a picture.

| Game | Build | Setting | Switched off | On |
|---|---|---|---|---|
| Call of Duty: WWII | `38cd406` | DLAA | 387 to 394 fps | about 160 fps |
| Hearts of Iron IV, one view | `1c0b3b0` | DLAA | 88 fps | 37 fps |
| Hearts of Iron IV, the same view | `1c0b3b0` | Performance | 88 fps | 47 fps |
| Hearts of Iron IV, a busier view | `1c0b3b0` | Performance | 45 fps | 27 fps |

These games were held back by the processor, which is where NeuralAlias costs the most. Each number is one visit to one spot, not
an average of several runs.

### Graphics card time per picture, DLAA

RTX 5070 Ti, 3440x1440, DX11, build `1c0b3b0`, 2026-12-23.

| Game | DLSS itself | Measuring motion | Waiting and the rest | Total |
|---|---|---|---|---|
| Call of Duty: WWII | 1.1 ms | 0.8 ms | 1.8 ms | 3.6 ms |
| Crusader Kings III | 1.0 ms | 1.3 ms | 0.5 ms | 2.9 ms |
| Stellaris | 0.7 to 1.0 ms | 2.9 to 3.0 ms | 0.4 to 0.7 ms | 4.2 to 4.8 ms |

### Not measured

- Any DX12 game, on against off.
- Frame Generation, Neural Rendering and sharpening, each on its own.
- FSR in a real game.
- Any AMD or Intel card in a real game.
- Memory use.
- The newest test builds. They hold speed repairs that have only been timed in our own test program.

## Adding a row

1. Note the game, the store and its number there, the graphics card, the driver version, the resolution, and the build from the
   installer window.
2. Say what was switched on and what you saw.
3. For speed: V-Sync off, stand still in one spot, wait ten seconds, read the frame rate with your usual counter. Switch
   NeuralAlias off in its menu, wait ten seconds, read it again. Do it three times and write down all six numbers.
4. If something went wrong, send **Report a Bug** from the installer and name the game.
