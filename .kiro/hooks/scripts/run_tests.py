"""Run pytest through the project environment, optionally limited to a keyword expression.

Usage: python .kiro/hooks/scripts/run_tests.py [keyword expression]

As the post-task hook (no keyword), the full suite runs. With a keyword
expression (for example "instructions" or "win32_layer or programs"), only the
matching tests run. Each call is logged to work/scratch/hook-runs.log so it can
be confirmed that the hook fired. Exits 0 when the environment or tests folder
does not exist yet.
"""

import datetime
import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CANDIDATES = [
    os.path.join(ROOT, ".venv", "Scripts", "python.exe"),
    os.path.join(ROOT, ".venv", "bin", "python"),
]


def _log_run(summary: str, payload: str = "") -> None:
    """Append one line per hook call to work/scratch/hook-runs.log."""
    folder = os.path.join(ROOT, "work", "scratch")
    os.makedirs(folder, exist_ok=True)
    stamp = datetime.datetime.now().isoformat(timespec="seconds")
    scope = " ".join(sys.argv[1:]) or "full suite"
    line = f"{stamp} run_tests.py [{scope}] {summary}"
    if payload:
        line += " | payload: " + " ".join(payload.split())[:300]
    with open(os.path.join(folder, "hook-runs.log"), "a", encoding="utf-8") as log:
        log.write(line + "\n")


def _read_payload() -> str:
    """Return the hook event payload from stdin, or '' when there is none."""
    if sys.stdin is None or sys.stdin.isatty():
        return ""
    try:
        return sys.stdin.read()
    except OSError:
        return ""


def main() -> int:
    keyword = " ".join(sys.argv[1:]) or None
    payload = _read_payload() if keyword is None else ""
    python = next((p for p in CANDIDATES if os.path.exists(p)), None)
    if python is None or not os.path.isdir(os.path.join(ROOT, "tests")):
        print("run_tests: no .venv or tests/ yet, skipped.")
        _log_run("skipped (no environment)", payload)
        return 0
    args = [python, "-m", "pytest", "-q", "--no-header"]
    if keyword:
        args += ["-k", keyword]
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    lines = (result.stdout + result.stderr).strip().splitlines()
    print("\n".join(lines[-25:]))
    _log_run(lines[-1] if lines else "no output", payload)
    return 0


if __name__ == "__main__":
    sys.exit(main())