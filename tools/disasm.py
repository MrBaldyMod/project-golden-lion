"""Disassemble the game's XBE, naming known addresses from config/game.toml.

Usage:
  py -3.13 tools/disasm.py <xbe> <va> [count]          disassemble count instructions (default 40) from va
  py -3.13 tools/disasm.py <xbe> --callers <va>        every direct call or jump to va, in all code sections
Options: --config <toml> (default config/game.toml)
Prints to the console only; nothing is written to disk.
"""
import argparse
import re

import capstone

from xbe_image import Xbe, load_names

CODE = (".text", "D3D", "D3DX", "XGRPH", "DSOUND", "XPP")


def name_operands(text, names):
    def sub(m):
        va = int(m.group(0), 16)
        return f"{m.group(0)} <{names[va]}>" if va in names else m.group(0)
    return re.sub(r"0x[0-9a-f]{5,8}", sub, text)


def disasm(x, va, count, names):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    code = x.read(va, count * 15)
    for n, i in enumerate(md.disasm(code, va)):
        if n >= count:
            break
        label = f"  <{names[i.address]}>" if i.address in names and n else ""
        print(f"{i.address:08X}  {i.bytes.hex():<20} {i.mnemonic} {name_operands(i.op_str, names)}{label}")


def callers(x, target, names):
    """Direct rel32 calls/jumps to target, found by a linear sweep of each code section."""
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.skipdata = True
    hits = []
    for s in x.sections:
        if s.name not in CODE:
            continue
        for i in md.disasm(x.section_bytes(s), s.va):
            if i.mnemonic in ("call", "jmp") and i.op_str.startswith("0x") and int(i.op_str, 16) == target:
                hits.append((i.address, i.mnemonic, s.name))
    label = f" <{names[target]}>" if target in names else ""
    print(f"{len(hits)} direct calls/jumps to 0x{target:08X}{label}")
    for va, m, sec in hits:
        print(f"  {va:08X}  {m:<4} in {sec}")


def main():
    p = argparse.ArgumentParser(usage=__doc__)
    p.add_argument("xbe")
    p.add_argument("va", nargs="?")
    p.add_argument("count", nargs="?", type=int, default=40)
    p.add_argument("--callers")
    p.add_argument("--config", default="config/game.toml")
    a = p.parse_args()
    x = Xbe(a.xbe)
    names = load_names(a.config)
    if a.callers:
        callers(x, int(a.callers, 16), names)
    elif a.va:
        disasm(x, int(a.va, 16), a.count, names)
    else:
        p.print_usage()


if __name__ == "__main__":
    main()
