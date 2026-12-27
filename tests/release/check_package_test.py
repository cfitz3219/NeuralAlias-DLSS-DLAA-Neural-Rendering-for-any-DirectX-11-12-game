"""Builds a small made-up download, sees it accepted, then breaks one thing at a time and sees each refused."""
import hashlib
import json
import pathlib
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools" / "release"))
import check_package as cp  # noqa: E402

COMMIT = "1234567" + "0" * 33


def good():
    store = {n: n.encode() for n in (
        "dx11/NeuralAliasDXGI.dll", "dx12/NeuralAliasDXGI.dll", "NAProfile.exe", "nvngx_dlss.dll",
        "fsr316/amd_fidelityfx_upscaler_dx12.dll", "fsr316/amd_fidelityfx_framegeneration_dx12.dll")}
    store["fsr316/LICENSE.md"] = b"a licence " * 40
    files = {"store/" + n: b for n, b in store.items()}
    files.update({n: b"x" for n in ("NeuralAliasInstaller.exe", "LICENSE.txt", "READ-ME.txt", "engine/na-engine.ps1",
                                    "engine/na-bug-report.ps1", "ui/index.html")})
    files["THIRD-PARTY-NOTICES.txt"] = b"The DLSS runtime (nvngx_dlss.dll)"
    files.update({"licences/" + n: b"somebody@example.org may be named here. " * 10 for n in cp.LICENCES})
    files["store/package.json"] = json.dumps({
        "source_commit": COMMIT, "architecture": "x64", "made": "2026-12-27T00:00:00Z",
        "files": [{"name": n.replace("/", "\\"), "sha256": hashlib.sha256(b).hexdigest().upper()} for n, b in store.items()],
    }).encode()
    return files


def verdict(files, name="NeuralAlias-Beta-1234567.zip", commit=COMMIT, top="NeuralAlias-Beta/"):
    with tempfile.TemporaryDirectory() as d:
        path = pathlib.Path(d) / name
        with zipfile.ZipFile(path, "w") as z:
            for n, b in files.items():
                z.writestr(top + n, b)
        wrong, notes = cp.check(path, commit)
        assert notes[1] == "SHA-256: " + hashlib.sha256(path.read_bytes()).hexdigest()
        return wrong


class Package(unittest.TestCase):
    def refused(self, words, files, **how):
        wrong = verdict(files, **how)
        self.assertEqual(len(wrong), 1, wrong)
        self.assertIn(words, wrong[0])

    def test_a_right_download_is_accepted(self):
        self.assertEqual(verdict(good()), [])

    def test_every_missing_file_is_noticed(self):
        for name in good():
            files = good()
            del files[name]
            self.assertTrue(any(name in w or "LICENSE" in w for w in verdict(files)), name)

    def test_damaged_or_unlisted_store_file(self):
        self.refused("not the file package.json lists", {**good(), "store/nvngx_dlss.dll": b"changed"})
        self.refused("not listed", {**good(), "store/extra.txt": b"x"})

    def test_wrong_build(self):
        self.refused("not from", good(), commit="f" * 40)
        self.refused("update check", good(), name="NeuralAlias-Beta.zip")

    def test_what_must_never_be_in_it(self):
        for name in ("mail.dat", "store/MAIL.DAT", "engine/run.log", "ui/x.pdb", "a.raw"):
            self.assertTrue(any("never" in w for w in verdict({**good(), name: b"x"})), name)
        self.refused("does not know", {**good(), "other.dll": b"x"})
        self.refused("outside", {**good(), "ui/../../x.txt": b"x"})
        self.refused("inside one folder", good(), top="")

    def test_keys_and_personal_things_are_refused_and_never_repeated(self):
        key = b"re_" + b"A1b2C3d4" * 4
        self.refused("a key", {**good(), "engine/na-engine.ps1": b"$k='" + key + b"'"})
        self.assertNotIn(key.decode(), " ".join(verdict({**good(), "engine/na-engine.ps1": key})))
        self.refused("mail address", {**good(), "ui/app.js": b"mailto:someone@example.org"})
        self.refused("folder", {**good(), "READ-ME.txt": rb"C:\Users\Someone\x"})

    def test_a_shipped_nvidia_file_must_be_in_the_notices(self):
        files = good()
        files["store/nvngx_dlssg.dll"] = b"g"
        p = json.loads(files["store/package.json"])
        p["files"].append({"name": "nvngx_dlssg.dll", "sha256": hashlib.sha256(b"g").hexdigest()})
        files["store/package.json"] = json.dumps(p).encode()
        self.refused("does not name nvngx_dlssg.dll", files)

    def test_unreadable_package_list(self):
        for text in (b"", b"{", b"[]", b'{"files": 3}', b'{"files": [{}]}'):
            self.assertTrue(any("cannot be read" in w for w in verdict({**good(), "store/package.json": text})), text)

    def test_every_licence_kept_in_the_repository_is_there(self):
        with tempfile.TemporaryDirectory() as d:
            missing = cp.gather(pathlib.Path(d), None, None)
            by_hand = {n for n, (kind, _) in cp.LICENCES.items() if kind != "repo"}
            self.assertEqual({m.split(":")[0] for m in missing}, by_hand)
            self.assertTrue(all(p.stat().st_size > 200 for p in pathlib.Path(d).iterdir()))


if __name__ == "__main__":
    unittest.main()
