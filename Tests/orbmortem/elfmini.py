#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Just enough of an ELF32 reader for the orbmortem tests; loadable contents and function symbols."""

import bisect
import struct

SHT_PROGBITS = 1
SHT_SYMTAB = 2
SHF_ALLOC = 2


class Elf:
    def __init__(self, filename):
        with open(filename, 'rb') as f:
            d = f.read()

        if d[:4] != b'\x7fELF' or d[4] != 1 or d[5] != 1:
            raise ValueError('%s is not a little endian ELF32 file' % filename)

        self.entry = struct.unpack_from('<I', d, 0x18)[0]
        shoff = struct.unpack_from('<I', d, 0x20)[0]
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2E)
        sh = [struct.unpack_from('<IIIIIIIIII', d, shoff + i * shentsize) for i in range(shnum)]
        strs = sh[shstrndx]

        def name(off, table):
            end = d.index(b'\0', table[4] + off)
            return d[table[4] + off:end].decode()

        self.sections = []          # (address, bytes, name), sorted by address
        self.symbols = {}           # name -> address (Thumb bit removed for functions)
        self.functions = []         # (address, size, name), sorted by address

        for s in sh:
            if s[1] == SHT_PROGBITS and (s[2] & SHF_ALLOC) and s[5]:
                self.sections.append((s[3], d[s[4]:s[4] + s[5]], name(s[0], strs)))

        self.sections.sort()

        for s in sh:
            if s[1] == SHT_SYMTAB:
                strtab = sh[s[6]]
                for o in range(s[4], s[4] + s[5], 16):
                    st_name, st_value, st_size, st_info, _, st_shndx = struct.unpack_from('<IIIBBH', d, o)
                    n = name(st_name, strtab)
                    if not n or n.startswith('$') or st_shndx == 0:
                        continue
                    kind = st_info & 0xF
                    if kind == 2:   # Function
                        st_value &= ~1
                        if st_size:
                            self.functions.append((st_value, st_size, n))
                    if kind in (0, 1, 2):
                        self.symbols.setdefault(n, st_value)

        self.functions.sort()
        self._fstarts = [f[0] for f in self.functions]

    def read(self, addr, length):
        """Return length bytes of image contents at addr, or None if they are not all there"""
        for start, data, _ in self.sections:
            if start <= addr and addr + length <= start + len(data):
                return data[addr - start:addr - start + length]
        return None

    def halfword(self, addr):
        b = self.read(addr, 2)
        return None if b is None else b[0] | (b[1] << 8)

    def function_at(self, addr):
        i = bisect.bisect_right(self._fstarts, addr) - 1
        if i >= 0:
            start, size, n = self.functions[i]
            if addr < start + size:
                return n
        return None
