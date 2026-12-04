# Animus

Animus ports 32-bit Windows games to the browser. It translates a game's x86 machine code to C ahead of time, compiles the C to WebAssembly, and runs it on its own implementation of the Windows and DirectX functions the game calls. No emulator runs while the game plays.

Animus ships with a porting agent, packaged as a Kiro Power in [`power/`](power/). Point the agent at a game you own and it runs one loop until the game plays: run a goal, read the diagnosis, add what is missing to the engine as a general fix with a test, check that nothing broke, record the fix, commit. Each game leaves the engine more capable for the next one.

| | |
|---|---|
| ![Age of Empires II: The Conquerors, translated by Animus, in a game session in the browser](docs/images/strategy-game-in-browser.png) | ![Rugby 08, translated by Animus, in a match in the browser](docs/images/sports-game-in-browser.png) |
| Age of Empires II: The Conquerors (DirectDraw) in a game session in the browser. | Rugby 08 (Direct3D 8 with pixel shaders) in a match in the browser, drawn with WebGPU. |

Animus has ported these two games: both run in the browser from the player's own installed copy. Animus never ships or uploads game files.

## Who it's for

- **Anyone who still loves the games they grew up with.** Today's computers are more than powerful enough for games from Windows 95 to XP. What stops them is the software they depend on: libraries, drivers and DirectX versions that are missing or no longer supported. Animus supplies them, and the game plays in a browser tab from the player's own copy.
- **Game preservation.** A game translated once keeps running wherever a browser runs, after the systems it was written for are gone.
- **Developers curious how a game works.** Every stop is diagnosed down to the instruction, the Windows call and the guest stack.

## How it works

```mermaid
flowchart LR
    A[Game folder] --> S[survey]
    S -->|GO| I[init: profile + goals]
    I --> AN[analyse]
    AN -->|image.json| T[translate]
    T -->|C, one function per guest function| B[build]
    R[runtime/ + win32/ + host/] --> B
    B -->|native| N[headless run + diagnosis]
    B -->|web| W[WebAssembly + page]
    W --> SV[animus serve]
    SV --> BR[Browser tab: canvas, WebGPU, audio worklet]
```

| Stage | Input | Output |
|---|---|---|
| `survey` | a game folder | the executable, its DLLs and imports, the DirectX version, protection and packing, and a verdict: GO, HARD or STOP |
| `analyse` | the executable | `image.json`: functions, basic blocks, jump tables |
| `translate` | `image.json` | C, one function per guest function, and the dispatch table |
| `build` | the C, the runtime and the Windows layer | a native binary, a Node build or a browser build |
| `run` | a build, the game folder and a goal | a JSON-lines log, screenshots and a diagnosis |

### The translator (`tools/animus/`)

- `pe.py` reads the PE file: sections, imports, relocations, resources.
- `analyse.py` finds functions by following calls and jumps from the entry point, exports and tables of code pointers. It decodes jump tables, follows calls hidden in obfuscated code (`push`/`ret` and `push`/`jmp` shapes) and rejects candidates that land inside an already decoded instruction.
- `x86/translate.py` turns each guest function into a C function over a guest CPU state. Integer, x87, MMX and string instructions are covered. Indirect calls and jumps go through a dispatch table. An address the table misses stops the run with a diagnosis, and `animus seed` adds it to the next build.

### The runtime (`runtime/`)

- `cpu`: guest registers, flags and x87 state, shared by translated code and host functions.
- `memory`, `loader`: the guest address space, section mapping and relocation.
- `dispatch`: guest address to translated function, plus thunks for imported functions.
- `process`: threads, TLS, events and structured exception dispatch over the guest frame chain.
- `display`, `raster`, `gpu`: frame presentation, a software reference rasterizer and a recorder that streams Direct3D work as GPU commands.
- `override`, `inflate`: files the profile replaces or supplies, and a DEFLATE decoder for compressed resources.

### The Windows layer (`win32/`)

Each DLL the game imports is a C file: `kernel32`, `user32`, `gdi32`, `registry`, `ddraw`, `d3d8` (with vertex and pixel shaders, translated to WGSL for WebGPU), `dsound`, `dinput`, `system` (advapi32, winmm, ole32, version, imm32, shell32) and `offline` (networking, video playback and printing answer "not available", so a game takes its own fallback path). Host functions follow documented Windows behaviour. Where a game needs less, the smallest correct behaviour is built and the gap is written down.

### The host (`host/`)

- `headless.c`: the native host the agent uses. It runs a goal for a set time, feeds an input script, writes screenshots and logs every stop as one JSON event with the reason, the address and the guest registers and stack.
- `web.c` and `web/`: the browser host. The page is one full-window canvas that starts the game straight away. Direct3D draws on the GPU through WebGPU (`gpu.js`) when the browser has a device, and in software otherwise. Sound plays through an audio worklet.
- `animus serve` serves the build with the headers WebAssembly threads need, and serves the player's game folder at `/game-files/` to `127.0.0.1` only. Paths outside the game folder return 404.

## The porting loop

```mermaid
flowchart TD
    G[Next goal: entry, window, first-frame, menu, session] --> RUN[animus run id --goal g]
    RUN --> D{Diagnosis}
    D -->|goal-reached| CH[animus check id: engine tests + every earlier goal]
    D -->|missing import| SC[animus scaffold dll!Name]
    D -->|dispatch miss| SE[animus seed id]
    D -->|unsupported instruction, crash, hang, wrong frame| LK[animus lookup symptom]
    SC --> FX[General fix in the engine + a test without a game]
    SE --> RUN
    LK --> FX
    FX --> RUN
    CH -->|pass| LE[animus learn --symptom --change --test]
    LE --> CM[Commit]
    CM --> G
    CH -->|regression| FX
```

1. `animus survey <folder>` reads the verdict. GO continues. HARD means the engine needs a new graphics layer first. STOP explains why and stops, for example on copy protection, which Animus never removes or bypasses.
2. `animus init <folder> --id <id>` creates `profiles/<id>/` with the executable's hash and the default goals `entry`, `window` and `first-frame`.
3. `animus run <id> --goal <goal>` builds, runs the goal headless and prints a diagnosis.
4. The agent fixes what the diagnosis names. It runs `animus lookup <symptom>` first, which searches the learned-fix log (`knowledge/fixes.jsonl`) for the same problem solved before.
5. The agent reruns the goal and compares: a step forward, the same, or a regression.
6. When a goal is reached, `animus check <id>` reruns the engine tests and every goal the game passed before. The fix is recorded with `animus learn` and committed.
7. The agent adds the next goal with an input script and repeats. When the game plays headless, `animus build <id> --target web` makes the browser build and `animus serve <id>` hands it over.

The engine stays general: game facts live in profiles. Nothing under `runtime/`, `win32/`, `host/` or `tools/` names a game. Every engine change comes with a test that runs without a game, so a fix made for one game is kept and checked for every game after it. The learned-fix log holds 29 entries.

## Setup

Requirements: Python 3.10 or later, Git and Node.js.

```sh
git clone <this repository>
cd <the cloned folder>
python -m venv .venv
.venv/bin/pip install -e .[test]        # Windows: .venv\Scripts\pip install -e .[test]
.venv/bin/animus setup                  # Emscripten, the native compiler, Node helpers, into third_party/
```

Port a game you own:

```sh
animus survey "/path/to/your/game"
animus init "/path/to/your/game" --id mygame
animus run mygame --goal first-frame
animus status mygame
animus build mygame --target web
animus serve mygame                     # open http://127.0.0.1:8080
```

Or let the agent do it: install the Power from `power/` and ask it to port the game in your folder.

The test suite needs no game:

```sh
.venv/bin/python -m pytest -q
```

## Commands

| Command | What it does |
|---|---|
| `survey <path>` | Checks whether an executable can be ported. `--json` for the report as JSON. |
| `init <folder> --id <id>` | Creates a profile for a game folder on this machine. |
| `analyse <exe>` | Finds functions and writes `image.json`. |
| `translate <exe>` | Translates the functions to C. |
| `build <id> --target native\|node\|web` | Analyses, translates and compiles a profile's game. |
| `run <id> --goal <goal>` | Runs a goal headless and diagnoses the result. |
| `diagnose <id> [--run N]` | Diagnoses a run, the last one by default. |
| `scaffold dll!Name` | Adds a host stub for a missing import. |
| `seed <id> [addr...]` | Adds addresses for the next build to translate, by default the last run's dispatch miss. |
| `learn --symptom --change --test` | Records a fix in the learned-fix log. |
| `lookup <query>` | Searches the learned-fix log, then local knowledge sources. |
| `check [id]` | Reruns the engine tests and every goal a game has passed. |
| `status <id>` | Goals passed, the next goal and the last run. |
| `setup` | Installs the toolchains into `third_party/`. |
| `serve <id>` | Serves a profile's browser build. |

## Testing

- **Differential instruction tests** (`tests/difftest.py`, `test_instructions.py`, `test_mmx.py`). Each case is a short assembly sequence. It is translated to C, compiled and run from a given register and flag state. The same bytes run in the Unicorn x86 engine from the same state. Registers, flags and a window of memory must match.
- **Property-based tests** (`tests/test_properties.py`, Hypothesis). One test per correctness property in the engine design, with generated inputs; a failing input is shrunk to the smallest one that still fails.
  - Property 1: 1,200 random instruction sequences per run (arithmetic, logic, inc/dec/neg/not, shifts and rotates, 8, 16 and 32 bits) from random register and flag states must match Unicorn.
  - Property 2: random functions with branches and loops must translate to the same C every time.
  - Property 5: random guest paths, with drive letters, `..`, `.`, mixed case and mixed separators, must map under the game or save folder, and writes only under the save folder.
- **GPU parity** (`tests/c/gpu_parity.c`, `test_gpu_browser.py`). Nine Direct3D 8 scenes are drawn by the software reference rasterizer and by the WebGPU backend in headless Chromium. All nine give the same pixels.
- **End-to-end programs** (`tests/programs.py`, `test_end_to_end.py`, `test_win32_layer.py`). Small Win32 programs, assembled for the tests, run through the whole pipeline: survey, analyse, translate, build, run.
- **Analyser and loader tests** for function discovery, jump tables, obfuscated call shapes, PE parsing and the survey.
- **Browser tests** for the page, the server and the WebAssembly build.

## Built with Kiro

Animus was built with Kiro CLI, spec first. Everything Kiro used is in [`.kiro/`](.kiro/).

### Specs

Two specs, each with requirements, a design and a task list:

- `.kiro/specs/engine`: the translator, runtime, Windows layer, hosts, browser build and WebGPU renderer, and property-based tests for the correctness properties. 82 tasks, all complete.
- `.kiro/specs/agent`: the CLI, the diagnosis, the learned-fix log, goals, the Power and the porting loop. 24 tasks, all complete.

Each task names the requirements it meets. A task is ticked in the commit that implements it, so the history shows when each part of the spec landed. A finding during the build that needed a spec change went back into the spec before the build continued.

### Steering

Eleven steering files in `.kiro/steering/`:

| File | What it sets |
|---|---|
| `product.md` | What Animus is, who it is for, its scope and principles. Always included. |
| `orchestration.md` | How the build runs: an orchestrator splits tasks into batches and briefs sub-agents. Always included. |
| `tech.md`, `structure.md` | The stack and where code lives. Always included. |
| `security.md`, `working-rules.md` | Game files, protection, local paths, secrets and how changes are made. Always included. |
| `translator.md`, `windows-layer.md` | Rules for translating instructions and writing host functions. Included when the translator or the runtime, Windows layer and hosts are in play. |
| `testing.md` | Test types and how much testing each change needs. Included for test files. |
| `profiles.md` | What goes in a profile and what never goes in the engine. Included for profiles and the agent code. |
| `writing.md` | Documents, comments, commit messages and the learned-fix log. Included for Markdown, the Power and the log. |

### Sub-agents and the orchestrator

The build ran as an orchestrator with sub-agents (`orchestration.md`). The orchestrator reads the spec, splits a top-level task into batches and writes each sub-agent a short brief: the files to touch and not to touch, the signatures, the behaviour with edge cases, the requirement numbers and the tests to write. Sub-agents build from the brief only and report in five lines. Batches on different files run in parallel. Each sub-agent works with a small context, so a task finishes faster and uses fewer credits than one agent reading the whole spec.

### Custom agents

In `.kiro/agents/`:

- `porter`: ports one game by following the Power's instructions and the porting loop.
- `reviewer`: read-only. Checks a finished part or a port fix against the specs and steering, with file and line references.
- `game-neutrality-checker`: read-only. Checks that the engine, its documents, the learned-fix log and the history name no game and carry no machine details.

### Hooks

In `.kiro/hooks/`:

- `guard-shell`: before any tool call, blocks shell commands that install outside `.venv`, force-push, hard-reset, delete recursively, print `.env` or stage `work/`, `third_party/`, game files or builds.
- `tests-after-task`: when a spec task is marked complete, runs the full suite and adds the summary to the context.
- `translator-tests`: when the translator, analyser or CPU helpers are saved, runs the instruction and analyser tests.
- `engine-tests`: when a C file in `runtime/`, `win32/` or `host/` is saved, runs the Windows-layer tests and the end-to-end programs.
- `profile-change`: when a profile, goal or input script is saved, reruns the goal and reports progress, no change or a regression.

### Skills

In `.kiro/skills/`: `add-an-instruction`, `add-a-host-function` and `browser-build`. Each is a step-by-step procedure with the files to change and the test to add.

### The Power

`power/` packages the porting agent as a Kiro Power: `plugin.json`, the loop in `dev.kiro/INSTRUCTIONS.md`, and steering for diagnoses, the engine, goals and the browser hand-over.

## Limits

- 32-bit x86 executables for Windows 95 to XP. No 64-bit code.
- GDI, DirectDraw, Direct3D 8 and earlier, DirectSound and DirectInput. Direct3D 9 and later are not implemented.
- No network play. Networking reports no providers.
- A protected or packed executable stops at the survey.
- A new game usually needs engine additions. The agent makes them; the engine does not run every game out of the box.
- The browser build runs on the player's machine, from their own game folder. Games cannot be hosted.

## Bring your own copy

Animus contains no game code or data. Profiles, translations and builds stay on the machine that made them and are ignored by Git. Use only games you own.

## Licence

[MIT](LICENSE)
