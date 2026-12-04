"""Two more obfuscated code shapes an executable can contain.

`push R; jmp T` is a call to T that returns to R, with junk between the jmp and R. Taken
literally, T's `ret` returns from the translated caller, so the code at R never runs.

A stolen prologue is a stub `jmp dword ptr [slot]` whose slot, in the image, holds the address
of a whole function: a tail jump to that function, which nothing else names."""

import struct

from animus import agent, analyse, profile
from animus.pe import PEFile
from animus.x86.translate import FunctionTranslator, Program
from difftest import CodeImage
from pebuild import CODE, DATA, PEBuilder
from pebuild import assemble
from test_agent import sandbox  # noqa: F401  (fixture)


def helper_source(k, wc, cls):
    """Registers a window class and creates a window, then returns."""
    return (f"mov eax, dword ptr [{k('user32.dll', 'DefWindowProcA')}]\n"
            f"mov dword ptr [{wc + 4:#x}], eax\npush {wc:#x}\n"
            f"call dword ptr [{k('user32.dll', 'RegisterClassA')}]\n"
            "push 0\npush 0x400000\npush 0\npush 0\npush 240\npush 320\npush 0\npush 0\n"
            f"push 0x10000000\npush {cls:#x}\npush {cls:#x}\npush 0\n"
            f"call dword ptr [{k('user32.dll', 'CreateWindowExA')}]\nret")


def window_exe(path, layout, slot_value=None):
    """A program whose window is created only by a helper T. `layout(text_va, k, t_va)`
    returns [(offset, bytes)] for the code that must reach T; T is placed at offset 0x200.
    `slot_value` (a function of T's address) is stored at the first word of .data+0x60."""
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"],
                         "user32.dll": ["RegisterClassA", "CreateWindowExA", "DefWindowProcA"]})
    k = lambda d, n: f"{iat[(d, n)]:#x}"
    text_rva = b.next_rva
    text_va = b.base + text_rva
    data_va = b.base + 0x8000
    wc, cls, slot = data_va, data_va + 0x40, data_va + 0x60
    t_va = text_va + 0x200
    code = bytearray(b"\xcc" * 0x200)
    for off, chunk in layout(text_va, k, t_va, slot):
        code[off:off + len(chunk)] = chunk
    code += assemble(helper_source(k, wc, cls), t_va)
    b.add_section(".text", bytes(code), CODE)
    b.set_entry(text_rva)
    while b.next_rva < 0x8000:
        b.add_section(".pad", b"\0", DATA)
    data = bytearray(0x80)
    struct.pack_into("<I", data, 36, cls)
    data[0x40:0x48] = b"Shapes\0\0"
    if slot_value is not None:
        struct.pack_into("<I", data, 0x60, slot_value(t_va))
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())
    return text_va, t_va


# ----------------------------------------------------------------- push R; jmp T

def push_jmp_layout(t_near: bool):
    """Entry: push R; jmp T; junk; R: call the window helper, then ExitProcess(0). T is a
    small function (+0x100 for a near jmp, +0x40 for a short one), so the window appears
    only if execution comes back to R after T returns."""
    def layout(text_va, k, helper_va, slot):
        r = text_va + 0x10
        t = text_va + (0x100 if t_near else 0x40)
        entry = assemble(f"push {r:#x}\njmp {t:#x}", text_va)
        cont = assemble(f"call {helper_va:#x}\npush 0\ncall dword ptr [{k('kernel32.dll', 'ExitProcess')}]", r)
        return [(0, entry), (0x10, cont), (t - text_va, assemble("mov eax, 1\nret", t))]
    return layout


def test_translator_turns_push_jmp_into_a_call():
    base = 0x401000
    r, t = 0x401010, 0x401020
    code = bytearray(b"\xcc" * 0x40)
    code[0x00:0x07] = assemble(f"push {r:#x}\njmp {t:#x}", base)       # push R; jmp short T
    code[0x10:0x16] = assemble("mov eax, 9\nret", r)                   # R, 9 bytes past the jmp
    code[0x20:0x26] = assemble("mov eax, 7\nret", t)                   # T
    assert code[5] == 0xEB                                             # the short form
    program = Program(CodeImage(base, bytes(code)), {base: [], t: [], r: []})
    c = FunctionTranslator(program, base, [base, base + 5, r, r + 5]).translate()
    assert "PUSH32(c, 0x00401010u); g_00401020(c); goto L_00401010;" in c
    assert "L_00401010:" in c


def test_analyser_reads_push_jmp_as_a_call_for_near_and_short_jumps(tmp_path):
    for near in (True, False):
        exe = tmp_path / f"pj{int(near)}.exe"
        text_va, _helper = window_exe(exe, push_jmp_layout(near))
        t_va = text_va + (0x100 if near else 0x40)
        assert PEFile.load(str(exe)).read(text_va - 0x400000 + 5, 1)[0] == (0xE9 if near else 0xEB)
        data = analyse.analyse_file(str(exe))
        entry = next(f for f in data["functions"] if f["start"] == data["entry"])
        blocks = {b["start"]: b for b in entry["blocks"]}
        assert blocks[text_va]["terminator"] == "obfuscated-call"
        assert text_va + 0x10 in blocks                 # R is decoded as the continuation
        assert t_va in entry["callees"]                 # T is a callee, not a tail call
        assert any(f["start"] == t_va for f in data["functions"])


def test_program_whose_window_hides_behind_push_jmp_reaches_its_goal(sandbox):  # noqa: F811
    game = sandbox / "game"
    game.mkdir()
    window_exe(game / "pj.exe", push_jmp_layout(True))
    profile.create_profile("pushjmp", game, "pj.exe")
    d = agent.run_goal("pushjmp", "window")["diagnosis"]
    assert d["outcome"] == "goal-reached", d


# ------------------------------------------------------------- stolen prologues

def stolen_layout(text_va, k, t_va, slot):
    """Entry: call stub; ExitProcess(0). Stub at +0x40: jmp dword ptr [slot]."""
    stub = text_va + 0x40
    entry = assemble(f"call {stub:#x}\npush 0\ncall dword ptr [{k('kernel32.dll', 'ExitProcess')}]", text_va)
    return [(0, entry), (0x40, assemble(f"jmp dword ptr [{slot:#x}]", stub))]


def test_analyser_follows_a_stolen_prologue_without_the_pointer_scan(tmp_path):
    exe = tmp_path / "stolen.exe"
    text_va, t_va = window_exe(exe, stolen_layout, slot_value=lambda t: t)
    a = analyse.Analyser(PEFile.load(str(exe)), scan_pointers=False)
    a.analyse()
    stub = a.functions[text_va + 0x40]
    assert t_va in stub.tail_calls
    assert t_va in a.functions                          # T is decoded, named only by the slot
    assert next(iter(stub.blocks.values())).terminator == "tail-call-pointer"


def test_translator_jumps_straight_to_the_slot_function():
    base = 0x401000
    slot, t = 0x401030, 0x401010
    code = bytearray(b"\xcc" * 0x40)
    code[0x00:0x06] = assemble(f"jmp dword ptr [{slot:#x}]", base)
    code[0x10:0x16] = assemble("mov eax, 7\nret", t)
    struct.pack_into("<I", code, 0x30, t)
    program = Program(CodeImage(base, bytes(code)), {base: [], t: []})
    c = FunctionTranslator(program, base, [base]).translate()
    assert "case 0x00401010u: { g_00401010(c); return; }" in c
    assert "default: jump_indirect(c, t_, 0x00401000u); return;" in c   # a slot rewritten at run time


def test_program_whose_window_hides_behind_a_stolen_prologue_reaches_its_goal(sandbox):  # noqa: F811
    game = sandbox / "game"
    game.mkdir()
    window_exe(game / "stolen.exe", stolen_layout, slot_value=lambda t: t)
    profile.create_profile("stolen", game, "stolen.exe")
    d = agent.run_goal("stolen", "window")["diagnosis"]
    assert d["outcome"] == "goal-reached", d
