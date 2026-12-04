---
inclusion: fileMatch
fileMatchPattern: ["tests/**", "pyproject.toml"]
---

# Testing

## Tools and commands

- pytest, run through the project environment: `.venv/bin/python -m pytest -q`.
- One `tests/test_<area>.py` per area. Helpers: `tests/pebuild.py` builds PE files from assembly, `tests/programs.py` holds whole test programs, `tests/difftest.py` compares instructions against the reference engine.
- Property-based tests use Hypothesis (`tests/test_properties.py`): one test per correctness property in the design, with generated inputs.
- Tests that need a toolchain or a browser the machine does not have (Emscripten, Node, Chromium) skip with a reason. They run on a machine that has them before a part is called done.

## When tests run

- Per sub-task: only the basic tests for the new code, and only those are run.
- At the end of a top-level task: one test pass over the whole task, then the full suite, a round of fixes, and the full suite again. A top-level task is complete when the full suite passes.
- Trivial steps are checked trivially (an import, `pip list`, a version check), never with a dedicated test file.

## How much to test

- Size tests to the risk. Prefer one table-driven test over many near-identical ones. Do not test the same behaviour twice because two sub-tasks touch it.
- Exact behaviour is tested where a defect is likely or costly:
  - Every translated instruction matches the reference x86 engine, registers and flags included (`test_instructions.py`).
  - A program assembled for the test runs through the whole pipeline and exits with the expected code and output (`test_end_to_end.py`, `test_programs.py`).
  - A screenshot from the headless host has the pixels the program drew.
  - The Node and browser builds run the same program and present frames (`test_wasm.py`, `test_browser.py`).
- Any other requirement is covered by an ordinary test, or by a test shared with related sub-tasks, where it matters.

## Traceability

- Each test states the requirement it validates in its docstring or a comment, for example `# engine 5.5: fatal stops carry the guest stack`.

## Rules

- **No game files.** Tests use programs assembled in the test, never a real game's executable or data, and never a binary checked into the repository.
- **No network.** The browser check serves the build from `127.0.0.1`.
- **No real secrets** in tests or fixtures.
- **Bug fixes start with a failing test** that reproduces the bug without a game: the smallest program that shows the same behaviour.
- A test that fails is fixed by fixing the code, unless the test itself is wrong; in that case explain why before changing it.
