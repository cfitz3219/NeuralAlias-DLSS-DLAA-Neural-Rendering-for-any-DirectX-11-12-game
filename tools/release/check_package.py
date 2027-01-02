#!/usr/bin/env python3
"""Checks a finished download before it is published, and prints the lines for its release notes.

    python tools/release/check_package.py NeuralAlias-Beta-1234567.zip --commit <full commit>

Reads the zip where it lies: nothing is unpacked, started or changed. Ends with 1 when anything is wrong.

Before zipping, gather the licence texts of what is built in or shipped:

    python tools/release/check_package.py --gather <package folder>/licences --build build --sdks <NVIDIA SDK folder>
"""
import argparse
import hashlib
import json
import pathlib
import re
import shutil
import sys
import zipfile

REPO = pathlib.Path(__file__).resolve().parents[2]

# licence file in the download -> where its text is: in this repository, in the build folder, or in the SDK folder
LICENCES = {
    "MinHook.txt": ("repo", "third_party/minhook/LICENSE.txt"),
    "Dear-ImGui.txt": ("repo", "third_party/imgui/LICENSE.txt"),
    "Detours.txt": ("repo", "third_party/detours/LICENSE.md"),
    "Taskflow.txt": ("repo", "third_party/taskflow/LICENSE"),
    "D3D12-Memory-Allocator.txt": ("repo", "third_party/d3d12ma/LICENSE.txt"),
    "NVRHI.txt": ("repo", "third_party/nvrhi/LICENSE.txt"),
    "DirectX-Headers.txt": ("repo", "third_party/nvrhi/DirectX-Headers-LICENSE.txt"),
    "FidelityFX-API.txt": ("repo", "third_party/ffx-api/LICENSE.txt"),
    "FidelityFX-Optical-Flow.txt": ("repo", "third_party/ffx-opticalflow/LICENSE.txt"),
    "FidelityFX-Breadcrumbs.txt": ("repo", "third_party/ffx-breadcrumbs/LICENSE.txt"),
    "NVIDIA-Streamline.txt": ("repo", "third_party/streamline/LICENSE.txt"),
    "NVIDIA-NVAPI.txt": ("repo", "third_party/nvapi/License.txt"),
    "NVIDIA-Image-Scaling.txt": ("repo", "third_party/nis/licence.txt"),
    "Poise-font.txt": ("repo", "assets/fonts/poise/OFL.txt"),
    "RmlUi.txt": ("build", "_deps/na_rmlui-src/LICENSE.txt"),
    "FreeType.txt": ("build", "_deps/freetype-src/docs/FTL.TXT"),
    "WebView2.txt": ("build", "**/*webview2*/LICENSE.txt"),
    "NVIDIA-Optical-Flow.txt": ("sdks", "optical-flow/LICENSE*"),
    "NVIDIA-DLSS.txt": ("sdks", "nvidia-dlss-sdk/LICENSE*"),
}
IN_THE_PROGRAM = [n for n in LICENCES if n not in ("WebView2.txt", "NVIDIA-DLSS.txt")]

# every program file a download may hold -> the licence texts that must come with it
PROGRAMS = {
    "neuralaliasinstaller.exe": ["WebView2.txt"],
    "store/dx11/neuralaliasdxgi.dll": IN_THE_PROGRAM,
    "store/dx12/neuralaliasdxgi.dll": IN_THE_PROGRAM,
    "store/naprofile.exe": ["NVIDIA-NVAPI.txt"],
    "store/nvngx_dlss.dll": ["NVIDIA-DLSS.txt"],
    "store/nvngx_dlssg.dll": ["NVIDIA-DLSS.txt"],
    "store/nvngx_dlssnr.dll": ["NVIDIA-DLSS.txt"],
    "store/fsr316/amd_fidelityfx_upscaler_dx12.dll": ["../store/fsr316/LICENSE.md"],
    "store/fsr316/amd_fidelityfx_framegeneration_dx12.dll": ["../store/fsr316/LICENSE.md"],
}
MUST_HAVE = [
    "NeuralAliasInstaller.exe", "THIRD-PARTY-NOTICES.txt", "engine/na-engine.ps1", "engine/na-bug-report.ps1",
    "ui/index.html", "store/package.json", "store/dx11/NeuralAliasDXGI.dll", "store/dx12/NeuralAliasDXGI.dll",
]
NEVER = re.compile(r"(^|/)(mail\.dat|\.env|.*\.(log|raw|nacap|dmp|pdb|lib|obj|pem|pfx|key|jsonl))$", re.I)
PROGRAM_FILE = re.compile(r"\.(dll|exe|sys|com|scr|msi)$", re.I)
TEXT_FILE = re.compile(r"\.(ps1|cmd|bat|js|json|html|css|txt|md|ini|cfg|xml|yml)$", re.I)
SECRET = re.compile(rb"\bre_[A-Za-z0-9_]{16,}|\bgh[pousr]_[A-Za-z0-9]{20,}|\bAKIA[0-9A-Z]{16}|-----BEGIN [A-Z ]*PRIVATE KEY")
PERSONAL = re.compile(rb"[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+\.[A-Za-z]{2,}|[A-Za-z]:\\+Users\\+[A-Za-z0-9]")


def sha256(stream):
    h = hashlib.sha256()
    for block in iter(lambda: stream.read(1 << 20), b""):
        h.update(block)
    return h.hexdigest()


def check(zip_path, commit=""):
    """Returns (what is wrong, what to put in the release notes)."""
    wrong, notes = [], []
    with zipfile.ZipFile(zip_path) as z:
        entries = [i for i in z.infolist() if not i.is_dir()]
        tops = {i.filename.split("/")[0] for i in entries}
        top = tops.pop() + "/" if len(tops) == 1 and all("/" in i.filename for i in entries) else ""
        files = {i.filename[len(top):]: i for i in entries}
        lower = {n.lower(): n for n in files}
        if len(lower) != len(entries):
            wrong.append("two files have the same name")
        if not top:
            wrong.append("the files are not inside one folder, so unpacking scatters them")

        def has(name):
            return name.lower() in lower

        for name in files:
            if name.startswith("/") or "\\" in name or ".." in name.split("/"):
                wrong.append(f"{name}: a path that leads outside the folder")
            if NEVER.search(name):
                wrong.append(f"{name}: must never be in a download")
            if PROGRAM_FILE.search(name) and name.lower() not in PROGRAMS:
                wrong.append(f"{name}: a program file this check does not know; add it with its licence, or leave it out")
        for name in MUST_HAVE:
            if not has(name):
                wrong.append(f"{name}: missing")
        if not (has("LICENSE") or has("LICENSE.txt")):
            wrong.append("LICENSE: missing")
        if not any(re.fullmatch(r"read-?me(\.txt|\.md)?", n, re.I) for n in files):
            wrong.append("READ-ME.txt: missing")

        needed = {}
        for name, texts in PROGRAMS.items():
            if name in lower:
                for text in texts:
                    needed.setdefault(text, lower[name])
        for text, because in sorted(needed.items()):
            path = text[3:] if text.startswith("../") else "licences/" + text
            if not has(path) or files[lower[path.lower()]].file_size < 200:
                wrong.append(f"{path}: licence text missing, needed for {because}")

        notices = z.read(files[lower["third-party-notices.txt"]]).decode("utf-8", "replace") if has("THIRD-PARTY-NOTICES.txt") else ""
        for name in lower.values():
            short = name.split("/")[-1]
            if short.lower().startswith("nvngx_") and short not in notices:
                wrong.append(f"THIRD-PARTY-NOTICES.txt does not name {short}")

        licence = re.compile(r"(^|/)(licen[cs]es?/|licen[cs]e|ofl\.|third-party|.*licen[cs]e\.)", re.I)
        for name, info in files.items():
            if TEXT_FILE.search(name) and info.file_size < 8 << 20:
                text = z.read(info)
                if SECRET.search(text):
                    wrong.append(f"{name}: looks as if it holds a key")  # never printed
                if not licence.search(name) and PERSONAL.search(text):
                    wrong.append(f"{name}: holds a mail address or somebody's folder")

        package = {}
        if has("store/package.json"):
            try:
                package = json.loads(z.read(files[lower["store/package.json"]]).decode("utf-8-sig"))
                listed = {f["name"].replace("\\", "/"): f["sha256"].lower() for f in package["files"]}
            except (ValueError, KeyError, TypeError, AttributeError):
                wrong.append("store/package.json: cannot be read")
                package, listed = {}, {}
            build = str(package.get("source_commit", ""))
            if not re.fullmatch(r"[0-9a-f]{40}", build):
                wrong.append("store/package.json: does not name the full commit it was built from")
            if commit and build != commit:
                wrong.append(f"store/package.json: built from {build[:12] or 'nothing'}, not from {commit[:12]}")
            if build[:7] not in pathlib.Path(zip_path).name:
                wrong.append(f"the zip's name does not hold {build[:7]}, so the update check cannot recognise it")
            for name, want in listed.items():
                if not has("store/" + name):
                    wrong.append(f"store/{name}: listed in package.json but missing")
                else:
                    with z.open(files[lower[("store/" + name).lower()]]) as stream:
                        if sha256(stream) != want:
                            wrong.append(f"store/{name}: not the file package.json lists")
            known = {("store/" + n).lower() for n in listed} | {"store/package.json"}
            wrong += [f"{n}: in the store but not listed in package.json" for low, n in lower.items() if low.startswith("store/") and low not in known]
    with open(zip_path, "rb") as stream:
        digest = sha256(stream)
    notes = [
        f"File: {pathlib.Path(zip_path).name}",
        f"SHA-256: {digest}",
        f"Built from commit: {package.get('source_commit', 'unknown')}",
        f"Built on: {str(package.get('made', 'unknown'))[:10]}, {package.get('architecture', 'x64')}",
    ]
    return wrong, notes


def gather(target, build, sdks):
    target.mkdir(parents=True, exist_ok=True)
    missing = []
    for name, (kind, where) in LICENCES.items():
        root = {"repo": REPO, "build": build, "sdks": sdks}[kind]
        found = sorted(p for p in root.glob(where) if p.is_file()) if root and root.is_dir() else []
        if found:
            shutil.copyfile(found[0], target / name)
        elif not (target / name).is_file():
            missing.append(f"{name}: not found at {where} in the {kind} folder; put the text there by hand")
    return missing


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("zip", nargs="?", type=pathlib.Path)
    p.add_argument("--commit", default="")
    p.add_argument("--gather", type=pathlib.Path)
    p.add_argument("--build", type=pathlib.Path)
    p.add_argument("--sdks", type=pathlib.Path)
    a = p.parse_args()
    if bool(a.zip) == bool(a.gather):
        p.error("name a zip to check, or a folder with --gather")
    wrong, notes = check(a.zip, a.commit) if a.zip else (gather(a.gather, a.build, a.sdks), [])
    for line in wrong:
        print("NOT READY  " + line)
    if a.zip:
        print("\nFor the release notes:\n\n" + "\n".join(notes) + "\n")
        print(f"{len(wrong)} things to put right." if wrong else "Ready.")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
