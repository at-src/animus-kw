---
inclusion: always
---

# Working rules

These rules apply to every session and every spec task in this workspace.

## Stay inside the workspace

- The animus folder is the only place to read, search or write. Do not scan parent folders, the home directory or other projects unless the user names a specific path.
- Searches start from the workspace root and skip `.venv/`, `work/`, `third_party/` and `node_modules/` unless the task is about them.
- A game folder is read where the user's profile points to it (`work/<id>/local.json`). It is never copied into the source tree.

## One virtual environment

- The project uses a single virtual environment at `.venv/`, created once at the start.
- Every Python, pip and pytest command runs through it: `.venv/Scripts/python -m …` on Windows, `.venv/bin/python -m …` elsewhere.
- Never install into the system Python and never upgrade the global pip.
- Toolchains (Emscripten, Node helpers) go into `third_party/` through `animus setup`, never system-wide.

## Dependencies

- Install the latest release: `python -m pip install -U <package>`. Never install an older version from memory.
- Do not add `==` pins or upper bounds in `pyproject.toml`. An existing bound stays only while a newer release is known to break the project.
- Before adding a package, check whether the standard library or an existing dependency already covers the need.
- The generated C and the runtime depend on the C standard library only. A new C dependency needs the user's approval.
- If a package turns out to be unnecessary, uninstall it and remove it from `pyproject.toml` in the same change.

## Keep the codebase clean

- Change only what the task needs. No unrequested refactors, renames or style sweeps. Note anything else that looks wrong instead of fixing it.
- Throwaway scripts, debug output and experiments go in `work/scratch/`, which is gitignored. Nothing temporary goes in the source tree or the repository root.
- If an attempt does not work, revert all of its changes (code, new files, installed packages) before trying another approach. The codebase returns to the last working state.

## Specs are changed only on purpose

- If the code needs to differ from a spec, or a spec looks wrong or incomplete, stop and explain the problem. Do not edit requirements, design or tasks on your own, and do not quietly build something different.

## Ask before

- **Any network call that costs money**, for example a paid model API or a paid build machine the user has not already named.
- **Deleting files or folders** outside `work/scratch/`, including any recursive delete.
- **Rewriting git history** or force-pushing.
- **Changing files outside the workspace.**

## Report truthfully

- A task is done only when its tests pass. Say which commands were run and what they returned.
- State plainly what failed, what was skipped and what was not verified.
- Never say the user chose or approved something unless they did in this session.
