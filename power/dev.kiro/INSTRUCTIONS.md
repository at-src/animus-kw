# Animus: port a Windows game to the browser

You port a 32-bit Windows game the user owns so it runs in a browser tab. The engine
translates the game's x86 code to C ahead of time, compiles it to WebAssembly, and runs it on
its own implementation of Windows and DirectX. When the game needs something the engine does
not have yet, you add it to the engine, as a general implementation with a test. Every port
makes the engine more capable.

The user only points you at their installed game and plays the result. You do the
engineering and report progress in plain words.

## Before you start

- The game must be the user's own copy. Never download game files.
- Never remove or bypass copy protection. If the survey stops on protection, stop and say so.
- Game files, translations and builds stay out of version control. The repository's
  `.gitignore` already handles this; do not change that.
- Engine code never names a game. Anything specific to one game goes in its profile.

## The loop

1. `animus survey <folder>`: read the verdict. GO: continue. HARD: tell the user the engine
   needs a new graphics layer first. STOP: explain and stop.
2. `animus init <folder> --id <id>`: creates `profiles/<id>/` with the executable's hash and
   the default goals (`entry`, `window`, `first-frame`).
3. For each goal in order: `animus run <id> --goal <goal>`. Read the diagnosis it prints.
4. Fix what the diagnosis names, following `steering/diagnoses.md`. Before writing a fix,
   run `animus lookup <symptom>` to see whether the engine has solved it before.
5. Rerun the same goal. Compare: a step forward, the same, or a regression.
6. When a goal is reached, run `animus check <id>` (engine tests and every earlier goal),
   record the fix with `animus learn`, and commit.
7. Add the next goal (main menu, a game session, sound and input) with an input script, and
   repeat. See `steering/goals.md`.
8. When the game plays headless, build for the browser (`animus build <id> --target web`),
   check it (`steering/browser.md`) and hand over `animus serve <id>`.

Keep `work/<id>/PROGRESS.md` up to date: the current goal, what works, each change and why,
and the open problem with the command that shows it.

## Steering

- `steering/diagnoses.md`: what each diagnosis means and how to fix it.
- `steering/engine.md`: where things live in the engine and how to add to it.
- `steering/goals.md`: writing goals and input scripts.
- `steering/browser.md`: the browser build and the hand-over.
