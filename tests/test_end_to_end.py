"""A small Win32 program, built for the test, runs through the whole pipeline natively."""

import json
import struct
import subprocess

import pytest

from animus.build import build
from pebuild import DATA, PEBuilder


def hello_exe(path, message=b"hello from the guest\n", exit_code=7):
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["GetStdHandle", "WriteFile", "ExitProcess", "GetTickCount",
                                          "HeapAlloc", "GetProcessHeap", "CreateFileA", "ReadFile",
                                          "CloseHandle"]})
    data_rva = b.next_rva + 0x1000          # the code section comes first, then .data
    data_va = b.base + data_rva
    msg_va = data_va
    written_va = data_va + 0x100
    fname_va = data_va + 0x110
    buf_va = data_va + 0x200

    def code(va):
        k = lambda n: f"{iat[('kernel32.dll', n)]:#x}"
        return f"""
            push -11
            call dword ptr [{k('GetStdHandle')}]
            mov ebx, eax
            push 0
            push {written_va:#x}
            push {len(message)}
            push {msg_va:#x}
            push ebx
            call dword ptr [{k('WriteFile')}]
            ; sum 1..100 in a loop, through a called function
            push 100
            call sum_to
            add esp, 4
            cmp eax, 5050
            jne bad
            ; open data.txt from the game folder and echo its first 16 bytes
            push 0
            push 0x80
            push 3
            push 0
            push 1
            push 0x80000000
            push {fname_va:#x}
            call dword ptr [{k('CreateFileA')}]
            cmp eax, -1
            je bad
            mov esi, eax
            push 0
            push {written_va:#x}
            push 16
            push {buf_va:#x}
            push esi
            call dword ptr [{k('ReadFile')}]
            push esi
            call dword ptr [{k('CloseHandle')}]
            push 0
            push {written_va:#x}
            push 16
            push {buf_va:#x}
            push ebx
            call dword ptr [{k('WriteFile')}]
            push {exit_code}
            call dword ptr [{k('ExitProcess')}]
        bad:
            push 99
            call dword ptr [{k('ExitProcess')}]
        sum_to:
            push ebp
            mov ebp, esp
            mov ecx, dword ptr [ebp+8]
            xor eax, eax
        again:
            add eax, ecx
            loop again
            pop ebp
            ret
        """
    text = b.add_code(code)
    b.set_entry(text)
    assert b.next_rva == data_rva
    data = bytearray(0x300)
    data[0:len(message)] = message
    data[0x110:0x110 + 9] = b"data.txt\0"
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())


@pytest.fixture(scope="module")
def built(tmp_path_factory):
    work = tmp_path_factory.mktemp("e2e")
    game = work / "game"
    game.mkdir()
    hello_exe(game / "hello.exe")
    (game / "DATA.TXT").write_bytes(b"0123456789abcdef-rest")
    binary, stats = build(str(game / "hello.exe"), str(work / "out"), "native")
    return work, game, binary, stats


def test_translation_stats(built):
    _work, _game, _binary, stats = built
    assert stats["functions"] >= 2
    assert not stats["unsupported"]


def test_runs_and_exits(built):
    work, game, binary, _ = built
    log = work / "run.log"
    r = subprocess.run([str(binary), "--game", str(game), "--exe", "hello.exe",
                        "--save", str(work / "save"), "--log", str(log)],
                       capture_output=True, timeout=60)
    assert r.stdout.replace(b"\r\n", b"\n") == b"hello from the guest\n0123456789abcdef"
    assert r.returncode == 7
    events = [json.loads(line) for line in log.read_text().splitlines() if line.strip()]
    kinds = {e["event"] for e in events}
    assert {"loader", "start", "exit"} <= kinds
    opened = [e for e in events if e["event"] == "file" and "open" in e["data"]]
    assert opened and opened[0]["data"]["ok"] is True   # found despite the different case


def test_unimplemented_import_is_reported(tmp_path):
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"], "mystery.dll": ["DoSomething"]})
    text = b.add_code(f"push 1\ncall dword ptr [{iat[('mystery.dll', 'DoSomething')]:#x}]\n"
                      f"push 0\ncall dword ptr [{iat[('kernel32.dll', 'ExitProcess')]:#x}]")
    b.set_entry(text)
    game = tmp_path / "game"
    game.mkdir()
    (game / "m.exe").write_bytes(b.build())
    binary, _ = build(str(game / "m.exe"), str(tmp_path / "out"), "native")
    r = subprocess.run([str(binary), "--game", str(game), "--exe", "m.exe", "--save", str(tmp_path / "s")],
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 3
    fatal = [json.loads(l) for l in r.stderr.splitlines() if '"fatal"' in l][0]
    assert fatal["kind"] == "unimplemented-import"
    assert fatal["detail"] == "mystery.dll!DoSomething"
