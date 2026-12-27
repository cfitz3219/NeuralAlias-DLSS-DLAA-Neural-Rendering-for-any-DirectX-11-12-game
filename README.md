# NeuralAlias: DLSS, DLAA & Neural Rendering for DirectX 11 and 12 games

![NeuralAlias kestrel logo](assets/branding/NeuralAlias-GitHub-640x320.png)

**Next-generation graphics for games that never got them.**

NeuralAlias brings **NVIDIA DLSS and DLAA**, **AMD FSR 3.1**, **DLSS 5 Neural Rendering** and **Frame Generation** to DirectX 11 and DirectX 12 PC games that shipped without them. Jagged edges smooth out, shimmering stops, fine detail comes back, motion gets smoother, and the whole picture comes alive. A sleek in-game menu lets you tune it all live while you play.

No game patches, no settings files to edit, no restarts. Drop it in, open the menu, and play.

To open the menu, press **Home** on your keyboard (or hold **Select/View/Share** on your controller for 2 seconds).

> **Not for games that already have DLSS.** NeuralAlias is built for games that shipped without it, and it will refuse to install on games that already have DLSS.
>
> **Games only.** NeuralAlias is for 64-bit DirectX 11 and 12 PC games. Not every one of them works yet: see [Which games work](#which-games-work). It does not work with video players or movies, because it needs the depth and motion information a game provides.

> **Status: public beta.** The first beta is on the [Releases page](https://github.com/cfitz3219/NeuralAlias-DLSS-DLAA-Neural-Rendering-for-any-DirectX-11-12-game/releases). It works well in some games and not at all in others, and it changes quickly. This page describes the newest code, which can be ahead of the download.

---

## What you get

| | |
|---|---|
| **DLAA in games that never offered it** | NVIDIA's best anti-aliasing at full resolution: clean, steady edges with no blur and no crawling stairs on every line. |
| **DLSS upscaling** | Quality and Performance levels for more frames per second when you want speed. |
| **AMD FSR 3.1** | Anti-aliasing and upscaling that does not need an NVIDIA RTX card. Switch between DLSS and FSR live, without leaving the game. |
| **DLSS 5 Neural Rendering** | NVIDIA's newest AI makes the whole picture richer and more lifelike. One slider sets how strong. |
| **Frame Generation, x2 and x3** | Two or three times the frames on screen for buttery motion, built so your HUD and menus stay sharp instead of smearing. |
| **NeuralAlias Sharpening** | Our own sharpener, designed from scratch. It sharpens real edges and leaves noise and flat areas alone, with no bright halos. |
| **The Referee** | A built-in brain that watches each game, works out where DLSS or FSR belongs in its frame, and keeps it locked on as you play. |
| **Its own motion tracking** | NeuralAlias measures how the picture moves by itself, so it works even when the game offers no motion data. If the game does have some, it uses that too. |
| **Glass in-game menu** | A frosted-glass menu that takes on each game's colours. Change settings live and see the difference instantly. |
| **Sharper textures, automatically** | Texture detail and filtering are tuned to match the level you pick. |

Works in Windowed, Borderless and Fullscreen.

## How it works, in plain words

1. **It slips in beside the game.** NeuralAlias loads as one small file in the game's folder. The game itself is never modified.
2. **It finds the 3D world.** Every frame, it picks out the game's scene and depth before the HUD is drawn on top.
3. **It measures motion.** It tracks how everything on screen moves, which is what DLSS needs to rebuild a clean picture.
4. **The Referee decides.** It chooses where DLSS fits in that game's frame, how to place each sample, and when to back off, then remembers what worked for next time.
5. **The AI does its magic.** DLSS or FSR 3.1 rebuilds a sharper, steadier picture, Neural Rendering brings it to life, Frame Generation adds the in-between frames, NeuralAlias Sharpening adds the finishing touch, and the HUD goes back on top untouched.

## Which games work

"Works" means DLAA was seen working by a person playing the real game. It does not mean every feature was tried there.

| Game | DLAA | Seen on |
|---|---|---|
| Anno 1800 | Works | The current beta |
| Call of Duty: WWII (campaign) | Works | The current beta |
| Crusader Kings III | Works | The current beta |
| Atomfall | Works; Frame Generation does nothing | The current beta, by a tester |
| Hearts of Iron IV | Works, but costs a lot of speed | A test build |
| Sniper Elite 4 | Works | A test build |
| Sniper Elite 5 | Works | A test build |
| Sniper Elite: Resistance | Works | A test build |
| Total War: Three Kingdoms | Works | A test build |
| Total War: Pharaoh Dynasties | Works | A test build |
| Tyrant's Realm | Froze with Frame Generation on, in exclusive full screen | The current beta, by a tester |
| Dolls Nest | Flickers | The current beta, by a tester |
| GRIME II | Does not start | The current beta, by a tester |
| Volkolak | Does not start | The current beta, by a tester |
| OPUS: Prism Peak | Does not start | The current beta, by a tester |
| 2nd EVE | DLSS never comes on | The current beta, by a tester |
| Resident Evil 3 | Black screen | The current beta, by a tester |

The card, resolution, date and build behind each line are in [docs/compatibility.md](docs/compatibility.md).

**Any game not in the table is untested or not confirmed.** NeuralAlias recognises how a game draws its picture and carries no fix for single titles, so many more should work, but we cannot promise it. Repairs for several of the faults above are written and still have to be tried in those games.

**Graphics cards:** played on NVIDIA RTX 40 and 50 cards. On Intel graphics FSR has only run in our own test program. We know of no AMD card it has been tried on.

**Speed:** expect DLAA to lower the frame rate, most of all in games that already keep the processor busy. In the few games measured so far, on one graphics card, it was a lot: Hearts of Iron IV went from 88 to 37 fps in one view. [All numbers, and what has not been measured](docs/compatibility.md).

## What is in the beta, and what is not

| | |
|---|---|
| **In the beta** | DLAA, DLSS Quality and Performance, FSR 3.1 and NeuralAlias Sharpening, in 64-bit DirectX 11 and 12 games. |
| **In the beta, off until you turn it on** | Frame Generation and Neural Rendering. They have been tried in fewer games than DLAA, so if something goes wrong, turn these off first. |
| **Not in the beta** | Vulkan games, 32-bit games, and replacing the DLSS, FSR or XeSS that a game already has. Some code for these is in this repository, but the installer leaves it out or switched off. |

## Using the menu

To open the menu, press **Home** on your keyboard (or hold **Select/View/Share** on your controller for 2 seconds). Do the same again to close it.

The mouse and any controller both work, and you can switch between them at any time. Xbox, PlayStation, Nintendo and most other USB or Bluetooth controllers are read. Select is called View on Xbox pads, Share or Create on PlayStation pads, and - on Nintendo pads.

| Controller | What it does |
|---|---|
| D-pad or left stick | Moves between settings. A border shows which one is selected. |
| **A** (Cross on PlayStation) | Selects. |
| **B** (Circle on PlayStation) | Goes back one step: from the Debug menu to the main menu, then out of More, then closes NeuralAlias's menu. |
| Hold **A** and push left or right | Changes a slider, such as Sharpening (right to increase). Keep holding to keep going. |
| Shoulder buttons | Previous / next setting. |

## Windows will warn you about the installer

When you first start NeuralAlias, Windows will probably show a blue window that says **"Windows protected your PC"**. That is expected, and you should know why before you decide.

- **Why it appears.** The installer is not signed. Signing means paying every year for a certificate that puts a verified name on the file, and this free project does not have one. Windows also counts how many people have safely used a file, and for unsigned programs that count starts again at zero with every new version. So the warning means "Windows does not know this file yet". It does not mean a virus was found, and it does not prove the file is safe either.
- **Check that you have the real file.** Download only from this project's [Releases page](https://github.com/cfitz3219/NeuralAlias-DLSS-DLAA-Neural-Rendering-for-any-DirectX-11-12-game/releases). In the folder with the zip, open PowerShell and run `Get-FileHash .\NeuralAlias-Beta-xxxxxxx.zip`, using your file's name. The long code must match the SHA-256 shown for that file on the Releases page. If it does not match, delete the file.
- **If it matches and you are happy to go on,** choose **More info**, then **Run anyway**.
- **If there is no Run anyway,** Smart App Control on Windows 11 or a rule on a work or school PC is blocking unsigned programs. NeuralAlias cannot be used on that PC as it is set up now.
- **If your antivirus names an actual threat,** that is a different message. Do not run the file; [open an issue](https://github.com/cfitz3219/NeuralAlias-DLSS-DLAA-Neural-Rendering-for-any-DirectX-11-12-game/issues) with the name it gives.

## Before you play

- **Turn off ALL of the game's own anti-aliasing, especially TAA.** NeuralAlias replaces it. TAA and similar anti-aliasing distort the picture our DLAA or DLSS processes, and the result becomes unbearable to look at. NeuralAlias cannot always tell that it is on, so check the game's settings yourself. Games that give you no way to turn it off are not supported yet.
- **Only for games that do not already have DLSS.** NeuralAlias is not designed for games that ship with their own DLSS and will refuse to install on them. Use the game's built-in DLSS there.
- **Extremely important: no other graphics mods in the game's folder, especially ReShade or another DLSS mod.** With a second one there, a black screen is the best you can expect.
- **Don't play online with NeuralAlias in games that have anti-cheat.** NeuralAlias does not block these games, but anti-cheat may flag graphics add-ons, which could lead to account restrictions. Uninstall NeuralAlias from the game before you play online.
- **Update your graphics driver.** Older drivers can refuse Frame Generation or Neural Rendering.
- **Requirements:** Windows 10 or 11 and a DirectX 11 or 12 game. DLSS, Neural Rendering and DLSS Frame Generation need an NVIDIA RTX graphics card; FSR 3.1 runs on other modern cards.

## If a game crashes, freezes or stays black

**After a crash or a freeze,** just start the game again. NeuralAlias notices that the game did not close normally and starts switched off, with every effect off. The menu says so. Your settings are kept; switch it on again when you like, one thing at a time, and Frame Generation and Neural Rendering last.

**If the game does not even show its first picture,** NeuralAlias may not get far enough to notice. Then switch it off for that one game, without uninstalling:

1. Open the game's folder (the one with the game's `.exe` file). In Steam: right-click the game, **Manage**, **Browse local files**.
2. Open `NeuralAliasHost.ini` with Notepad. Near the top, under `[host]`, change `enabled=1` to `enabled=0` and save. If Windows does not let you save there, start Notepad with **Run as administrator**.
3. Start the game. NeuralAlias now does nothing at all in it; other games are not affected.

Change it back to `enabled=1` to use NeuralAlias again; installing or updating it in the installer does the same.

Either way, please tell us with **Report a Bug** in the installer, so that it can be repaired for everyone.

## Removing NeuralAlias completely

1. Close your games. In the installer, choose each game and press **Uninstall**. That takes out the files NeuralAlias added and nothing else, and puts back the Windows and NVIDIA driver settings it changed for that game.
2. **Only after that,** delete the folder `%LOCALAPPDATA%\NeuralAlias` (paste it into the address bar of File Explorer). It holds your settings, logs, recordings and the program files kept for reinstalling. It also holds the list of what was added to each game, so if you delete it first, Uninstall may leave some files behind.
3. Delete the folder you unpacked the installer into, and any `NeuralAlias-install-report` files in Documents.

One small note stays in the Windows registry if you ever used **Fix for this game**: `HKEY_CURRENT_USER\Software\NeuralAlias`. It does nothing, and you can delete it.

If the installer is gone, close the game and delete `dxgi.dll` and `NeuralAliasHost.ini` from its folder: without them NeuralAlias never starts there.

## What goes over the internet

NeuralAlias goes online for two things only. Nothing is counted, tracked or sold.

- **Is there a newer version?** When you open the installer it asks GitHub, at most once a day. The question holds the build number of your installer and nothing about you or your games; GitHub sees your internet address, as with any web page. If there is a newer version you get a link. Nothing is ever downloaded or replaced by itself. There is no switch for this yet; without a connection the installer works just the same.
- **Report a Bug,** only when you press **Send report**. It goes through a Google service to the maker's mailbox and holds: your words; your mail address, if you typed one; the installer's build; your graphics card; your Windows version and display scaling; the games NeuralAlias is installed in; the program's logs and settings of the last 6 hours, with notes on what the game drew (names of drawing steps, sizes and formats, as text); crash records of the last 7 days; and the install log. Your Windows user name is taken out of the logs first. No pictures of your games are sent.

## Building from source

Run `./build.ps1` in PowerShell with Visual Studio 2022 or newer and CMake. NVIDIA SDK headers are not stored in this repository; see [third_party/README.md](third_party/README.md) for what to download and where it goes.

Want to help? [CONTRIBUTING.md](CONTRIBUTING.md) says how, also without writing code. [CHANGELOG.md](CHANGELOG.md) says what changed in each beta.

## Licences

NeuralAlias itself is released under the [MIT License](LICENSE). It uses NVIDIA DLSS and Streamline, AMD FidelityFX, Microsoft Detours, Dear ImGui, RmlUi, Taskflow, D3D12 Memory Allocator and MinHook. Each keeps its own licence, listed in [third_party/README.md](third_party/README.md). The NVIDIA DLSS runtime (`nvngx_dlss.dll`) included in downloads is not covered by the MIT License and is redistributed under NVIDIA's DLSS license terms. The Poise interface font is based on Jost and released under the SIL Open Font License.

NVIDIA, DLSS and GeForce RTX are trademarks of NVIDIA Corporation. AMD and FidelityFX are trademarks of Advanced Micro Devices, Inc. NeuralAlias is an independent project and is not affiliated with or endorsed by NVIDIA or AMD.
