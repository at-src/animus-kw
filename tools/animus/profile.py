"""Game profiles: what is specific to one game, kept out of the engine.

profiles/<id>/profile.toml
    [game]      id, name, exe, sha256
    [guest]     root (where the game thinks it is installed), cd_label, cd_folder (the folder
                in the game folder that the disc drive reads from)
    [analysis]  extra_entries (guest addresses)
    [stand_ins.<export>]  an export of a DLL the game ships that the host answers: dll,
                convention (cdecl | stdcall), args, returns; with owner_accepts = true it returns
                `returns` only after the owner accepted (local.json "licence_accepted": true)
                and `declined` otherwise
    [overrides."0x<address>"]  a guest function handed to a host routine: routine, convention
                (cdecl | stdcall), args (the stack slot of each routine argument), values
    [registry]  "HKLM\\Software\\...\\Value" = "sz:..." or "dword:..."
profiles/<id>/goals/<goal>.toml
    frames, seconds, input (file in the goal folder), shots ([frames]), expect ([log events])

work/<id>/local.json (not tracked): where this machine keeps the game's files.
"""

from __future__ import annotations

import hashlib
import json
import re
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROFILES = ROOT / "profiles"
WORK = ROOT / "work"


# ---------------------------------------------------------------- a small TOML reader/writer
#
# Covers what profiles use: [tables], key = "string" | 'literal' | integer | true/false |
# [arrays of those]. Comments start with '#'.

_KEY = re.compile(r'^\s*("(?:[^"\\]|\\.)*"|[A-Za-z0-9_.-]+)\s*=\s*(.*)$')


def _parse_value(text: str):
    text = text.strip()
    if text.startswith("["):
        inner = text[1:text.rindex("]")]
        items, cur, depth, quote = [], "", 0, None
        for ch in inner:
            if quote:
                cur += ch
                if ch == quote:
                    quote = None
            elif ch in "\"'":
                quote = ch
                cur += ch
            elif ch == "," and depth == 0:
                if cur.strip():
                    items.append(_parse_value(cur))
                cur = ""
            else:
                cur += ch
        if cur.strip():
            items.append(_parse_value(cur))
        return items
    if text.startswith('"'):
        end = text.rindex('"')
        return bytes(text[1:end], "utf-8").decode("unicode_escape")
    if text.startswith("'"):
        return text[1:text.rindex("'")]
    if text in ("true", "false"):
        return text == "true"
    value = text.split("#", 1)[0].strip()
    if re.fullmatch(r"[+-]?(\d[\d_]*)?\.?\d*([eE][+-]?\d+)?", value) and re.search(r"[.eE]", value) \
            and not value.lower().startswith(("0x", "-0x", "+0x")):
        return float(value.replace("_", ""))
    return int(value, 0)


def toml_loads(text: str) -> dict:
    data: dict = {}
    table = data
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("[") and not _KEY.match(line):
            name = line[1:line.index("]")].strip()
            table = data
            for part in name.split("."):
                table = table.setdefault(part.strip('"'), {})
            continue
        m = _KEY.match(raw)
        if not m:
            raise ValueError(f"cannot parse line: {raw}")
        key = m.group(1)
        if key.startswith('"'):
            key = bytes(key[1:-1], "utf-8").decode("unicode_escape")
        table[key] = _parse_value(m.group(2))
    return data


def _dump_value(v) -> str:
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return repr(v)
    if isinstance(v, list):
        return "[" + ", ".join(_dump_value(x) for x in v) + "]"
    if "\\" in v and "'" not in v:
        return f"'{v}'"
    return json.dumps(v)


def _dump_key(k: str) -> str:
    return k if re.fullmatch(r"[A-Za-z0-9_-]+", k) else json.dumps(k)


def toml_dumps(data: dict) -> str:
    lines = []
    for section, values in data.items():
        if not isinstance(values, dict):
            continue
        plain = {k: v for k, v in values.items() if not isinstance(v, dict)}
        nested = {k: v for k, v in values.items() if isinstance(v, dict)}
        if plain or not nested:
            lines.append(f"[{section}]")
            lines += [f"{_dump_key(k)} = {_dump_value(v)}" for k, v in plain.items()]
            lines.append("")
        for name, sub in nested.items():
            lines.append(f"[{section}.{json.dumps(name)}]")
            lines += [f"{_dump_key(k)} = {_dump_value(v)}" for k, v in sub.items()]
            lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------- profiles

@dataclass
class Goal:
    name: str
    frames: int = 0
    seconds: float = 30.0
    input: str | None = None
    shots: list[int] = field(default_factory=list)
    expect: list[str] = field(default_factory=list)


@dataclass
class Profile:
    id: str
    data: dict

    @property
    def dir(self) -> Path:
        return PROFILES / self.id

    @property
    def work(self) -> Path:
        return WORK / self.id

    @property
    def exe(self) -> str:
        return self.data["game"]["exe"]

    @property
    def sha256(self) -> str:
        return self.data["game"].get("sha256", "")

    @property
    def guest_root(self) -> str:
        return self.data.get("guest", {}).get("root", "C:\\Game")

    @property
    def cd_label(self) -> str:
        return self.data.get("guest", {}).get("cd_label", "")

    @property
    def cd_folder(self) -> str:
        return self.data.get("guest", {}).get("cd_folder", "")

    @property
    def extra_entries(self) -> list[int]:
        return list(self.data.get("analysis", {}).get("extra_entries", []))

    def add_extra_entries(self, addresses: list[int]) -> list[int]:
        """Add guest addresses for the next build to translate, and save. Returns the new ones."""
        analysis = self.data.setdefault("analysis", {})
        have = list(analysis.get("extra_entries", []))
        added = [a for a in addresses if a not in have]
        if added:
            analysis["extra_entries"] = have + added
            self.save()
        return added

    @property
    def overrides(self) -> dict[int, dict]:
        """Guest address -> host-routine record, from [overrides."0x..."] tables."""
        return {int(k, 0): dict(v) for k, v in self.data.get("overrides", {}).items()}

    @property
    def licence_accepted(self) -> bool:
        """The owner's own decision, kept on their machine in work/<id>/local.json."""
        local = self.work / "local.json"
        return bool(local.exists() and json.loads(local.read_text()).get("licence_accepted"))

    def stand_ins_text(self) -> str:
        """The host's stand-in file: dll|export|convention|arguments|value per line."""
        lines = []
        for export, si in self.data.get("stand_ins", {}).items():
            value = si.get("returns", 0)
            if si.get("owner_accepts") and not self.licence_accepted:
                value = si.get("declined", 0)
            lines.append(f"{si['dll']}|{export}|{si.get('convention', 'stdcall')}|{int(si.get('args', 0))}|{int(value)}\n")
        return "".join(lines)

    @property
    def registry(self) -> dict:
        return self.data.get("registry", {})

    def game_folder(self) -> Path:
        local = self.work / "local.json"
        if not local.exists():
            raise FileNotFoundError(f"no game folder recorded for {self.id}: run `animus init` on this machine")
        return Path(json.loads(local.read_text())["game_folder"])

    def goals(self) -> list[Goal]:
        out = []
        gdir = self.dir / "goals"
        for p in sorted(gdir.glob("*.toml")) if gdir.exists() else []:
            g = toml_loads(p.read_text(encoding="utf-8"))
            inp = g.get("input")
            out.append(Goal(p.stem, int(g.get("frames", 0)), float(g.get("seconds", 30)),
                            str(gdir / inp) if inp else None, list(g.get("shots", [])), list(g.get("expect", []))))
        return out

    def goal(self, name: str) -> Goal:
        for g in self.goals():
            if g.name == name:
                return g
        raise KeyError(f"no goal {name!r} in {self.dir / 'goals'}")

    def save(self) -> None:
        self.dir.mkdir(parents=True, exist_ok=True)
        (self.dir / "profile.toml").write_text(toml_dumps(self.data), encoding="utf-8")


def load_profile(pid: str) -> Profile:
    path = PROFILES / pid / "profile.toml"
    if not path.exists():
        raise FileNotFoundError(f"no profile {pid!r} (expected {path})")
    return Profile(pid, toml_loads(path.read_text(encoding="utf-8")))


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


DEFAULT_GOALS = {
    "entry": {"seconds": 10, "expect": ["start"]},
    "window": {"seconds": 20, "expect": ["start", "user32:create_window"]},
    "first-frame": {"seconds": 30, "shots": [1], "expect": ["first-frame"]},
}


def create_profile(pid: str, game_folder: Path, exe: str, name: str | None = None) -> Profile:
    exe_path = game_folder / exe
    if not exe_path.exists():
        raise FileNotFoundError(exe_path)
    data = {
        "game": {"id": pid, "name": name or pid, "exe": exe, "sha256": sha256_file(exe_path)},
        "guest": {"root": "C:\\Game", "cd_label": ""},
        "analysis": {"extra_entries": []},
        "registry": {},
    }
    prof = Profile(pid, data)
    prof.save()
    gdir = prof.dir / "goals"
    gdir.mkdir(exist_ok=True)
    for gname, g in DEFAULT_GOALS.items():
        p = gdir / f"{gname}.toml"
        if not p.exists():
            p.write_text("\n".join(f"{k} = {_dump_value(v)}" for k, v in g.items()) + "\n", encoding="utf-8")
    prof.work.mkdir(parents=True, exist_ok=True)
    (prof.work / "local.json").write_text(json.dumps({"game_folder": str(game_folder.resolve())}))
    return prof
