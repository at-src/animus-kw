"""Add a host implementation stub for a missing import, with its registration and a test slot.

The argument count is read from the guest's own call sites in image.json: a cdecl caller
cleans up with `add esp, N` after the call; for stdcall the pushes before the call are
counted. The agent then replaces the stub's body with the real implementation.
"""

from __future__ import annotations

import json
import re
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WIN32 = ROOT / "win32"
REGISTRY_C = WIN32 / "registry.c"
COVERED = ROOT / "tests" / "imports_covered.txt"

DLL_FILES = {
    "kernel32.dll": "kernel32.c", "user32.dll": "user32.c", "gdi32.dll": "gdi32.c", "ddraw.dll": "ddraw.c",
    "advapi32.dll": "system.c", "winmm.dll": "system.c", "ole32.dll": "system.c", "version.dll": "system.c",
    "imm32.dll": "system.c", "shell32.dll": "system.c",
}


def argument_count(image: dict, dll: str, name: str) -> tuple[int, str, int]:
    """(argument count, calling convention, call sites seen)."""
    slots = {i["iat_va"] for i in image["imports"] if i["dll"] == dll.lower() and (i["name"] or f"#{i['ordinal']}") == name}
    if not slots:
        return 0, "stdcall", 0
    counts: Counter = Counter()
    cdecl = 0
    sites = 0
    for fn in image["functions"]:
        for block in fn["blocks"]:
            ins = block["instructions"]
            for k, i in enumerate(ins):
                if i["mnemonic"] not in ("call", "jmp"):
                    continue
                m = re.search(r"\[(0x[0-9a-f]+)\]", i["op_str"])
                if not m or int(m.group(1), 16) not in slots:
                    continue
                sites += 1
                nxt = ins[k + 1] if k + 1 < len(ins) else None
                if nxt and nxt["mnemonic"] == "add" and nxt["op_str"].startswith("esp,"):
                    cdecl += 1
                    counts[int(nxt["op_str"].split(",")[1], 0) // 4] += 1
                    continue
                pushes = 0
                for j in range(k - 1, -1, -1):
                    if ins[j]["mnemonic"] == "push":
                        pushes += 1
                    elif ins[j]["mnemonic"] in ("call", "ret", "jmp") or ins[j]["mnemonic"].startswith("j"):
                        break
                counts[pushes] += 1
    if not counts:
        return 0, "stdcall", sites
    n = counts.most_common(1)[0][0]
    return n, "cdecl" if cdecl > sites // 2 else "stdcall", sites


def _ident(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9_]", "_", name)


def _new_dll_file(dll: str) -> Path:
    stem = _ident(dll.lower().removesuffix(".dll"))
    path = WIN32 / f"{stem}.c"
    if not path.exists():
        path.write_text(
            f"/* {dll}: functions added while porting, implemented as the games need them. */\n"
            f'#include "win32.h"\n\n#define DLL_{stem.upper()} "{dll.lower()}"\n\n'
            f"TABLE({stem}_imports,\n)\n", encoding="utf-8", newline="\n")
        reg = REGISTRY_C.read_text(encoding="utf-8")
        reg = reg.replace("void register_all_imports(void) {",
                          f"extern const ImportTable {stem}_imports;\n\nvoid register_all_imports(void) {{")
        reg = reg.replace("    ddraw_register();", f"    import_register_table(&{stem}_imports);\n    ddraw_register();")
        REGISTRY_C.write_text(reg, encoding="utf-8", newline="\n")
    return path


def _dll_macro(text: str, dll: str) -> str:
    for m in re.finditer(r'#define (\w+) "([^"]+)"', text):
        if m.group(2) == dll.lower():
            return m.group(1)
    return f'"{dll.lower()}"'


def scaffold(dll: str, name: str, image_json: Path | None = None, args: int | None = None) -> dict:
    dll = dll.lower()
    if not dll.endswith(".dll"):
        dll += ".dll"
    conv = "stdcall"
    sites = 0
    if args is None and image_json and image_json.exists():
        args, conv, sites = argument_count(json.loads(image_json.read_text()), dll, name)
    args = args or 0
    fname = DLL_FILES.get(dll)
    path = WIN32 / fname if fname else _new_dll_file(dll)
    text = path.read_text(encoding="utf-8")
    fn = _ident(name)
    if re.search(rf"WINAPI_FN\({re.escape(fn)}\)", text):
        return {"file": str(path), "status": "exists", "function": fn}
    ret = "RET_CDECL(0)" if conv == "cdecl" else f"RET({args}, 0)"
    stub = (f"/* Scaffolded: {dll}!{name}, {args} argument(s), {conv}"
            f"{f', seen at {sites} call site(s)' if sites else ''}. Implement, then remove this note. */\n"
            f"WINAPI_FN({fn}) {{\n"
            f'    log_event("stub", "{{\\"function\\":\\"{dll}!{name}\\"}}");\n'
            f"    {ret};\n}}\n\n")
    table_at = text.rindex("TABLE(")
    text = text[:table_at] + stub + text[table_at:]
    close = text.rindex(")")
    entry = f"    IMPORT({_dll_macro(text, dll)}, {fn}),\n"
    text = text[:close] + entry + text[close:]
    path.write_text(text, encoding="utf-8", newline="\n")
    COVERED.parent.mkdir(parents=True, exist_ok=True)
    existing = COVERED.read_text().splitlines() if COVERED.exists() else []
    line = f"{dll}!{name}"
    if line not in existing:
        COVERED.write_text("\n".join(sorted(existing + [line])) + "\n")
    return {"file": str(path), "status": "added", "function": fn, "arguments": args, "convention": conv,
            "call_sites": sites}
