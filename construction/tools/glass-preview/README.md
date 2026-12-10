# glass-preview

Draws the glass Home menu off-screen on Linux, with no game and no Windows build. It loads the same
`src/host_dx12/overlay/glass/menu.rml` and `glass_view.cpp` the game uses, runs them in RmlUi 6.3 with
RmlUi's stock OpenGL 3 renderer, and writes pictures at chosen times. Use it to change the menu's look
or timings and see the result in seconds. It is not part of the CMake build.

What it proves: the document, its styles, animations and click handling. What it does not prove: the
game-side Direct3D 12 drawing (`glass_renderer.cpp`); that is `construction/tests/host/glass_menu_test.cpp`.

## Build

Needs RmlUi 6.3 built as a static library (`cmake -DBUILD_SHARED_LIBS=OFF`), FreeType, GLFW and Mesa.

    R=<RmlUi 6.3 source, built in $R/build>
    g++ -std=c++17 -O1 -DRMLUI_STATIC_LIB -Isrc -I$R/Include -I$R/Backends \
        construction/tools/glass-preview/main.cpp src/host_dx12/overlay/glass/glass_view.cpp \
        $R/Backends/RmlUi_Renderer_GL3.cpp $R/build/librmlui.a -lfreetype -lglfw -lGL -o glass-preview

## Run

    xvfb-run -a -s "-screen 0 1920x1080x24" env LIBGL_ALWAYS_SOFTWARE=1 \
        ./glass-preview <repo root> <output folder> 1920 1080 "open,t=0.5,t=1.0,t=2.5,more,t=3.2"

The last argument is a comma-separated script:

| Step | Meaning |
|---|---|
| `open` | the menu was just opened: play the entrance |
| `t=<seconds>` | run to that time at 120 steps a second and save a picture (`.ppm`) |
| `level=<n>`, `sharp=<n>`, `fg`, `stop`, `fold` | change what the program reports (level, sharpness, Frame Generation, stopped by game AA, levels by coarser shading) |
| `preparing` | pulse the selected mode label while it prepares |
| `tools` | show or hide the Loupe and Split screen buttons |
| `more` | open or close More |
| `click=<x>:<y>` | press and release the left button there |
| `hover=<x>:<y>` | move the pointer there |
| `tab`, `right`, `enter` | keys, as a controller sends them |

At the end it prints which actions the clicks produced and what the document asked of the renderer
(clip masks, layers, filters, transforms, textures, gradient kinds). The game-side renderer draws
exactly that list; if a style change makes a new item appear there, the game-side renderer needs it too.
