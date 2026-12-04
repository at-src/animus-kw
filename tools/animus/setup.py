"""Installs what the tools need beyond Python: Emscripten (in third_party/emsdk) and the
Node helper for the headless browser check. Safe to run again."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EMSDK = ROOT / "third_party" / "emsdk"


def _run(cmd, cwd=None) -> bool:
    print("$", " ".join(str(c) for c in cmd))
    return subprocess.run(cmd, cwd=cwd).returncode == 0


def setup() -> int:
    ok = True
    ok &= _run([sys.executable, "-m", "pip", "install", "-q", "capstone>=5.0", "pytest>=8,<9", "unicorn>=2.0",
                "keystone-engine>=0.9", "hypothesis>=6.100,<6.150", "ziglang"])
    if not (EMSDK / "emsdk.py").exists():
        EMSDK.parent.mkdir(parents=True, exist_ok=True)
        ok &= _run(["git", "clone", "--depth", "1", "https://github.com/emscripten-core/emsdk.git", str(EMSDK)])
    if (EMSDK / "emsdk.py").exists():
        ok &= _run([sys.executable, str(EMSDK / "emsdk.py"), "install", "latest"], cwd=EMSDK)
        ok &= _run([sys.executable, str(EMSDK / "emsdk.py"), "activate", "latest"], cwd=EMSDK)
    npm = shutil.which("npm")
    if npm:
        ok &= _run([npm, "install", "--silent", "--no-audit", "--no-fund"], cwd=ROOT / "tools" / "animus")
    else:
        print("npm not found: the headless browser check needs Node.js")
    print("setup complete" if ok else "setup finished with errors")
    return 0 if ok else 1
