"""The browser build links, and the page is staged with its config and served with the
cross-origin isolation headers."""

import json
import threading
import urllib.request

import pytest

from animus import profile, web
from animus.agent import build_profile
from test_end_to_end import hello_exe
from test_wasm import _have_emcc


def test_stage_and_headers(tmp_path, monkeypatch):
    monkeypatch.setattr(profile, "PROFILES", tmp_path / "profiles")
    monkeypatch.setattr(profile, "WORK", tmp_path / "work")
    game = tmp_path / "game"
    game.mkdir()
    hello_exe(game / "hello.exe")
    prof = profile.create_profile("hello", game, "hello.exe", "Hello")
    prof.data["registry"] = {"HKLM\\Software\\X\\Path": "sz:C:\\Game"}
    out = web.stage(prof)
    cfg = json.loads((out / "config.json").read_text())
    assert cfg["exe"] == "hello.exe" and "HKLM" in cfg["registry"]
    assert (out / "index.html").exists() and (out / "page.js").exists()
    assert not list(out.glob("*.exe"))
    with web.serve_dir(out, 0) as httpd:
        port = httpd.server_address[1]
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        r = urllib.request.urlopen(f"http://127.0.0.1:{port}/index.html")
        assert r.headers["Cross-Origin-Opener-Policy"] == "same-origin"
        assert r.headers["Cross-Origin-Embedder-Policy"] == "require-corp"
        httpd.shutdown()


@pytest.mark.skipif(not _have_emcc(), reason="needs Emscripten")
def test_web_build_links(tmp_path, monkeypatch):
    monkeypatch.setattr(profile, "PROFILES", tmp_path / "profiles")
    monkeypatch.setattr(profile, "WORK", tmp_path / "work")
    game = tmp_path / "game"
    game.mkdir()
    hello_exe(game / "hello.exe")
    profile.create_profile("hello", game, "hello.exe")
    mjs = build_profile(profile.load_profile("hello"), "web")
    assert mjs.exists() and (mjs.parent / "animus.wasm").exists() and (mjs.parent / "config.json").exists()
