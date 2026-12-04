"""Makes a copy of the installer window that can be looked at in a plain browser.

The shipped window (installer/ui) holds no made-up data. This copies it to a folder of your choice and puts
standin.js in front of app.js, so the copy shows a made-up library and made-up results.

    python construction/installer/preview/make_preview.py [output folder]

Without an output folder it writes to build/installer-preview. Then open index.html there.
"""
import shutil
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
repo = here.parents[2]
ui = repo / "installer" / "ui"
out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else repo / "build" / "installer-preview"

if out == ui or ui in out.parents:
    sys.exit("The preview must not be written inside installer/ui: that folder ships.")
if out.exists():
    if not (out / "standin.js").is_file():
        sys.exit(f"{out} exists and is not an earlier preview. Choose another folder.")
    shutil.rmtree(out)
shutil.copytree(ui, out)
shutil.copyfile(here / "standin.js", out / "standin.js")

page = out / "index.html"
text = page.read_text(encoding="utf-8")
mark = '<script src="app.js"></script>'
if text.count(mark) != 1:
    sys.exit("index.html no longer loads app.js the way this script expects; update make_preview.py.")
page.write_text(text.replace(mark, '<script src="standin.js"></script>\n' + mark), encoding="utf-8", newline="\n")
print(f"Preview written to {out}. Open {page} in a browser.")
