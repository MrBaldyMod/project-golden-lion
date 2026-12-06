"""Print an XBE's header facts: certificate, entry, kernel thunk, XDK library versions, sections, SHA-1.

Usage: python tools/xbe_info.py assets/default.xbe
Reads only; prints facts (addresses, names, versions), never the image's bytes.
"""
import hashlib
import struct
import sys

ENTRY_KEYS = {"retail": 0xA8FC57AB, "debug": 0x94859D4B}
THUNK_KEYS = {"retail": 0x5B6D40B6, "debug": 0xEFB1F152}
REGIONS = {1: "NA", 2: "JP", 4: "ROW", 0x80000000: "MFG"}


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def cstr(b, o):
    end = b.index(b"\0", o)
    return b[o:end].decode("ascii", "replace")


def main(path):
    data = open(path, "rb").read()
    if data[:4] != b"XBEH":
        sys.exit(f"{path}: not an XBE")
    base = u32(data, 0x104)

    def off(va):
        return va - base

    # entry and kernel thunk are XORed with the retail or the debug key; the one that lands inside the image wins
    image_size = u32(data, 0x10C)
    kind = "retail"
    for k in ("retail", "debug"):
        if base <= u32(data, 0x128) ^ ENTRY_KEYS[k] < base + image_size:
            kind = k
            break
    entry = u32(data, 0x128) ^ ENTRY_KEYS[kind]
    thunk = u32(data, 0x158) ^ THUNK_KEYS[kind]

    cert = off(u32(data, 0x118))
    title_id = u32(data, cert + 8)
    title = data[cert + 0xC:cert + 0xC + 80].decode("utf-16-le").split("\0")[0]
    media = u32(data, cert + 0x9C)
    region = u32(data, cert + 0xA0)
    regions = "+".join(n for bit, n in REGIONS.items() if region & bit) or hex(region)

    print(f"file        {path}")
    print(f"sha1        {hashlib.sha1(data).hexdigest()}")
    print(f"title       {title}  (id 0x{title_id:08X}, region {regions}, media 0x{media:X})")
    print(f"build       {kind}")
    print(f"base        0x{base:08X}  image 0x{image_size:08X}")
    print(f"entry       0x{entry:08X}")
    print(f"kernel thunk 0x{thunk:08X}")
    print(f"tls         0x{u32(data, 0x12C):08X}")

    print("libraries")
    count, at = u32(data, 0x160), off(u32(data, 0x164))
    for i in range(count):
        o = at + i * 16
        name = data[o:o + 8].split(b"\0")[0].decode("ascii")
        major, minor, build, flags = struct.unpack_from("<HHHH", data, o + 8)
        print(f"  {name:<9} {major}.{minor}.{build}  flags 0x{flags:04X}")

    print("sections")
    count, at = u32(data, 0x11C), off(u32(data, 0x120))
    for i in range(count):
        o = at + i * 56
        flags, va, vsize, raw, rsize, name_va = struct.unpack_from("<6I", data, o)
        attrs = "".join(c for bit, c in ((1, "W"), (4, "X")) if flags & bit)
        print(f"  {cstr(data, off(name_va)):<10} va 0x{va:08X}  vsize 0x{vsize:08X}  raw 0x{rsize:08X}  {attrs}")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(sys.argv[1])
