"""Stage a profile's browser build and serve it with the headers WebAssembly threads need."""

from __future__ import annotations

import http.server
import json
import shutil
import socketserver
from functools import partial
from pathlib import Path

from .build import ROOT
from .profile import Profile, load_profile

PAGE = ROOT / "host" / "web"


def stage(prof: Profile) -> Path:
    """Copies the page next to the web build and writes its config. No game files go here."""
    out = prof.work / "build" / "web"
    out.mkdir(parents=True, exist_ok=True)
    for f in PAGE.iterdir():
        if f.is_file():
            shutil.copy2(f, out / f.name)
    registry = "".join(f"{k}={v}\n" for k, v in prof.registry.items())
    config = {"name": prof.data["game"].get("name", prof.id), "exe": prof.exe, "guest_root": prof.guest_root,
              "cd_label": prof.cd_label, "cd_folder": prof.cd_folder, "registry": registry,
              "stand_ins": prof.stand_ins_text()}
    (out / "config.json").write_text(json.dumps(config, indent=1))
    return out


class IsolatedHandler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map,
                      ".wasm": "application/wasm", ".mjs": "text/javascript", ".js": "text/javascript"}

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()

    def log_message(self, fmt, *args):
        pass


def serve_dir(directory: Path, port: int = 8080, host: str = "127.0.0.1"):
    handler = partial(IsolatedHandler, directory=str(directory))
    socketserver.ThreadingTCPServer.allow_reuse_address = True
    return socketserver.ThreadingTCPServer((host, port), handler)


def serve(pid: str, port: int = 8080) -> int:
    prof = load_profile(pid)
    out = stage(prof)
    if not (out / "animus.mjs").exists():
        print(f"no browser build yet: run `animus build {pid} --target web`")
        return 1
    with serve_dir(out, port) as httpd:
        print(f"http://127.0.0.1:{port}/  (the build contains no game files; the page reads yours)")
        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            pass
    return 0
