---
inclusion: fileMatch
fileMatchPattern: ["**/*.md", "knowledge/**", "power/**", "pyproject.toml"]
---

# Writing in the repository

This covers documents, specs, steering, the Power's instructions, code comments, commit messages and the learned-fix log. People read them to understand and judge the project.

## Content

- Write what the project does and why, in product and design terms. A scope or design decision is justified by what it does for players, ports or the engine.
- Write only what was asked for. No extra claims, notes or commentary.
- Do not name other recompilation or porting projects, or specific commercial games, in the engine, its documents or its history. Game facts belong in profiles. The one exception is the README's results: its screenshots, their captions and the line saying which games Animus has ported may name those games.
- Do not mention how the work was organised: schedules, deadlines, sessions, or who or what wrote a change.
- Machine-specific details (host names, addresses, local paths) stay out.
- Claims about behaviour are true of the code as committed. A feature that is planned is called planned.

## Style

- Plain language, short sentences, one idea per sentence. Active voice.
- Name the mechanism and the number: "the probe rejects candidates that land inside a decoded instruction", not "improved discovery".
- Use one term per concept, the same as the code: guest, host, thunk, profile, goal, run, diagnosis.
- No exclamation marks, no rhetorical questions, no filler.

## Commit messages

- A subject line in the imperative, under about 70 characters, that says what changed ("Dispatch raised exceptions over the guest frame chain").
- A body when the reason is not obvious: what was wrong or missing, and how it is covered by tests.
- Messages for engine changes describe the general behaviour, never the game that showed it.
