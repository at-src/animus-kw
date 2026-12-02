"""The same small Win32 program, built to WebAssembly and run headless under Node."""

import shutil
import subprocess

import pytest

from animus.build import build, emcc
from test_end_to_end import hello_exe


def _have_emcc():
    try:
        emcc()
        return shutil.which("node") is not None
    except RuntimeError:
        return False


pytestmark = pytest.mark.skipif(not _have_emcc(), reason="needs Emscripten and Node")


def test_runs_as_webassembly(tmp_path):
    game = tmp_path / "game"
    game.mkdir()
    hello_exe(game / "hello.exe")
    (game / "DATA.TXT").write_bytes(b"0123456789abcdef-rest")
    js, _stats = build(str(game / "hello.exe"), str(tmp_path / "out"), "node")
    r = subprocess.run(["node", str(js), "--game", str(game), "--exe", "hello.exe",
                        "--save", str(tmp_path / "save")], capture_output=True, timeout=300)
    assert r.stdout.replace(b"\r\n", b"\n") == b"hello from the guest\n0123456789abcdef", r.stderr[-2000:]
    assert r.returncode == 7
