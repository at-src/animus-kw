---
inclusion: always
---

# Structure

Planned layout. Keep this file in step with the real tree.

```
animus/
├── tools/animus/            # the Python package behind the `animus` command
│   ├── cli.py               # entry point and subcommands
│   ├── pe.py                # PE reader: headers, sections, imports, exports, relocations, TLS, version
│   ├── survey.py            # `survey`: can this executable be ported (imports, graphics API, protection)
│   ├── analyse.py           # `analyse`: functions, blocks, jump tables, code pointers → image.json
│   ├── x86/translate.py     # `translate`: one C function per guest function, and the dispatch table
│   ├── build.py             # `build`: analyse, translate, compile for native, node or web
│   ├── profile.py           # game profiles and goals (profiles/<id>/), machine-local paths (work/<id>/local.json)
│   ├── agent.py             # `run`, `diagnose`, `check`, `status`: the porting loop's commands
│   ├── scaffold.py          # `scaffold`: a host stub, its registration and a test slot for a missing import
│   ├── knowledge.py         # `learn`, `lookup`: the learned-fix log and local knowledge sources
│   ├── setup.py             # `setup`: Emscripten and Node helpers into third_party/
│   ├── web.py               # `serve`: stage and serve a browser build
│   ├── browser_check.mjs    # headless Chromium check of a browser build
│   └── package.json         # Node helper dependencies
├── runtime/                 # what translated code runs on
│   ├── cpu.h, cpu.c         # Cpu state, guest memory access, flag arithmetic, x87 helpers
│   ├── dispatch.h, dispatch.c # guest address → function, thunks → host functions, fatal reporting
│   ├── memory.c             # the guest address space: arena, heap, page allocations, fixed areas
│   ├── loader.c             # PE images into guest memory, imports bound to host functions
│   ├── process.c            # threads, the TIB, host-to-guest calls, handles, paths, logging, exit
│   ├── win32.h              # what every Windows-layer file shares (WINAPI_FN, ARG, RET, TABLE)
│   ├── com.h, com.c         # host COM objects: vtables of thunks
│   ├── display.h, display.c # the screen surface, frame presentation, shared input state
│   ├── audio.h              # the mixed output the host plays
│   └── raster.h, raster.c   # reference software rasterizer for Direct3D
├── win32/                   # the Windows and DirectX layer, one file per DLL or API family
│   ├── kernel32.c, user32.c, gdi32.c, system.c
│   ├── ddraw.c, dsound.c, dinput.c, d3d8.c, d3d_shader.h, d3d_shader.c
│   ├── font5x7.h            # the GDI fallback font
│   └── registry.c           # every import table and COM class, registered by name
├── host/                    # process start and the hosts
│   ├── main.c               # shared start: options, loading, the entry point
│   ├── headless.c           # no window: frames, screenshots, input scripts (tests and agent runs)
│   ├── web.c                # browser host: worker, canvas frames, input, audio
│   └── web/                 # index.html, page.js, audio-worklet.js
├── knowledge/fixes.jsonl    # the learned-fix log, one general fix per line
├── profiles/<id>/           # one game's profile.toml and goals/*.toml (game facts only)
├── power/                   # the porting agent, packaged: plugin.json, dev.kiro/INSTRUCTIONS.md, dev.kiro/steering/
├── tests/
│   ├── pebuild.py           # builds small PE files from assembly for tests
│   ├── programs.py          # test programs that exercise the engine end to end
│   ├── difftest.py          # runs instruction cases through the translation and a reference x86 engine
│   ├── test_*.py            # one file per area
│   └── c/win32_tests.c      # C tests of the Windows layer
├── work/                    # gitignored: game builds, runs, machine-local settings, scratch/
├── third_party/             # gitignored: downloaded toolchains
├── .kiro/
│   ├── steering/            # standing rules
│   ├── specs/               # engine and agent specs
│   ├── agents/              # reviewer, game-neutrality-checker, porter
│   ├── skills/              # add-a-host-function, add-an-instruction, browser-build
│   └── hooks/               # hook definitions; scripts/ holds their helpers
├── pyproject.toml
└── LICENSE
```

## Conventions

- **Generated code never goes in the tree.** Translations and builds live in `work/<id>/build/`.
- **One Windows DLL or API family per file** in `win32/`. Each file ends with its `TABLE(...)` of imports, and the table is listed in `win32/registry.c`.
- **Host functions** are `WINAPI_FN(Name)`, read arguments with `ARG(i)` and return with `RET(n, value)` (stdcall) or `RET_CDECL(value)`.
- **Game facts live in profiles.** Registry values, extra entry points, goals and input scripts for one game go in `profiles/<id>/`, never in engine code.
- **Tests** are one `tests/test_<area>.py` per area. Programs a test runs are assembled in the test, never checked in as binaries.
- **Names:** Python modules and functions in `snake_case`, C functions in `snake_case`, host functions under their Windows name, CLI subcommands as single lowercase words.
