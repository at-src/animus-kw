"""Reader for Portable Executable (PE) files.

Parses only what the engine needs: headers, sections, data directories, imports,
exports, base relocations, the TLS directory and the version resource. The file is read
into memory once and never modified.
"""

from __future__ import annotations

import math
import struct
from dataclasses import dataclass, field

MACHINE_I386 = 0x014C
MACHINE_AMD64 = 0x8664

OPT_MAGIC_PE32 = 0x10B
OPT_MAGIC_PE32_PLUS = 0x20B

SCN_CNT_CODE = 0x00000020
SCN_MEM_EXECUTE = 0x20000000
SCN_MEM_READ = 0x40000000
SCN_MEM_WRITE = 0x80000000

DIR_EXPORT = 0
DIR_IMPORT = 1
DIR_RESOURCE = 2
DIR_BASERELOC = 5
DIR_TLS = 9
DIR_IAT = 12
DIR_DELAY_IMPORT = 13

REL_ABSOLUTE = 0
REL_HIGHLOW = 3

RT_VERSION = 16


class PEError(Exception):
    """The file is not a PE file, or a structure in it is malformed."""


@dataclass
class Section:
    name: str
    virtual_address: int
    virtual_size: int
    raw_offset: int
    raw_size: int
    characteristics: int
    entropy: float = 0.0

    @property
    def is_executable(self) -> bool:
        return bool(self.characteristics & (SCN_MEM_EXECUTE | SCN_CNT_CODE))

    @property
    def is_writable(self) -> bool:
        return bool(self.characteristics & SCN_MEM_WRITE)

    @property
    def mapped_size(self) -> int:
        return max(self.virtual_size, self.raw_size)


@dataclass
class ImportedFunction:
    dll: str
    name: str | None
    ordinal: int | None
    hint: int
    iat_va: int

    @property
    def label(self) -> str:
        return self.name if self.name is not None else f"#{self.ordinal}"


@dataclass
class ExportedFunction:
    name: str | None
    ordinal: int
    rva: int
    forwarder: str | None = None


@dataclass
class Tls:
    raw_start_va: int
    raw_end_va: int
    index_va: int
    callbacks: list[int] = field(default_factory=list)
    zero_fill: int = 0


@dataclass
class VersionInfo:
    file_version: tuple[int, int, int, int] | None = None
    product_version: tuple[int, int, int, int] | None = None
    strings: dict[str, str] = field(default_factory=dict)


def _u8(b, o):
    return b[o]


def _u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def _u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def shannon_entropy(data: bytes) -> float:
    """Bits of entropy per byte, 0.0 to 8.0."""
    if not data:
        return 0.0
    counts = [0] * 256
    for x in data:
        counts[x] += 1
    n = len(data)
    return -sum((c / n) * math.log2(c / n) for c in counts if c)


class PEFile:
    """A parsed PE file. Construct with `PEFile.load(path)` or `PEFile(data)`."""

    def __init__(self, data: bytes, path: str | None = None):
        self.data = bytes(data)
        self.path = path
        self._parse_headers()
        self._imports: list[ImportedFunction] | None = None
        self._exports: list[ExportedFunction] | None = None
        self._relocs: list[int] | None = None

    @classmethod
    def load(cls, path: str) -> "PEFile":
        with open(path, "rb") as f:
            return cls(f.read(), path)

    # ---------------------------------------------------------------- headers

    def _parse_headers(self) -> None:
        b = self.data
        if len(b) < 0x40 or b[:2] != b"MZ":
            raise PEError("no MZ signature")
        self.nt_offset = _u32(b, 0x3C)
        if self.nt_offset + 24 > len(b) or b[self.nt_offset:self.nt_offset + 4] != b"PE\0\0":
            raise PEError("no PE signature")
        coff = self.nt_offset + 4
        self.machine = _u16(b, coff)
        num_sections = _u16(b, coff + 2)
        self.timestamp = _u32(b, coff + 4)
        opt_size = _u16(b, coff + 16)
        self.characteristics = _u16(b, coff + 18)
        opt = coff + 20
        if opt + 2 > len(b):
            raise PEError("truncated optional header")
        self.opt_magic = _u16(b, opt)
        if self.opt_magic == OPT_MAGIC_PE32:
            self.entry_rva = _u32(b, opt + 16)
            self.image_base = _u32(b, opt + 28)
            dirs_count_off, dirs_off = opt + 92, opt + 96
            self.stack_reserve = _u32(b, opt + 72)
            self.heap_reserve = _u32(b, opt + 80)
        elif self.opt_magic == OPT_MAGIC_PE32_PLUS:
            self.entry_rva = _u32(b, opt + 16)
            self.image_base = _u64(b, opt + 24)
            dirs_count_off, dirs_off = opt + 108, opt + 112
            self.stack_reserve = _u64(b, opt + 72)
            self.heap_reserve = _u64(b, opt + 88)
        else:
            raise PEError(f"unknown optional header magic 0x{self.opt_magic:x}")
        self.section_alignment = _u32(b, opt + 32)
        self.file_alignment = _u32(b, opt + 36)
        self.size_of_image = _u32(b, opt + 56)
        self.size_of_headers = _u32(b, opt + 60)
        self.subsystem = _u16(b, opt + 68)
        self.dll_characteristics = _u16(b, opt + 70)
        n_dirs = min(_u32(b, dirs_count_off), 16)
        self.directories: list[tuple[int, int]] = []
        for i in range(16):
            if i < n_dirs and dirs_off + 8 * i + 8 <= len(b):
                self.directories.append((_u32(b, dirs_off + 8 * i), _u32(b, dirs_off + 8 * i + 4)))
            else:
                self.directories.append((0, 0))
        self.sections: list[Section] = []
        sec = opt + opt_size
        for i in range(num_sections):
            s = sec + 40 * i
            if s + 40 > len(b):
                raise PEError("truncated section table")
            name = b[s:s + 8].split(b"\0", 1)[0].decode("latin-1")
            section = Section(
                name=name,
                virtual_size=_u32(b, s + 8),
                virtual_address=_u32(b, s + 12),
                raw_size=_u32(b, s + 16),
                raw_offset=_u32(b, s + 20),
                characteristics=_u32(b, s + 36),
            )
            raw = b[section.raw_offset:section.raw_offset + min(section.raw_size, 8 << 20)]
            section.entropy = round(shannon_entropy(raw), 3)
            self.sections.append(section)

    @property
    def is_pe32(self) -> bool:
        return self.opt_magic == OPT_MAGIC_PE32

    @property
    def is_x86(self) -> bool:
        return self.machine == MACHINE_I386 and self.is_pe32

    @property
    def is_dll(self) -> bool:
        return bool(self.characteristics & 0x2000)

    @property
    def entry_va(self) -> int:
        return self.image_base + self.entry_rva

    # ------------------------------------------------------------ addressing

    def section_for_rva(self, rva: int) -> Section | None:
        for s in self.sections:
            if s.virtual_address <= rva < s.virtual_address + s.mapped_size:
                return s
        return None

    def rva_to_offset(self, rva: int) -> int | None:
        """File offset of `rva`, or None when it is not backed by file data."""
        if rva < self.size_of_headers and rva < len(self.data):
            return rva
        s = self.section_for_rva(rva)
        if s is None:
            return None
        delta = rva - s.virtual_address
        if delta >= s.raw_size:
            return None
        off = s.raw_offset + delta
        return off if off < len(self.data) else None

    def read(self, rva: int, size: int) -> bytes:
        """Bytes at `rva` as mapped in memory; unbacked bytes read as zero."""
        out = bytearray(size)
        i = 0
        while i < size:
            off = self.rva_to_offset(rva + i)
            if off is None:
                i += 1
                continue
            s = self.section_for_rva(rva + i)
            limit = size - i
            if s is not None:
                limit = min(limit, s.raw_size - (rva + i - s.virtual_address))
            chunk = self.data[off:off + limit]
            out[i:i + len(chunk)] = chunk
            i += max(len(chunk), 1)
        return bytes(out)

    def read_u16(self, rva: int) -> int:
        return _u16(self.read(rva, 2), 0)

    def read_u32(self, rva: int) -> int:
        return _u32(self.read(rva, 4), 0)

    def read_cstr(self, rva: int, limit: int = 4096) -> str:
        off = self.rva_to_offset(rva)
        if off is None:
            raise PEError(f"string at rva 0x{rva:x} is not in the file")
        end = self.data.find(b"\0", off, off + limit)
        if end < 0:
            end = min(off + limit, len(self.data))
        return self.data[off:end].decode("latin-1")

    def directory(self, index: int) -> tuple[int, int]:
        return self.directories[index]

    # --------------------------------------------------------------- imports

    @property
    def imports(self) -> list[ImportedFunction]:
        if self._imports is None:
            self._imports = self._parse_imports()
        return self._imports

    def _parse_imports(self) -> list[ImportedFunction]:
        rva, size = self.directory(DIR_IMPORT)
        if not rva:
            return []
        thunk_size = 4 if self.is_pe32 else 8
        ordinal_flag = 1 << (thunk_size * 8 - 1)
        out: list[ImportedFunction] = []
        desc = rva
        for _ in range(4096):
            d = self.read(desc, 20)
            original_first_thunk, _ts, _fwd, name_rva, first_thunk = struct.unpack("<5I", d)
            if not (original_first_thunk or name_rva or first_thunk):
                break
            dll = self.read_cstr(name_rva).lower()
            lookup = original_first_thunk or first_thunk
            for i in range(65536):
                entry = self.read(lookup + i * thunk_size, thunk_size)
                value = int.from_bytes(entry, "little")
                if value == 0:
                    break
                iat_va = self.image_base + first_thunk + i * thunk_size
                if value & ordinal_flag:
                    out.append(ImportedFunction(dll, None, value & 0xFFFF, 0, iat_va))
                else:
                    hint_rva = value & 0x7FFFFFFF
                    out.append(ImportedFunction(dll, self.read_cstr(hint_rva + 2), None,
                                                self.read_u16(hint_rva), iat_va))
            desc += 20
        return out

    def imports_by_dll(self) -> dict[str, list[ImportedFunction]]:
        grouped: dict[str, list[ImportedFunction]] = {}
        for imp in self.imports:
            grouped.setdefault(imp.dll, []).append(imp)
        return grouped

    # --------------------------------------------------------------- exports

    @property
    def exports(self) -> list[ExportedFunction]:
        if self._exports is None:
            self._exports = self._parse_exports()
        return self._exports

    def _parse_exports(self) -> list[ExportedFunction]:
        rva, size = self.directory(DIR_EXPORT)
        if not rva:
            return []
        d = self.read(rva, 40)
        base = _u32(d, 16)
        n_functions = _u32(d, 20)
        n_names = _u32(d, 24)
        functions_rva = _u32(d, 28)
        names_rva = _u32(d, 32)
        ordinals_rva = _u32(d, 36)
        names_by_index: dict[int, str] = {}
        for i in range(min(n_names, 65536)):
            name_rva = self.read_u32(names_rva + 4 * i)
            index = self.read_u16(ordinals_rva + 2 * i)
            names_by_index[index] = self.read_cstr(name_rva)
        out = []
        for i in range(min(n_functions, 65536)):
            func_rva = self.read_u32(functions_rva + 4 * i)
            if func_rva == 0:
                continue
            forwarder = None
            if rva <= func_rva < rva + size:
                forwarder = self.read_cstr(func_rva)
            out.append(ExportedFunction(names_by_index.get(i), base + i, func_rva, forwarder))
        return out

    # ----------------------------------------------------------- relocations

    @property
    def relocations(self) -> list[int]:
        """RVAs of every 32-bit absolute (HIGHLOW) relocation."""
        if self._relocs is None:
            self._relocs = self._parse_relocations()
        return self._relocs

    def rebased(self, new_base: int) -> "PEFile":
        """The same image as if loaded at `new_base`: every relocated value moved by the
        difference, and the header's image base changed. Needs a relocation table."""
        if new_base == self.image_base:
            return self
        if not self.relocations:
            raise PEError(f"cannot move the image to {new_base:#x}: it has no relocations")
        delta = (new_base - self.image_base) & 0xFFFFFFFF
        data = bytearray(self.data)
        for rva in self.relocations:
            off = self.rva_to_offset(rva)
            if off is None or off + 4 > len(data):
                continue
            struct.pack_into("<I", data, off, (struct.unpack_from("<I", data, off)[0] + delta) & 0xFFFFFFFF)
        struct.pack_into("<I", data, self.nt_offset + 4 + 20 + 28, new_base)
        return PEFile(bytes(data), self.path)

    def _parse_relocations(self) -> list[int]:
        rva, size = self.directory(DIR_BASERELOC)
        if not rva or not size:
            return []
        data = self.read(rva, size)
        out = []
        pos = 0
        while pos + 8 <= len(data):
            page, block_size = struct.unpack_from("<II", data, pos)
            if block_size < 8:
                break
            for i in range((block_size - 8) // 2):
                entry = _u16(data, pos + 8 + 2 * i)
                kind, offset = entry >> 12, entry & 0xFFF
                if kind == REL_HIGHLOW:
                    out.append(page + offset)
                elif kind != REL_ABSOLUTE:
                    raise PEError(f"unsupported relocation type {kind}")
            pos += block_size
        return out

    # ------------------------------------------------------------------- TLS

    @property
    def tls(self) -> Tls | None:
        rva, _size = self.directory(DIR_TLS)
        if not rva or not self.is_pe32:
            return None
        d = self.read(rva, 24)
        start, end, index, callbacks_va, zero_fill = struct.unpack_from("<5I", d)
        callbacks = []
        if callbacks_va:
            cb_rva = callbacks_va - self.image_base
            for i in range(256):
                va = self.read_u32(cb_rva + 4 * i)
                if va == 0:
                    break
                callbacks.append(va)
        return Tls(start, end, index, callbacks, zero_fill)

    # ------------------------------------------------------------- resources

    def _resource_leaves(self, type_id: int) -> list[bytes]:
        root, size = self.directory(DIR_RESOURCE)
        if not root:
            return []

        def entries(dir_rva):
            hdr = self.read(dir_rva, 16)
            count = _u16(hdr, 12) + _u16(hdr, 14)
            for i in range(min(count, 4096)):
                name, target = struct.unpack("<II", self.read(dir_rva + 16 + 8 * i, 8))
                yield name, target

        leaves = []

        def walk(dir_rva, depth):
            for _name, target in entries(dir_rva):
                if target & 0x80000000:
                    if depth < 3:
                        walk(root + (target & 0x7FFFFFFF), depth + 1)
                else:
                    data_rva, data_size = struct.unpack("<II", self.read(root + target, 8))
                    leaves.append(self.read(data_rva, min(data_size, 1 << 20)))

        for name, target in entries(root):
            if not (name & 0x80000000) and name == type_id and target & 0x80000000:
                walk(root + (target & 0x7FFFFFFF), 1)
        return leaves

    @property
    def version_info(self) -> VersionInfo | None:
        for blob in self._resource_leaves(RT_VERSION):
            info = parse_version_info(blob)
            if info is not None:
                return info
        return None


def _version_tuple(ms: int, ls: int) -> tuple[int, int, int, int]:
    return (ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF)


def parse_version_info(blob: bytes) -> VersionInfo | None:
    """Parse a VS_VERSIONINFO block: the fixed file info and the string table."""
    info = VersionInfo()

    def align4(x):
        return (x + 3) & ~3

    def read_key(pos, end):
        chars = []
        while pos + 2 <= end:
            ch = _u16(blob, pos)
            pos += 2
            if ch == 0:
                break
            chars.append(chr(ch))
        return "".join(chars), pos

    def node(pos, depth):
        if pos + 6 > len(blob):
            return pos + 6
        length, value_length, value_type = struct.unpack_from("<HHH", blob, pos)
        if length < 6:
            return len(blob)
        end = min(pos + length, len(blob))
        key, p = read_key(pos + 6, end)
        p = align4(p)
        if key == "VS_VERSION_INFO" and value_length >= 52 and _u32(blob, p) == 0xFEEF04BD:
            info.file_version = _version_tuple(_u32(blob, p + 8), _u32(blob, p + 12))
            info.product_version = _version_tuple(_u32(blob, p + 16), _u32(blob, p + 20))
        if depth == 3 and value_type == 1:
            raw = blob[p:min(p + value_length * 2, end)]
            info.strings[key] = raw.decode("utf-16-le", "replace").rstrip("\0")
            return align4(end)
        child = align4(p + (value_length * 2 if value_type == 1 else value_length))
        if key in ("VS_VERSION_INFO", "StringFileInfo") or depth == 2:
            while child < end:
                nxt = node(child, depth + 1)
                if nxt <= child:
                    break
                child = nxt
        return align4(end)

    if len(blob) < 6:
        return None
    node(0, 0)
    return info if (info.file_version or info.strings) else None
