"""MMX instructions: translated code must match the Unicorn x86 engine, and a program whose
only path uses MMX must reach its goal."""

import struct

from difftest import Case, run_cases

from animus import agent, profile
from pebuild import DATA, PEBuilder
from test_agent import sandbox  # noqa: F401  (fixture)


def q(*lanes, width):
    """Pack lanes of `width` bytes, low lane first, into 8 bytes."""
    fmt = {1: "<8B", 2: "<4H", 4: "<2I"}[width]
    return struct.pack(fmt, *[v & ((1 << (8 * width)) - 1) for v in lanes])


# Operand pairs that reach both saturation limits, sign changes and carries between lanes.
BYTES = [(q(0x7F, 0x80, 0xFF, 0x01, 0x00, 0x40, 0xC0, 0x10, width=1),
          q(0x01, 0xFF, 0x01, 0xFF, 0x00, 0x40, 0xC0, 0xF0, width=1))]
WORDS = [(q(0x7FFF, 0x8000, 0xFFFF, 0x0001, width=2), q(0x0001, 0xFFFF, 0x0001, 0x8000, width=2)),
         (q(1234, -300, 0x4000, -1, width=2), q(-5, 77, 4, 0x7FFF, width=2))]
DWORDS = [(q(0x7FFFFFFF, 0x80000000, width=4), q(0x00000001, 0xFFFFFFFF, width=4)),
          (q(0x00012345, 0xFFFF0000, width=4), q(0x7FFF8000, 0x00010001, width=4))]


def binary(op, pairs):
    """mm0 = [esi] op [esi+8], from a register and from memory; both results stored."""
    cases = []
    for k, (a, b) in enumerate(pairs):
        asm = (f"movq mm0, qword ptr [esi]\nmovq mm1, qword ptr [esi+8]\nmovq mm2, mm0\n"
               f"{op} mm0, mm1\n{op} mm2, qword ptr [esi+8]\n"
               f"movq qword ptr [esi+16], mm0\nmovq qword ptr [esi+24], mm2\nemms")
        cases.append(Case(f"{op} #{k}", asm, {}, {}, "", data=a + b))
    return cases


def mmx_cases():
    c = []
    for op in ("paddb", "psubb", "paddsb", "psubsb", "paddusb", "psubusb", "pcmpeqb", "pcmpgtb",
               "punpcklbw", "punpckhbw", "pand", "pandn", "por", "pxor"):
        c += binary(op, BYTES)
    for op in ("paddw", "psubw", "paddsw", "psubsw", "paddusw", "psubusw", "pmullw", "pmulhw", "pmaddwd",
               "pcmpeqw", "pcmpgtw", "packsswb", "packuswb", "punpcklwd", "punpckhwd"):
        c += binary(op, WORDS)
    for op in ("paddd", "psubd", "pcmpeqd", "pcmpgtd", "packssdw", "punpckldq", "punpckhdq"):
        c += binary(op, DWORDS)
    for op in ("psllw", "psrlw", "psraw", "pslld", "psrld", "psrad", "psllq", "psrlq"):
        for n in (0, 1, 7, 15, 16, 31, 32, 63, 64):
            c.append(Case(f"{op} imm {n}", f"movq mm0, qword ptr [esi]\n{op} mm0, {n}\n"
                          f"movq qword ptr [esi+16], mm0\nemms", {}, {}, "", data=WORDS[0][0] + WORDS[1][1]))
        c.append(Case(f"{op} by register", f"movd mm1, ecx\nmovq mm0, qword ptr [esi]\n{op} mm0, mm1\n"
                      f"movq qword ptr [esi+16], mm0\nemms", {"ecx": 5}, {}, "", data=DWORDS[1][0]))
    # Moves between MMX, general registers and memory.
    c.append(Case("movd in and out", "movd mm0, eax\nmovd mm1, dword ptr [esi]\npaddd mm0, mm1\nmovd ebx, mm0\n"
                  "movd dword ptr [esi+16], mm1\nemms", {"eax": 0x11111111}, {}, "", data=q(5, 6, width=4)))
    c.append(Case("movd zero-extends", "movq mm0, qword ptr [esi]\nmovd mm0, eax\nmovq qword ptr [esi+16], mm0\n"
                  "emms", {"eax": 0xDEADBEEF}, {}, "", data=q(-1, -1, width=4)))
    # x87 code after EMMS still works.
    c.append(Case("emms then x87", "movq mm0, qword ptr [esi]\nemms\nfld1\nfld1\nfaddp st(1), st(0)\n"
                  "fstp dword ptr [esi+16]", {}, {}, ""))
    return c


def test_mmx_matches_reference():
    problems = run_cases(mmx_cases())
    assert not problems, "\n".join(problems[:40]) + (f"\n... {len(problems) - 40} more" if len(problems) > 40 else "")


# Words [1, 2, 3, 4] + [10, 20, 30, 40], then times [10, 20, 30, 40]: the low dword is 110 | 440 << 16.
MMX_RESULT = 110 | (440 << 16)


def mmx_window_exe(path):
    """Computes with MMX, without asking CPUID first, and opens a window only if the result is
    right: the way code with no non-MMX path (video decoders among it) behaves."""
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"],
                         "user32.dll": ["RegisterClassA", "CreateWindowExA", "DefWindowProcA"]})
    data_va = b.base + b.next_rva + 0x1000
    wc, cls, vec = data_va, data_va + 0x40, data_va + 0x60
    k = lambda d, n: f"{iat[(d, n)]:#x}"
    b.set_entry(b.add_code(f"""
        movq mm0, qword ptr [{vec:#x}]
        movq mm1, qword ptr [{vec + 8:#x}]
        paddw mm0, mm1
        pmullw mm0, mm1
        movd eax, mm0
        emms
        cmp eax, {MMX_RESULT:#x}
        jne fail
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
        push 0
        call dword ptr [{k('kernel32.dll', 'ExitProcess')}]
    fail:
        push 1
        call dword ptr [{k('kernel32.dll', 'ExitProcess')}]
    """))
    data = bytearray(0x80)
    struct.pack_into("<I", data, 36, cls)
    data[0x40:0x48] = b"MmxWin\0\0"
    data[0x60:0x70] = q(1, 2, 3, 4, width=2) + q(10, 20, 30, 40, width=2)
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())


def test_cpuid_reports_mmx():
    # Only EDX bit 23 (MMX) is compared; the rest of CPUID describes the reference engine's CPU.
    probe = Case("cpuid mmx bit", "mov eax, 1\ncpuid\nmov eax, edx\nand eax, 0x800000\n"
                 "xor ebx, ebx\nxor ecx, ecx\nxor edx, edx", {}, {}, "")
    assert not run_cases([probe])


def test_program_that_needs_mmx_reaches_its_window(sandbox):  # noqa: F811
    game = sandbox / "game"
    game.mkdir()
    mmx_window_exe(game / "mmx.exe")
    profile.create_profile("mmxgame", game, "mmx.exe")
    d = agent.run_goal("mmxgame", "window")["diagnosis"]
    assert d["outcome"] == "goal-reached", d
