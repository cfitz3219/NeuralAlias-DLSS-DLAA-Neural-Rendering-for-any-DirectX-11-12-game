"""Turn a NeuralAlias recording into a small test case that runs on every push.

    python tools/recording_to_test.py <recording folder> <case name> --says "what went wrong, in one line"

Reads only the *-meta.json files of a recording (More > Debug: capture, in the menu). Writes
tests/recordings/<case name>.txt: about 600 bytes per frame, numbers only. No picture is copied, and neither is
anything about the PC: the game's program name, folders, process numbers and dates stay behind.

The recording says what the program DID. Before committing the case, open it and change the marked words
(cut, restart) to what it SHOULD have done: that is what the test then holds the program to.
"""
import argparse
import json
import math
import re
import sys
from pathlib import Path

MOST_FRAMES = 60  # 60 frames are about 36 KB


def numbers(values, count, what):
    if not isinstance(values, list) or len(values) != count:
        raise ValueError(f"{what}: expected {count} numbers")
    if any(isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) for v in values):
        raise ValueError(f"{what}: not a number")
    return " ".join(f"{v:.17g}" for v in values)


def frame_line(meta, first):
    camera = meta["camera"]
    number = int(meta["inputs_frame"]) - first
    size = [int(v) for v in meta["size"]]
    line = f"frame {number} size {size[0]} {size[1]} jitter {numbers(meta['jitter_px'], 2, 'jitter')}"
    line += " restart" if int(meta["reset"]) else " keep"
    if not camera["valid"]:
        return line + " nocamera"
    line += " cut" if int(meta["camera_cut"]) else " same"
    line += f" drawn {numbers(meta['raster_jitter_px'], 2, 'raster jitter')}"
    return line + f" camera {numbers(camera['vp_current_row'], 16, 'camera')}"


def convert(folder, says):
    metas = []
    for path in sorted(folder.glob("*-meta.json")):
        meta = json.loads(path.read_text(encoding="utf-8"))
        if meta.get("format") == "na-j2-capture-1" and meta.get("capture_kind", "evaluation") == "evaluation":
            metas.append(meta)
    if len(metas) < 2:
        raise ValueError("fewer than two frames that went to DLSS in this recording")
    metas = sorted(metas, key=lambda m: int(m["inputs_frame"]))[:MOST_FRAMES]
    first = int(metas[0]["inputs_frame"]) - 1
    return "\n".join([f"# {says}"] + [frame_line(m, first) for m in metas]) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("recording", type=Path)
    parser.add_argument("name")
    parser.add_argument("--says", required=True)
    parser.add_argument("--out", type=Path, default=Path(__file__).resolve().parent.parent / "tests" / "recordings")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-z0-9_]{3,60}", args.name):
        parser.error("case name: small letters, digits and _ only; describe the fault, not the game")
    try:
        text = convert(args.recording, " ".join(args.says.split()))
    except (KeyError, ValueError, OSError) as problem:
        print(f"Nothing written: {problem!r}", file=sys.stderr)
        return 1
    target = args.out / f"{args.name}.txt"
    target.write_text(text, encoding="ascii", errors="strict")
    print(f"{target}: {len(text)} bytes. Now check the words cut and restart in it.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
