"""Builds small PE32 files for tests, with code assembled by Keystone.

Sections are placed in the order they are added, one section alignment apart, starting
at RVA 0x1000. Imports are placed first so their IAT addresses are known before any code
that calls them is assembled.
"""

from __future__ import annotations

import struct

SECTION_ALIGN = 0x1000
FILE_ALIGN = 0x200

CODE = 0x60000020   # code | execute | read
RDATA = 0x40000040  # initialized data | read
DATA = 0xC0000040   # initialized data | read | write


def _align(x: int, a: int) -> int:
    return (x + a - 1) & ~(a - 1)


def assemble(source: str, address: int) -> bytes:
    """Assemble Intel-syntax x86-32 `source` as if placed at `address`."""
    import keystone

    ks = keystone.Ks(keystone.KS_ARCH_X86, keystone.KS_MODE_32)
    # The assembler does not accept comments; drop anything after ';' on each line.
    source = "\n".join(line.split(";", 1)[0] for line in source.splitlines())
    encoding, _count = ks.asm(source, address)
    return bytes(encoding or [])


class PEBuilder:
    def __init__(self, image_base: int = 0x400000, dll: bool = False, machine: int = 0x14C):
        self.image_base = image_base
        self.dll = dll
        self.machine = machine
        self.sections: list[tuple[str, bytes, int, int, int]] = []  # name, data, chars, rva, vsize
        self.next_rva = SECTION_ALIGN
        self.entry_rva = 0
        self.dirs: dict[int, tuple[int, int]] = {}

    @property
    def base(self) -> int:
        return self.image_base

    def add_section(self, name: str, data: bytes, characteristics: int, virtual_size: int | None = None) -> int:
        rva = self.next_rva
        vsize = max(virtual_size or 0, len(data), 1)
        self.sections.append((name, bytes(data), characteristics, rva, vsize))
        self.next_rva = _align(rva + vsize, SECTION_ALIGN)
        return rva

    def add_code(self, source_or_fn, name: str = ".text") -> int:
        """Add a code section. `source_or_fn` is assembly text, or a function from the
        section's virtual address to assembly text."""
        rva = self.next_rva
        va = self.image_base + rva
        source = source_or_fn(va) if callable(source_or_fn) else source_or_fn
        return self.add_section(name, assemble(source, va), CODE)

    def set_entry(self, rva: int) -> None:
        self.entry_rva = rva

    def add_imports(self, imports: dict[str, list[str | int]]) -> dict[tuple[str, str | int], int]:
        """Add an import section. Returns {(dll, name or ordinal): IAT virtual address}."""
        rva = self.next_rva
        dlls = list(imports)
        desc_size = 20 * (len(dlls) + 1)
        pos = desc_size
        lookup_rvas, iat_rvas = {}, {}
        for dll in dlls:
            n = len(imports[dll]) + 1
            lookup_rvas[dll] = pos
            pos += 4 * n
            iat_rvas[dll] = pos
            pos += 4 * n
        name_rvas, hint_rvas = {}, {}
        strings = bytearray()
        for dll in dlls:
            name_rvas[dll] = pos + len(strings)
            strings += dll.encode() + b"\0"
            if len(strings) % 2:
                strings += b"\0"
            for fn in imports[dll]:
                if isinstance(fn, str):
                    hint_rvas[(dll, fn)] = pos + len(strings)
                    strings += struct.pack("<H", 0) + fn.encode() + b"\0"
                    if len(strings) % 2:
                        strings += b"\0"
        blob = bytearray(pos) + strings
        result = {}
        for i, dll in enumerate(dlls):
            struct.pack_into("<5I", blob, 20 * i, rva + lookup_rvas[dll], 0, 0,
                             rva + name_rvas[dll], rva + iat_rvas[dll])
            for j, fn in enumerate(imports[dll]):
                value = (0x80000000 | fn) if isinstance(fn, int) else rva + hint_rvas[(dll, fn)]
                struct.pack_into("<I", blob, lookup_rvas[dll] + 4 * j, value)
                struct.pack_into("<I", blob, iat_rvas[dll] + 4 * j, value)
                result[(dll, fn)] = self.image_base + rva + iat_rvas[dll] + 4 * j
        self.add_section(".idata", bytes(blob), DATA)
        self.dirs[1] = (rva, desc_size)
        return result

    def add_exports(self, dll_name: str, exports: list[tuple[str | None, int]], ordinal_base: int = 1) -> int:
        """Add an export section. `exports` is [(name or None, rva)] in ordinal order."""
        rva = self.next_rva
        n = len(exports)
        named = sorted((name, i) for i, (name, _r) in enumerate(exports) if name)
        functions_off = 40
        names_off = functions_off + 4 * n
        ordinals_off = names_off + 4 * len(named)
        strings_off = ordinals_off + 2 * len(named)
        strings = bytearray()
        dll_name_off = strings_off + len(strings)
        strings += dll_name.encode() + b"\0"
        name_offs = []
        for name, _i in named:
            name_offs.append(strings_off + len(strings))
            strings += name.encode() + b"\0"
        blob = bytearray(strings_off) + strings
        struct.pack_into("<IIHHIIIIIII", blob, 0, 0, 0, 0, 0, rva + dll_name_off, ordinal_base, n,
                         len(named), rva + functions_off, rva + names_off, rva + ordinals_off)
        for i, (_name, func_rva) in enumerate(exports):
            struct.pack_into("<I", blob, functions_off + 4 * i, func_rva)
        for k, (name, i) in enumerate(named):
            struct.pack_into("<I", blob, names_off + 4 * k, rva + name_offs[k])
            struct.pack_into("<H", blob, ordinals_off + 2 * k, i)
        self.add_section(".edata", bytes(blob), RDATA)
        self.dirs[0] = (rva, len(blob))
        return rva

    def add_relocations(self, rvas: list[int]) -> int:
        blocks = bytearray()
        pages: dict[int, list[int]] = {}
        for r in sorted(rvas):
            pages.setdefault(r & ~0xFFF, []).append(r & 0xFFF)
        for page, offsets in pages.items():
            entries = [(3 << 12) | o for o in offsets]
            if len(entries) % 2:
                entries.append(0)
            blocks += struct.pack("<II", page, 8 + 2 * len(entries))
            blocks += struct.pack(f"<{len(entries)}H", *entries)
        rva = self.add_section(".reloc", bytes(blocks), RDATA)
        self.dirs[5] = (rva, len(blocks))
        return rva

    def add_tls(self, callback_vas: list[int]) -> int:
        rva = self.next_rva
        va = self.image_base + rva
        # directory (24) | index slot (4) | callbacks (4 * n + 4)
        callbacks_va = va + 28
        blob = struct.pack("<6I", 0, 0, va + 24, callbacks_va, 0, 0) + struct.pack("<I", 0)
        blob += struct.pack(f"<{len(callback_vas) + 1}I", *callback_vas, 0)
        self.add_section(".tls", blob, DATA)
        self.dirs[9] = (rva, 24)
        return rva

    def set_directory(self, index: int, rva: int, size: int) -> None:
        self.dirs[index] = (rva, size)

    def build(self) -> bytes:
        nt_off = 0x80
        opt_size = 224
        headers_size = _align(nt_off + 4 + 20 + opt_size + 40 * len(self.sections), FILE_ALIGN)
        raw_pos = headers_size
        layout = []
        for name, data, chars, rva, vsize in self.sections:
            raw_size = _align(len(data), FILE_ALIGN)
            layout.append((name, data, chars, rva, vsize, raw_pos, raw_size))
            raw_pos += raw_size
        out = bytearray(raw_pos)
        out[0:2] = b"MZ"
        struct.pack_into("<I", out, 0x3C, nt_off)
        out[nt_off:nt_off + 4] = b"PE\0\0"
        characteristics = 0x0102 | (0x2000 if self.dll else 0)
        struct.pack_into("<HHIIIHH", out, nt_off + 4, self.machine, len(self.sections), 0, 0, 0,
                         opt_size, characteristics)
        opt = nt_off + 24
        struct.pack_into("<HBB", out, opt, 0x10B, 1, 0)
        struct.pack_into("<I", out, opt + 16, self.entry_rva)
        struct.pack_into("<I", out, opt + 28, self.image_base)
        struct.pack_into("<II", out, opt + 32, SECTION_ALIGN, FILE_ALIGN)
        struct.pack_into("<HH", out, opt + 40, 4, 0)
        struct.pack_into("<HH", out, opt + 48, 4, 0)
        struct.pack_into("<I", out, opt + 56, self.next_rva)
        struct.pack_into("<I", out, opt + 60, headers_size)
        struct.pack_into("<HH", out, opt + 68, 2, 0)
        struct.pack_into("<IIII", out, opt + 72, 0x100000, 0x1000, 0x100000, 0x1000)
        struct.pack_into("<I", out, opt + 92, 16)
        for index, (rva, size) in self.dirs.items():
            struct.pack_into("<II", out, opt + 96 + 8 * index, rva, size)
        sec = opt + opt_size
        for i, (name, data, chars, rva, vsize, raw_off, raw_size) in enumerate(layout):
            struct.pack_into("<8sIIIIIIHHI", out, sec + 40 * i, name.encode()[:8], vsize, rva,
                             raw_size, raw_off, 0, 0, 0, 0, chars)
            out[raw_off:raw_off + len(data)] = data
        return bytes(out)
