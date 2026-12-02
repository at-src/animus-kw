---
inclusion: fileMatch
fileMatchPattern: ["profiles/**", "knowledge/**", "tools/animus/profile.py", "tools/animus/knowledge.py", "tools/animus/agent.py"]
---

# Profiles and the learned-fix log

## Profiles

Each game has one folder, `profiles/<id>/`. It holds facts about the game and nothing from its files:

- `profile.toml`: `[game]` id, name, exe and its SHA-256; `[guest]` the install path the game expects and the disc label; `[analysis]` extra entries; `[registry]` values the game reads.
- `goals/<goal>.toml` and their input scripts: what a run must show (`expect`), for how long, and which frames to save.

Rules:

- The id is short, lowercase ASCII with hyphens, and stable.
- Where this machine keeps the game's files goes in `work/<id>/local.json`, never in the profile.
- A registry value or extra entry is added only with the run that showed it was needed. Each one has a comment saying why.
- An `extra_entries` value is temporary: it names a gap in the analyser to fix in general.
- Goals go from start to play in order: `entry`, `window`, `first-frame`, then `menu`, `session`, `play`. A goal counts as passed only when every expected event appears, and for visual goals when the screenshot has been looked at.

## The learned-fix log

`knowledge/fixes.jsonl` holds one fix per line, written so it applies to any game: the symptom as the diagnosis showed it, what changed in the engine, and the test that covers it.

- `animus learn` adds an entry; it refuses one that names a game. Write the symptom in terms of Windows and x86 (a function, a return value, an instruction, a message), not a game's screens or files.
- `animus lookup` searches the log first, then local sources listed in `~/.animus/knowledge.toml`, which is outside the repository.
- One entry per fix. An entry is never edited to describe a different fix; a later fix that changes the behaviour gets its own entry.

## Runs

- Runs live in `work/<id>/runs/NNNN/` with the command, the log, the diagnosis and screenshots. They are never committed.
- After every fix, `animus check <id>` reruns the engine tests and every goal the game has passed. A fix that breaks an earlier goal is reverted or fixed before it is committed.
