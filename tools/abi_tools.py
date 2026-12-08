#!/usr/bin/env python3
"""abi_tools.py -- keep ads.h, the built library, and ads.def in agreement.

  abi_tools.py check <libads.so>   exported symbols == functions declared in
                                   ads.h (nothing missing, nothing extra,
                                   nothing non-ADS_ leaking)
  abi_tools.py gen-def             write ads.def (Windows export list) from ads.h
  abi_tools.py check-def           ads.def on disk matches what gen-def would write

Why it exists: a client shipped an ads.dll/ads.def built from an older ADS
and nobody noticed because nothing compared them. ads.h is the single
source of truth; everything else is checked against it.
"""
import re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEADER = ROOT / "include" / "ads.h"
DEF = ROOT / "ads.def"

def declared():
    text = HEADER.read_text()
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)       # drop comments
    return sorted(set(re.findall(r"\bADS_CALL\s+(ADS_\w+)\s*\(", text)))

def exported(lib):
    out = subprocess.run(["nm", "-D", "--defined-only", lib], capture_output=True, text=True, check=True).stdout
    return sorted({l.split()[-1] for l in out.splitlines() if len(l.split()) == 3 and l.split()[1] in "TtDdBbRrWw"})

def def_text():
    return "LIBRARY ads\nEXPORTS\n" + "".join(f"    {n}\n" for n in declared())

def main(argv):
    if len(argv) < 2: print(__doc__); return 2
    cmd = argv[1]
    if cmd == "gen-def":
        DEF.write_text(def_text()); print(f"wrote {DEF} ({len(declared())} exports)"); return 0
    if cmd == "check-def":
        if not DEF.exists() or DEF.read_text() != def_text():
            print("FAIL: ads.def is missing or stale; run: python3 tools/abi_tools.py gen-def"); return 1
        print(f"OK: ads.def matches ads.h ({len(declared())} exports)"); return 0
    if cmd == "check" and len(argv) == 3:
        want, got = set(declared()), set(exported(argv[2]))
        missing, extra = sorted(want - got), sorted(got - want)
        for n in missing: print(f"FAIL: declared in ads.h but not exported: {n}")
        for n in extra:   print(f"FAIL: exported but not declared in ads.h: {n}")
        if missing or extra: return 1
        print(f"OK: {len(want)} exported symbols match ads.h exactly"); return 0
    print(__doc__); return 2

sys.exit(main(sys.argv))
