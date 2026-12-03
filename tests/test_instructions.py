"""Translated instructions must match the Unicorn x86 engine."""

import itertools

import pytest

from difftest import DATA, Case, run_cases

VALUES32 = [0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x12345678, 0xDEADBEEF]
PAIRS = [(a, b) for a, b in itertools.product(VALUES32, repeat=2)][::3]


def binop_cases():
    cases = []
    for op in ["add", "adc", "sub", "sbb", "cmp", "and", "or", "xor", "test"]:
        logic = op in ("and", "or", "xor", "test")
        flags = "cf pf zf sf of" + ("" if logic else " af")
        for reg_a, reg_b, size in [("eax", "ebx", 32), ("ax", "bx", 16), ("al", "bl", 8), ("ah", "bl", 8)]:
            for cf in (0, 1) if op in ("adc", "sbb") else (0,):
                for a, b in PAIRS:
                    cases.append(Case(f"{op} {reg_a},{reg_b} {a:#x},{b:#x} cf={cf}",
                                      f"{op} {reg_a}, {reg_b}", {"eax": a, "ebx": b}, {"cf": cf}, flags))
        cases.append(Case(f"{op} mem,imm", f"{op} dword ptr [esi+4], 0x1234",
                          {}, {}, flags))
        cases.append(Case(f"{op} reg,mem8", f"{op} cl, byte ptr [esi+9]", {"ecx": 0x80}, {}, flags))
    return cases


def unary_cases():
    cases = []
    for op in ["inc", "dec", "neg", "not"]:
        flags = {"not": "", "neg": "cf pf zf sf of af"}.get(op, "pf zf sf of af")
        for v in VALUES32:
            for reg in ("eax", "ax", "al", "ah"):
                cases.append(Case(f"{op} {reg} {v:#x}", f"{op} {reg}", {"eax": v}, {"cf": 1}, flags or "cf"))
        cases.append(Case(f"{op} mem", f"{op} dword ptr [esi]", {}, {}, flags or "cf"))
    return cases


def shift_cases():
    cases = []
    for op in ["shl", "shr", "sar", "rol", "ror", "rcl", "rcr"]:
        for v in [0x1, 0x80000001, 0x7FFFFFFF, 0xF0F0F0F0, 0x12345678]:
            for n in [0, 1, 2, 7, 8, 15, 16, 31]:
                for reg, size in (("eax", 32), ("ax", 16), ("al", 8)):
                    if op in ("rcl", "rcr") and n > size:
                        continue
                    # OF is defined only for 1-bit shifts; AF is undefined for shifts.
                    flags = "cf" if n else ""
                    if op in ("shl", "shr", "sar") and n:
                        flags += " zf sf pf"
                        if n >= size:
                            flags = "zf sf pf" if op != "sar" else flags
                    if n == 1:
                        flags += " of"
                    cases.append(Case(f"{op} {reg},{n} {v:#x}", f"mov cl, {n}\n{op} {reg}, cl",
                                      {"eax": v}, {"cf": 1}, flags.strip()))
    for op in ("shld", "shrd"):
        for n in (1, 4, 15):   # counts above the operand size are undefined for 16-bit operands
            flags = "cf zf sf pf" + (" of" if n == 1 else "")
            cases.append(Case(f"{op} eax,ebx,{n}", f"{op} eax, ebx, {n}",
                              {"eax": 0x12345678, "ebx": 0x9ABCDEF0}, {}, flags))
            cases.append(Case(f"{op} ax,bx,{n}", f"{op} ax, bx, {n}",
                              {"eax": 0x1234, "ebx": 0x9ABC}, {}, flags))
    return cases


def muldiv_cases():
    cases = []
    for a, b in [(3, 5), (0xFFFFFFFF, 2), (0x80000000, 0xFFFFFFFF), (0x12345678, 0x9ABCDEF0), (7, 0xFFFFFFF9)]:
        cases.append(Case(f"mul {a:#x},{b:#x}", "mul ebx", {"eax": a, "ebx": b}, {}, "cf of"))
        cases.append(Case(f"imul1 {a:#x},{b:#x}", "imul ebx", {"eax": a, "ebx": b}, {}, "cf of"))
        cases.append(Case(f"imul2 {a:#x},{b:#x}", "imul eax, ebx", {"eax": a, "ebx": b}, {}, "cf of"))
        cases.append(Case(f"imul3 {a:#x}", "imul eax, ebx, -3", {"eax": a, "ebx": b}, {}, "cf of"))
        cases.append(Case(f"mul16 {a:#x}", "mul bx", {"eax": a, "ebx": b}, {}, "cf of"))
        cases.append(Case(f"mul8 {a:#x}", "mul bl", {"eax": a, "ebx": b}, {}, "cf of"))
        cases.append(Case(f"imul8 {a:#x}", "imul bl", {"eax": a, "ebx": b}, {}, "cf of"))
    for n, d in [(100, 7), (0xFFFFFFF0, 3), (12345678, 1000)]:
        cases.append(Case(f"div {n},{d}", "xor edx, edx\ndiv ebx", {"eax": n, "ebx": d}, {}, ""))
        cases.append(Case(f"idiv {n},{d}", "cdq\nidiv ebx", {"eax": n, "ebx": d}, {}, ""))
        cases.append(Case(f"div16 {n},{d}", "xor edx, edx\ndiv bx", {"eax": n & 0xFFFF, "ebx": d}, {}, ""))
        cases.append(Case(f"div8 {n},{d}", "div bl", {"eax": n & 0xFF, "ebx": d}, {}, ""))
    return cases


def misc_cases():
    c = []
    c.append(Case("movzx/movsx", "movzx eax, byte ptr [esi+3]\nmovsx ebx, byte ptr [esi+200]\n"
                  "movzx ecx, word ptr [esi+5]\nmovsx edx, word ptr [esi+130]", {}, {}, ""))
    c.append(Case("lea", "lea eax, [ebx+ecx*4+0x10]\nlea edx, [eax+eax*2]", {"ebx": 0x100, "ecx": 3}, {}, ""))
    c.append(Case("xchg", "xchg eax, ebx\nxchg cl, dl\nxchg dword ptr [esi], eax",
                  {"eax": 1, "ebx": 2, "ecx": 0x33, "edx": 0x44}, {}, ""))
    c.append(Case("push/pop", "push eax\npush 0x1234\npop ebx\npop ecx\npush word ptr [esi]\npop dx",
                  {"eax": 0xCAFE}, {}, ""))
    c.append(Case("pushad/popad", "pushad\nmov eax, 0\nmov ebx, 0\npopad", {"eax": 5, "ebx": 6}, {}, ""))
    c.append(Case("pushfd/popfd", "stc\npushfd\npop eax\nand eax, 0xfffffdff\nclc\npush eax\npopfd",
                  {}, {}, "cf zf sf of"))   # IF (bit 9) is 1 in a real user-mode process, 0 in the reference
    c.append(Case("lahf/sahf", "stc\nlahf\nclc\nsahf", {}, {"zf": 1}, "cf zf sf pf"))
    c.append(Case("cdq/cwde/cbw/cwd", "cwde\nmov ebx, eax\nmov eax, 0x80\ncbw\nmov ecx, eax\ncdq\ncwd",
                  {"eax": 0x8001}, {}, ""))
    c.append(Case("bswap", "bswap eax", {"eax": 0x11223344}, {}, ""))
    for cond in ["o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"]:
        for a, b in [(1, 2), (2, 1), (5, 5), (0x80000000, 1), (0x7FFFFFFF, 0xFFFFFFFF)]:
            c.append(Case(f"set{cond} {a:#x},{b:#x}", f"cmp eax, ebx\nset{cond} cl\ncmov{cond} edx, ebx",
                          {"eax": a, "ebx": b}, {}, ""))
            c.append(Case(f"j{cond} {a:#x},{b:#x}",
                          f"mov edx, 1\ncmp eax, ebx\nj{cond} taken\nmov edx, 2\ntaken:\nnop",
                          {"eax": a, "ebx": b}, {}, ""))
    for op in ("bt", "bts", "btr", "btc"):
        for n in (0, 5, 31, 37):
            c.append(Case(f"{op} reg {n}", f"{op} eax, ebx", {"eax": 0xA5A5A5A5, "ebx": n}, {}, "cf"))
            c.append(Case(f"{op} imm {n}", f"{op} eax, {n & 31}", {"eax": 0x5A5A5A5A}, {}, "cf"))
            c.append(Case(f"{op} mem {n}", f"{op} dword ptr [esi+8], ebx", {"ebx": n}, {}, "cf"))
    for v in (1, 0x80000000, 0x00F00000, 0):
        c.append(Case(f"bsf/bsr {v:#x}", "mov ecx, 99\nmov edx, 99\nbsf ecx, eax\nbsr edx, eax",
                      {"eax": v}, {}, "zf"))
    c.append(Case("xadd", "xadd dword ptr [esi], eax\nxadd ebx, ecx", {"eax": 5, "ebx": 7, "ecx": 9}, {},
                  "cf zf sf of pf"))
    c.append(Case("cmpxchg eq", "mov eax, dword ptr [esi]\ncmpxchg dword ptr [esi], ebx", {"ebx": 77}, {}, "zf"))
    c.append(Case("cmpxchg ne", "mov eax, 1\ncmpxchg dword ptr [esi], ebx", {"ebx": 77}, {}, "zf"))
    c.append(Case("lock add", "lock add dword ptr [esi], 3", {}, {}, "cf zf sf of"))
    c.append(Case("flag ops", "stc\ncmc\nstd\ncld", {}, {}, "cf"))
    c.append(Case("leave", "push ebp\nmov ebp, esp\nsub esp, 16\nleave", {}, {}, ""))
    c.append(Case("enter", "enter 16, 0\nleave", {}, {}, ""))
    c.append(Case("loop", "mov ecx, 5\nxor eax, eax\nagain:\nadd eax, ecx\nloop again", {}, {}, ""))
    c.append(Case("jecxz", "xor ecx, ecx\nmov eax, 1\njecxz skip\nmov eax, 2\nskip:\nnop", {}, {}, ""))
    c.append(Case("call/ret local", "call sub\njmp done\nsub:\nmov eax, 42\nret\ndone:\nnop", {}, {}, ""))
    c.append(Case("xlatb", "mov ebx, esi\nmov al, 10\nxlatb", {}, {}, ""))
    return c


def string_cases():
    c = []
    # The assembler does not accept the movsd string mnemonic, so it is written as bytes.
    movs = {"b": "movsb", "w": "movsw", "d": ".byte 0xa5"}
    rep_movs = {"b": "rep movsb", "w": "rep movsw", "d": ".byte 0xf3, 0xa5"}
    for w in ("b", "w", "d"):
        c.append(Case(f"movs{w}", movs[w], {}, {}, ""))
        c.append(Case(f"rep movs{w}", f"mov ecx, 9\n{rep_movs[w]}", {}, {}, ""))
        c.append(Case(f"rep stos{w}", f"mov ecx, 7\nmov eax, 0x11223344\nrep stos{w}", {}, {}, ""))
        c.append(Case(f"lods{w}", f"lods{w}\nlods{w}", {}, {}, ""))
        c.append(Case(f"repne scas{w}", f"mov ecx, 64\nmov eax, 0x40\nrepne scas{w}", {}, {}, "zf cf"))
        c.append(Case(f"repe cmps{w}", f"mov ecx, 8\nmov edi, esi\nrepe cmps{w}", {}, {}, "zf cf"))
        c.append(Case(f"std movs{w}", f"std\nadd esi, 32\nadd edi, 32\nmov ecx, 4\n{rep_movs[w]}\ncld", {}, {}, ""))
    return c


def x87_cases():
    c = []
    c.append(Case("fld/fstp", "fld dword ptr [esi]\nfld qword ptr [esi+8]\nfaddp st(1), st(0)\n"
                  "fstp qword ptr [esi+16]", {}, {}, "", data=bytes.fromhex("0000c03f") + b"\0" * 4 +
                  bytes.fromhex("0000000000002440")))
    c.append(Case("fild/fistp", "fild dword ptr [esi]\nfild dword ptr [esi+4]\nfmulp st(1), st(0)\n"
                  "fistp dword ptr [esi+8]", {}, {}, "",
                  data=(-7).to_bytes(4, "little", signed=True) + (6).to_bytes(4, "little", signed=True)))
    c.append(Case("arith", "fld1\nfld1\nfaddp st(1), st(0)\nfld1\nfsubp st(1), st(0)\nfld1\nfdivp st(1), st(0)\n"
                  "fstp dword ptr [esi]", {}, {}, ""))
    c.append(Case("fsubr/fdivr", "fld dword ptr [esi]\nfsubr dword ptr [esi+4]\nfdivr dword ptr [esi+4]\n"
                  "fstp dword ptr [esi+8]", {}, {}, "",
                  data=bytes.fromhex("00000040") + bytes.fromhex("00002041")))
    c.append(Case("fcom/fnstsw", "fld dword ptr [esi]\nfcomp dword ptr [esi+4]\nfnstsw ax\nand eax, 0x4500",
                  {}, {}, "", data=bytes.fromhex("0000803f") + bytes.fromhex("00000040")))
    c.append(Case("fcomi", "fld dword ptr [esi+4]\nfld dword ptr [esi]\nfcomip st(0), st(1)\nfstp st(0)",
                  {}, {}, "cf zf pf", data=bytes.fromhex("0000803f") + bytes.fromhex("00000040")))
    c.append(Case("fxch/fchs/fabs", "fld1\nfldz\nfxch st(1)\nfchs\nfabs\nfstp dword ptr [esi]\n"
                  "fstp dword ptr [esi+4]", {}, {}, ""))
    c.append(Case("fistp rounding", "fld dword ptr [esi]\nfistp dword ptr [esi+4]", {}, {}, "",
                  data=bytes.fromhex("0000203f")))   # 0.625 rounds to 1
    c.append(Case("fldcw truncate", "fninit\nfnstcw word ptr [esi+16]\nmov ax, word ptr [esi+16]\nor ax, 0x0c00\n"
                  "mov word ptr [esi+18], ax\nfldcw word ptr [esi+18]\nfld dword ptr [esi]\n"
                  "fistp dword ptr [esi+4]\nfldcw word ptr [esi+16]", {}, {}, "",
                  data=bytes.fromhex("0000e03f")))  # 1.75 truncates to 1
    c.append(Case("fsqrt", "fld dword ptr [esi]\nfsqrt\nfstp dword ptr [esi+4]", {}, {}, "",
                  data=bytes.fromhex("00001041")))
    c.append(Case("fld tword", "fld xword ptr [esi]\nfstp qword ptr [esi+16]", {}, {}, "",
                  data=bytes.fromhex("0000000000000080ff3f")))   # 1.0 as 80-bit
    # fsincos leaves cos in st(0) and sin in st(1).
    c.append(Case("fsincos", "fld dword ptr [esi]\nfsincos\nfstp dword ptr [esi+4]\nfstp dword ptr [esi+8]",
                  {}, {}, "", data=bytes.fromhex("0000003f")))   # 0.5
    # fprem keeps the dividend's sign (truncating); fprem1 is the IEEE remainder (round to nearest).
    for op in ("fprem", "fprem1"):
        c.append(Case(op, f"fld dword ptr [esi+4]\nfld dword ptr [esi]\n{op}\nfstp dword ptr [esi+8]\nfstp st(0)",
                      {}, {}, "", data=bytes.fromhex("0000e040") + bytes.fromhex("00000040")))   # 7 rem 2
    # Division by zero gives infinity; an out-of-range fistp stores the integer indefinite value.
    c.append(Case("fdiv by zero", "fld1\nfldz\nfdivp st(1), st(0)\nfstp dword ptr [esi]", {}, {}, ""))
    c.append(Case("fistp out of range", "fld dword ptr [esi]\nfistp dword ptr [esi+4]", {}, {}, "",
                  data=bytes.fromhex("0000804f")))   # 4294967296.0
    # fnstsw reports the stack top in bits 11-13; the CRT's argument classification reads it with
    # sar on a byte.
    c.append(Case("fnstsw top", "fld1\nfld1\nfnstsw ax\nand eax, 0x3800\nfstp st(0)\nfstp st(0)", {}, {}, ""))
    c.append(Case("fxam class", "fld dword ptr [esi]\nfxam\nfnstsw ax\nmov ch, ah\nshl ch, 1\nsar ch, 1\nrol ch, 1\n"
                  "fstp st(0)", {}, {}, "", data=bytes.fromhex("000080bf")))   # -1.0
    # _ftol's truncation fix-up reads the carry of an add.
    c.append(Case("add carry into sbb", "mov ecx, 0x80000001\nadd ecx, 0x7fffffff\nmov eax, 5\nsbb eax, 0",
                  {}, {}, "cf"))
    return c


GROUPS = {
    "binary": binop_cases, "unary": unary_cases, "shifts": shift_cases, "muldiv": muldiv_cases,
    "misc": misc_cases, "strings": string_cases, "x87": x87_cases,
}


@pytest.mark.parametrize("group", list(GROUPS))
def test_group_matches_reference(group):
    problems = run_cases(GROUPS[group]())
    assert not problems, "\n".join(problems[:40]) + (f"\n... {len(problems) - 40} more" if len(problems) > 40 else "")
