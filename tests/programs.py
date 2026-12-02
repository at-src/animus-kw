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
