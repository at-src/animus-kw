# Requirements Document

## Introduction

The porting agent is the centre of Animus. Given a game the user owns, it drives the engine from survey to a playable browser build on its own: it builds, runs the game headless, reads what went wrong, changes the engine or the game's profile, and repeats until the game plays. The user only points it at their game and plays the result.

The agent is shipped as a Kiro Power, with specs, hooks and steering that structure the work.

## Requirements

### Requirement 1: Start a port

**User Story:** As a game owner, I want to point the agent at my installed game and have it start a port.

#### Acceptance Criteria

1. WHEN the user gives a game folder, THE agent SHALL run the survey and report the verdict in plain language.
2. IF the verdict is STOP, THEN THE agent SHALL explain why and stop.
3. WHEN the verdict is GO or HARD, THE agent SHALL create the game's profile with the executable's name and SHA-256, and SHALL tell the user what it will install.

### Requirement 2: Diagnose

**User Story:** As the agent, I need to know exactly why a run failed, so that I fix the right thing.

#### Acceptance Criteria

1. THE `animus diagnose` command SHALL read a run's log and classify the outcome as one of: unimplemented import, dispatch miss, unsupported instruction, crash, early exit, hang, no frames, or reached the run's goal.
2. THE diagnosis SHALL include the guest address, the import or instruction name, the guest call stack, and the last log lines, as JSON.
3. WHEN a run hangs, THE diagnosis SHALL include the guest functions most active in the last seconds of the run.

### Requirement 3: Fix and verify

**User Story:** As the agent, I need a loop that turns a diagnosis into a change and proves the change helped.

#### Acceptance Criteria

1. THE agent SHALL change only engine code, the game's profile, or translator rules, and SHALL never change the game's files.
2. AFTER each change, THE agent SHALL rebuild and rerun the same scripted run, and SHALL compare the new diagnosis with the previous one.
3. IF a change makes an earlier passing check fail, THEN THE agent SHALL revert the change.
4. THE agent SHALL commit each change that moves the port forward, with a message that says what changed and why.
5. THE agent SHALL keep a progress log in the game's work folder with what works, what was changed, and what is next.

### Requirement 4: Goals

**User Story:** As the agent, I need clear goals for each stage, so that I know when to move on.

#### Acceptance Criteria

1. THE goals SHALL be, in order: the entry point runs; a window is created; the first frame is presented; the main menu is shown; a game session starts; the session plays with sound and input; the browser build plays.
2. EACH goal SHALL have a scripted headless check (input script, frames to capture, and the expected log events).
3. THE agent SHALL inspect screenshots to confirm visual goals.

### Requirement 5: Knowledge when stuck

**User Story:** As the agent, when I meet a problem I don't know how to solve, I want to look up how such problems are solved, and then write my own fix.

#### Acceptance Criteria

1. THE `animus lookup` command SHALL search the knowledge sources listed in the user's local configuration file for a symptom, an address, an import name or a keyword.
2. THE list of knowledge sources SHALL live in a local, untracked configuration file outside the repository.
3. THE agent SHALL use what it finds to understand the problem, and SHALL write its own implementation of the fix.

### Requirement 8: Self-improvement

**User Story:** As the agent, I want the engine to grow with each port, so that every fix makes the next port faster.

#### Acceptance Criteria

1. THE `animus scaffold` command SHALL, for a missing import named by a diagnosis, add a host implementation stub to the right Windows-layer file with the right argument count, register it, and add a test slot for it.
2. THE agent SHALL record every fix in a learned-fix log as a symptom, the change, and the test that covers it, written so the entry applies to any game.
3. WHEN the agent meets a symptom, THE `animus lookup` command SHALL search the learned-fix log before any other knowledge source.
4. AFTER each fix, THE `animus check` command SHALL rerun every earlier goal of the current game and the engine test suite, and SHALL report any that no longer pass.

### Requirement 6: Hand over

**User Story:** As a game owner, I want one command to play my game when the port is done.

#### Acceptance Criteria

1. WHEN the browser build passes its goal check, THE agent SHALL give the user the command that serves the page, and the controls.
2. THE agent SHALL tell the user that the build contains their game's data and must stay private.

### Requirement 7: Packaging

**User Story:** As a Kiro user, I want to install the agent as a Kiro Power.

#### Acceptance Criteria

1. THE repository SHALL contain the Power's definition, its steering, and the hooks that rebuild and rerun after a change.
2. THE Power SHALL describe the porting workflow, the goals and the rules the agent follows.
