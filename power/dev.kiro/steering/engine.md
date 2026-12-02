# The engine

| Folder | What |
|---|---|
| `tools/animus/` | The tools: PE reader, survey, analyser, translator (`x86/translate.py`), build, the agent commands |
| `runtime/` | CPU state and flags (`cpu.h`), dispatch, loader, memory, threads and handles (`process.c`), COM objects, display and input, the rasterizer |
| `win32/` | Windows and DirectX: one file per DLL family, each ending in a `TABLE(...)` of its imports |
| `host/` | `main.c` (process start), `headless.c` (tests and runs), `web.c` and `web/` (the browser) |
| `profiles/<id>/` | What is specific to one game: identity, hash, registry values, extra entries, goals |
| `knowledge/fixes.jsonl` | The learned-fix log |

## Host functions

```c
WINAPI_FN(GetTickCount) { RET(0, ...); }       /* stdcall: RET(argument count, value) */
WINAPI_FN(wsprintfA) { RET_CDECL(...); }        /* cdecl: the caller cleans up */
```

`ARG(i)` reads argument i from the guest stack. Guest memory: `R8/R16/R32`, `W8/W16/W32`,
`HP(addr)` for a host pointer. Strings: `GSTR(addr)`. Allocate guest memory with
`heap_alloc`. Register each function in its file's `TABLE`.

## COM objects

`com_vtable(name, methods, count)` builds a vtable once; `com_object(vtable, host_ptr)`
makes a guest object; `com_host(obj)` gets the host record back. Methods receive `this` in
`ARG(0)`.

## Calling back into the game

`guest_call(c, address, nargs, args)` calls guest code (window procedures, callbacks).

## Logging

`log_event("kind", "{json}", ...)` writes to the run log. Escape strings with `jesc()`.
The diagnosis reads these events, so log what the next person needs to see.

## Tests

- `tests/test_instructions.py`: translated instructions against a reference x86 engine.
- `tests/c/win32_tests.c`: the Windows layer called the way guest code calls it.
- `tests/programs.py` + `tests/test_programs.py`: small Win32 programs end to end.
- `python -m pytest -q` runs everything; `animus check` runs it for you.
