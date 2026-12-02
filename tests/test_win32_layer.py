"""Builds and runs the C tests for the Windows layer (tests/c/win32_tests.c)."""

import os
import subprocess
from pathlib import Path

from animus.build import ROOT, engine_sources, native_cc


def test_windows_layer(tmp_path):
    sources = [p for p in engine_sources("native") if p.name not in ("main.c", "headless.c")]
    exe = tmp_path / ("win32_tests.exe" if os.name == "nt" else "win32_tests")
    cmd = native_cc() + ["-O1", "-g", "-std=gnu11", "-w", "-pthread", f"-I{ROOT / 'runtime'}",
                         "-o", str(exe), str(ROOT / "tests" / "c" / "win32_tests.c")] + [str(s) for s in sources]
    if os.name != "nt":
        cmd.append("-lm")
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-3000:]
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120, cwd=tmp_path)
    assert r.returncode == 0, r.stdout[-3000:] + r.stderr[-2000:]
    assert "0 failures" in r.stdout
