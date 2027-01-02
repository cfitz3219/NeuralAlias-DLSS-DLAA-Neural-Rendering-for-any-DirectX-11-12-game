# What changed

Newest first, in the words of somebody playing. When a beta is published, "Next beta" becomes its name and date, and its text
goes into the release notes; see [docs/release-checklist.md](docs/release-checklist.md).

## Next beta

Not published yet. Built and tested automatically; most of it still has to be confirmed in real games.

**Picture**

- Quality and Performance no longer put black pixels and bright sparks into grass, twigs and thin edges, and the first column
  and row of the screen are drawn.
- Less shimmer on fine patterns such as roof tiles while the picture stands still.
- Motion is steadier on railings, slanted lines, repeating patterns and plain areas.
- Sharpening treats both sides of an edge alike, holds grain back and keeps the brightness. Vibrance lifts pale colours most.
- DLAA also runs in games that draw with their own MSAA, even without a setting to turn that off.
- Where a game's own TAA cannot be turned off, DLAA takes its place in the picture instead of working on top of it.
- NeuralAlias checks its own picture while you play. In most games it could not see enough to do so; now it can.

**Smoothness**

- **Low Latency Frame Pacing** takes the place of the NVIDIA Reflex row and works on any graphics card.
- The long freezes at level changes, while DLSS or Frame Generation starts, and at the first click in the menu were traced and
  repaired.
- Frame Generation has its own V-Sync switch, runs at an even pace and keeps names on the screen in place. Games on DirectX 12
  where it never started were traced and repaired. It no longer shuts off when a game throws prepared work away, and starts
  fresh after a skipped picture.
- DirectX 12 games that prepare the next picture before they show the current one get DLSS on every picture, not on every
  second one, and each picture is built with its own depth and motion.
- Less work for the processor in games that draw thousands of things at once, such as large strategy maps.
- Switched off in the menu, NeuralAlias now costs much less, and the game gets its own texture filtering back.
- Less graphics memory used. When it runs short, optional parts step aside.

**Installer**

- Finds many more games, also in other launchers and folders. **Add a game** adds one by hand, **Remove from list** hides one.
- Games that offer both DirectX 11 and 12 get the right program instead of a black screen. Unity games are recognised.
- One damaged launcher record no longer hides the launcher's other games.
- If a file arrives damaged during an install, the game's folder really is put back as it was.
- Installs also when it was started from PowerShell 7.
- Says when a newer beta is out, as a link. It never downloads anything by itself.

**When something goes wrong**

- After a crash the game starts with NeuralAlias switched off, and the menu says why.
- What happened just before a crash is kept for **Report a Bug**.
- DLSS, FSR, Neural Rendering and their helpers start again by themselves after a failure, and the menu always lets you
  switch them on again.
- Long loading or a minimised game is no longer taken for a freeze.
- One hiccup of NVIDIA's optical flow no longer keeps a game on AMD's for good.
- A game that changes its graphics device while it runs keeps DLAA.
- The [README](README.md#if-a-game-crashes-freezes-or-stays-black) says how to switch NeuralAlias off for one game without
  uninstalling it.

**Updating from 0.9.0**

- Your settings stay. The Neural Rendering strength has a new scale: a strength you saved is converted, so it looks the same.

## 0.9.0 beta, 12 December 2026

The first public beta, for 64-bit DirectX 11 and 12 games without DLSS of their own.

- DLAA, and DLSS at Quality and Performance; AMD FSR 3.1 for other modern cards.
- Neural Rendering and Frame Generation, off until you turn them on.
- The glass menu (**Home**), sharpening, and an installer that finds your games and puts them back as they were.
- Played and confirmed: Anno 1800, Call of Duty: WWII (campaign), Crusader Kings III.
