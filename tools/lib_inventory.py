"""Which XDK library functions the game's own code calls, named from config/game.toml where known.

Usage: py -3.13 tools/lib_inventory.py <xbe> [--config config/game.toml] [--section D3D] [--unnamed]

Sweeps .text for direct calls and jumps whose target lies in a library section (D3D, D3DX, XGRPH, DSOUND, XPP),
or is a named symbol anywhere (XAPI, LIBCMT and DMUSIC are linked into .text). A missing [symbols] name whose
function the game never calls needs no host replacement. Prints to the console only.
"""
import argparse
from collections import defaultdict

import capstone

from xbe_image import Xbe, load_names

LIBRARY_SECTIONS = ("D3D", "D3DX", "XGRPH", "DSOUND", "XPP")


def main():
    p = argparse.ArgumentParser(usage=__doc__)
    p.add_argument("xbe")
    p.add_argument("--config", default="config/game.toml")
    p.add_argument("--section", help="only targets in this section")
    p.add_argument("--unnamed", action="store_true", help="only targets with no name in the config")
    a = p.parse_args()

    x = Xbe(a.xbe)
    names = load_names(a.config)
    text = x.section(".text")
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.skipdata = True

    sites = defaultdict(list)
    for i in md.disasm(x.section_bytes(text), text.va):
        if i.mnemonic not in ("call", "jmp") or not i.op_str.startswith("0x"):
            continue
        t = int(i.op_str, 16)
        sec = x.section(t)
        if sec is None:
            continue
        if sec.name in LIBRARY_SECTIONS or t in names:
            sites[t].append(i.address)

    rows = []
    for t, calls in sorted(sites.items()):
        sec = x.section(t).name
        if a.section and sec != a.section:
            continue
        name = names.get(t, "")
        if a.unnamed and name:
            continue
        rows.append((sec, t, name, len(calls)))

    by_sec = defaultdict(int)
    for sec, t, name, n in rows:
        by_sec[sec] += 1
        print(f"{sec:<7} {t:08X}  {n:>4} sites  {name}")
    print("-- targets per section: " + ", ".join(f"{k} {v}" for k, v in sorted(by_sec.items())))
    named = sum(1 for r in rows if r[2])
    print(f"-- {len(rows)} targets, {named} named, {len(rows) - named} unnamed")


if __name__ == "__main__":
    main()
