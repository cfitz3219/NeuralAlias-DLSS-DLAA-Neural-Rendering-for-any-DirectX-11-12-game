# A made-up game that judges the frame pacer

`pacer_game.cpp` has one, two or three threads in a row, like real engines, and a load that can be set for each of
them and for the graphics card. It keeps its own clocks: when it read its input, and when the card had finished the
picture made from that input. Nothing the pacer measures is used.

Build (x64 command prompt of Visual Studio), then put `NeuralAlias`'s `dxgi.dll` and its ini beside it:

    cl /std:c++20 /O2 /EHsc /MT pacer_game.cpp d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib winmm.lib
    cl /std:c++20 /O2 /MT /LD input_lib.cpp user32.lib

In the ini, `[latency]`: `reflex=0` is off, `reflex=1` on; `pacer_at_input=0` always waits after Present;
`pace_unfocused=1` is needed because the window never has the focus. It stands outside the screen (`PACER_SHOW=1` puts it on the screen).

    pacer_game --api 12 --threads 2 --card 16 --think 4 --draw 5 --input raw --seconds 30 --out results.txt

The game measures the card before it starts. To compare runs, give each the same `--loops` (the `loops_per_ms` of one run).
