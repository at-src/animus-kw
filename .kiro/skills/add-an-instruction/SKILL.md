---
name: add-an-instruction
description: Step-by-step procedure for adding or fixing an x86 instruction in the Animus translator, with differential test cases against the reference x86 engine for registers, flags and memory. Use when a build reports unsupported instructions, a run stops on unsupported-instruction, or translated code computes a wrong value.
---

# Adding an instruction

The translator is `tools/animus/x86/translate.py`; flag and x87 helpers are in `runtime/cpu.h`. Rules are in `.kiro/steering/translator.md`; this skill is the procedure.

## 1. Find what is missing

- A build prints `unsupported: <mnemonic> (<reason>) xN` with counts. Work through them from the most frequent.
- A run that stops on `unsupported-instruction` gives the address. Its bytes and decoding are in `work/<id>/build/gen/image.json`.
- Note every operand form the game uses (register, memory, immediate, sizes 8, 16 and 32, prefixes such as `rep` and segment overrides), not only the first one seen.

## 2. Write the cases first

Add a group to `tests/test_instructions.py`, or cases to an existing group. A `Case` has a name, the assembly, starting registers, starting flags, and the flags to compare:

```python
Case("bt eax,ecx bit 31", "bt eax, ecx", {"eax": 0x80000000, "ecx": 31}, {}, "cf")
```

- Cover each operand size and form the game uses, and memory operands through `[esi+…]` (the test data window).
- Cover the edges: 0, 1, the sign bit, carries out of bits 7, 15 and 31, counts of 0, 1, the operand size and above it.
- Compare only the flags the Intel manual defines for the instruction, plus undefined ones real code reads.

## 3. Implement

- Add the mnemonic to the translator, reusing the existing operand readers and writers so every addressing mode works.
- Put multi-line arithmetic in an inline helper in `runtime/cpu.h`, next to the similar ones.
- Set exactly the flags the instruction defines; leave the others untouched. Parity goes through `pf_src`.
- For x87: values are host doubles on `st[]` indexed through `top`; follow the existing load, store and compare helpers, and the control word's rounding mode where the instruction uses it.

## 4. Test

Run `.venv/bin/python -m pytest -q tests/test_instructions.py -k <group>`. A mismatch prints the case, both register sets and both flag sets. Fix the translation until every case matches, then run the full instruction suite once.

## 5. Record it

Rebuild the game to confirm the count for that mnemonic is zero, `animus learn` the fix in x86 terms, and commit.
