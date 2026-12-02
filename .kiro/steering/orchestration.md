---
inclusion: always
---

# How the build is run

## Roles

- The orchestrator manages the build. It reads the spec, splits a top-level task into batches, writes a brief for each batch, checks what comes back and fits the pieces together.
- Sub-agents build from their brief only. They do not open `requirements.md`, `design.md` or `tasks.md`. If a brief is unclear or looks wrong, they stop and ask instead of researching the spec.

## Briefs

A brief is short and exact. It gives:

- the files to create or change, and the files not to touch;
- the function signatures, with inputs and outputs (for host functions: the Windows name, its arguments and return value, and the calling convention);
- the behaviour, including edge cases and errors, condensed from the spec and the documented Windows behaviour;
- the requirement numbers it meets, for commits and review;
- the basic tests to write.

The brief carries the spec text the sub-agent needs. It never points the sub-agent at the whole spec.

## Batches

- Related sub-tasks go to one sub-agent together: code with its own tests, and functions that share a module (for example one DLL or one COM interface).
- Batches that touch different files may run in parallel. Two batches never edit the same DLL file or `win32/registry.c` at once.
- The orchestrator marks sub-tasks complete after it has checked the batch.

## Reports

A sub-agent reports in at most five lines: what changed, the commit hash, the tests it ran and their result, and anything blocking or different from the brief.

## Testing effort

- Size tests to the risk. A trivial step gets a trivial check: an install is checked with `pip list` or an import, not with a test file.
- Per sub-task: only the basic tests that show the new code works, and only those tests are run.
- At the end of a top-level task: one test pass over the whole task, so behaviour shared by several sub-tasks is tested once. Then the full suite runs, failures are fixed, and the suite runs again.
- The program is the sum of its parts. Effort goes to whether the parts work together and a program runs end to end, not to polishing a single part.

## Spec changes

A finding during the build that needs a spec change is reported to the user. The spec is changed after the user approves, and the build continues.
