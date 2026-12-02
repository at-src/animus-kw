# Implementation Plan: agent

## Overview

The plan builds the porting agent on top of the engine's tools: the command line, the diagnosis, goals, lookup, the fix loop, the Power and the self-improvement commands. Each task is tested with test programs built for the tests, so the loop works without a game. Every Python, pip and pytest command runs through the project environment: `.venv/bin/python -m …`.

## Tasks

- [x] 1. Command-line interface
  - [x] 1.1 `survey`, `init`, `analyse`, `translate`, `build`, `run`, `serve` wired to the engine tools
    - _Requirements: 1.1, 1.2, 1.3_
  - [x] 1.2 Run folders under `work/<id>/runs/<n>/` with log, screenshots and the command used
    - _Requirements: 1.3_

- [x] 2. Diagnose
  - [x] 2.1 Log parser and the outcome classes
    - _Requirements: 2.1_
  - [x] 2.2 Guest call stack and hang hot spots in the diagnosis
    - _Requirements: 2.2, 2.3_
  - [x] 2.3 Tests: a missing import diagnosed from a real run, a window goal reached, and the comparison of two diagnoses
    - _Requirements: 2.1, 2.2_

- [x] 3. Goals
  - [x] 3.1 Goal file format and the run-to-goal check
    - _Requirements: 4.2_
  - [x] 3.2 Default goals: entry, window, first frame
    - _Requirements: 4.1, 4.3_

- [x] 4. Lookup
  - [x] 4.1 Local configuration file and text search with file and line results
    - _Requirements: 5.1, 5.2, 5.3_

- [x] 5. Fix loop support
  - [x] 5.1 Compare two diagnoses and report progress or regression
    - _Requirements: 3.2, 3.3_
  - [x] 5.2 `animus status`: goals passed, the next goal and the last run (the agent keeps PROGRESS.md)
    - _Requirements: 3.4, 3.5_

- [x] 6. Power
  - [x] 6.1 Power definition and steering: workflow, goals, rules
    - _Requirements: 7.1, 7.2_
  - [x] 6.2 Rebuild-and-rerun hook
    - _Requirements: 7.1_
  - [x] 6.3 Hand-over message
    - _Requirements: 6.1, 6.2_

- [x] 7. Self-improvement
  - [x] 7.1 `animus scaffold`: stub, registration and test slot for a missing import
    - _Requirements: 8.1_
  - [x] 7.2 Learned-fix log format and writer
    - **Property 3: The learned-fix log stays general**
    - **Validates: Requirements 8.2**
  - [x] 7.3 `animus lookup` searches the learned-fix log first
    - _Requirements: 8.3_
  - [x] 7.4 `animus check`: rerun earlier goals and the engine tests, report regressions
    - **Property 2: A fix never breaks a goal that passed**
    - **Validates: Requirements 3.2, 3.3, 8.4**

## Notes

- The agent's own fixes during a port go into the engine spec's tasks 15 and 16; this plan covers the tools the agent uses.
- Property 4 (the game's files are never changed) holds by construction: the commands read the game folder and write only to `profiles/`, `work/` and the engine.

## Task Dependency Graph

```json
{
  "waves": [
    { "id": 0, "tasks": ["1"] },
    { "id": 1, "tasks": ["2", "3", "4"] },
    { "id": 2, "tasks": ["5", "7"] },
    { "id": 3, "tasks": ["6"] }
  ]
}
```
