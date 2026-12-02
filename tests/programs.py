"""Small Win32 programs, assembled for the tests, that exercise the engine end to end."""

import struct

from pebuild import DATA, PEBuilder


def gdi_window_exe(path, seconds_ms=3000):
    """Opens a window, fills it blue, writes text in yellow, then pumps messages for a while
    (so the host presents frames) and exits with code 5."""
    b = PEBuilder()
    iat = b.add_imports({
        "kernel32.dll": ["ExitProcess", "Sleep", "GetTickCount"],
        "user32.dll": ["RegisterClassA", "CreateWindowExA", "DefWindowProcA", "GetDC", "ReleaseDC",
                       "FillRect", "PeekMessageA", "DispatchMessageA"],
        "gdi32.dll": ["CreateSolidBrush", "SetTextColor", "SetBkMode", "TextOutA"],
    })
    data_va = b.base + b.next_rva + 0x1000
    wc, cls, rect, msg, text = data_va, data_va + 0x40, data_va + 0x60, data_va + 0x80, data_va + 0xc0
    k = lambda d, n: f"{iat[(d, n)]:#x}"

    def code(va):
        return f"""
            mov eax, dword ptr [{k('user32.dll', 'DefWindowProcA')}]
            mov dword ptr [{wc + 4:#x}], eax
            push {wc:#x}
            call dword ptr [{k('user32.dll', 'RegisterClassA')}]
            push 0
            push 0x400000
            push 0
            push 0
            push 240
            push 320
            push 0
            push 0
            push 0x10000000
            push {cls:#x}
            push {cls:#x}
            push 0
            call dword ptr [{k('user32.dll', 'CreateWindowExA')}]
            mov esi, eax
            push esi
            call dword ptr [{k('user32.dll', 'GetDC')}]
            mov edi, eax
            push 0x00c04020
            call dword ptr [{k('gdi32.dll', 'CreateSolidBrush')}]
            push eax
            push {rect:#x}
            push edi
            call dword ptr [{k('user32.dll', 'FillRect')}]
            push 1
            push edi
            call dword ptr [{k('gdi32.dll', 'SetBkMode')}]
            mov eax, 0x0000ffff
            push eax
            push edi
            call dword ptr [{k('gdi32.dll', 'SetTextColor')}]
            push 12
            push {text:#x}
            push 40
            push 20
            push edi
            call dword ptr [{k('gdi32.dll', 'TextOutA')}]
            push edi
            push esi
            call dword ptr [{k('user32.dll', 'ReleaseDC')}]
            call dword ptr [{k('kernel32.dll', 'GetTickCount')}]
            mov ebx, eax
        pump:
            push 1
            push 0
            push 0
            push 0
            push {msg:#x}
            call dword ptr [{k('user32.dll', 'PeekMessageA')}]
            test eax, eax
            je idle
            push {msg:#x}
            call dword ptr [{k('user32.dll', 'DispatchMessageA')}]
            jmp pump
        idle:
            push 10
            call dword ptr [{k('kernel32.dll', 'Sleep')}]
            call dword ptr [{k('kernel32.dll', 'GetTickCount')}]
            sub eax, ebx
            cmp eax, {seconds_ms}
            jb pump
            push 5
            call dword ptr [{k('kernel32.dll', 'ExitProcess')}]
        """

    b.set_entry(b.add_code(code))
    data = bytearray(0x100)
    struct.pack_into("<I", data, 36, cls)
    data[0x40:0x48] = b"GdiTest\0"
    struct.pack_into("<4I", data, 0x60, 0, 0, 320, 240)
    data[0xc0:0xcd] = b"Hello, Animus\0"[:13]
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())


def seh_exe(path, unhandled=False):
    """Registers two exception frames, raises, unwinds to the outer frame and exits with
    code 5 when every step behaved; another code names the failed step. With `unhandled`
    the frames are popped first and the raise reaches no handler."""
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess", "RaiseException", "RtlUnwind"]})
    data_va = b.base + b.next_rva + 0x1000
    inner_count, outer_count, inner_flags = data_va, data_va + 4, data_va + 8
    k = lambda n: f"{iat[('kernel32.dll', n)]:#x}"
    pop_all = """
            mov eax, dword ptr [esp]
            mov eax, dword ptr [eax]
            mov dword ptr fs:[0], eax
    """ if unhandled else ""

    from pebuild import assemble
    inner_src = f"""
            mov eax, dword ptr [esp+4]
            mov eax, dword ptr [eax+4]
            mov dword ptr [{inner_flags:#x}], eax
            inc dword ptr [{inner_count:#x}]
            mov eax, 1
            ret
    """
    outer_src = f"""
            mov eax, dword ptr [esp+4]
            cmp dword ptr [eax], 0xe0000001
            jne outer_skip
            inc dword ptr [{outer_count:#x}]
            xor eax, eax
            ret
        outer_skip:
            mov eax, 1
            ret
    """
    handlers_len = []

    def code(va):
        # The handlers come first, so their addresses are known to the pushes below.
        inner = va
        outer = inner + len(assemble(inner_src, inner))
        main = outer + len(assemble(outer_src, outer))
        handlers_len.append(main - va)
        return inner_src + outer_src + f"""
            push {outer:#x}
            push dword ptr fs:[0]
            mov dword ptr fs:[0], esp
            mov esi, esp
            push {inner:#x}
            push dword ptr fs:[0]
            mov dword ptr fs:[0], esp
            {pop_all}
            push 0
            push 0
            push 0
            push 0xe0000001
            call dword ptr [{k('RaiseException')}]
            cmp dword ptr [{inner_count:#x}], 1
            jne fail1
            cmp dword ptr [{outer_count:#x}], 1
            jne fail2
            push 0x55
            push 0
            push 0
            push esi
            call dword ptr [{k('RtlUnwind')}]
            cmp eax, 0x55
            jne fail3
            cmp dword ptr fs:[0], esi
            jne fail3
            cmp dword ptr [{inner_count:#x}], 2
            jne fail4
            test dword ptr [{inner_flags:#x}], 2
            je fail4
            mov eax, dword ptr [esi]
            mov dword ptr fs:[0], eax
            add esp, 16
            push 5
            call dword ptr [{k('ExitProcess')}]
        fail1:
            push 11
            call dword ptr [{k('ExitProcess')}]
        fail2:
            push 12
            call dword ptr [{k('ExitProcess')}]
        fail3:
            push 13
            call dword ptr [{k('ExitProcess')}]
        fail4:
            push 14
            call dword ptr [{k('ExitProcess')}]
        """

    b.set_entry(b.add_code(code) + handlers_len[0])
    b.add_section(".data", bytes(0x100), DATA)
    path.write_bytes(b.build())

def big_exe(path, padding=4 << 20):
    """Exits with code 4 after reading the last byte of a large data section, so the loader
    must keep everything it needs from the file after the file's buffer is gone."""
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"]})
    data_va = b.base + b.next_rva + 0x1000
    last = data_va + padding - 1

    def code(va):
        return f"""
            movzx eax, byte ptr [{last:#x}]
            push eax
            call dword ptr [{iat[('kernel32.dll', 'ExitProcess')]:#x}]
        """

    b.set_entry(b.add_code(code))
    data = bytearray(padding)
    data[-1] = 4
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())

def _dll(path, value_src, dllmain_src=None, data=b"\0" * 16):
    """A DLL at preferred base 0x10000000 exporting `Value`, with code that reads its own
    data through absolute addresses (relocated), and an optional entry point."""
    from pebuild import RDATA, assemble
    b = PEBuilder(image_base=0x10000000, dll=True)
    text_va = b.base + b.next_rva
    data_va = text_va + 0x1000
    srcs = [value_src.format(data=data_va)] + ([dllmain_src.format(data=data_va)] if dllmain_src else [])
    code, offsets, at = b"", [], text_va
    for src in srcs:
        offsets.append(at - b.base)
        part = assemble(src, at)
        code += part
        at += len(part)
    text = b.add_code(lambda va: "\n".join(srcs))
    assert b.next_rva - text <= 0x1000
    b.add_section(".data", data, DATA)
    if dllmain_src:
        b.set_entry(offsets[1])
    b.add_exports(path.name, [("Value", offsets[0])])
    needle = data_va.to_bytes(4, "little")
    relocs = [text + i for i in range(len(code) - 3) if code[i:i + 4] == needle]
    b.add_relocations(relocs)
    path.write_bytes(b.build())


def two_dlls_exe(folder):
    """Loads one.dll and two.dll, which both want base 0x10000000. one.dll's entry point
    stores 3 that its Value returns; two.dll's Value returns 4 from its data. Exits with
    10 * one + two, so 34 when both load at separate bases and the entry point ran."""
    _dll(folder / "one.dll", "mov eax, dword ptr [{data:#x}]\nret",
         "mov dword ptr [{data:#x}], 3\nmov eax, 1\nret 12")
    _dll(folder / "two.dll", "mov eax, dword ptr [{data:#x}]\nret", data=(4).to_bytes(4, "little") + b"\0" * 12)
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["LoadLibraryA", "GetProcAddress", "ExitProcess"]})
    data_va = b.base + b.next_rva + 0x1000
    k = lambda n: f"{iat[('kernel32.dll', n)]:#x}"

    def code(va):
        return f"""
            push {data_va:#x}
            call dword ptr [{k('LoadLibraryA')}]
            push {data_va + 0x20:#x}
            push eax
            call dword ptr [{k('GetProcAddress')}]
            call eax
            imul ebx, eax, 10
            push {data_va + 0x10:#x}
            call dword ptr [{k('LoadLibraryA')}]
            push {data_va + 0x20:#x}
            push eax
            call dword ptr [{k('GetProcAddress')}]
            call eax
            add ebx, eax
            push ebx
            call dword ptr [{k('ExitProcess')}]
        """

    b.set_entry(b.add_code(code))
    d = bytearray(0x40)
    d[0:8] = b"one.dll\0"
    d[0x10:0x18] = b"two.dll\0"
    d[0x20:0x26] = b"Value\0"
    b.add_section(".data", bytes(d), DATA)
    (folder / "dlls.exe").write_bytes(b.build())