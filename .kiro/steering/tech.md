---
inclusion: always
---

# Tech

## Platform

- Animus is developed, built and tested on Linux (x86-64).
- Players need no install: the browser build plays in current Chrome and Edge on any operating system.

## Languages

- **Python 3.10 or newer** for the tools (`tools/animus/`). Runtime dependency: Capstone for decoding.
- **C (gnu11)** for the runtime, the Windows layer, the hosts and the generated code. The C standard library and POSIX threads only.
- **JavaScript** for the browser page, its audio worklet and the headless browser check.

## Command line

- Everything is an `animus` subcommand. The CLI never prompts for input and uses clear exit codes.
- Commands the agent reads print JSON: `run`, `diagnose`, `check`, `status`, `scaffold`, `learn`, `lookup`, and `survey --json`.

## Translation

- Static: every guest function found by the analyser becomes one C function, `void g_XXXXXXXX(Cpu *c)`, before the game runs. Nothing is interpreted or compiled at run time.
- Registers, flags and the x87 stack live in `Cpu`. Flags are one byte per flag, computed where they are set; parity comes from the saved low result byte.
- Indirect calls and jumps go through the dispatch table. A target that is not a known function is a `dispatch-miss` fatal, never a guess.

## Toolchains

- **Native:** a Linux binary built with the bundled clang from the `ziglang` Python package (`python -m ziglang cc`), for fast headless runs and debugging.
- **Node and browser:** Emscripten (`emcc`) with threads (`-pthread`, `PROXY_TO_PTHREAD` in the browser). The browser build needs cross-origin isolation, which `animus serve` sets.
- `animus setup` installs Emscripten and the Node helpers into `third_party/`.

## Windows and DirectX

- Host functions are reached through thunk addresses written into the import table. COM objects are guest-visible vtables of thunks.
- Graphics draw into surfaces in guest memory. Direct3D 8 renders through WebGPU in the browser, with fixed-function stages and shaders translated to WGSL.
- Audio is mixed by the engine into 44.1 kHz stereo floats; the browser plays them in an audio worklet.
- Files: the game folder is mapped to a guest drive path, case-insensitively. Saves go to a separate folder. In the browser, the game folder lives in the origin's private file system.

## Tests

- **pytest** for everything. **Keystone** assembles test programs, **Unicorn** is the reference for instruction tests. Both are test dependencies only.
- The browser check uses `playwright-core` with a Chromium the machine already has (`ANIMUS_CHROMIUM`); without one it is skipped.
