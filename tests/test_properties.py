"""Property-based tests for the engine's correctness properties (design: Correctness Properties).

Hypothesis generates the inputs: register and flag states, instruction sequences and guest
paths. A failing input is shrunk to the smallest one that still fails.

- Property 1: random instruction sequences from random states give the same registers, defined
  flags and memory in the translation as in the Unicorn x86 engine.
- Property 2: translating the same code twice gives the same C, byte for byte.
- Property 5: every guest path, however it is written, maps under the game or save folder, and
  writes only under the save folder.
"""

from __future__ import annotations

import os
import subprocess

import capstone
import pytest
from hypothesis import HealthCheck, given, settings
from hypothesis import strategies as st

from animus.build import ROOT, engine_sources, native_cc
from animus.x86.translate import Program, translate_program
from difftest import CODE_BASE, Case, CodeImage, run_cases
from pebuild import assemble

SLOW = settings(max_examples=8, deadline=None,
                suppress_health_check=[HealthCheck.too_slow, HealthCheck.data_too_large, HealthCheck.large_base_example,
                                       HealthCheck.function_scoped_fixture])

u32 = st.integers(0, 0xFFFFFFFF)
REGS32 = ["eax", "ebx", "ecx", "edx"]
REGS = {32: REGS32, 16: ["ax", "bx", "cx", "dx"], 8: ["al", "bl", "cl", "dl", "ah", "bh"]}
ARITH = ["add", "adc", "sub", "sbb", "cmp"]
LOGIC = ["and", "or", "xor", "test"]

# --------------------------------------------------------------------------- Property 1


@st.composite
def instruction(draw):
    """One instruction and the flags it defines (the ones compared when it is last)."""
    kind = draw(st.sampled_from(["binop", "binop-imm", "unary", "shift"]))
    size = draw(st.sampled_from([32, 32, 16, 8]))
    a = draw(st.sampled_from(REGS[size]))
    if kind in ("binop", "binop-imm"):
        op = draw(st.sampled_from(ARITH + LOGIC))
        src = draw(st.sampled_from(REGS[size])) if kind == "binop" else hex(draw(st.integers(0, (1 << size) - 1)))
        flags = "cf pf zf sf of" + ("" if op in LOGIC else " af")
        return f"{op} {a}, {src}", flags
    if kind == "unary":
        op = draw(st.sampled_from(["inc", "dec", "neg", "not"]))
        flags = {"inc": "pf zf sf of af", "dec": "pf zf sf of af", "neg": "cf pf zf sf of af", "not": ""}[op]
        return f"{op} {a}", flags
    op = draw(st.sampled_from(["shl", "shr", "sar", "rol", "ror"]))
    n = draw(st.integers(1, size - 1))
    flags = "cf" + (" zf sf pf" if op in ("shl", "shr", "sar") else "") + (" of" if n == 1 else "")
    return f"{op} {a}, {n}", flags


@st.composite
def sequence_case(draw):
    body = draw(st.lists(instruction(), min_size=1, max_size=5))
    regs = {r: draw(u32) for r in REGS32}
    flags = {"cf": int(draw(st.booleans()))}
    asm = "\n".join(text for text, _ in body)
    return Case(asm.replace("\n", "; "), asm, regs, flags, body[-1][1])


@SLOW
@given(st.lists(sequence_case(), min_size=150, max_size=150))
def test_property1_random_sequences_match_x86(cases):
    """Property 1: Translated instructions match x86. Validates: Requirements 3.2, 3.3, 3.8."""
    problems = run_cases(cases)
    assert not problems, "\n".join(problems[:20])


# --------------------------------------------------------------------------- Property 2

BRANCHY = ["jz", "jnz", "jc", "jnc", "js", "jl", "jge", "jbe", "ja"]


@st.composite
def function_source(draw):
    """A function with straight-line code, forward branches and a loop."""
    lines = []
    for i in range(draw(st.integers(1, 12))):
        text, _ = draw(instruction())
        lines.append(text)
        if draw(st.booleans()):
            lines.append(f"{draw(st.sampled_from(BRANCHY))} L{i}")
            lines.append(draw(instruction())[0])
            lines.append(f"L{i}:")
    if draw(st.booleans()):
        lines = ["mov ecx, 3", "top:"] + lines + ["dec ecx", "jnz top"]
    return "\n".join(lines + ["ret"])


def _translate(code: bytes) -> dict[str, str]:
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    addrs = [i.address for i in md.disasm(code, CODE_BASE)]
    program = Program(CodeImage(CODE_BASE, code), {CODE_BASE: None})
    files, _stats = translate_program(program, {CODE_BASE: addrs})
    return files


@settings(max_examples=60, deadline=None)
@given(function_source())
def test_property2_translation_is_deterministic(source):
    """Property 2: Translation is deterministic. Validates: Requirements 3.7."""
    code = assemble(source, CODE_BASE)
    assert code
    first = _translate(code)
    second = _translate(code)
    assert first == second


# --------------------------------------------------------------------------- Property 5

GAME_ROOT, SAVE_ROOT = "gameroot", "saveroot"
PART = st.one_of(st.sampled_from(["..", ".", "", "data", "DATA", "Maps", "a.txt", "SAVE", "x y", "Game"]),
                 st.text(alphabet="abcXYZ09_.-", min_size=1, max_size=8))
PREFIX = st.sampled_from(["", "C:\\Game\\", "c:\\game\\", "C:\\", "D:\\", "\\", "/", "C:", "..\\", "C:\\Game\\..\\"])


@st.composite
def guest_path(draw):
    parts = draw(st.lists(PART, min_size=1, max_size=8))
    seps = [draw(st.sampled_from(["\\", "/", "\\\\"])) for _ in parts]
    return draw(PREFIX) + "".join(p + s for p, s in zip(parts, seps)).rstrip("\\/")


@pytest.fixture(scope="module")
def path_map_exe(tmp_path_factory):
    out = tmp_path_factory.mktemp("pathmap")
    sources = [p for p in engine_sources("native") if p.name not in ("main.c", "headless.c")]
    exe = out / ("path_props.exe" if os.name == "nt" else "path_props")
    cmd = native_cc() + ["-O1", "-std=gnu11", "-w", "-pthread", f"-I{ROOT / 'runtime'}", "-o", str(exe),
                         str(ROOT / "tests" / "c" / "path_props.c")] + [str(s) for s in sources]
    if os.name != "nt":
        cmd.append("-lm")
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-3000:]
    return exe, out


@settings(max_examples=40, deadline=None, suppress_health_check=[HealthCheck.function_scoped_fixture])
@given(st.lists(st.tuples(guest_path(), st.booleans()), min_size=1, max_size=40))
def test_property5_guest_paths_stay_inside_their_roots(path_map_exe, paths):
    """Property 5: Guest file access stays in the game and save folders. Validates: Requirements 5.2."""
    exe, cwd = path_map_exe
    lines = "".join(f"{'W' if w else 'R'}{p}\n" for p, w in paths)
    r = subprocess.run([str(exe)], input=lines, capture_output=True, text=True, timeout=60, cwd=cwd)
    assert r.returncode == 0, r.stderr
    hosts = r.stdout.splitlines()
    assert len(hosts) == len(paths)
    for (guest, write), host in zip(paths, hosts):
        root = host.split("/", 1)[0]
        assert root == SAVE_ROOT or (root == GAME_ROOT and not write), (guest, host)
        assert ".." not in host.split("/"), (guest, host)
