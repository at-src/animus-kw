---
inclusion: fileMatch
fileMatchPattern: ["tools/animus/x86/**", "tools/animus/analyse.py", "runtime/cpu.h", "runtime/cpu.c", "tests/test_instructions.py", "tests/difftest.py", "tests/test_analyse.py"]
---

# The analyser and the translator

## What the translation is

- Each guest function becomes `void g_XXXXXXXX(Cpu *c)`. Branches inside it are `goto`; a call or jump to another function's start is a direct C call; anything else goes through `call_indirect` or `jump_indirect`.
- An instruction the translator cannot express is a `guest_trap(..., "unsupported: …")` at that address, counted in the build stats. It is never skipped or approximated silently.
- Generated C is deterministic: the same `image.json` gives the same files, byte for byte.

## Flags

- One byte per flag in `Cpu` (`cf`, `zf`, `sf`, `of`, `af`), set by the instruction that defines them. Parity comes from `pf_src`, the low byte of the last result, through `PF(c)`.
- Flags follow the Intel manual exactly, including the ones it calls undefined where the reference engine fixes a value that real code reads (`imul`, shifts and rotates by more than one).
- An instruction that leaves a flag unchanged must not write it.

## Adding or changing an instruction

1. Add the case to `tests/test_instructions.py` first: the assembly, the starting registers and flags, and which flags to compare. Include the edge cases: zero, sign changes, carries out of bit 7, 15 and 31, counts of 0, 1 and above the operand size.
2. Implement it in `tools/animus/x86/translate.py`, with helpers in `runtime/cpu.h` when the C is longer than a line.
3. Run the instruction tests. The translation must match the reference engine for registers, the compared flags and the memory window.

## Assembling test code

- Test programs are assembled with Keystone through `tests/pebuild.py`.
- Keystone has no `;` comments in its input (`pebuild` strips them), cannot take a forward label as a `push` immediate (place the target first and compute its address), needs `xword ptr` for 80-bit memory, and reads `push 0x0000ffff` as a 16-bit push. String `movsd` is written as `.byte 0xa5`.

## The analyser

- Entries: the image entry, TLS callbacks, exports, relocated code pointers, profile `extra_entries`, then direct call targets. After descent settles, code pointers in data and immediates are probed by decoding; a probe that meets an implausible instruction or the middle of decoded code is rejected.
- A change to discovery is checked with a test program where the function is reachable only the new way, and one where a lookalike value must not be taken.
- A real game that stops on `dispatch-miss` at a real function start is a discovery gap. Fix the analyser for the general case; a profile `extra_entries` value is a stopgap until then.
