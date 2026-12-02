# Design Document: agent

## Overview

The porting agent drives the engine from a game folder to a playable browser build. It runs one loop: run a goal headless, read the diagnosis, make the smallest general fix in the engine (or a profile entry the game needs), check that nothing that worked before broke, record the fix, commit, and run again. Goals go from the entry point running to the browser build playing.

The agent works through the `animus` command line, which prints JSON for every command it reads. It is shipped as a Kiro Power in `power/`: a manifest, the workflow and rules, and steering for diagnoses, goals and the browser hand-over. Workspace hooks rerun tests and goals as files change.

## Architecture

```mermaid
flowchart TB
  S[survey] --> I[init: profile]
  I --> B[build]
  B --> R[run goal headless, scripted]
  R --> D[diagnose]
  D -->|goal reached| N[next goal or browser build]
  D -->|not reached| C[classify the failure]
  C --> L[lookup: learned-fix log, then local sources]
  L --> F[write the fix: engine, profile or translator rule, with a test]
  F --> K[check: engine tests and every goal passed before]
  K -->|regression| V[revert or fix]
  V --> F
  K -->|no regression| E[learn, commit]
  E --> B
  N --> W[build --target web, browser check, serve]
```

## Components and Interfaces

### Component 1: Commands (`tools/animus/cli.py`)

| Command | Does |
|---|---|
| `animus survey <folder> [--json]` | Verdict and report |
| `animus init <folder> --id <id> [--exe] [--name]` | Creates `profiles/<id>/profile.toml` and `work/<id>/local.json`; refuses a STOP verdict |
| `animus analyse <exe> [-o] [--entry]` | `image.json` |
| `animus translate <exe> [-o] [--entry]` | Generated C |
| `animus build <id> [--target native\|node\|web]` | Builds into `work/<id>/build/` |
| `animus run <id> --goal <goal> [--target] [--no-build]` | Headless run with that goal's script; writes `work/<id>/runs/<n>/` and prints the diagnosis |
| `animus diagnose <id> [--run n]` | JSON diagnosis of a run (default: the last one) |
| `animus scaffold <dll!Name> [--id] [--args]` | Adds a host stub for a missing import, with its argument count, registration and a coverage entry |
| `animus learn --symptom --change --test [--file] [--tag]` | Records a fix in the learned-fix log |
| `animus lookup <query>` | Searches the learned-fix log, then the local knowledge sources |
| `animus check [<id>] [--no-tests]` | Engine tests and every goal passed before; reports regressions |
| `animus status <id>` | Goals passed, the next goal and the last run |
| `animus setup` | Installs Emscripten and the Node helpers into `third_party/` |
| `animus serve <id> [--port]` | Serves the browser build |

### Component 2: Run and diagnose (`tools/animus/agent.py`)

A run lives in `work/<id>/runs/<n>/`: `command.json`, `log.jsonl` (the engine's event log), `stdout.txt`, `stderr.txt`, `result.json` and any screenshots. `diagnose_run` reads the log and classifies the outcome:

| Class | Signal in the log | Usual fix |
|---|---|---|
| `unimplemented-import` | stub hit with DLL and name | Implement the function in `win32/` |
| `unimplemented-method` | COM interface and slot | Implement the method in the DirectX file |
| `dispatch-miss` | target and caller | Fix function discovery or jump table recovery; an analysis entry meanwhile |
| `unsupported-instruction` | address and mnemonic | Add the instruction to the translator, with a test |
| `crash` | fault kind and address, registers, guest stack | Read the guest code at the address; fix the host function that returned bad data |
| `early-exit` | ExitProcess or a message box | Find the check that failed (missing file, registry value, caps) |
| `hang` | no window and no frames, hot return addresses | Find the wait or spin loop and the event it waits for |
| `no-frames` | window created, no present | Presentation path |
| `goal-not-reached` | frames, but not every expected event | Next input step, or the feature the goal needs |
| `goal-reached` | the goal's expected events | Move to the next goal |

`compare(before, after)` reports `progress`, `same`, `regression` or `goal-reached` between two diagnoses.

### Component 3: Goals and scripts (`profiles/<id>/goals/`)

Each goal is `profiles/<id>/goals/<goal>.toml`: the input script, the frames to capture, the run length, and the log events that mark success. The agent writes these scripts as it learns the game (for example, the clicks that reach the main menu).

### Component 4: Knowledge (`tools/animus/knowledge.py`)

`knowledge/fixes.jsonl` is the learned-fix log: one entry per fix with the symptom, the change and the covering test, written so it applies to any game (`animus learn` refuses entries that name a game with a profile). `animus lookup` searches it first.

`~/.animus/knowledge.toml` (outside the repository, never committed) lists local folders and files to search next. `animus lookup` prints matching passages with their file and line.

### Component 5: Self-improvement (`tools/animus/scaffold.py`)

`animus scaffold dll!Name` reads the argument count from the guest's own call sites in `image.json` (a cdecl caller cleans up with `add esp, N`; for stdcall the pushes before the call are counted), writes a stub in the DLL's file, adds its `IMPORT` entry and records it in `tests/imports_covered.txt`. The agent replaces the stub's body with the real behaviour and a test.

### Component 6: Power and hooks (`power/`, `.kiro/hooks/`)

`power/` is the Kiro Power: `plugin.json` (the manifest), `dev.kiro/INSTRUCTIONS.md` (the workflow and the rules) and `dev.kiro/steering/` (diagnoses and their fixes, the engine's layout, goals and input scripts, the browser build and hand-over).

The workspace hooks in `.kiro/hooks/` run the matching engine tests after an engine change (`engine-tests.json`, `translator-tests.json`), the full suite after a spec task (`tests-after-task.json`), guard shell commands (`guard-shell.json`), and ask the agent to rerun the current goal after a profile or goal change (`profile-change.json`).

## Data Models

### Goal (`profiles/<id>/goals/<goal>.toml`)

```toml
seconds = 60                 # stop after this much guest time
frames = 0                   # or after this many presented frames
input = "menu.input"         # scripted input, in the same folder
shots = [100, 300]           # save these frames as screenshots
expect = ["first-frame", "ddraw:display_mode"]   # log events (kind or kind:key) that must all appear
```

Input script lines, by presented frame: `<frame> key <vk> down|up`, `<frame> tap <vk>`, `<frame> move <x> <y>`, `<frame> click <x> <y> [right]`.

### Diagnosis

```json
{"outcome": "unimplemented-import", "detail": "kernel32.dll!GetDiskFreeSpaceA", "frames": 0,
 "events": {"import": 41}, "hints": [], "screenshots": [], "fatal": {}, "guest_stack": ["0x00401234"]}
```

### Learned-fix entry (`knowledge/fixes.jsonl`)

```json
{"time": "2026-01-01T12:00:00", "symptom": "...", "change": "...", "test": "tests/...", "files": ["win32/..."], "tags": ["kernel32"]}
```

### Progress log (`work/<id>/PROGRESS.md`)

Written by the agent: the current goal, what works, each change and its reason, the open problem, and the commands to reproduce it.

## Correctness Properties

### Property 1: A stopped run always gets one class

Every run's log yields exactly one outcome from the diagnosis classes, with the address, the name and the guest stack when the log has them.

**Validates: Requirements 2.1, 2.2, 2.3**

### Property 2: A fix never breaks a goal that passed

After every fix, `animus check` reruns the engine tests and every goal the game passed before; a change that makes any of them fail is reverted or fixed before it is committed.

**Validates: Requirements 3.2, 3.3, 8.4**

### Property 3: The learned-fix log stays general

No entry in `knowledge/fixes.jsonl` names a game that has a profile.

**Validates: Requirements 8.2**

### Property 4: The game's files are never changed

The agent changes engine code, profiles and translator rules only; the game folder is read, never written.

**Validates: Requirements 3.1**

## Error Handling

- A STOP verdict ends the port with the survey's reasons, in plain language.
- A build that fails reports the first compiler errors or the linker's output; the agent fixes the engine or the translation before running again. A web or Node build without Emscripten stops and names `animus setup`.
- A run whose log shows none of the classes is classified `unknown` with the exit code; a log line the parser cannot read is kept as `unknown` with its raw text.
- `animus learn` refuses an entry that names a game, with the matched word.
- `animus lookup` with no local configuration searches only the learned-fix log.

## Testing Strategy

- **Loop tests** (`tests/test_agent.py`): a missing import diagnosed from a real run, a window goal reached, and the comparison between two diagnoses.
- **Command tests** for the CLI entry point (`tests/test_cli.py`).
- **End-to-end** runs of a test program through `init`, `run` and `diagnose`, and a goal reached by a window program, so the loop works without a game.
- **Scaffold and learn** tests: the argument count read from call sites and the registration; recording a fix and finding it with `lookup`.
