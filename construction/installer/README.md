# NeuralAlias desktop installer

The real installer window from the approved glass design (`design/installer/glass/installer-latest.html`, plan in `docs/INSTALLER-BUILD-PLAN.md` sections 9 and 10).

| Folder | What it is |
|---|---|
| `ui/` | The window: the approved page, wired to the program. Opened in a plain browser it runs on a small stand-in library. |
| `app/` | `NeuralAliasInstaller.exe`: a frameless Windows window that shows `ui/` through WebView2, finds the games, reads the graphics card, knows where NeuralAlias is installed, and starts the install step. |
| `core/` | Library search, program-file reading and install detection. Portable, tested by `tests/installer/installer_core_test.cpp` on every build. |
| `engine/` | `na-engine.ps1` installs and uninstalls (the same additive, recorded, fingerprint-checked transaction as the numbered `.cmd` packages); `na-bug-report.ps1` sends Report a Bug. `na-engine.selftest.ps1` runs install and uninstall on a made-up game folder. |
| `catalog.json` | What our own tests have shown, as data keyed by the launcher's id. No game is named in code. |
| `stage-installer.ps1` | Puts a ready-to-run folder together on the build PC (program, window, and NVIDIA's and AMD's files from the PC). |

What it installs: the one NeuralAlias program, with the settings the test packages proved for DirectX 11 and for DirectX 12 games, the glass Home menu, and the before/after Loupe window (`[overlay] looking_glass=1`) switched on. The build is kept in `%LOCALAPPDATA%\NeuralAlias\builds\<build>` so a game never depends on the installer's own folder. Every install is recorded under `%LOCALAPPDATA%\NeuralAlias\runs\<game>\manifest.json`; installs made by the test packages are recognised from our file in the game folder and removed with their own record.

Limits today, stated plainly: 64-bit games only; the graphics card check reads the card's name against the plan's table (section 4a) rather than asking NVIDIA's and AMD's libraries; covers come from Steam's own cache, other launchers get a drawn stand-in cover; a game offering both DirectX 11 and 12 gets the DirectX 12 settings with automatic choice, which no real dual game has confirmed yet.
