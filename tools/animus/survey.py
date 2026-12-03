"""First look at a game: can the engine port this executable?

For each PE file it reports architecture, sections, imports, the graphics API, signs of
copy protection or packing, how many imports the host already implements, and a verdict:

- GO: 32-bit, unprotected, DirectDraw / Direct3D 3-8 or no 3D
- HARD: unprotected, but a graphics API the engine does not have yet
- STOP: 64-bit, not x86, protected or packed
"""

from __future__ import annotations

import json
import os
import re
from dataclasses import asdict, dataclass, field
from pathlib import Path

from .pe import PEError, PEFile

REPO_ROOT = Path(__file__).resolve().parents[2]
IMPORT_REGISTRY = REPO_ROOT / "win32" / "imports.json"

# Section names left behind by protection systems and packers.
PROTECTION_SECTIONS = {
    ".securom": "SecuROM", ".cms_t": "SecuROM", ".cms_d": "SecuROM",
    "stxt774": "SafeDisc", "stxt371": "SafeDisc",
    ".sforce": "StarForce", ".sforce3": "StarForce",
    ".tages": "TAGES",
    "upx0": "UPX packer", "upx1": "UPX packer",
    ".aspack": "ASPack packer", ".adata": "ASPack packer",
    ".themida": "Themida", ".winlice": "WinLicense",
    ".vmp0": "VMProtect", ".vmp1": "VMProtect",
    ".bind": "Steam DRM wrapper",
    ".enigma1": "Enigma Protector", ".enigma2": "Enigma Protector",
    "pec1": "PECompact packer", "pec2": "PECompact packer",
    ".petite": "Petite packer", ".nsp0": "NsPack packer", ".mpress1": "MPRESS packer",
}

# DLLs whose import marks a protection system.
PROTECTION_IMPORTS = {
    "drm.dll": "SecuROM", "dplayerx.dll": "SafeDisc", "clcd32.dll": "SafeDisc", "drvmgt.dll": "SafeDisc", "protect.dll": "StarForce",
    "tages.dll": "TAGES", "lgcore.dll": "LaserLock", "steam_api.dll": "Steam API",
}

# Byte strings embedded by protection systems.
PROTECTION_STRINGS = {
    b"BoG_ *90.0&!!  Yy>": "SafeDisc",
    b"AddD\x03\x00\x00\x00": "SecuROM",
}

PACKED_ENTROPY = 7.2

# (dll, label, verdict) in order of precedence: the strongest requirement wins.
GRAPHICS = [
    ("d3d11.dll", "Direct3D 11", "STOP"),
    ("d3d10.dll", "Direct3D 10", "STOP"),
    ("d3d9.dll", "Direct3D 9", "HARD"),
    ("opengl32.dll", "OpenGL", "HARD"),
    ("glide3x.dll", "3dfx Glide", "HARD"),
    ("glide2x.dll", "3dfx Glide", "HARD"),
    ("d3d8.dll", "Direct3D 8", "GO"),
    ("ddraw.dll", "DirectDraw / Direct3D 7 or earlier", "GO"),
]

OTHER_APIS = {
    "dsound.dll": "DirectSound", "dinput.dll": "DirectInput", "dinput8.dll": "DirectInput 8",
    "dplayx.dll": "DirectPlay", "winmm.dll": "Windows multimedia", "ws2_32.dll": "Winsock 2",
    "wsock32.dll": "Winsock", "binkw32.dll": "Bink video", "smackw32.dll": "Smacker video",
    "mss32.dll": "Miles Sound System", "msvfw32.dll": "Video for Windows", "ole32.dll": "COM",
}


@dataclass
class ExeReport:
    path: str
    size: int
    verdict: str = "STOP"
    reasons: list[str] = field(default_factory=list)
    machine: str = ""
    image_base: int = 0
    entry_point: int = 0
    is_dll: bool = False
    sections: list[dict] = field(default_factory=list)
    graphics: str = "none"
    other_apis: list[str] = field(default_factory=list)
    protection: list[str] = field(default_factory=list)
    imports_total: int = 0
    imports_implemented: int = 0
    imports_missing: dict[str, list[str]] = field(default_factory=dict)
    version: dict = field(default_factory=dict)


_DLL_MACRO = re.compile(r'^#define\s+([A-Z0-9_]+)\s+"([A-Za-z0-9_]+\.dll)"', re.M)
_IMPORT = re.compile(r'\bIMPORT\(\s*("?[A-Za-z0-9_.]+"?)\s*,\s*([A-Za-z0-9_]+)\s*\)')


def scan_host_imports(win32_dir: Path = REPO_ROOT / "win32") -> dict[str, set[str]]:
    """DLL -> names the host implements, read from the IMPORT(...) entries in win32/*.c."""
    found: dict[str, set[str]] = {}
    for src in sorted(win32_dir.glob("*.c")):
        text = src.read_text(encoding="utf-8", errors="replace")
        macros = {m.group(1): m.group(2).lower() for m in _DLL_MACRO.finditer(text)}
        for m in _IMPORT.finditer(text):
            dll = m.group(1)
            dll = dll.strip('"').lower() if dll.startswith('"') else macros.get(dll)
            if dll:
                found.setdefault(dll, set()).add(m.group(2))
    return found


_ORDINAL = re.compile(r'\{"([a-z0-9_]+\.dll)",\s*(\d+),\s*"([A-Za-z0-9_]+)"\}')


def known_ordinals(loader: Path = REPO_ROOT / "runtime" / "loader.c") -> dict[tuple[str, int], str]:
    """(dll, ordinal) -> export name, from the loader's table of exports known by number."""
    if not loader.exists():
        return {}
    text = loader.read_text(encoding="utf-8", errors="replace")
    return {(m.group(1), int(m.group(2))): m.group(3) for m in _ORDINAL.finditer(text)}


def load_registry(path: Path = IMPORT_REGISTRY) -> dict[str, set[str]]:
    """DLL -> names the host implements: from `path` when it exists, otherwise read from
    the Windows layer's sources."""
    if not path.exists():
        return scan_host_imports()
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    return {dll.lower(): set(names) for dll, names in data.items()}


def _runtime_dlls(data: bytes) -> set[str]:
    """DLL names that appear as strings, which covers DLLs loaded with LoadLibrary."""
    found = set()
    for m in re.finditer(rb"[A-Za-z0-9_]{3,16}\.dll", data, re.IGNORECASE):
        found.add(m.group(0).decode("latin-1").lower())
    for m in re.finditer(rb"(?:[A-Za-z0-9_]\x00){3,16}\.\x00[dD]\x00[lL]\x00[lL]\x00", data):
        found.add(m.group(0).decode("utf-16-le").lower())
    return found


def survey_file(path: str, registry: dict[str, set[str]] | None = None) -> ExeReport:
    registry = load_registry() if registry is None else registry
    report = ExeReport(path=str(path), size=os.path.getsize(path))
    try:
        pe = PEFile.load(path)
    except (PEError, OSError) as e:
        report.reasons.append(f"not a PE file: {e}")
        return report

    report.machine = {0x14C: "x86", 0x8664: "x64"}.get(pe.machine, f"0x{pe.machine:x}")
    report.image_base = pe.image_base
    report.entry_point = pe.entry_va
    report.is_dll = pe.is_dll
    report.sections = [
        {"name": s.name, "rva": s.virtual_address, "size": s.mapped_size,
         "executable": s.is_executable, "writable": s.is_writable, "entropy": s.entropy}
        for s in pe.sections
    ]
    info = pe.version_info
    if info:
        report.version = {
            "file_version": ".".join(map(str, info.file_version)) if info.file_version else None,
            "product": info.strings.get("ProductName"),
            "description": info.strings.get("FileDescription"),
        }

    stop: list[str] = []
    if not pe.is_x86:
        stop.append(f"{report.machine} {'PE32+' if not pe.is_pe32 else 'PE32'} executable: only 32-bit x86 is supported")

    markers: list[str] = []   # left behind in the file; the code itself is readable
    active: list[str] = []    # the code is encrypted or packed, or calls a protection DLL
    for s in pe.sections:
        hit = PROTECTION_SECTIONS.get(s.name.lower())
        if hit:
            markers.append(f"{hit} (section {s.name})")
    try:
        imports = pe.imports
    except PEError as e:
        imports = []
        stop.append(f"import table unreadable: {e}")
    dlls = {i.dll for i in imports}
    for dll in sorted(dlls):
        if dll in PROTECTION_IMPORTS:
            active.append(f"{PROTECTION_IMPORTS[dll]} (imports {dll})")
    for needle, name in PROTECTION_STRINGS.items():
        if needle in pe.data:
            markers.append(f"{name} (signature string)")
    code = [s for s in pe.sections if s.is_executable and s.raw_size]
    if code and max(s.entropy for s in code) > PACKED_ENTROPY:
        active.append(f"packed or encrypted code (entropy {max(s.entropy for s in code):.2f} bits/byte)")
    if pe.is_x86 and code and len(imports) <= 4 and pe.size_of_image > 0x100000:
        active.append(f"almost no imports ({len(imports)}) in a large image: likely packed")
    report.protection = active + markers
    if active:
        stop.append("copy protection or packing found: " + "; ".join(report.protection))

    all_dlls = dlls | _runtime_dlls(pe.data)
    graphics_verdict = "GO"
    for dll, label, verdict in GRAPHICS:
        if dll in all_dlls:
            report.graphics = label
            graphics_verdict = verdict
            break
    report.other_apis = sorted({label for dll, label in OTHER_APIS.items() if dll in all_dlls})

    report.imports_total = len(imports)
    ordinals = known_ordinals()
    for imp in imports:
        name = ordinals.get((imp.dll, imp.ordinal), imp.label) if imp.ordinal is not None else imp.label
        if name in registry.get(imp.dll, ()):
            report.imports_implemented += 1
        else:
            report.imports_missing.setdefault(imp.dll, []).append(imp.label)

    if stop:
        report.verdict = "STOP"
        report.reasons = stop
    elif graphics_verdict == "STOP":
        report.verdict = "STOP"
        report.reasons = [f"{report.graphics} is not supported"]
    elif graphics_verdict == "HARD":
        report.verdict = "HARD"
        report.reasons = [f"{report.graphics}: the engine needs a new graphics layer first"]
    else:
        report.verdict = "GO"
        report.reasons = [f"32-bit x86, no protection found, graphics: {report.graphics}"]
    if markers and not stop:
        report.reasons.append("protection markers found, but the code is readable as supplied: " + "; ".join(markers))
    return report


def find_executables(path: str) -> list[str]:
    p = Path(path)
    if p.is_file():
        return [str(p)]
    found = []
    for root, _dirs, files in os.walk(p):
        for name in files:
            if name.lower().endswith((".exe", ".dll")):
                found.append(os.path.join(root, name))
    return sorted(found, key=lambda s: (not s.lower().endswith(".exe"), s.lower()))


def survey(path: str, registry: dict[str, set[str]] | None = None) -> list[ExeReport]:
    registry = load_registry() if registry is None else registry
    return [survey_file(f, registry) for f in find_executables(path)]


def format_report(r: ExeReport) -> str:
    lines = [f"{r.path}", f"  verdict: {r.verdict}"]
    lines += [f"    {reason}" for reason in r.reasons]
    if r.machine:
        kind = "DLL" if r.is_dll else "executable"
        lines.append(f"  {r.machine} {kind}, image base 0x{r.image_base:08x}, entry 0x{r.entry_point:08x}")
    if r.version.get("product") or r.version.get("file_version"):
        lines.append(f"  version: {r.version.get('product') or ''} {r.version.get('file_version') or ''}".rstrip())
    if r.sections:
        lines.append("  sections: " + ", ".join(
            f"{s['name']}({'x' if s['executable'] else ''}{'w' if s['writable'] else ''} {s['entropy']:.1f})"
            for s in r.sections))
    lines.append(f"  graphics: {r.graphics}")
    if r.other_apis:
        lines.append(f"  other APIs: {', '.join(r.other_apis)}")
    if r.imports_total:
        lines.append(f"  imports: {r.imports_implemented} of {r.imports_total} implemented by the host")
        for dll, names in sorted(r.imports_missing.items()):
            shown = ", ".join(names[:12]) + (f", ... (+{len(names) - 12})" if len(names) > 12 else "")
            lines.append(f"    {dll}: {shown}")
    return "\n".join(lines)


def run_survey_command(path: str, as_json: bool = False) -> int:
    if not os.path.exists(path):
        print(f"not found: {path}")
        return 2
    reports = survey(path)
    if as_json:
        print(json.dumps([asdict(r) for r in reports], indent=2))
    elif not reports:
        print(f"no .exe or .dll files under {path}")
    else:
        print("\n\n".join(format_report(r) for r in reports))
    if not reports:
        return 2
    exes = [r for r in reports if not r.is_dll] or reports
    return 0 if any(r.verdict != "STOP" for r in exes) else 1
