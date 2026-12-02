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

Uses the PE reader. Reports architecture, sections with entropy, imports, the graphics API from the imported DLLs (and `LoadLibrary` strings for DLLs loaded at run time), and host coverage: the imports the host implements, read from the import registry `win32/imports.json`.

Verdict rules:

| Condition | Verdict |
|---|---|
| Not PE32 (64-bit or not x86) | STOP |
| Known protection section or import, or a code section with entropy above 7.2 | STOP |
| DirectDraw, Direct3D 3-8, or no graphics | GO |
| Direct3D 9, OpenGL, Glide | HARD |

### Component 3: Analyser (`tools/animus/analyse.py`)

Decodes with Capstone (32-bit mode, detail on). Work list of entry points:

1. the image entry point and TLS callbacks,
2. exports,
3. every relocated 32-bit value that points into an executable section and decodes as code,
4. direct call targets found while decoding,
5. extra entries from the profile.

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
    CALL(c, 0x00401234, g_00401234, 0x0040100f);   /* push return address, call */
    ...
    RET(c, 0);                                     /* pop, check, return */
}
```

- **State**: `Cpu` holds the eight 32-bit registers, segment bases for FS, the flag state, the x87 state and a pointer to the guest memory base.
- **Memory**: `R32(c, addr)`, `W32(c, addr, v)` and the 8- and 16-bit forms read and write guest memory at `mem_base + addr`. A debug build checks bounds.
- **Flags**: lazy. Each flag-setting instruction stores its operation kind, operands and result; `CF(c)`, `ZF(c)`, `SF(c)`, `OF(c)`, `PF(c)`, `AF(c)` compute on demand. Instructions that read all flags (`pushf`, `lahf`, `adc` chains) materialise them.
- **x87**: eight `double` registers, a top-of-stack index, the control, status and tag words. Precision is double, not 80-bit extended; this is a documented approximation.
- **Control flow**: blocks become labels and `goto`. Conditional jumps become `if (...) goto`. Jump tables become `switch`. A direct call to a known function is a C call; a call through a register or memory goes through `dispatch(c, target)`.
- **Returns**: `CALL` pushes the guest return address and calls the function. `RET` pops the address. If the popped address is not the one the caller pushed, the runtime continues through dispatch at the popped address (handles code that rewrites its return address).
- **Unsupported instructions** become `trap_unsupported(c, addr, "mnemonic")`.
- **Output**: functions are split into chunk files of about 20,000 lines each, plus `dispatch_table.c` mapping guest addresses to functions (sorted array, binary search).

### Component 5: Runtime (`runtime/`)

| File | Role |
|---|---|
| `cpu.h` | `Cpu`, memory macros, flag and x87 helpers used by generated code |
| `memory.c` | One guest arena (size from the profile, default 1 GB) and a page map |
| `loader.c` | Map sections from the embedded image, apply relocations, build the IAT with thunk addresses, run TLS callbacks |
| `dispatch.c` | Guest address → function lookup; thunk addresses → host functions; miss reporting |
| `heap.c` | Guest heap (HeapAlloc, GlobalAlloc, LocalAlloc, VirtualAlloc) on the arena |
| `thread.c` | Guest threads on host threads, TEB/TIB with TLS slots and the SEH chain head |
| `seh.c` | Exception frame chain walk for RaiseException and faults the guest handles |
| `callback.c` | Host-to-guest calls (window procedures, enumeration callbacks) |
| `log.c` | Structured JSON-lines log: import first calls, stubs hit, misses, traps, crashes |

**Host functions** are declared with one macro that also feeds the import registry:

```c
WINAPI(kernel32, GetTickCount, 0) {      /* DLL, name, argument bytes */
    return clock_ms();
}
```

A generator collects these into `win32/imports.json` (used by the survey) and the thunk table (used by the loader).

### Component 6: Windows layer (`win32/`)

kernel32 (files, memory, threads, sync objects, time, environment, locale, modules), user32 (windows, messages, input state, timers, dialogs as needed), gdi32 (device contexts, fonts, text into 8- and 16-bit surfaces, palettes, bitmaps), advapi32 (registry from the profile), winmm (timers, wave out, MCI stubs), ole32 (CoInitialize, CoCreateInstance for the DirectX classes). File paths: the guest's drive and folder map onto the game folder, compared case-insensitively; writes go to a separate save folder layered over it.

### Component 7: DirectDraw (`win32/ddraw/`)

Surfaces are byte buffers in guest memory (so `Lock` returns a guest pointer). Supports 8- and 16-bit formats, palettes, colour-keyed blits, flips, clippers and `GetDC` for GDI drawing. Each frame the presenter converts the primary surface to RGBA (through the palette for 8-bit) and hands it to the host display.

### Component 8: Direct3D 8 (`win32/d3d8/`)

The device records state and draw calls into a command stream. The browser backend replays the stream with WebGPU (Emscripten's `emdawnwebgpu` port). Vertex formats (FVF) become vertex layouts; fixed-function stages and shaders become WGSL generated from the current state, cached by a state key. Vertex and pixel shaders at version 1.x are translated from their bytecode to WGSL. Textures, including DXT1/3/5, upload as WebGPU textures (compressed formats where the device supports them, decompressed otherwise). Unimplemented render states and caps are logged by name.

### Component 9: Sound and input (`win32/dsound.c`, `win32/dinput.c`, `host/audio.c`)

DirectSound buffers live in guest memory; a mixer thread mixes playing buffers into a ring of 44.1 kHz stereo float samples. The browser plays the ring through an AudioWorklet reading a SharedArrayBuffer; the headless host can write it to a WAV file. DirectInput devices and window messages read one host input state that the page or the input script fills.

### Component 10: Hosts (`host/`)

- **Browser** (`host/web/`): `index.html` and `animus.js`. The player picks their game folder; it is copied into OPFS once. The wasm module runs with `-sPROXY_TO_PTHREAD` on a worker, WasmFS mounts the OPFS folder read-only and a save folder read-write. The canvas shows each presented frame. `serve.py` serves the build with COOP/COEP headers.
- **Headless** (`host/node/`): the same wasm with NODERAWFS, so it reads the game folder from disk. Options: `--frames N`, `--input script`, `--shots 100,500`, `--log file`. DirectDraw frames are saved as PNG. Direct3D 8 frames are checked in the browser through an automated Chromium-based browser session, because Node has no WebGPU.

### Component 11: Build (`tools/animus/build.py`)

`animus build <profile>` runs analyse and translate when their inputs changed, then compiles the engine and the translation with emcc in parallel, and links two outputs: `work/<id>/web/` (browser) and `work/<id>/node/` (headless). Engine objects are shared between games. A native debug build with clang is optional when a native compiler exists.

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
  "errors": [{"address": 0, "reason": "cannot decode"}]
}
```

The translator never re-reads the executable for code; it reads data sections from the executable at build time to embed them.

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
arena_mb = 1024

[registry]
'HKLM\Software\Vendor\Game\InstallPath' = 'C:\Game'

[analysis]
extra_entries = []

[patches]                 # address = reason; applied to the translation, never to the file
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
- A raised exception stops with `raise-exception` and the code.
- A Direct3D render state or cap the layer does not implement is logged by name and the draw continues.

## Testing Strategy

- **Unit tests** (pytest) for the PE reader, survey, analyser and translator, on PE files built for the tests from assembly (`tests/pebuild.py`).
- **Instruction tests**: small instruction sequences are translated and run, and their registers, flags and memory are compared with reference results from the Unicorn x86 engine (a test-only dependency). They check Property 1.
- **C unit tests** for the runtime and Windows layer, built with emcc and run under Node.
- **Test programs**: small Win32 programs built for these tests exercise the loader, imports, DirectDraw and Direct3D 8 end to end.
- **Game runs**: headless runs with scripted input and screenshots, driven by the porting agent.

## Dependencies

| Dependency | Use | Kind |
|---|---|---|
| Linux (x86-64) | development, build and test platform | build |
| Python 3.10+ | tools | build |
| Capstone | x86 decoding in the analyser | build |
| Emscripten | C to WebAssembly | build |
| Node.js | headless host, tests | build/test |
| pytest, Unicorn, Keystone | tests | test |
