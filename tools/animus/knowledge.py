"""What the agent knows: the learned-fix log in the repository, then local knowledge sources.

The learned-fix log (knowledge/fixes.jsonl) holds one entry per fix, written so it applies to
any game: the symptom, what changed, and the test that covers it. Local sources are folders
listed in ~/.animus/knowledge.toml (outside the repository):

    sources = ['/path/to/notes', '/path/to/other']
"""

from __future__ import annotations

import json
import os
import re
import time
from pathlib import Path

from .profile import PROFILES, toml_loads

ROOT = Path(__file__).resolve().parents[2]
FIXES = ROOT / "knowledge" / "fixes.jsonl"
LOCAL_CONFIG = Path(os.path.expanduser("~")) / ".animus" / "knowledge.toml"
TEXT_SUFFIXES = {".md", ".txt", ".c", ".h", ".cpp", ".py", ".js", ".json", ".toml", ".rs", ".ts"}


def _game_words() -> set[str]:
    """Names of games with profiles: the fix log must stay free of them."""
    words = set()
    for p in PROFILES.glob("*/profile.toml"):
        data = toml_loads(p.read_text(encoding="utf-8"))
        g = data.get("game", {})
        words.add(p.parent.name.lower())
        if g.get("name"):
            words.add(str(g["name"]).lower())
        if g.get("exe"):
            words.add(Path(str(g["exe"])).stem.lower())
    return {w for w in words if len(w) >= 3}


def record_fix(symptom: str, change: str, test: str, files: list[str] | None = None, tags: list[str] | None = None) -> dict:
    text = " ".join([symptom, change, test] + (files or []) + (tags or [])).lower()
    named = sorted(w for w in _game_words() if re.search(rf"\b{re.escape(w)}\b", text))
    if named:
        raise ValueError(f"fix entries must not name a game; found: {', '.join(named)}")
    entry = {"time": time.strftime("%Y-%m-%dT%H:%M:%S"), "symptom": symptom, "change": change, "test": test,
             "files": files or [], "tags": tags or []}
    FIXES.parent.mkdir(parents=True, exist_ok=True)
    with open(FIXES, "a", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(entry) + "\n")
    return entry


def fixes() -> list[dict]:
    if not FIXES.exists():
        return []
    return [json.loads(line) for line in FIXES.read_text(encoding="utf-8").splitlines() if line.strip()]


def _terms(query: str) -> list[str]:
    return [t for t in re.split(r"[^A-Za-z0-9_!:.]+", query.lower()) if len(t) >= 2]


def _score(text: str, terms: list[str]) -> int:
    low = text.lower()
    return sum(low.count(t) for t in terms)


def local_sources() -> list[Path]:
    if not LOCAL_CONFIG.exists():
        return []
    data = toml_loads(LOCAL_CONFIG.read_text(encoding="utf-8"))
    return [Path(s) for s in data.get("sources", []) if Path(s).exists()]


def lookup(query: str, limit: int = 12, context: int = 2) -> dict:
    terms = _terms(query)
    out = {"query": query, "fixes": [], "sources": []}
    scored = [(_score(json.dumps(f), terms), f) for f in fixes()]
    out["fixes"] = [f for s, f in sorted(scored, key=lambda x: -x[0]) if s > 0][:limit]
    hits = []
    for root in local_sources():
        for dirpath, _dirs, files in os.walk(root):
            if any(part in (".git", "node_modules", "__pycache__") for part in Path(dirpath).parts):
                continue
            for name in files:
                p = Path(dirpath) / name
                if p.suffix.lower() not in TEXT_SUFFIXES:
                    continue
                try:
                    if p.stat().st_size > 2_000_000:
                        continue
                    lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
                except OSError:
                    continue
                for i, line in enumerate(lines):
                    s = _score(line, terms)
                    if s:
                        hits.append((s, str(p), i + 1, lines[max(0, i - context):i + context + 1]))
    hits.sort(key=lambda h: -h[0])
    out["sources"] = [{"file": f, "line": n, "text": "\n".join(t)} for _s, f, n, t in hits[:limit]]
    return out
