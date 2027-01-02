# Helping with NeuralAlias

Thank you for looking under the hood. You do not have to write code to help:

- **Play, and tell us.** A game that works is as useful as one that does not. See
  [docs/compatibility.md](docs/compatibility.md#adding-a-row) for what to write down.
- **Report a problem.** **Report a Bug** in the installer sends the logs along. An issue here works too.
- **Found a way to do harm with it?** Please don't open an issue; see [SECURITY.md](SECURITY.md).

The rest of this page is for changing the program. Read [docs/architecture.md](docs/architecture.md) first: it says how one
frame travels through the program and explains the names used in the code.

## Build it

You need Windows 10 or 11, Visual Studio 2022 or newer with **Desktop development with C++**, and PowerShell:

```powershell
./build.ps1
```

It configures, builds into `build`, and runs the tests. A plain copy of the repository builds without NVIDIA's files, but
cannot run DLSS. [third_party/README.md](third_party/README.md) says what to download from NVIDIA and where it goes. Never add
those files to the repository.

On Linux, `cmake -S . -B build && cmake --build build` builds the part without Windows. That is enough for most of the
decisions in `src/core` and their tests.

## Run the tests

```powershell
ctest --test-dir build -C Release -L unit --no-tests=error --output-on-failure -j 4
```

One test alone: add `-R <name>`, for example `-R unit.camera_tracker`. They need no game and no graphics card, and take
seconds. GitHub runs them on Windows and Linux for every push. [tests/README.md](tests/README.md) says how to add one.

## How we work

1. **Ask what it does for every game.** The goal is one program that suits all of them. A repair describes *how a game behaves*
   ("draws its scene in two halves"), never which game it is. No game names in code.
2. **Reproduce it first.** Write a test that shows the fault, and see it fail for the reason the report gives.
3. **Look at the neighbours.** Before touching shared code, find who else calls it. If what they rely on has no test, write
   that test first, and see it pass before your change.
4. **Make the smallest change that repairs the cause.** One concern per commit. Tidying up goes in a commit of its own.
5. **Run everything:** the new test, then all tests, then the full build. A warning counts as an error.
6. **Read your own change** file by file, as if somebody else had written it.

**Every fix carries a regression test.** If a test really is impossible, because only a graphics card or a game can show the
fault, say so in the pull request and say how you checked it.

**A test that turns red means the change is wrong,** until shown otherwise. Never weaken, delete or "update" a test to make it
pass. If the promise itself changed on purpose, say in the test which change did that and why.

**Say only what you saw.** "Built and tested" is not "played". Name the games you tried, and what you did not check. A
measurement comes with the card, the resolution and the setting.

## What must never break

The full list is in [docs/architecture.md](docs/architecture.md#rules-that-must-never-break). The ones broken most easily:

- When in doubt, leave the frame as the game drew it, and log why.
- Scene, depth, motion and shift belong to the same frame, or they are not used.
- A camera is optional. DLSS runs on every frame.
- Never make the game wait, and put back every DirectX setting you touch.
- DirectX 11 and DirectX 12 get the same repair.
- Settings files from earlier releases keep working.
- The installer adds files and takes the same ones out again. It never overwrites.

## Your pull request

Say in plain words what a player notices, what caused it, which test was red before and is green now, and what you did *not*
check. If a player would notice the change, add a line under "Next beta" in [CHANGELOG.md](CHANGELOG.md).

Keep recordings, pictures of games, logs with your name in them, keys and NVIDIA's files out of the repository.
