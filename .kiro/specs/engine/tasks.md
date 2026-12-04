# Implementation Plan: engine

## Overview

The plan builds the engine in five phases: foundation (repository, PE reader, survey), analysis and translation, the runtime and Windows layer, graphics, sound and input, and the browser host with the first ported games. Each phase depends only on the phases before it. Every engine feature comes with a test that runs without a game. Every Python, pip and pytest command runs through the project environment: `.venv/bin/python -m …`.

## Tasks

- [x] 1. Repository skeleton
  - [x] 1.1 Folder layout, `.gitignore` for `work/`, `third_party/`, game folders and build output
    - _Requirements: 11.3_
  - [x] 1.2 Python package `tools/animus` with a `animus` command-line entry point
    - _Requirements: 11.3_
  - [x] 1.3 pytest configuration and a first passing test
    - _Requirements: 11.3_

- [x] 2. PE reader
  - [x] 2.1 Headers, sections, data directories
    - _Requirements: 1.1_
  - [x] 2.2 Imports by name and ordinal, with IAT addresses
    - _Requirements: 1.2, 4.3_
  - [x] 2.3 Exports, base relocations, TLS directory, version resource
    - _Requirements: 2.1, 4.2_
  - [x] 2.4 Tests against PE files built for the tests
    - _Requirements: 1.1, 2.1, 4.2_

- [x] 3. Survey
  - [x] 3.1 Architecture, sections and entropy, imports, graphics API detection
    - _Requirements: 1.1, 1.2, 1.3_
  - [x] 3.2 Protection and packer signatures
    - _Requirements: 1.4, 11.2_
  - [x] 3.3 Host coverage from the Windows layer's import tables
    - _Requirements: 1.2_
  - [x] 3.4 GO / HARD / STOP verdict, text and JSON output
    - _Requirements: 1.5, 1.6_
  - [x] 3.5 Tests for each verdict
    - _Requirements: 1.1, 1.2, 1.3, 1.4, 1.5, 1.6_

- [x] 4. Analyser
  - [x] 4.1 Capstone decoding, basic blocks, recursive descent from entry, exports, TLS
    - _Requirements: 2.1, 2.3_
  - [x] 4.2 Relocated code pointers as entries
    - _Requirements: 2.1_
  - [x] 4.3 Jump table recovery
    - _Requirements: 2.2_
  - [x] 4.4 Profile extra entries, decode errors reported
    - _Requirements: 2.5, 2.6_
  - [x] 4.5 `image.json` output and tests
    - _Requirements: 2.4_
  - [x] 4.6 Code pointers in data and immediates, probed by decoding
    - _Requirements: 2.1_

- [x] 5. Translator core
  - [x] 5.1 `Cpu` state, memory macros, flags (`runtime/cpu.h`)
    - _Requirements: 3.2_
  - [x] 5.2 Integer instructions: mov, arithmetic, logic, shifts and rotates, mul/div, lea, movzx/movsx, setcc, cmovcc, bt family
    - _Requirements: 3.3_
  - [x] 5.3 Stack and control flow: push/pop, call/ret, jmp/jcc, jump tables, indirect calls through dispatch
    - _Requirements: 3.1, 3.4, 3.5_
  - [x] 5.4 String instructions with rep prefixes
    - _Requirements: 3.3_
  - [x] 5.5 x87 instructions
    - _Requirements: 3.2, 3.3_
  - [x] 5.6 Chunked output and the dispatch table
    - _Requirements: 3.4, 3.7_
  - [x] 5.7 Unsupported instructions trap at run time
    - _Requirements: 3.6_

- [x] 6. Instruction tests
  - [x] 6.1 Test harness: translate a sequence, run it, compare with Unicorn
    - _Requirements: 3.8_
  - [x] 6.2 Cases for every supported instruction group, including flag edge cases
    - **Property 1: Translated instructions match x86**
    - **Validates: Requirements 3.2, 3.3, 3.8**

- [x] 7. Toolchain setup
  - [x] 7.1 `animus setup`: install Emscripten into `third_party/` and Python dependencies
    - _Requirements: 9.2, 10.1_
  - [x] 7.2 `animus build`: parallel emcc compile, web and node outputs
    - _Requirements: 9.2, 10.1_

- [x] 8. Runtime
  - [x] 8.1 Guest arena, loader, relocations, IAT thunks
    - _Requirements: 4.1, 4.2, 4.3_
  - [x] 8.2 Dispatch, miss reporting, crash report with guest return addresses
    - **Property 3: Dispatch never guesses**
    - **Property 4: Every stop can be diagnosed**
    - **Validates: Requirements 3.4, 3.5, 4.6**
  - [x] 8.3 `WINAPI` macro, import registry generator, stubs that stop with the name
    - _Requirements: 4.3_
  - [x] 8.4 Heap, TEB/TIB, TLS, guest threads
    - _Requirements: 4.4_
  - [x] 8.5 Host-to-guest callbacks
    - _Requirements: 4.4, 5.4_
  - [x] 8.6 SEH frame chain and RaiseException
    - _Requirements: 4.5_
  - [x] 8.7 JSON-lines log
    - _Requirements: 5.5_
  - [x] 8.8 The game's own DLLs: translated with the executable, loaded at the base they were translated at with relocations applied, entry point run on load
    - _Requirements: 4.1, 4.2_

- [x] 9. Headless host
  - [x] 9.1 Node runner: frames, seconds, log file
    - _Requirements: 10.1, 10.4, 10.5_
  - [x] 9.2 Scripted input
    - _Requirements: 10.2_
  - [x] 9.3 Screenshots of presented frames
    - _Requirements: 10.3_

- [x] 10. Windows layer
  - [x] 10.1 kernel32: files with case-insensitive mapping and save overlay, memory, sync objects, time, environment, modules
    - _Requirements: 5.1, 5.2_
  - [x] 10.2 user32: windows, message queue, input state, timers
    - _Requirements: 5.1, 5.4_
  - [x] 10.3 gdi32: DCs, fonts, text, palettes, bitmaps
    - _Requirements: 5.1_
  - [x] 10.4 advapi32 registry from the profile; winmm; ole32
    - _Requirements: 5.1, 5.3_
  - [x] 10.5 Test programs for loader, files, messages and GDI
    - _Requirements: 5.1, 5.2, 5.3, 5.4_

- [x] 11. DirectDraw
  - [x] 11.1 IDirectDraw, surfaces, palettes, clippers
    - _Requirements: 6.1_
  - [x] 11.2 Lock, colour-keyed blits, flips, GetDC
    - _Requirements: 6.2, 6.3_
  - [x] 11.3 Presenter: primary surface to RGBA, to the host display
    - _Requirements: 6.4_
  - [x] 11.4 DirectDraw test program
    - _Requirements: 6.1, 6.2, 6.3, 6.4_

- [x] 12. Direct3D 8
  - [x] 12.1 IDirect3D8, device, resources, command stream
    - _Requirements: 7.1_
  - [x] 12.2 Reference rasterizer: depth, texture stages, alpha test and blending, culling, near clipping
    - _Requirements: 7.3_
  - [x] 12.3 Textures including DXT
    - _Requirements: 7.3_
  - [x] 12.4 Fixed-function stages in the reference rasterizer
    - _Requirements: 7.3, 7.4_
  - [x] 12.5 Vertex and pixel shader 1.x interpreter
    - _Requirements: 7.3_
  - [x] 12.6 Direct3D 8 test program
    - _Requirements: 7.1, 7.3, 7.4_
  - [x] 12.7 WebGPU backend for the browser: rasterization, texture stages, pixel shaders, blending, depth and stencil on the GPU, with read-back when the guest reads a render target
    - _Requirements: 7.2_

- [x] 13. Sound and input
  - [x] 13.1 DirectSound buffers and mixer
    - _Requirements: 8.1_
  - [x] 13.2 AudioWorklet output in the browser, WAV output headless
    - _Requirements: 8.1, 8.3_
  - [x] 13.3 DirectInput keyboard, mouse, joystick; gamepad mapping
    - _Requirements: 8.2_

- [x] 14. Browser host
  - [x] 14.1 Page: folder picker, OPFS copy, canvas, worker start
    - _Requirements: 9.1, 9.2_
  - [x] 14.2 `serve.py` with COOP/COEP
    - _Requirements: 9.3_
  - [x] 14.3 Automated browser check that captures frames
    - _Requirements: 9.2, 9.4_

- [x] 15. Port a 2D DirectDraw game with the agent
  - _Requirements: 12.1, 12.2, 12.3_

- [x] 16. Port a 3D Direct3D 8 game with the agent
  - _Requirements: 12.1, 12.2, 12.3_

- [x] 17. Property-based tests for the correctness properties
  - [x] 17.1 Random instruction sequences from random register and flag states match the reference x86 engine
    - **Property 1: Translated instructions match x86**
    - **Validates: Requirements 3.2, 3.3, 3.8**
  - [x] 17.2 Random functions with branches and loops translate to the same C every time
    - **Property 2: Translation is deterministic**
    - **Validates: Requirements 3.7**
  - [x] 17.3 Random guest paths, for reading and writing, map under the game or save folder; writes only under the save folder
    - **Property 5: Guest file access stays in the game and save folders**
    - **Validates: Requirements 5.2**

## Notes

- Tasks 1-14 build the general engine and are tested with programs assembled for the tests; no task before 15 needs a game.
- Tasks 15 and 16 are done by the porting agent (see the agent spec). Every engine change they need is added as a general feature with its own test, under the task it belongs to.
- Task 12.7 moves the per-pixel work of Direct3D 8 to the GPU in the browser; native and headless builds keep the reference rasterizer.

## Task Dependency Graph

```json
{
  "waves": [
    { "id": 0, "tasks": ["1"] },
    { "id": 1, "tasks": ["2"] },
    { "id": 2, "tasks": ["3", "4"] },
    { "id": 3, "tasks": ["5"] },
    { "id": 4, "tasks": ["6", "7"] },
    { "id": 5, "tasks": ["8"] },
    { "id": 6, "tasks": ["9", "10"] },
    { "id": 7, "tasks": ["11", "12", "13"] },
    { "id": 8, "tasks": ["14"] },
    { "id": 9, "tasks": ["15", "16"] },
    { "id": 10, "tasks": ["17"] }
  ]
}
```
