"""Block shell commands that break the working rules.

Reads the hook event payload as JSON on stdin, finds the shell command in it,
and exits with status 2 (block) and a reason on stderr if the command matches
a forbidden pattern. Any other payload passes through with status 0.
"""

import json
import re
import sys

RULES = [
    (r"(?<![\w./\\-])(pip3?|python3?|py)(\s+-m\s+pip)?\s+install\b",
     "Install packages only through the project environment: .venv/Scripts/python -m pip install -U <package> (or .venv/bin/python on Linux and macOS)."),
    (r"\bpip(3)?\s+install\b(?!.*\.venv)",
     "Install packages only through the project environment (.venv)."),
    (r"--upgrade\s+pip\b(?!.*\.venv)|-U\s+pip\b(?!.*\.venv)",
     "Do not upgrade the global pip."),
    (r"\bnpm\s+(install|i)\s+(-g|--global)\b",
     "Node helpers go into third_party/ through `animus setup`, never global."),
    (r"\bgit\s+push\b.*(\s--force\b|\s-f\b|--force-with-lease)",
     "Force-pushing rewrites shared history. Ask the user first."),
    (r"\bgit\s+reset\s+--hard\b",
     "git reset --hard discards work. Ask the user first."),
    (r"\bgit\s+clean\s+-[a-z]*f",
     "git clean -f deletes untracked files. Ask the user first."),
    (r"\bgit\s+(filter-branch|filter-repo)\b|\bgit\s+rebase\b",
     "Rewriting git history needs the user's approval."),
    (r"\brm\s+-[a-z]*r[a-z]*\b|\brm\s+-[a-z]*f[a-z]*r",
     "Recursive deletes need the user's approval."),
    (r"Remove-Item\b.*-Recurse|\brmdir\s+/s\b|\brd\s+/s\b",
     "Recursive deletes need the user's approval."),
    (r"\b(cat|type|more|less|head|tail|Get-Content|gc)\b[^|;&]*\.env\b",
     "Never print the contents of .env."),
    (r"\bgit\s+add\b[^|;&]*(\s-f\b|--force\b)",
     "Ignored files (work/, third_party/, game files, builds) are never committed."),
    (r"\bgit\s+add\b[^|;&]*(\bwork[\\/]|\bthird_party[\\/]|\.(exe|dll|wasm)\b)",
     "work/, third_party/, game files and builds are never committed."),
]

# Commands that use the project environment are allowed to install.
ALLOWED_INSTALL = re.compile(r"\.venv[\\/](Scripts|bin)[\\/]python(\.exe)?\s+-m\s+pip\s+install|\buv\s+(pip\s+install|add|sync|venv)\b")


def find_commands(node):
    """Yield every string stored under a key named 'command' or 'cmd'."""
    if isinstance(node, dict):
        for key, value in node.items():
            if key in ("command", "cmd") and isinstance(value, str):
                yield value
            else:
                yield from find_commands(value)
    elif isinstance(node, list):
        for item in node:
            yield from find_commands(item)


def main() -> int:
    raw = sys.stdin.read()
    try:
        payload = json.loads(raw) if raw.strip() else {}
    except json.JSONDecodeError:
        return 0
    for command in find_commands(payload):
        if "guard_shell.py" in command:
            continue
        for pattern, reason in RULES:
            if re.search(pattern, command, re.IGNORECASE):
                if "install" in pattern and ALLOWED_INSTALL.search(command):
                    continue
                print(f"Blocked by guard-shell: {reason}\nCommand: {command}", file=sys.stderr)
                return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
