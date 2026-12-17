"""Trace a NeuralAlias DX11 or DX12 motion capture to its recorded decisions.

Run with Python 3 and pass the status log and capture directory. Optional
--runtime checks the runtime file against the fingerprint recorded at startup.
Only *-meta.json and the log are read unless a runtime path is provided.
The startup fingerprint and settings must agree with the recording. Older
logs without repeat settings can still verify their original fields.
accepted=-1 means there is no residual acceptance count on that path.
The JSON report goes to stdout. Missing or conflicting evidence returns 1.

For controlled comparisons, the game-specific [diagnostics] motion_checks
mask selects camera depth (1), separate far layers (2) and outline checks (4).
Default 7 enables all. Use 1 for camera only, 3 for camera plus far layers,
5 for camera plus outlines, 6 for both local checks and 0 for none of those three.
motion_repeat=0 separately disables the repeat check on eligible NVIDIA
grids. repeat_run means the GPU check was recorded. With motion_trace=1,
repeat_changed counts replaced cells before depth and final acceptance.
A count of -1 means unavailable. Direct DX12 fusion writes motion_repeat
events separately and cannot be joined by the shared recording ID.
Use separate runs of the same build with the same settings and scene. Set
motion_trace=1 for all retired pairs during a short comparison. Captured
recordings request their own trace automatically. A late or dropped event
remains unverified. Counts record decisions before final reconstruction.
"""

import argparse
import hashlib
import json
import re
from collections import defaultdict
from pathlib import Path


def fingerprint(path):
    # Same FNV-1a as referee_recovery.hpp BuildIdentity, plus SHA-256 for archives.
    h = 14695981039346656037
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(65536), b""):
            sha.update(chunk)
            for b in chunk:
                h = ((h ^ b) * 1099511628211) & 0xffffffffffffffff
    return "binary-%016x" % h, sha.hexdigest()


def index_log(path):
    events, runtimes = defaultdict(list), defaultdict(set)
    build = None
    with path.open(encoding="utf-8-sig", errors="replace") as stream:
        for line in stream:
            if line.startswith("NeuralAlias build "):
                build = line[18:].strip()
                continue
            match = re.search(r"\b(motion_origin|motion_runtime) (.+)", line)
            if not match:
                continue
            fields = dict(re.findall(r"(\w+)=(\S+)", match[2]))
            if fields.get("v") != "1":
                continue
            key = (fields.get("session"), fields.get("pid"))
            if match[1] == "motion_runtime":
                runtimes[key].add((fields.get("binary"), fields.get("checks"), fields.get("repeat")))
            else:
                events[key + (fields.get("id"),)].append((build, fields))
    return events, runtimes


def trace(meta, events, runtimes, expected_binary=None):
    data = json.loads(meta.read_text(encoding="utf-8-sig"))
    c = data.get("motion_origin", {})
    row = {"capture": meta.name, "present": data.get("present_ordinal"), "origin": c}
    if c.get("v") != 1 or not c.get("id") or not c.get("session"):
        return dict(row, result="no identified motion recording")
    if c.get("no_pair"):
        return dict(row, result="no eligible frame pair")
    run = str(c["session"]), str(data["pid"])
    records = events.get(run + (str(c["id"]),), [])
    if len(records) != 1:
        return dict(row, result="ambiguous log" if records else "missing log event")
    build, event = records[0]
    ids = runtimes.get(run, set())
    binary, checks, repeat = next(iter(ids)) if len(ids) == 1 else (None, None, None)
    row.update(build_label=build, runtime=binary)
    if not re.fullmatch(r"binary-[0-9a-fA-F]{16}", binary or "") or (expected_binary and expected_binary != binary):
        return dict(row, result="runtime mismatch or unavailable")
    if checks != str(c["checks"]) or (repeat is not None and repeat not in ("0", "1")):
        return dict(row, result="runtime settings mismatch")
    expected = {k: str(c[k]) for k in ("source", "checks", "active")}
    expected.update(api="dx%s" % c["api"], pair="%s/%s" % (c["previous"], c["frame"]),
                    block="%sx%s" % tuple(c["block"]))
    if any(event.get(k) != v for k, v in expected.items()):
        return dict(row, result="frame metadata mismatch")
    keys = ("path", "depth", "delta", "fit", "camera_votes", "fit_votes", "regions",
            "far", "edge_reject", "edge_restore", "accepted")
    if any(k not in event for k in keys):
        return dict(row, result="incomplete decision")
    row["decision"] = {k: event[k] for k in keys}
    if repeat is not None:
        ran, changed = event.get("repeat_run"), event.get("repeat_changed")
        if ran not in ("0", "1") or not re.fullmatch(r"-1|[0-9]+", changed or ""):
            return dict(row, result="incomplete repeat decision")
        if (repeat == "0" and ran != "0") or (ran == "0" and changed != "-1"):
            return dict(row, result="inconsistent repeat decision")
    for k in ("repeat_run", "repeat_changed", "engine_block", "fractions"):
        if k in event:
            row["decision"][k] = event[k]
    return dict(row, result="matched")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("status", type=Path)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--runtime", type=Path)
    args = parser.parse_args()
    events, runtimes = index_log(args.status)
    binary, sha = fingerprint(args.runtime) if args.runtime else (None, None)
    rows = []
    for meta in sorted(args.capture.glob("*-meta.json")):
        try:
            rows.append(trace(meta, events, runtimes, binary))
        except (OSError, TypeError, KeyError, ValueError):
            rows.append({"capture": meta.name, "result": "incomplete metadata"})
    print(json.dumps({"supplied_runtime_sha256": sha, "frames": rows}, indent=2))
    return 0 if rows and all(r["result"] == "matched" for r in rows) else 1


if __name__ == "__main__":
    raise SystemExit(main())
