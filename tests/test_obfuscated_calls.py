"""Obfuscated code hides calls as `push R; push T; ret` (a call to T that returns to R, with junk
between the ret and R). The analyser must find T and R, and the translator must turn the shape
into a real call so control reaches T."""

import struct

from animus import agent, analyse, profile
from animus.x86.translate import FunctionTranslator, Program
from difftest import CodeImage
from pebuild import CODE, DATA, PEBuilder
from pebuild import assemble
from test_agent import sandbox  # noqa: F401  (fixture)


def test_translator_turns_the_shape_into_a_call():
    base = 0x401000
    t, r = 0x401010, 0x401020
    code = bytearray(0x40)
    code[0x00:0x0B] = assemble(f"push {r:#x}\npush {t:#x}\nret", base)   # push R; push T; ret
    code[0x0B:0x10] = b"\x90" * 5                                        # junk between ret and R
    code[0x10:0x16] = assemble("mov eax, 7\nret", base + 0x10)          # T
    code[0x20:0x26] = assemble("mov eax, 9\nret", base + 0x20)          # R
    program = Program(CodeImage(base, bytes(code)), {base: [], t: [], r: []})
    addrs = [base, base + 5, base + 10, r, r + 5]                       # the two pushes, ret, R block
    c = FunctionTranslator(program, base, addrs).translate()
    assert "g_00401010(c);" in c          # T is called
    assert "PUSH32(c, 0x00401020u)" in c  # with R as its return address
    assert "L_00401020:" in c             # and execution continues at R
    assert "c->esp += 4u; return;" not in c.split("L_00401020")[0]      # the ret is not emitted literally


def obfuscated_window_exe(path):
    """The window is created only by a helper reached through `push R; push T; ret`; if the
    hidden call is not followed, no window appears and the goal is not reached."""
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"],
                         "user32.dll": ["RegisterClassA", "CreateWindowExA", "DefWindowProcA"]})
    k = lambda d, n: f"{iat[(d, n)]:#x}"
    text_rva = b.next_rva
    text_va = b.base + text_rva
    data_va = b.base + 0x8000
    wc, cls = data_va, data_va + 0x40

    helper = (f"mov eax, dword ptr [{k('user32.dll', 'DefWindowProcA')}]\n"
              f"mov dword ptr [{wc + 4:#x}], eax\npush {wc:#x}\n"
              f"call dword ptr [{k('user32.dll', 'RegisterClassA')}]\n"
              "push 0\npush 0x400000\npush 0\npush 0\npush 240\npush 320\npush 0\npush 0\n"
              f"push 0x10000000\npush {cls:#x}\npush {cls:#x}\npush 0\n"
              f"call dword ptr [{k('user32.dll', 'CreateWindowExA')}]\nret")
    after = f"push 0\ncall dword ptr [{k('kernel32.dll', 'ExitProcess')}]"

    entry_len = len(assemble("push 0x11111111\npush 0x22222222\nret", text_va))
    pad = 6
    r_off = entry_len + pad
    r_bytes = assemble(after, text_va + r_off)
    t_off = r_off + len(r_bytes) + 2
    t_bytes = assemble(helper, text_va + t_off)

    r_abs, t_abs = text_va + r_off, text_va + t_off
    code = bytearray(t_off + len(t_bytes))
    code[0:entry_len] = assemble(f"push {r_abs:#x}\npush {t_abs:#x}\nret", text_va)
    code[entry_len:r_off] = b"\x90" * pad
    code[r_off:r_off + len(r_bytes)] = r_bytes
    code[t_off:t_off + len(t_bytes)] = t_bytes
    b.add_section(".text", bytes(code), CODE)
    b.set_entry(text_rva)

    while b.next_rva < 0x8000:
        b.add_section(".pad", b"\0", DATA)
    data = bytearray(0x80)
    struct.pack_into("<I", data, 36, cls)
    data[0x40:0x48] = b"ObfWin\0\0"
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())


def test_analyser_finds_the_hidden_callee_and_continuation(tmp_path):
    exe = tmp_path / "obf.exe"
    obfuscated_window_exe(exe)
    data = analyse.analyse_file(str(exe))
    entry = next(f for f in data["functions"] if f["start"] == data["entry"])
    terminators = {b["terminator"] for b in entry["blocks"]}
    assert "obfuscated-call" in terminators
    # The helper (T) was decoded as its own function, reached only through the hidden call.
    assert len(data["functions"]) >= 2


def test_program_whose_window_hides_behind_the_shape_reaches_its_goal(sandbox):  # noqa: F811
    game = sandbox / "game"
    game.mkdir()
    obfuscated_window_exe(game / "obf.exe")
    profile.create_profile("obfgame", game, "obf.exe")
    d = agent.run_goal("obfgame", "window")["diagnosis"]
    assert d["outcome"] == "goal-reached", d
