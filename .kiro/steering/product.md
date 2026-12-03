---
inclusion: always
---

# Product

## What Animus is

Animus ports 32-bit Windows games to the browser. It translates a game's x86 machine code to C ahead of time, compiles the C to WebAssembly, and runs it on its own implementation of the Windows and DirectX functions the game calls. No emulator runs while the game plays.

| Stage | Input | Output |
|---|---|---|
| `survey` | a game folder | the executable, its DLLs and imports, the DirectX version, protection and packing |
| `analyse` | the executable | `image.json`: functions, basic blocks, jump tables |
| `translate` | `image.json` | C, one function per guest function, and the dispatch table |
| `build` | the C, the runtime and the Windows layer | a native binary, a Node build or a browser build |
| `run` | a build, the game folder and a goal | a JSON-lines log, screenshots and a diagnosis |

## The porting agent

Animus ships with a porting agent, packaged in `power/`. Given a game folder, the agent runs one loop until the game plays: run a goal, read the diagnosis, add what is missing to the engine, check that nothing that worked before broke, record the fix in the learned-fix log, commit. The engine grows with each game, and because every fix is general, the next game starts further ahead.

## Who it is for

- People who own an old Windows game and want to play it in a browser.
- Game preservation: games whose original platform no longer runs them.
- Developers who want to see how a game uses Windows and DirectX.

## Scope

- 32-bit x86 PE executables written for Windows 95 to XP.
- GDI, DirectDraw, Direct3D 8 and earlier, DirectSound and DirectInput.
- Executables whose code is readable as supplied. The survey reports protection; Animus never removes or bypasses it.

## Principles

- **The engine is general.** Nothing under `runtime/`, `win32/`, `host/` or `tools/` names a specific game. Facts about one game live in its profile, `profiles/<id>/`.
- **The game files belong to the user.** They are never committed, published or bundled. A browser build reads the game from the player's own copy, served from their machine by `animus serve`.
- **Every engine change has a test that runs without a game.**
- **Documented behaviour first.** Host functions follow documented Windows behaviour. Where a game needs less, the smallest correct behaviour is built and the gap is written down.
- **Every stop can be diagnosed.** A fatal stop is one JSON event with the reason, the address and the guest registers and stack.
- **Easy to start.** One install, `animus setup` for toolchains, then `animus init` on a game folder.
