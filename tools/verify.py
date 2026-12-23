#!/usr/bin/env python3
"""Verify the mod's byte signatures are unique in a libminecraftpe.so."""
import mmap, re, sys

SIGS = {
    "ClientInstanceUpdate": "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 59 D0 3B D5 ? ? ? 52 F5 03 02 2A",
    "GetFov": "? ? ? FC ? ? ? 6D ? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? 91 08 40 20 1E F4 03 01 2A",
    "NormalTick": "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39",
    "ClientInstanceGetLocalPlayer": "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA ? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? ? ? ? ? ? E0 03 1F AA ? ? ? F9 ? ? ? F8 1F 01 09 EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 C0 03 5F D6 ? ? ? ? C0 03 5F D6",
}

def parse(p):
    masks, off = [], 0
    for tok in p.split():
        if tok == "?":
            masks.append((off, None)); off += 1
        else:
            masks.append((off, int(tok, 16))); off += 1
    return masks, off

def search(data, masks, length):
    fixed = [(o, b) for o, b in masks if b is not None]
    o0, b0 = fixed[0]
    out, start = [], 0
    while True:
        j = data.find(bytes([b0]), start)
        if j < 0:
            break
        base = j - o0
        if base >= 0 and base + length <= len(data):
            if all(data[base + o] == b for o, b in fixed):
                out.append(base)
        start = j + 1
    return out

def main():
    path = sys.argv[1]
    f = open(path, "rb")
    data = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    bad = 0
    for name, sig in SIGS.items():
        hits = search(data, *parse(sig))
        print(f"{name}: {len(hits)} hit(s){'' if len(hits)==1 else '  <-- FAIL'} {[hex(x) for x in hits[:3]]}")
        bad += len(hits) != 1
    sys.exit(1 if bad else 0)

if __name__ == "__main__":
    main()
