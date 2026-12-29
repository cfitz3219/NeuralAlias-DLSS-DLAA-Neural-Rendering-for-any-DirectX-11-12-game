# The glow scene: a small game for tests on a graphics card

`glow_game.cpp` is a made-up DX11 and DX12 game with depth, glow, moving pieces laid over the scene, names and marks. The
tests here need an NVIDIA RTX card, so GitHub does not run them.

| Test | What it catches |
|---|---|
| `quality_right_after_start.ps1` | coloured bands when a level is chosen before the start-up warm-up is through |

Build NeuralAliasDXGI once with `-DNA_TEST_SLOW_WARM_UP=ON` in a build folder of its own, then run the script; its head says
how. The rule behind it is also tested without a card: `unit.dlss_order`.
