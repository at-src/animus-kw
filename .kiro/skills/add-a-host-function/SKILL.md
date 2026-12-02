---
name: add-a-host-function
description: Step-by-step procedure for adding or completing a Windows import or a COM method in the Animus Windows layer - signature, scaffold, documented behaviour, registration and a test without a game. Use when a run stops on unimplemented-import or unimplemented-method, or when a host function returns the wrong thing.
---

# Adding a host function

Host functions live in `win32/`, one file per DLL or API family. Conventions are in `.kiro/steering/windows-layer.md`; this skill is the procedure.

## 1. Read the stop

From the diagnosis, take the DLL and the function name (or the interface and vtable slot for a COM method), and the guest stack. `animus lookup <name>` shows whether the learned-fix log already covers it.

## 2. Pin down the signature

Take the exact signature from the Windows documentation: argument count and order, the calling convention (WINAPI functions are stdcall; `wsprintfA` and other variadic ones are cdecl), the return type, and every output parameter. For a COM method, the slot number comes from the interface's method order, `IUnknown`'s three methods first.

## 3. Scaffold

For an import: `animus scaffold dll!Name --id <id>`. It reads the argument count from the game's own call sites, writes a stub in the DLL's file, adds the `IMPORT` entry to the file's `TABLE`, and records the import in `tests/imports_covered.txt`. If the counted arguments disagree with the documentation, the documentation wins; say so in the report.

For a COM method: replace the slot's `unimplemented-method` entry in the interface's vtable in the DirectX file.

## 4. Write the behaviour

- Implement what the documentation says, for the inputs games pass: return value, `SetLastError` code on failure, every output parameter, buffer sizes and truncation, NULL arguments.
- Read guest strings with a bound; check guest pointers and lengths before writing.
- Log the first call with `log_event` when the behaviour is partial, naming what is left out.
- Never return success for something not done. If part of the function is not needed yet, make that part a `runtime_fatal` with a clear kind, so a game that needs it stops with a diagnosis.

## 5. Test it without a game

- Host-level behaviour: add a check to the matching `test_<area>()` in `tests/c/win32_tests.c`, calling the function through `call("dll", "Name", n, ...)` the way guest code does.
- Behaviour that needs guest code (a callback, a window procedure, an exception handler, a COM call from guest code): add a program to `tests/programs.py` and a test that runs it.
- Run the Windows-layer tests, then the full suite at the end of the fix.

## 6. Record it

`animus learn` with the symptom in Windows terms ("GetDiskFreeSpaceA returned 0, game refused to install"), the change, and the test. Then commit with a message that describes the general behaviour.
