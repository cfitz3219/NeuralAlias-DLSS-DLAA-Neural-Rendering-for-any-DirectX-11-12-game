# The glow scene: a small game for tests on a graphics card

`glow_game.cpp` is a made-up DX11 and DX12 game with depth, glow, moving pieces laid over the scene, names and marks. The
tests here need an NVIDIA RTX card, so GitHub does not run them.

| Test | What it catches |
|---|---|
| `quality_right_after_start.ps1` | coloured bands when a level is chosen before the start-up warm-up is through |

Build NeuralAliasDXGI once with `-DNA_TEST_SLOW_WARM_UP=ON` in a build folder of its own, then run the script; its head says
how. The rule behind it is also tested without a card: `unit.dlss_order`.

`camera2.hpp` adds scenes in which the game writes its camera in two places, or in another buffer on every picture (DX11). Start
the game with `camera2=turns`, `thirds`, `swap` or `one`; the head of the file says what each one does. `hidden` keeps the window
out of sight. What to read in the provider's log: `motion_supplier` (camera against measured) and the `camera_cut` lines.
