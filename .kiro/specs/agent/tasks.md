# Implementation Plan: agent

## Overview

The plan builds the porting agent on top of the engine's tools: the command line, the diagnosis, goals, lookup, the fix loop, the Power and the self-improvement commands. Each task is tested with test programs built for the tests, so the loop works without a game. Every Python, pip and pytest command runs through the project environment: `.venv/Scripts/python -m …` on Windows, `.venv/bin/python -m …` elsewhere.

## Tasks

- [ ] 1. Command-line interface
  - [ ] 1.1 `survey`, `init`, `analyse`, `translate`, `build`, `run`, `serve` wired to the engine tools
    - _Requirements: 1.1, 1.2, 1.3_
  - [ ] 1.2 Run folders under `work/<id>/runs/<n>/` with log, screenshots and the command used
    - _Requirements: 1.3_

- [ ] 2. Diagnose
  - [ ] 2.1 Log parser and the outcome classes
    - _Requirements: 2.1_
  - [ ] 2.2 Guest call stack and hang hot spots in the diagnosis
    - _Requirements: 2.2, 2.3_
  - [ ] 2.3 Tests with recorded logs for every class
    - **Property 1: A stopped run always gets one class**
    - **Validates: Requirements 2.1, 2.2, 2.3**

- [ ] 3. Goals
  - [ ] 3.1 Goal file format and the run-to-goal check
    - _Requirements: 4.2_
  - [ ] 3.2 Default goals: entry, window, first frame
    - _Requirements: 4.1, 4.3_

- [ ] 4. Lookup
  - [ ] 4.1 Local configuration file and text search with file and line results
    - _Requirements: 5.1, 5.2, 5.3_

- [ ] 5. Fix loop support
  - [ ] 5.1 Compare two diagnoses and report progress or regression
    - _Requirements: 3.2, 3.3_
  - [ ] 5.2 Progress log writer
    - _Requirements: 3.4, 3.5_

- [ ] 6. Power
  - [ ] 6.1 Power definition and steering: workflow, goals, rules
    - _Requirements: 7.1, 7.2_
  - [ ] 6.2 Rebuild-and-rerun hook
    - _Requirements: 7.1_
  - [ ] 6.3 Hand-over message
    - _Requirements: 6.1, 6.2_

## Notes

- The agent's own fixes during a port go into the engine spec's tasks 15 and 16; this plan covers the tools the agent uses.
- Property 4 (the game's files are never changed) holds by construction: the commands read the game folder and write only to `profiles/`, `work/` and the engine.

## Task Dependency Graph

```json
{
  "waves": [
    { "id": 0, "tasks": ["1"] },
    { "id": 1, "tasks": ["2", "3", "4"] },
    { "id": 2, "tasks": ["5"] },
    { "id": 3, "tasks": ["6"] }
  ]
}
```
