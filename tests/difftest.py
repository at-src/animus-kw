"""Differential instruction tests: translated C against the Unicorn x86 engine.

Each case is a short assembly sequence. It is assembled, translated as one guest function
ending in `ret`, compiled with the runtime into a native test program, and run from a
given register and flag state. The same bytes run in Unicorn from the same state. Registers,
the selected flags and a window of memory must match.
"""

from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

import capstone

from animus.x86.translate import FunctionTranslator, Program, fn_name
from pebuild import assemble

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "runtime"

MEM_SIZE = 0x100000
CODE_BASE = 0x1000
CASE_STRIDE = 0x400
DATA = 0x80000
DATA_SIZE = 0x100
STACK_TOP = 0xF0000
RETURN_MAGIC = 0x000FFF00

REGS = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
FLAG_BITS = {"cf": 0, "pf": 2, "af": 4, "zf": 6, "sf": 7, "of": 11}


@dataclass
class Case:
    name: str
    asm: str
    regs: dict[str, int] = field(default_factory=dict)
    flags: dict[str, int] = field(default_factory=dict)
    check_flags: str = "cf pf zf sf of"   # flags compared; undefined ones are left out
    data: bytes = b""


class CodeImage:
    """Minimal PE-like object for the translator: code bytes at a base address."""

    def __init__(self, base: int, code: bytes):
        self.image_base = 0
        self.base = base
        self.code = code

    def read(self, rva: int, size: int) -> bytes:
        off = rva - self.base
        if off < 0 or off >= len(self.code):
            return b"\0" * size
        chunk = self.code[off:off + size]
        return chunk + b"\0" * (size - len(chunk))


def _linear_addresses(code: bytes, base: int) -> list[int]:
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    return [i.address for i in md.disasm(code, base)]


def _initial_data(case: Case) -> bytes:
    pattern = bytes((i * 37 + 11) & 0xFF for i in range(DATA_SIZE))
    return (case.data + pattern[len(case.data):])[:DATA_SIZE]


def _initial_regs(case: Case) -> dict[str, int]:
    regs = {r: 0 for r in REGS}
    regs.update({"esi": DATA, "edi": DATA + 0x80, "ebp": DATA + 0x40})
    regs.update(case.regs)
    regs["esp"] = STACK_TOP
    return regs


def _eflags(case: Case) -> int:
    f = 0x2
    for name, bit in FLAG_BITS.items():
        if case.flags.get(name):
            f |= 1 << bit
    if case.flags.get("df"):
        f |= 1 << 10
    return f


def run_unicorn(cases: list[Case], codes: list[bytes]) -> list[dict]:
    from unicorn import UC_ARCH_X86, UC_MODE_32, Uc
    from unicorn import x86_const as U

    reg_ids = {r: getattr(U, f"UC_X86_REG_{r.upper()}") for r in REGS}
    results = []
    for k, (case, code) in enumerate(zip(cases, codes)):
        uc = Uc(UC_ARCH_X86, UC_MODE_32)
        uc.mem_map(0, MEM_SIZE)
        addr = CODE_BASE + k * CASE_STRIDE
        uc.mem_write(addr, code)
        uc.mem_write(DATA, _initial_data(case))
        regs = _initial_regs(case)
        esp = regs["esp"] - 4
        uc.mem_write(esp, struct.pack("<I", RETURN_MAGIC))
        for r, v in regs.items():
            uc.reg_write(reg_ids[r], v & 0xFFFFFFFF)
        uc.reg_write(U.UC_X86_REG_ESP, esp)
        uc.reg_write(U.UC_X86_REG_EFLAGS, _eflags(case))
        uc.emu_start(addr, RETURN_MAGIC, count=100000)
        out = {r: uc.reg_read(reg_ids[r]) for r in REGS}
        fl = uc.reg_read(U.UC_X86_REG_EFLAGS)
        out.update({n: (fl >> b) & 1 for n, b in FLAG_BITS.items()})
        out["data"] = bytes(uc.mem_read(DATA, DATA_SIZE)).hex()
        results.append(out)
    return results


HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include "cpu.h"
#include "dispatch.h"
#include "functions.h"

extern jmp_buf *g_fatal_recovery;

typedef struct { uint32_t regs[8]; uint32_t eflags; const char *data; } Init;

static void hexload(uint8_t *dst, const char *hex, int n) {
    for (int i = 0; i < n; i++) { unsigned v; sscanf(hex + 2 * i, "%%2x", &v); dst[i] = (uint8_t)v; }
}

int main(void) {
    g_mem_size = %(mem)su;
    g_mem = calloc(1, g_mem_size);
    static const GuestFn fns[] = { %(fns)s };
    static const Init inits[] = { %(inits)s };
    int n = (int)(sizeof fns / sizeof fns[0]);
    printf("[\n");
    for (int k = 0; k < n; k++) {
        Cpu c; memset(&c, 0, sizeof c);
        c.fpu_cw = 0x037f;
        uint32_t *r = &c.eax;
        for (int i = 0; i < 8; i++) r[i] = inits[k].regs[i];
        set_eflags(&c, inits[k].eflags);
        c.pf_src = (inits[k].eflags & 4) ? 0 : 1;
        memset(g_mem + %(data_addr)su, 0, %(data_size)s);
        hexload(g_mem + %(data_addr)su, inits[k].data, %(data_size)s);
        PUSH32(&c, %(magic)su);
        jmp_buf jb; g_fatal_recovery = &jb;
        int failed = setjmp(jb);
        if (!failed) fns[k](&c);
        printf("%%s{\"fatal\":%%d", k ? "," : "", failed);
        static const char *names[8] = {"eax","ecx","edx","ebx","esp","ebp","esi","edi"};
        for (int i = 0; i < 8; i++) printf(",\"%%s\":%%u", names[i], r[i]);
        printf(",\"cf\":%%d,\"pf\":%%d,\"af\":%%d,\"zf\":%%d,\"sf\":%%d,\"of\":%%d,\"data\":\"",
               c.cf, PF(&c), c.af, c.zf, c.sf, c.of);
        for (int i = 0; i < %(data_size)s; i++) printf("%%02x", g_mem[%(data_addr)su + i]);
        printf("\"}\n");
    }
    printf("]\n");
    return 0;
}
"""


def compiler() -> list[str]:
    return [sys.executable, "-m", "ziglang", "cc"]


def run_translated(cases: list[Case], codes: list[bytes], workdir: str) -> list[dict]:
    starts = [CODE_BASE + k * CASE_STRIDE for k in range(len(cases))]
    image = bytearray(CASE_STRIDE * len(cases))
    for k, code in enumerate(codes):
        image[k * CASE_STRIDE:k * CASE_STRIDE + len(code)] = code
    pe = CodeImage(CODE_BASE, bytes(image))
    # Direct call targets inside a snippet are functions of their own, as the analyser makes them.
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    funcs: dict[int, list[int]] = {}
    for s, code in zip(starts, codes):
        funcs[s] = _linear_addresses(code, s)
        for ins in md.disasm(code, s):
            if ins.mnemonic == "call" and ins.op_str.startswith("0x"):
                t = int(ins.op_str, 16)
                if s <= t < s + len(code):
                    funcs[t] = _linear_addresses(code[t - s:], t)
    program = Program(pe, {s: None for s in funcs})
    sources = ['#include <math.h>\n#include "cpu.h"\n#include "functions.h"\n']
    for s in sorted(funcs):
        ft = FunctionTranslator(program, s, funcs[s])
        sources.append(ft.translate())
    work = Path(workdir)
    (work / "functions.h").write_text("#pragma once\n#include \"cpu.h\"\n" +
                                      "".join(f"void {fn_name(s)}(Cpu *c);\n" for s in sorted(funcs)))
    (work / "gen.c").write_text("\n".join(sources))
    table = ",\n".join(f"{{0x{s:08x}u, {fn_name(s)}}}" for s in sorted(funcs))
    (work / "table.c").write_text('#include "dispatch.h"\n#include "functions.h"\n'
                                  f"const DispatchEntry g_dispatch_table[] = {{ {table} }};\n"
                                  f"const uint32_t g_dispatch_count = {len(funcs)}u;\n"
                                  "const GuestImageBase g_guest_image_bases[] = { { 0, 0 } };\n")
    inits = []
    for case in cases:
        regs = _initial_regs(case)
        regs["esp"] = STACK_TOP
        vals = ", ".join(f"{regs[r] & 0xFFFFFFFF}u" for r in REGS)
        inits.append(f'{{ {{ {vals} }}, {_eflags(case)}u, "{_initial_data(case).hex()}" }}')
    (work / "main.c").write_text(HARNESS % {
        "mem": MEM_SIZE, "fns": ", ".join(fn_name(s) for s in starts), "inits": ", ".join(inits),
        "data_addr": DATA, "data_size": DATA_SIZE, "magic": RETURN_MAGIC,
    })
    exe = work / ("difftest.exe" if os.name == "nt" else "difftest")
    cmd = compiler() + ["-O1", "-std=gnu11", "-w", f"-I{RUNTIME}", f"-I{work}", "-o", str(exe),
                        str(RUNTIME / "cpu.c"), str(RUNTIME / "dispatch.c"),
                        str(work / "gen.c"), str(work / "table.c"), str(work / "main.c"), "-lm"]
    if os.name == "nt":
        cmd.remove("-lm")
    subprocess.run(cmd, check=True, capture_output=True, text=True)
    out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
    return json.loads(out)


BATCH = 200   # cases per compiled test program; keeps all code inside the mapped memory


def run_cases(cases: list[Case]) -> list[str]:
    """Run all cases both ways and return a list of mismatch descriptions."""
    problems = []
    for i in range(0, len(cases), BATCH):
        problems += _run_batch(cases[i:i + BATCH])
    return problems


def _run_batch(cases: list[Case]) -> list[str]:
    codes = []
    for k, case in enumerate(cases):
        codes.append(assemble(case.asm + "\nret", CODE_BASE + k * CASE_STRIDE))
        assert len(codes[-1]) < CASE_STRIDE, case.name
    with tempfile.TemporaryDirectory() as tmp:
        native = run_translated(cases, codes, tmp)
    reference = run_unicorn(cases, codes)
    problems = []
    for case, got, want in zip(cases, native, reference):
        if got["fatal"]:
            problems.append(f"{case.name}: translated code stopped with a fatal error")
            continue
        diffs = []
        for r in REGS:
            if got[r] != want[r]:
                diffs.append(f"{r} {got[r]:#x} != {want[r]:#x}")
        for flag in case.check_flags.split():
            if got[flag] != want[flag]:
                diffs.append(f"{flag} {got[flag]} != {want[flag]}")
        if got["data"] != want["data"]:
            diffs.append("memory differs")
        if diffs:
            problems.append(f"{case.name}: " + "; ".join(diffs))
    return problems
