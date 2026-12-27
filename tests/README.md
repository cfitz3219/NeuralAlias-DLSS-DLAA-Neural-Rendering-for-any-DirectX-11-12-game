# Tests

Automatic checks that need no game and no graphics card. Each one guards something the program
promises: which picture it takes, when it keeps or restarts DLSS's history, what the Referee
accepts, what the installer offers. They run on every push, on Windows and Linux, in seconds.

```sh
cmake -S . -B build -A x64                 # Linux: leave out -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release -L unit --no-tests=error --output-on-failure -j 4
```

`unit.install_step` (Windows only) runs the real install script on made-up games in a temporary folder. On Linux, CI also
runs every test under AddressSanitizer and UBSan, which see reads past the end that otherwise go unnoticed, and clang-tidy
over the portable code. `unit.hostile_inputs` feeds the readers damaged files; add a reader of outside files there. `unit.recordings`
plays recorded stretches of play through the camera logic; how to add one is in [recordings/README.md](recordings/README.md).
`unit.check_package` tries the check of a finished download on made-up ones (needs Python).

Tests labelled `gpu` need a real graphics card and are not part of this set.

## Adding a test

1. Write it before the fix, in the matching `unit/<name>_test.cpp`, and watch it fail for the reason
   the bug report gives. A test nobody has seen fail proves nothing.
   A test for a fault that is already repaired carries the repair's commit in its name, e.g. (431ce412):
   run it against the program as it was one commit earlier to see it fail.
2. Test code the program really runs. Look for the callers first: a function without any is not a guard.
3. Test the promise, not how the code is arranged, and never a game's name: describe the way the
   game behaves, so every game built that way is covered.
4. When an older test turns red, assume the change broke something. If the program's promise really
   changed, say in the test which commit changed it and why.

A new file must be named in `CMakeLists.txt`; the configure step stops if one is not.

## What these tests cannot say

- Whether a game looks right. Only playing it says that.
- Whether the graphics card's programs are right. `total_motion`, `flow_candidates`, `neighbour_motion`
  and the sampling half of `referee` test a processor copy of a shader that is kept in step by hand.

## Files players already have

Settings, install records and saved caches from every public release must go on working. Do not rename or move a settings key, a
file or a folder without carrying the old one over, and without a test holding a file exactly as that release wrote it:
`unit.settings_files` for settings, the `beta-` cases in `installer/install_step_test.ps1` for install records. When a number
changes its meaning, the old one must be converted too. Caches (`shader-cache`, the shader list, what the Referee remembers) carry
a version number: raise it when the layout changes, and the old file is thrown away and made again.
