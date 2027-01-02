# Corner test game

Proof for drawing fewer pixels in a game that is told nothing. The game keeps its full-size pictures. Our layer shrinks
its viewports, so the world fills a corner of those same pictures, and teaches every shader before the hand-over to find
things there (`src/core/corner_rule.hpp`, `corner_dxbc.hpp` for older shaders, `corner_dxil.hpp` for newer ones). Nothing
in the program uses this yet.

The scene holds what broke earlier attempts: a picture with several parts and a separate lighting step, lights found by
screen tile in a buffer, a compute pass, one shader that reads both by pixel and by 0..1, darkened corners with blur,
see-through glass at half size, a haze that reads the picture behind it, a visibility count, and a fade pattern.

`run.ps1 -Out <folder>` builds it and runs it once per API (`11`, `12`, and `12old` = DX12 with shader model 5.1) and per
level. Nothing opens on the screen; pictures are JPEG, about 2 MB a run.

- **Pictures:** the corner against the same game honestly told to run that small, and against the corner without
  translated shaders. "Clearly off" = share of pixels more than a tenth of the brightness range away.
- **Times:** full size, the Fold's block shading (at its best: only where the blocks do not show; and on every pass), the
  corner, the honest small render, and full size again to show drift. Then eight level changes, to catch a hitch.

`tests/unit/corner_shaders_test.cpp` covers the rule's arithmetic, refusals and damaged shaders without a card.
