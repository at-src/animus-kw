# Design Document: engine

## Overview

The engine ports a 32-bit Windows game to the browser in five stages: survey the executable, analyse it into functions, translate every function to C, compile the translation with the engine's runtime and Windows layer, and run it in a host. The game's own code runs as translated C on top of a reimplementation of the Windows and DirectX functions it calls; no CPU emulator runs at play time.

The tools are a Python package (`tools/animus`). The runtime, the Windows layer and the hosts are C (gnu11). The engine is developed and built on Linux. The same C builds three ways: a native Linux binary for fast headless runs and debugging, WebAssembly under Node for headless runs, and WebAssembly for the browser page.

The engine is general. Facts about one game (its executable's hash, the install path it expects, registry values, extra entry points, goals) live in that game's profile, never in engine code.

## Architecture

```mermaid
flowchart LR
  EXE[game executable] --> S[survey]
  S -->|GO or HARD| A[analyse]
  S -->|STOP| X[stop with the reason]
  A --> IJ[image.json: functions, blocks, jump tables]
  IJ --> T[translate]
  T --> GEN[generated C + dispatch table]
  GEN --> B[build]
  ENG[runtime/ + win32/ + host/] --> B
  B --> N[native binary]
  B --> NODE[Node build]
  B --> WEB[browser build]
  N --> H[headless host: frames, input scripts, screenshots, log]
  NODE --> H
  WEB --> P[browser page: worker, canvas, audio worklet, OPFS game folder]
```

At run time the translated code calls the host in two ways. Every import in the guest's import table holds a thunk address; an indirect call to a thunk reaches the host function. COM objects the host creates have vtables of thunk addresses in guest memory, so a call through a vtable reaches the host method the same way.

```mermaid
flowchart TB
  G[translated guest function] -->|direct call| G2[another translated function]
  G -->|call through register, memory or IAT| D[dispatch]
  D -->|guest address| G2
  D -->|thunk address| HF[host function in win32/]
  HF -->|window procedure, callback, exception handler| GC[guest_call]
  GC --> G2
  D -->|unknown address| F[fatal: dispatch-miss]
```

## Components and Interfaces

### Component 1: PE reader (`tools/animus/pe.py`)

Our own parser for the PE32 format: DOS and NT headers, optional header, data directories, sections, imports (by name and ordinal, with IAT addresses), exports, base relocations, the TLS directory and the version resource. It reads bytes and never modifies files.

### Component 2: Survey (`tools/animus/survey.py`)

Uses the PE reader. Reports architecture, sections with entropy, imports, the graphics API from the imported DLLs (and `LoadLibrary` strings for DLLs loaded at run time), and host coverage: the imports the host implements, read from the `IMPORT` entries of the Windows layer's import tables in `win32/*.c` (or from `win32/imports.json` when that file exists).

Verdict rules:

| Condition | Verdict |
|---|---|
| Not PE32 (64-bit or not x86) | STOP |
| A code section with entropy above 7.2, almost no imports in a large image, or an import of a protection DLL | STOP |
| Protection section names or signature strings over readable code | reported; the verdict comes from the other rules |
| DirectDraw, Direct3D 3-8, or no graphics | GO |
| Direct3D 9, OpenGL, Glide | HARD |

### Component 3: Analyser (`tools/animus/analyse.py`)

Decodes with Capstone (32-bit mode, detail on). Work list of entry points:

1. the image entry point and TLS callbacks,
2. exports,
3. every relocated 32-bit value that points into an executable section and decodes as code,
4. direct call targets found while decoding,
5. extra entries from the profile,
6. once descent settles, immediates in decoded code and every 4-byte value (at any byte offset) in the non-code sections that lands in code outside decoded instructions; a candidate is kept when its straight-line decode reaches a return or a jump without an instruction user-mode code does not use. Images without relocations name vtable slots, callbacks and window procedures this way only.

Each function is decoded block by block until every path ends in `ret`, an unconditional jump out of the function, or a tail call. A `jmp [table + reg*4]` preceded by a bounds check (`cmp reg, N` / `ja default`) is a jump table of N+1 entries; table entries become block starts. Bytes that fail to decode end the block with a recorded error.

Interface: `analyse_pe(pe, extra_entries) -> Analyser`, `write_image_json(path, out_path, extra_entries)`.

### Component 4: Translator (`tools/animus/x86/translate.py`)

One C function per guest function:

```c
void g_00401000(Cpu *c) {
L_00401000:
    PUSH32(c, c->ebp);
    c->ebp = c->esp;
    ...
    PUSH32(c, 0x0040100fu); g_00401234(c);          /* direct call to a known function */
    ...
    c->esp += 4u; return;                           /* ret */
}
```

- **State**: `Cpu` holds the eight 32-bit registers, the FS base, the flags, the x87 state and the host thread record. Guest memory is one arena; `R32(addr)`, `W32(addr, v)` and the 8- and 16-bit forms read and write it with a bounds check.
- **Flags**: each flag is a byte in `Cpu`, set by the arithmetic helpers in `runtime/cpu.h`; PF is computed on demand from `pf_src`, the low byte of the last result. `pushfd`/`lahf` assemble EFLAGS from the bytes and `popfd`/`sahf` split it back.
- **x87**: eight `double` registers, a top-of-stack index, the control, status and tag words. Precision is double, not 80-bit extended; this is a documented approximation.
- **Control flow**: blocks become labels and `goto`. Conditional jumps become `if (...) goto`. Jump tables become `switch`. A direct call to a known function is a C call; a call or jump through a register or memory goes through `call_indirect` or `jump_indirect`.
- **Returns**: `call` pushes the guest return address and calls the C function; `ret` pops it and returns from the C function.
- **Unsupported instructions** become `guest_trap(c, addr, "unsupported: <mnemonic> <operands>")`, counted in the build statistics.
- **Output**: functions are split into chunk files of about 20,000 lines each, plus `dispatch_table.c` mapping guest addresses to functions (sorted array, binary search).

Interface: `program_from_analysis(pe, analyser) -> Program`, `translate_program(program, functions, chunk_lines) -> (files, stats)`.

### Component 5: Runtime (`runtime/`)

| File | Role |
|---|---|
| `cpu.h`, `cpu.c` | `Cpu`, memory access, flag and x87 helpers used by generated code |
| `memory.c` | The guest address space: one arena, the guest heap, page-granular allocations (VirtualAlloc) and fixed areas |
| `loader.c` | Map sections from the image file, place a DLL at the base it was translated at and apply its relocations, bind imports to thunk addresses, run TLS callbacks |
| `dispatch.h`, `dispatch.c` | Guest address → function lookup; thunk addresses → host functions; `runtime_fatal` with registers and guest stack |
| `process.c` | Guest threads on host threads, the TIB with TLS slots and the exception chain head, host-to-guest calls (`guest_call`), handles, path mapping, the JSON-lines log, process exit |
| `win32.h` | What every Windows-layer file shares: `WINAPI_FN`, `ARG`, `RET`, `RET_CDECL`, `TABLE`, `IMPORT` |
| `com.h`, `com.c` | Host COM objects: vtables of thunks and host records |
| `display.h`, `display.c` | The screen surface, frame presentation and the shared input state |
| `audio.h` | The mixed output the host plays |
| `raster.h`, `raster.c` | The reference software rasterizer for Direct3D |

**Host functions** are declared with one macro under their Windows name and listed in their file's import table:

```c
WINAPI_FN(GetTickCount) { RET(0, clock_ms()); }    /* stdcall: RET(argument count, value) */

TABLE(kernel32_imports, IMPORT(K32, GetTickCount), ...)
```

`win32/registry.c` collects every table so the loader binds imports by name. An import with no host function is bound to a stub that stops with the DLL and the function name.

**Structured exceptions**: `RaiseException` builds an exception record and a context below the guest stack and offers them to each handler on the fs:[0] chain, called as guest code. `RtlUnwind` calls the frames above its target with the unwinding flag and pops them. A handler continuing inside a translated function stops as `seh-continue`.

### Component 6: Windows layer (`win32/`)

kernel32 (files, memory, threads, sync objects, time, environment, locale, modules, exceptions), user32 (windows, messages, input state, timers, the cursor, message boxes), gdi32 (device contexts, fonts, text into 8- and 16-bit surfaces, palettes, bitmaps, regions), and in `system.c` advapi32 (registry from the profile), winmm (timers, multimedia), ole32 (CoInitialize, CoCreateInstance for the DirectX classes), version, imm32 and shell32. File paths: the guest's drive and folder map onto the game folder, compared case-insensitively; writes go to a separate save folder layered over it.

### Component 7: DirectDraw (`win32/ddraw.c`)

Surfaces are byte buffers in guest memory, so `Lock` returns a guest pointer. Supports 8- and 16-bit formats, palettes, colour-keyed blits, flips, clippers and `GetDC` for GDI drawing. One vtable per interface family covers versions 1, 2, 4 and 7. Each frame the presenter converts the primary surface to RGBA (through the palette for 8-bit) and hands it to the host display.

### Component 8: Direct3D 8 (`win32/d3d8.c`, `win32/d3d_shader.c`, `runtime/raster.c`)

The device keeps the Direct3D state and turns draw calls into transformed, clipped triangles. The reference software rasterizer draws them into the back buffer: depth test, texturing with filtering and wrap/clamp, two texture stages, alpha test and blending, culling and near clipping. It runs the same everywhere, so headless runs and screenshots match the browser. Vertex formats (FVF) are read per vertex. Fixed-function stages run in the rasterizer. Vertex and pixel shaders at version 1.x run in an interpreter over their bytecode, per vertex and per pixel. Textures include DXT1/3/5, decompressed on load. Unimplemented render states and caps are logged by name.

In the browser, a WebGPU backend replays the same triangles on the GPU (task 12.7): vertices are transformed and clipped as before, then rasterized, shaded, blended and depth- and stencil-tested by WebGPU. The reference rasterizer stays the path for native and headless builds and the reference the GPU output is compared against.

### Component 9: Sound and input (`win32/dsound.c`, `win32/dinput.c`, `host/web/audio-worklet.js`)

DirectSound buffers live in guest memory; a mixer thread mixes playing buffers into a ring of 44.1 kHz stereo float samples. The browser plays the ring through an AudioWorklet reading shared memory; the headless host can write it to a WAV file. DirectInput devices (keyboard, mouse) and window messages read one host input state that the page or the input script fills.

### Component 10: Hosts (`host/`)

- **Shared start** (`host/main.c`): options (`--game`, `--exe`, `--save`, `--guest-root`, `--log`), loading the image and calling the entry point.
- **Browser** (`host/web.c`, `host/web/`): `index.html`, `page.js` and `audio-worklet.js`. The player picks their game folder; it is copied into OPFS once. The WebAssembly module runs with `PROXY_TO_PTHREAD` on a worker and mounts the OPFS folder. The canvas shows each presented frame. `animus serve` serves the build with the cross-origin isolation headers.
- **Headless** (`host/headless.c`): native or under Node. Options given as `--host key=value`: `frames`, `seconds`, `shots`, `shots_dir`, `input` (script file), `audio` (WAV file), `registry`. Presented frames are saved as PPM images.

### Component 11: Build (`tools/animus/build.py`)

`animus build <id> --target native|node|web` analyses and translates when their inputs changed, then compiles the engine and the translation in parallel and links one output in `work/<id>/build/`. Native builds use the bundled clang (`python -m ziglang cc`); Node and browser builds use Emscripten with threads.

The game's own DLLs are translated with the executable: every DLL next to it that it imports or names, that the host does not stand in for, that has code and that is not protected, followed recursively. Each gets a base before translation: its preferred base when that range is free, otherwise the first free 64 KB-aligned range from `0x10000000`. It is translated as if loaded there, and `dispatch_table.c` lists those bases (`g_guest_image_bases`) so the loader maps each DLL at the same address, applies its relocations, and runs its entry point with `DLL_PROCESS_ATTACH`.

## Data Models

### `image.json`

```json
{
  "image_base": 4194304, "entry": 4198400,
  "sections": [{"name": ".text", "rva": 4096, "size": 65536, "executable": true, "writable": false}],
  "imports": [{"dll": "kernel32.dll", "name": "GetTickCount", "ordinal": null, "iat_va": 4268032}],
  "functions": [{"start": 4198400, "end": 4198460, "incomplete": false, "callees": [], "tail_calls": [],
                 "jump_tables": [{"at": 0, "base": 0, "count": 0, "targets": []}],
                 "blocks": [{"start": 4198400, "end": 4198420, "terminator": "call", "successors": [4198420],
                             "instructions": [{"address": 4198400, "size": 1, "mnemonic": "push", "op_str": "ebp", "bytes": "55"}]}]}],
  "pointer_entries": [],
  "errors": [{"address": 0, "reason": "cannot decode"}]
}
```

The translator never re-reads the executable for code; it reads data sections from the executable at build time to embed them.

### Guest address space

| Range | Use |
|---|---|
| below `0x20000000` | images at their preferred bases |
| `0x20000000`-`0x40000000` | guest heap |
| up to `0x58000000` | VirtualAlloc |
| up to `0x5c000000` | thread stacks |
| up to `0x60000000` | TIBs and other fixed areas |
| `0xfff00000` and up | thunk addresses for host functions |

### Profile (`profiles/<id>/profile.toml`)

```toml
[game]
id = "example"
name = "Example Game"
exe = "game.exe"
sha256 = "<hash of the supported executable>"

[guest]
root = 'C:\Game'          # where the game thinks it is installed
cd_label = ""             # volume label if the game checks its disc

[registry]
'HKLM\Software\Vendor\Game\InstallPath' = 'sz:C:\Game'

[analysis]
extra_entries = []
```

### Log events

One JSON object per line: `{"event": "<kind>", "data": {...}}`. A fatal stop is written to stderr as `{"event": "fatal", "kind": ..., "addr": ..., "detail": ..., "eax": ..., ..., "stack": [...]}`.

## Correctness Properties

### Property 1: Translated instructions match x86

For every supported instruction and operand form, running the translation from a given register, flag and memory state gives the same registers, the same architecturally defined flags and the same memory as the reference x86 engine.

**Validates: Requirements 3.2, 3.3, 3.8**

### Property 2: Translation is deterministic

The same `image.json` always produces the same C files, byte for byte.

**Validates: Requirements 3.7**

### Property 3: Dispatch never guesses

An indirect call or jump to an address that is neither a translated function nor a thunk stops with `dispatch-miss`, the target and the caller; it never continues at another address.

**Validates: Requirements 3.4, 3.5**

### Property 4: Every stop can be diagnosed

Every fatal stop (unimplemented import or method, unsupported instruction, dispatch miss, memory fault, unhandled exception) writes one JSON event with its kind, the address, the registers and the guest return addresses on the stack.

**Validates: Requirements 3.6, 4.3, 4.6, 10.4**

### Property 5: Guest file access stays in the game and save folders

Every guest path resolves to a file under the game folder or the save folder, compared case-insensitively; writes go only to the save folder.

**Validates: Requirements 5.2**

### Property 6: No game content leaves the user's machine

Builds, the browser page, the repository and the learned-fix log contain no game files and no code generated from a game.

**Validates: Requirements 9.4, 11.1, 11.3**

## Error Handling

- A STOP verdict ends the survey with the reasons; `animus init` refuses an executable the survey marks as protected.
- Bytes the analyser cannot decode end the block, are recorded in `errors`, and the rest of the image is analysed.
- An unsupported instruction becomes a run-time trap at its address; the build reports the count per mnemonic.
- An import with no host function is bound to a stub that stops with `unimplemented-import`; a COM method not written stops with `unimplemented-method`, the interface and the slot.
- A guest memory access outside the arena stops with a fault and the address.
- A raised exception no handler takes stops with `raise-exception` and the code; a handler continuing inside a translated function stops with `seh-continue` and the target.
- A Direct3D render state or cap the layer does not implement is logged by name and the draw continues.

## Testing Strategy

- **Unit tests** (pytest) for the PE reader, survey, analyser and translator, on PE files built for the tests from assembly (`tests/pebuild.py`).
- **Instruction tests**: small instruction sequences are translated and run, and their registers, flags and memory are compared with reference results from the Unicorn x86 engine (a test-only dependency). They check Property 1.
- **C tests** for the runtime and Windows layer (`tests/c/win32_tests.c`), calling host functions the way guest code does.
- **Test programs** (`tests/programs.py`): small Win32 programs built for the tests exercise the loader, imports, GDI, DirectDraw, Direct3D 8 and structured exceptions end to end through the native build.
- **WebAssembly tests**: the same programs run under Node, and in headless Chromium for the browser build.
- **Game runs**: headless runs with scripted input and screenshots, driven by the porting agent.

## Dependencies

| Dependency | Use | Kind |
|---|---|---|
| Linux (x86-64) | development, build and test platform | build |
| Python 3.10+ | tools | build |
| Capstone | x86 decoding in the analyser | build |
| ziglang (bundled clang) | native builds | build |
| Emscripten | C to WebAssembly | build |
| Node.js, playwright-core | headless WebAssembly and browser checks | test |
| pytest, Unicorn, Keystone | tests | test |
