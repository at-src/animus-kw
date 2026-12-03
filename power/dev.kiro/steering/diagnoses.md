# Diagnoses and their fixes

`animus run` and `animus diagnose` classify each run. Fix the first problem only, then rerun.

## unimplemented-import

The game called a Windows function the engine does not provide. The detail is `dll!Name`.

1. `animus scaffold dll!Name --id <id>` adds a stub with the argument count read from the
   game's call sites, registers it, and lists it in `tests/imports_covered.txt`.
2. Implement it properly in the file the scaffold names. Follow the function's documented
   behaviour, not only what this game seems to need. Return values and output parameters
   matter: games check them.
3. Add a check for it in `tests/c/win32_tests.c` (call it through `call(...)`).

A stub that only returns success is acceptable when the function has no observable effect
in a browser (for example screen savers, power management). Say so in a comment.

## unimplemented-method

A COM method on a DirectX object. The detail is `Interface::Method`. Implement it in the
interface's file (`win32/ddraw.c`, `win32/d3d8.c`, `win32/dsound.c`, `win32/dinput.c`).
Method order in a vtable is fixed by the interface; never reorder.

## dispatch-miss

Code jumped or called to an address the analyser did not find as a function start.

- If the target is real code that is only reached through a pointer, the analyser's
  pointer probe rejected or missed it. Add it to the profile's `[analysis] extra_entries`
  for now, and improve the probe so it finds such entries on its own.
- If the target is inside a function (a jump into the middle), the analyser split a
  function wrongly or missed a jump table. Look at the code around the address with
  `animus analyse` output (`work/<id>/build/gen/image.json`).

## unsupported-instruction

Add the instruction to `tools/animus/x86/translate.py` and add a case to
`tests/test_instructions.py`. The test compares against a reference x86 engine, so the
flags must be exact.

## crash (read-fault, write-fault, divide-error, trap)

The guest stack in the diagnosis lists return addresses, newest first. Usually a host
function returned something the game did not expect (a NULL pointer, a short buffer, a
wrong size field). Find the last host call before the crash in the log and check its
output against the documented behaviour.

A `raise-exception` crash means the game raised an exception (the `exception` event has
the code) and no frame on its fs:[0] chain handled it. Look for the failing call just
before the raise. An `seh-continue` crash means a handler took the exception and tried to
continue at an except block inside the function that registered the frame; the
translation needs a landing point for that function at the target address.

## early-exit

The game called ExitProcess on its own. Look at the hints: missing files (wrong path
mapping, a disc check, a file in a user folder), missing registry values (add them to the
profile's `[registry]` table), or a message box with the reason.

## hang / no-frames / goal-not-reached

The game is waiting. Typical causes: an event that is never signalled, a thread that never
starts, a message the window procedure waits for, a timer. The log shows the last calls.

## Tracing host calls

When a diagnosis does not show what led to a stop (a message box, an early exit), run the build
directly with `ANIMUS_TRACE_CALLS=N` in the environment. The first N host calls are written to
stderr with their guest return address and first four arguments; the calls just before the
stop name the check that failed.

## After every fix

- `animus check <id>` must pass: no engine test and no earlier goal may break.
- `animus learn --symptom ... --change ... --test ...` records the fix. Write it so it
  applies to any game; the command refuses entries that name one.
- Commit with a message that says what the engine can now do.
