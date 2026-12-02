"""Build a game: analyse, translate, and compile the translation with the engine.

Targets:
- native: a host executable built with the bundled clang (`python -m ziglang cc`), for fast
  headless runs and debugging on the developer's machine;
- node: WebAssembly with Emscripten, run headless under Node;
- web: WebAssembly with Emscripten for the browser page.
"""

from __future__ import annotations

import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

from .analyse import analyse_pe
from .pe import PEFile
from .x86.translate import program_from_analysis, translate_program

ROOT = Path(__file__).resolve().parents[2]
ENGINE_DIRS = ["runtime", "win32", "host"]
HOST_FILES = {"native": ["host/headless.c"], "node": ["host/headless.c"], "web": ["host/web.c"]}
SKIP = {"host/headless.c", "host/web.c"}


def engine_sources(target: str) -> list[Path]:
    files = []
    for d in ENGINE_DIRS:
        for p in sorted((ROOT / d).rglob("*.c")):
            rel = p.relative_to(ROOT).as_posix()
            if rel in SKIP:
                continue
            files.append(p)
    files += [ROOT / f for f in HOST_FILES[target]]
    return files


def native_cc() -> list[str]:
    return [sys.executable, "-m", "ziglang", "cc"]


def emcc() -> list[str]:
    emsdk = ROOT / "third_party" / "emsdk"
    candidates = [emsdk / "upstream" / "emscripten" / ("emcc.bat" if os.name == "nt" else "emcc")]
    for c in candidates:
        if c.exists():
            return [str(c)]
    found = shutil.which("emcc")
    if found:
        return [found]
    raise RuntimeError("Emscripten not found: run `animus setup` first")


def translate_exe(exe: str, gen_dir: Path, extra_entries=None) -> dict:
    """Analyse and translate `exe` into gen_dir, skipping work when the inputs are unchanged."""
    gen_dir.mkdir(parents=True, exist_ok=True)
    data = Path(exe).read_bytes()
    translator_src = (ROOT / "tools" / "animus" / "x86" / "translate.py").read_bytes() + \
                     (ROOT / "tools" / "animus" / "analyse.py").read_bytes()
    key = hashlib.sha256(data + translator_src + json.dumps(sorted(extra_entries or [])).encode()).hexdigest()
    stamp = gen_dir / "stamp.json"
    if stamp.exists() and json.loads(stamp.read_text()).get("key") == key:
        return json.loads(stamp.read_text())["stats"]
    for old in gen_dir.glob("*.c"):
        old.unlink()
    pe = PEFile(data, exe)
    analyser = analyse_pe(pe, extra_entries=extra_entries)
    program, functions = program_from_analysis(pe, analyser)
    files, stats = translate_program(program, functions)
    for name, text in files.items():
        (gen_dir / name).write_text(text, encoding="utf-8", newline="\n")
    (gen_dir / "image.json").write_text(json.dumps(analyser.to_dict()))
    stamp.write_text(json.dumps({"key": key, "stats": stats}))
    return stats


def _compile_one(cmd: list[str]) -> tuple[list[str], int, str]:
    r = subprocess.run(cmd, capture_output=True, text=True)
    return cmd, r.returncode, r.stderr


def compile_and_link(target: str, gen_dir: Path, out_dir: Path, jobs: int | None = None,
                     opt: str = "-O1") -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    obj_dir = out_dir / "obj"
    obj_dir.mkdir(exist_ok=True)
    cc = native_cc() if target == "native" else emcc()
    includes = [f"-I{ROOT / 'runtime'}", f"-I{gen_dir}"]
    flags = [opt, "-std=gnu11", "-w", "-fno-strict-aliasing", "-pthread"] + includes
    if target == "native":
        flags += ["-g"]
    sources = engine_sources(target) + sorted(gen_dir.glob("*.c"))
    work = []
    objects = []
    for src in sources:
        tag = hashlib.sha1(str(src).encode()).hexdigest()[:8]
        obj = obj_dir / f"{src.stem}_{tag}.o"
        objects.append(obj)
        if obj.exists() and obj.stat().st_mtime >= src.stat().st_mtime and \
                all(obj.stat().st_mtime >= h.stat().st_mtime for h in (ROOT / "runtime").glob("*.h")):
            continue
        work.append(cc + flags + ["-c", str(src), "-o", str(obj)])
    errors = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs or os.cpu_count()) as pool:
        for cmd, code, err in pool.map(_compile_one, work):
            if code != 0:
                errors.append(f"{' '.join(cmd[-3:])}\n{err}")
    if errors:
        raise RuntimeError("compile failed:\n" + "\n".join(errors[:5]))
    if target == "native":
        exe = out_dir / ("animus-run.exe" if os.name == "nt" else "animus-run")
        link = cc + ["-pthread", "-o", str(exe)] + [str(o) for o in objects]
        if os.name != "nt":
            link.append("-lm")
    else:
        exe = out_dir / ("animus.js" if target == "node" else "animus.mjs")
        link = cc + [opt, "-pthread", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=4GB",
                     "-sINITIAL_MEMORY=2048MB", "-sSTACK_SIZE=8MB", "-sPTHREAD_POOL_SIZE=8",
                     "-sDEFAULT_PTHREAD_STACK_SIZE=4MB", "-sEXIT_RUNTIME=1",
                     "-o", str(exe)] + [str(o) for o in objects]
        if target == "node":
            link += ["-sNODERAWFS=1", "-sENVIRONMENT=node,worker"]
        else:
            link += ["-sPROXY_TO_PTHREAD=1", "-sENVIRONMENT=web,worker", "-sMODULARIZE=1",
                     "-sEXPORT_ES6=1", "-sWASMFS=1", "-sFORCE_FILESYSTEM=1",
                     "-sEXPORTED_FUNCTIONS=_main,_malloc,_free,_animus_key,_animus_mouse_move,_animus_mouse_button,_animus_audio_info",
                     "-sEXPORTED_RUNTIME_METHODS=FS,HEAPU8,HEAP32,wasmMemory"]
    r = subprocess.run(link, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("link failed:\n" + r.stderr[-4000:])
    return exe


def build(exe: str, out_dir: str, target: str = "native", extra_entries=None, jobs=None) -> tuple[Path, dict]:
    out = Path(out_dir)
    gen = out / "gen"
    stats = translate_exe(exe, gen, extra_entries)
    binary = compile_and_link(target, gen, out / target, jobs)
    return binary, stats
