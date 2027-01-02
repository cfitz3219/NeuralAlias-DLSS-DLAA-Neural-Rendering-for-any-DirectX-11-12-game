# Recordings as tests

Each `.txt` here is a short stretch of play as numbers: per frame the picture size, the jitter, whether DLSS's history
was kept or restarted, and the camera. `unit.recordings` plays every file through the program's camera logic on every
push. No pictures, no game name, nothing about the PC; the test refuses a file with anything else in it.

## For testers: making a recording

1. In the game, open the menu, then **More**, then **Debug menu**. Under **Debug: capture**, press the button beside
   **DLAA frames, in and out**, and let the fault happen while it records.
2. The recording lands in a folder of its own in `%LOCALAPPDATA%\NeuralAlias\captures`. The pictures in it show your game, so
   keep them to yourself: only the small `*-meta.json` files are needed.
3. Send those files with the bug report, and say what you saw and about when.

## For contributors: making the test

    python tools/recording_to_test.py <recording folder> <case name> --says "what went wrong"

The file then says what the program **did**. Change `cut`/`same` and `restart`/`keep` to what it **should** have done,
run the test and see it fail, then repair the program. Name the case after the way the game behaves, never after the game.

`made_up_walk_and_scene_change` is not from a game. It is there so that the replay itself is tested; no recording from a
real game has been added yet.
