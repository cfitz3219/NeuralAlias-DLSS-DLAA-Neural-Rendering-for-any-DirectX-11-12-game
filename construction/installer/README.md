# NeuralAlias desktop installer

The real installer window from the approved glass design (`construction/design/installer/glass/installer-latest.html`, plan in `construction/docs/INSTALLER-BUILD-PLAN.md` sections 9 and 10).

## What ships (`installer/`)

| Folder | What it is |
|---|---|
| `ui/` | The window: the approved page, wired to the program. It holds no made-up data; without the program behind it, it stays on its first screen. `ui/fonts/OFL.txt` is the fonts' licence and travels with them. |
| `app/` | `NeuralAliasInstaller.exe`: a frameless Windows window that shows `ui/` through WebView2, finds the games, reads the graphics card, knows where NeuralAlias is installed, and starts the install step. |
| `core/` | Library search, program-file reading and install detection. Portable. |
| `engine/` | `na-engine.ps1` installs and uninstalls (the same additive, recorded, fingerprint-checked transaction as the numbered `.cmd` packages); `na-bug-report.ps1` sends Report a Bug. |
| `catalog.json` | What our own tests have shown, as data keyed by the launcher's id. No game is named in code. |

## What builds and tests it (`construction/`, never shipped)

| File | What it is |
|---|---|
| `construction/installer/na-engine.selftest.ps1` | Runs install and uninstall on a made-up game folder. Run by the build server on every push. |
| `construction/installer/stage-installer.ps1` | Puts a ready-to-run folder together on the build PC (program, window, and NVIDIA's and AMD's files from the PC). |
| `construction/installer/preview/` | Looks at the window in a plain browser. `python construction/installer/preview/make_preview.py` copies `installer/ui` to `build/installer-preview` and puts `standin.js` (a made-up library of nine games and made-up results) in front of it. |
| `construction/tests/installer/installer_core_test.cpp` | Tests `core/` on every build. |

The build server fails if the preview stand-in or the self-test is found beside the built program.

What it installs: the one NeuralAlias program, with the settings the test packages proved for DirectX 11 and for DirectX 12 games, the glass Home menu, and the before/after Loupe and Split screen picture tools (`[overlay] looking_glass=1`), which stay hidden in the menu until Ctrl+Delete+Home. The build is kept in `%LOCALAPPDATA%\NeuralAlias\builds\<build>` so a game never depends on the installer's own folder. Every install is recorded under `%LOCALAPPDATA%\NeuralAlias\runs\<game>\manifest.json`; installs made by the test packages are recognised from our file in the game folder and removed with their own record.

Press **Home**, select **Loupe**, and hold the camera still while it takes two pictures. Click a scene detail to see that spot in both circles. Scroll to zoom. The dock stays open, and **Snapshot** saves a PNG in `Pictures\NeuralAlias\<game>`. **New pair** captures the current settings again. Moving objects can shift between the two game frames. If the renderer cannot establish a native baseline, the dock explains why.

**Game captures.** F8 requests 12 diagnostic frames by default. The Debug menu also offers a one-time 30-frame capture. DirectX 11 and DirectX 12 check that the selected capture drive can keep 25 GiB free after writing. When a request needs space, the recorder tries to make room using the oldest completed routine sessions. If the menu shows that storage is being prepared, retry the capture once it finishes. Add a `keep.txt` file inside a capture folder to preserve it. Current and recent recordings, shared files, and manually organized folders remain protected. Older custom INIs can still set a capture length and the `[capture]` keys `min_free_gb` and `recycle_oldest`.


Limits today, stated plainly: 64-bit games only; the graphics card check reads the card's name against the plan's table (section 4a) rather than asking NVIDIA's and AMD's libraries; covers come from Steam's own cache, other launchers get a drawn stand-in cover; a game offering both DirectX 11 and 12 gets the DirectX 12 settings with automatic choice, which no real dual game has confirmed yet.
