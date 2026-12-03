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
import re
import shutil
import subprocess
import sys
from pathlib import Path

from .analyse import analyse_pe
from .pe import PEError, PEFile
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


def translate_image(pe: PEFile, gen_dir: Path, extra_entries=None, overrides=None) -> dict:
    """Analyse and translate one image into gen_dir, skipping work when the inputs are
    unchanged. `overrides` maps guest addresses to the profile's host-routine records;
    each address is also an entry. Returns the stats, with the function starts under
    "starts"."""
    overrides = {a: o for a, o in (overrides or {}).items() if pe.image_base <= a < pe.image_base + pe.size_of_image}
    extra_entries = sorted(set(extra_entries or []) | set(overrides))
    gen_dir.mkdir(parents=True, exist_ok=True)
    translator_src = (ROOT / "tools" / "animus" / "x86" / "translate.py").read_bytes() + \
                     (ROOT / "tools" / "animus" / "analyse.py").read_bytes()
    key = hashlib.sha256(pe.data + translator_src + json.dumps([sorted(extra_entries), sorted((hex(a), o) for a, o in overrides.items())],
                                                                   sort_keys=True).encode()).hexdigest()
    stamp = gen_dir / "stamp.json"
    if stamp.exists():
        saved = json.loads(stamp.read_text())
        if saved.get("key") == key and "starts" in saved.get("stats", {}):
            return saved["stats"]
    for old in gen_dir.glob("*.c"):
        old.unlink()
    analyser = analyse_pe(pe, extra_entries=extra_entries)
    program, functions = program_from_analysis(pe, analyser)
    files, stats = translate_program(program, functions, overrides=overrides)
    files.pop("dispatch_table.c", None)   # one table for every image, written by build()
    for name, text in files.items():
        (gen_dir / name).write_text(text, encoding="utf-8", newline="\n")
    (gen_dir / "image.json").write_text(json.dumps(analyser.to_dict()))
    stats["starts"] = sorted(functions)
    stamp.write_text(json.dumps({"key": key, "stats": stats}))
    return stats


def translate_exe(exe: str, gen_dir: Path, extra_entries=None) -> dict:
    stats = translate_image(PEFile(Path(exe).read_bytes(), exe), gen_dir, extra_entries)
    write_dispatch_table(gen_dir, {"": stats["starts"]}, [])
    return stats


# ---------------------------------------------------------------- the game's own DLLs

IMAGE_AREA_HI = 0x20000000   # GUEST_IMAGES_HI in runtime/win32.h
DLL_AREA_LO = 0x10000000


def host_dlls() -> set[str]:
    """DLLs the host stands in for: the Windows layer's import tables and kernel32's list."""
    from .survey import scan_host_imports
    names = set(scan_host_imports())
    text = (ROOT / "win32" / "kernel32.c").read_text(encoding="utf-8", errors="replace")
    m = re.search(r"g_host_dlls\[\]\s*=\s*\{(.*?)NULL", text, re.S)
    if m:
        names |= {n.lower() for n in re.findall(r'"([^"]+)"', m.group(1))}
    return names


def _find_ci(folder: Path, name: str) -> Path | None:
    want = name.lower()
    for p in folder.iterdir():
        if p.is_file() and p.name.lower() == want:
            return p
    return None


def guest_dlls(exe: str, skip: set[str] | None = None) -> list[Path]:
    """DLLs next to the executable that it imports or names, and that the host does not
    stand in for, have code, are 32-bit x86 and are not protected; followed recursively.
    Names in `skip` (lower case) are left out: the profile answers their exports."""
    from .survey import PROTECTION_IMPORTS, _runtime_dlls, survey_file
    folder = Path(exe).parent
    host = host_dlls() | {n.lower() for n in (skip or set())}
    seen: set[str] = set()
    found: list[Path] = []
    work = [Path(exe)]
    while work:
        pe = PEFile.load(str(work.pop(0)))
        names = {i.dll.lower() for i in pe.imports} | _runtime_dlls(pe.data)
        for name in sorted(names):
            if name in seen or name in host or name in PROTECTION_IMPORTS:
                continue
            seen.add(name)
            path = _find_ci(folder, name)
            if path is None:
                continue
            try:
                dll = PEFile.load(str(path))
            except PEError:
                continue
            if not dll.is_x86 or not any(s.is_executable and s.raw_size for s in dll.sections):
                continue
            if survey_file(str(path)).verdict == "STOP":
                continue
            found.append(path)
            work.append(path)
    return found


def assign_bases(main: PEFile, dlls: list[PEFile]) -> list[int]:
    """A base for each DLL: its preferred base when that range is free, otherwise the first
    free 64 KB-aligned range from DLL_AREA_LO. The runtime loads each DLL at the same base."""
    used = [(main.image_base, main.image_base + main.size_of_image)]

    def free(lo, hi):
        return hi <= IMAGE_AREA_HI and all(hi <= a or lo >= b for a, b in used)

    bases = []
    for pe in dlls:
        size = (pe.size_of_image + 0xFFFF) & ~0xFFFF
        base = pe.image_base
        if not free(base, base + size) or (base != pe.image_base and not pe.relocations):
            base = DLL_AREA_LO
            while not free(base, base + size):
                base += 0x10000
            if base + size > IMAGE_AREA_HI:
                raise RuntimeError("no room in the image area for the game's DLLs")
        used.append((base, base + size))
        bases.append(base)
    return bases


def write_dispatch_table(gen_dir: Path, starts: dict[str, list[int]], images: list[tuple[str, int]]) -> None:
    """One dispatch table for every translated image, and the bases the DLLs load at."""
    includes = "".join(f'#include "{sub + "/" if sub else ""}functions.h"\n' for sub in sorted(starts))
    all_starts = sorted({s for v in starts.values() for s in v})
    entries = ",\n".join(f"    {{0x{s:08x}u, g_{s:08x}}}" for s in all_starts)
    bases = "".join(f'    {{"{name}", 0x{base:08x}u}},\n' for name, base in images)
    (gen_dir / "dispatch_table.c").write_text(
        "/* Generated by animus build. Do not edit. */\n" + includes + '#include "dispatch.h"\n\n'
        f"const DispatchEntry g_dispatch_table[] = {{\n{entries}\n}};\n"
        f"const uint32_t g_dispatch_count = {len(all_starts)}u;\n"
        f"const GuestImageBase g_guest_image_bases[] = {{\n{bases}    {{0, 0}}\n}};\n",
        encoding="utf-8", newline="\n")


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
    sources = engine_sources(target) + sorted(gen_dir.rglob("*.c"))
    work = []
    objects = []
    for src in sources:
        tag = hashlib.sha1(str(src).encode()).hexdigest()[:8]   # path-based, so equal names in subfolders differ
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


def build(exe: str, out_dir: str, target: str = "native", extra_entries=None, jobs=None,
          overrides=None, skip_dlls=None) -> tuple[Path, dict]:
    """Translate the executable and the game's own DLLs next to it, then compile them with
    the engine. Each DLL is translated at the base the runtime will load it at."""
    out = Path(out_dir)
    gen = out / "gen"
    gen.mkdir(parents=True, exist_ok=True)
    main = PEFile(Path(exe).read_bytes(), exe)
    stats = translate_image(main, gen, extra_entries, overrides)
    starts = {"": stats["starts"]}
    dll_paths = guest_dlls(exe, skip_dlls)
    dll_pes = [PEFile(p.read_bytes(), str(p)) for p in dll_paths]
    bases = assign_bases(main, dll_pes)
    images = []
    keep = set()
    for path, pe, base in zip(dll_paths, dll_pes, bases):
        sub = "dll_" + re.sub(r"[^a-z0-9]", "_", path.name.lower())
        keep.add(sub)
        dstats = translate_image(pe.rebased(base), gen / sub, overrides=overrides)
        starts[sub] = dstats["starts"]
        images.append((path.name.lower(), base))
        stats["functions"] += dstats["functions"]
        stats["instructions"] += dstats["instructions"]
        for k, v in dstats["unsupported"].items():
            stats["unsupported"][k] = stats["unsupported"].get(k, 0) + v
    for old in gen.glob("dll_*"):
        if old.is_dir() and old.name not in keep:
            shutil.rmtree(old)
    write_dispatch_table(gen, starts, images)
    stats["dlls"] = [f"{n} at 0x{b:08x}" for n, b in images]
    binary = compile_and_link(target, gen, out / target, jobs)
    return binary, stats
