#!/usr/bin/env python3
import json, os, zipfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIST = os.path.join(ROOT, "dist")
with open(os.path.join(DIST, "manifest.json"), encoding="utf-8") as f:
    m = json.load(f)
pkg = os.path.join(DIST, f"{m['name']}_{m['version']}.levipack")
with zipfile.ZipFile(pkg, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.write(os.path.join(DIST, "manifest.json"), "manifest.json")
    z.write(os.path.join(DIST, m["entry"]), m["entry"])
    icon = os.path.join(DIST, "icon.png")
    if os.path.exists(icon):
        z.write(icon, "icon.png")
print("==>", pkg, os.path.getsize(pkg), "B")
