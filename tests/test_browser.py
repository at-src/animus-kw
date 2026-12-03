"""A GDI program built for the browser, loaded and played in headless Chromium.

Needs Emscripten, Node with playwright-core, and a Chromium; ANIMUS_CHROMIUM names its
executable when it is not on the default path."""

import json
import os
import shutil
import subprocess
import threading
from pathlib import Path

import pytest

from animus import profile, web
from animus.agent import build_profile
from programs import gdi_window_exe
from test_wasm import _have_emcc

CHECK = Path(__file__).resolve().parents[1] / "tools" / "animus" / "browser_check.mjs"


def _have_playwright():
    if not shutil.which("node"):
        return False
    r = subprocess.run(["node", "-e", "import('playwright-core').then(()=>process.exit(0),()=>process.exit(1))"],
                       capture_output=True, cwd=CHECK.parent)
    return r.returncode == 0


pytestmark = pytest.mark.skipif(not (_have_emcc() and _have_playwright()), reason="needs Emscripten and playwright-core")


def test_gdi_program_draws_in_browser(tmp_path, monkeypatch):
    monkeypatch.setattr(profile, "PROFILES", tmp_path / "profiles")
    monkeypatch.setattr(profile, "WORK", tmp_path / "work")
    game = tmp_path / "game"
    game.mkdir()
    gdi_window_exe(game / "gdi.exe", seconds_ms=60000)
    prof = profile.create_profile("gdi", game, "gdi.exe", "GDI test")
    mjs = build_profile(prof, "web")
    out = mjs.parent
    # Serve a copy of the test program from the same origin, as a player could for themselves.
    files = out / "files"
    files.mkdir(exist_ok=True)
    shutil.copy2(game / "gdi.exe", files / "gdi.exe")
    (files / "list.json").write_text(json.dumps(["gdi.exe"]))
    cfg = json.loads((out / "config.json").read_text())
    cfg["files_url"] = "files/list.json"
    (out / "config.json").write_text(json.dumps(cfg))
    with web.serve_dir(out, 0) as httpd:
        port = httpd.server_address[1]
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        shot = tmp_path / "shot.png"
        cmd = ["node", str(CHECK), f"http://127.0.0.1:{port}/index.html", str(shot), "60"]
        if os.environ.get("ANIMUS_CHROMIUM"):
            cmd.append(os.environ["ANIMUS_CHROMIUM"])
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=180, cwd=CHECK.parent)
        httpd.shutdown()
    report = json.loads(r.stdout.strip().splitlines()[-1]) if r.stdout.strip() else {"raw": r.stderr}
    assert r.returncode == 0, json.dumps(report, indent=1)[-4000:]
    assert report["size"] == [640, 480], report["size"]   # the test program's window size
    assert shot.exists() and shot.stat().st_size > 1000
