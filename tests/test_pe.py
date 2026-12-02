import os
import struct

import pytest

from animus.pe import PEError, PEFile, parse_version_info, shannon_entropy
from pebuild import CODE, DATA, PEBuilder, assemble

SYSWOW64 = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "SysWOW64")


def build_sample():
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["GetTickCount", "ExitProcess"], "user32.dll": [5, "MessageBoxA"]})
    text = b.add_code(lambda va: f"""
        call dword ptr [{iat[("kernel32.dll", "GetTickCount")]:#x}]
        push eax
        call dword ptr [{iat[("kernel32.dll", "ExitProcess")]:#x}]
        ret
    """)
    b.set_entry(text)
    data = b.add_section(".data", struct.pack("<II", b.base + text, b.base + text + 6), DATA)
    b.add_relocations([text + 2, text + 9, data, data + 4])
    b.add_exports("sample.exe", [("Start", text), (None, text + 6), ("Alpha", text + 7)])
    b.add_tls([b.base + text + 6])
    return b, text, data, iat


def test_rejects_non_pe():
    with pytest.raises(PEError):
        PEFile(b"hello world" * 10)
    with pytest.raises(PEError):
        PEFile(b"MZ" + b"\0" * 0x3A + struct.pack("<I", 0x40) + b"XX\0\0" + b"\0" * 64)


def test_headers_and_sections():
    b, text, data, _ = build_sample()
    pe = PEFile(b.build())
    assert pe.is_x86 and pe.is_pe32 and not pe.is_dll
    assert pe.image_base == 0x400000
    assert pe.entry_va == 0x400000 + text
    names = [s.name for s in pe.sections]
    assert names == [".idata", ".text", ".data", ".reloc", ".edata", ".tls"]
    t = pe.sections[1]
    assert t.is_executable and not t.is_writable
    assert pe.section_for_rva(text) is t
    assert pe.read(text, 2) == b"\xff\x15"  # call dword ptr [imm32]


def test_imports():
    b, _text, _data, iat = build_sample()
    pe = PEFile(b.build())
    got = {(i.dll, i.name if i.name else i.ordinal): i.iat_va for i in pe.imports}
    assert got == iat
    grouped = pe.imports_by_dll()
    assert [i.label for i in grouped["user32.dll"]] == ["#5", "MessageBoxA"]


def test_exports():
    b, text, _data, _ = build_sample()
    pe = PEFile(b.build())
    ex = {(e.name, e.ordinal): e.rva for e in pe.exports}
    assert ex == {("Start", 1): text, (None, 2): text + 6, ("Alpha", 3): text + 7}


def test_relocations_and_tls():
    b, text, data, _ = build_sample()
    pe = PEFile(b.build())
    assert pe.relocations == sorted([text + 2, text + 9, data, data + 4])
    tls = pe.tls
    assert tls is not None and tls.callbacks == [0x400000 + text + 6]


def test_unbacked_bytes_read_as_zero():
    b = PEBuilder()
    rva = b.add_section(".bss", b"\x01\x02", DATA, virtual_size=0x3000)
    pe = PEFile(b.build())
    assert pe.read(rva, 4) == b"\x01\x02\0\0"
    assert pe.read(rva + 0x2000, 8) == b"\0" * 8


def test_entropy():
    assert shannon_entropy(b"") == 0.0
    assert shannon_entropy(b"\0" * 100) == 0.0
    assert abs(shannon_entropy(bytes(range(256))) - 8.0) < 1e-9


def _version_blob():
    def node(key, value=b"", value_type=0, children=b"", value_len=None):
        k = (key + "\0").encode("utf-16-le")
        head = 6 + len(k)
        pad = (4 - head % 4) % 4
        body = k + b"\0" * pad + value
        body += b"\0" * ((4 - (6 + len(body)) % 4) % 4)
        vl = value_len if value_len is not None else (len(value) // 2 if value_type == 1 else len(value))
        total = 6 + len(body) + len(children)
        return struct.pack("<HHH", total, vl, value_type) + body + children

    fixed = struct.pack("<13I", 0xFEEF04BD, 0x10000, 0x00010002, 0x00030004, 0x00050006, 0x00070008,
                        0, 0, 0, 0, 0, 0, 0)
    s1 = node("ProductName", "Test Game\0".encode("utf-16-le"), 1)
    table = node("040904B0", children=s1, value_type=1)
    sfi = node("StringFileInfo", children=table, value_type=1)
    return node("VS_VERSION_INFO", fixed, 0, sfi)


def test_version_info_parser():
    info = parse_version_info(_version_blob())
    assert info.file_version == (1, 2, 3, 4)
    assert info.product_version == (5, 6, 7, 8)
    assert info.strings["ProductName"] == "Test Game"


@pytest.mark.skipif(not os.path.isdir(SYSWOW64), reason="needs a Windows SysWOW64 folder")
def test_real_32bit_system_dll():
    pe = PEFile.load(os.path.join(SYSWOW64, "kernel32.dll"))
    assert pe.is_x86 and pe.is_dll
    names = {e.name for e in pe.exports}
    assert {"GetTickCount", "CreateFileA", "ExitProcess"} <= names
    assert pe.relocations
    info = pe.version_info
    assert info is not None and info.file_version is not None
    assert "FileDescription" in info.strings
