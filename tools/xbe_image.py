"""Minimal XBE loader shared by the tools: sections, virtual-address reads, the names in config/game.toml."""
import re
import struct


class Section:
    def __init__(self, name, va, vsize, raw, rsize, flags):
        self.name, self.va, self.vsize, self.raw, self.rsize, self.flags = name, va, vsize, raw, rsize, flags

    def contains(self, va):
        return self.va <= va < self.va + self.vsize


class Xbe:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        if self.data[:4] != b"XBEH":
            raise ValueError(f"{path}: not an XBE")
        self.base = self.u32_file(0x104)
        self.sections = []
        count, at = self.u32_file(0x11C), self.u32_file(0x120) - self.base
        for i in range(count):
            flags, va, vsize, raw, rsize, name_va = struct.unpack_from("<6I", self.data, at + i * 56)
            name_off = name_va - self.base
            name = self.data[name_off:self.data.index(b"\0", name_off)].decode("ascii")
            self.sections.append(Section(name, va, vsize, raw, rsize, flags))

    def u32_file(self, off):
        return struct.unpack_from("<I", self.data, off)[0]

    def section(self, name_or_va):
        for s in self.sections:
            if s.name == name_or_va or (isinstance(name_or_va, int) and s.contains(name_or_va)):
                return s
        return None

    def read(self, va, size):
        """Bytes at va (zero past the stored part of a section)."""
        s = self.section(va)
        if s is None:
            raise ValueError(f"0x{va:X} is in no section")
        off = va - s.va
        stored = self.data[s.raw + off:s.raw + min(off + size, s.rsize)] if off < s.rsize else b""
        return stored + b"\0" * (size - len(stored))

    def section_bytes(self, s):
        return self.read(s.va, s.vsize)


def load_names(config_path):
    """address -> name from the [symbols], [data] and [names] tables of a game config (0 entries skipped)."""
    names, table = {}, None
    try:
        lines = open(config_path, encoding="utf-8").read().splitlines()
    except FileNotFoundError:
        return names
    for line in lines:
        line = line.split("#", 1)[0].strip()
        if line.startswith("["):
            table = line.strip("[]")
            continue
        m = re.match(r"(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)$", line)
        if m and table in ("symbols", "data", "names"):
            va = int(m.group(2), 0)
            if va:
                names.setdefault(va, m.group(1))
    return names
