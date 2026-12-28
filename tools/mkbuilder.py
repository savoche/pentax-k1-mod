#!/usr/bin/env python3
"""Write docs/index.html: the card builder page with the mod's own files embedded (no Ricoh data)."""
import base64, glob, json, os
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
menus = sorted(os.path.relpath(p, root).replace(os.sep, "/") for p in glob.glob(os.path.join(root, "card/K1/MENU*.BIN")))   # every part the build made
names = ["card/script/startup.ttl", *menus, "card/K1/FONT.BIN", "card/K1/CMD.TXT",
         "card/K1/LENSES.TXT", "card/K1/LENSNAME.TXT", "setup/script-mode-on/00077970.562", "setup/script-mode-off/00077970.562"]
files = {n: base64.b64encode(open(os.path.join(root, n), "rb").read()).decode() for n in names}
version = open(os.path.join(root, "VERSION")).read().strip()
page = open(os.path.join(root, "tools/builder.html"), encoding="utf-8").read()
page = page.replace("__VERSION__", version).replace("__FILES__", json.dumps(files, indent=0))
open(os.path.join(root, "docs/index.html"), "w", encoding="utf-8", newline="\n").write(page)
print("docs/index.html", len(page), "bytes")
