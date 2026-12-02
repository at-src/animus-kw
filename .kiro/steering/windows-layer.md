---
inclusion: fileMatch
fileMatchPattern: ["win32/**", "runtime/**", "host/**", "tests/c/**", "tests/test_win32_layer.py", "tests/test_programs.py"]
---

# The Windows and DirectX layer

## Host functions

- One file per DLL or API family in `win32/`. A function is `WINAPI_FN(Name)` under its exact Windows name; the `A` and `W` forms are separate functions.
- Arguments come from `ARG(i)`. A stdcall function returns with `RET(nargs, value)`, a cdecl one with `RET_CDECL(value)`. The argument count must match the Windows signature, or the guest stack is wrong after the call.
- Every function is listed in its file's `TABLE(...)` with `IMPORT(dll, Name)`, and a new table is added to `win32/registry.c`.
- `animus scaffold dll!Name` writes the stub, the table entry and a test slot. The stub is replaced by the real behaviour before the change is committed.
- A function a game calls but does not need to act (for example a setting it ignores) returns the documented success value and logs once. It is never left as a silent zero.

## Behaviour

- Follow the documented Windows behaviour: return values, error codes through `SetLastError`, output parameters, buffer sizes and truncation, and what happens on a NULL pointer.
- When the documentation and observed behaviour differ, follow the behaviour games rely on, and note it in a comment with the reason.
- Guest pointers are checked before use; guest strings are read with a bound.
- Host state that the guest can observe (handles, window and message order, timers, tick counts) is deterministic under the headless host, so runs repeat.

## COM and DirectX

- A COM object is a vtable of thunks in guest memory plus a host record (`runtime/com.h`). One vtable covers every version of an interface family where the methods line up; methods that differ by version are separate.
- `QueryInterface` answers only interfaces the object really implements. A method not yet written is an `unimplemented-method` fatal with the interface and slot, never a silent success.
- Surfaces and buffers live in guest memory, so `Lock` returns a guest pointer.

## Logging and stops

- `log_event(kind, json)` writes one JSON line. Strings from the guest go through `jesc()`.
- `runtime_fatal(c, kind, addr, detail)` is the only way to stop on an error. The kinds the agent knows are listed in `power/dev.kiro/steering/diagnoses.md`; a new kind is added there in the same change.

## Tests

- A new or changed function gets a test without a game: a case in `tests/c/win32_tests.c` for host-level behaviour, or a test program in `tests/programs.py` when the behaviour depends on guest code (callbacks, window procedures, exceptions, COM calls).
