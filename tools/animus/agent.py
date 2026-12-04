"""The porting loop's commands: run a goal headless, diagnose the run, check for regressions.

A run lives in work/<id>/runs/<n>/: command.json, log.jsonl (the engine's event log),
stdout.txt, stderr.txt, result.json and any screenshots.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import time
from collections import Counter
from pathlib import Path

from .build import ROOT, build
from .profile import Goal, Profile, load_profile, sha256_file

# ---------------------------------------------------------------- run


def _next_run_dir(prof: Profile) -> Path:
    runs = prof.work / "runs"
    runs.mkdir(parents=True, exist_ok=True)
    n = 1 + max([int(p.name) for p in runs.iterdir() if p.name.isdigit()] or [0])
    d = runs / f"{n:04d}"
    d.mkdir()
    return d


def _registry_file(prof: Profile, run_dir: Path) -> Path | None:
    if not prof.registry:
        return None
    p = run_dir / "registry.txt"
    p.write_text("".join(f"{k}={v}\n" for k, v in prof.registry.items()), encoding="utf-8")
    return p


def build_profile(prof: Profile, target: str = "native") -> Path:
    game = prof.game_folder()
    exe = game / prof.exe
    if prof.sha256 and sha256_file(exe) != prof.sha256:
        raise RuntimeError(f"{exe} does not match the profile's SHA-256")
    binary, _stats = build(str(exe), str(prof.work / "build"), target, prof.extra_entries,
                         overrides=prof.overrides,
                         skip_dlls={str(s["dll"]).lower() for s in prof.data.get("stand_ins", {}).values()})
    if target == "web":
        from .web import stage

        out = stage(prof)
        for f in binary.parent.glob("animus.*"):
            if f.resolve() != (out / f.name).resolve():
                shutil.copy2(f, out / f.name)
        return out / "animus.mjs"
    return binary


def run_goal(pid: str, goal_name: str, target: str = "native", rebuild: bool = True) -> dict:
    prof = load_profile(pid)
    goal = prof.goal(goal_name)
    binary = build_profile(prof, target) if rebuild else (
        prof.work / "build" / target / ("animus-run.exe" if os.name == "nt" and target == "native" else
                                         "animus-run" if target == "native" else "animus.js"))
    run_dir = _next_run_dir(prof)
    log = run_dir / "log.jsonl"
    save = prof.work / "save"
    save.mkdir(parents=True, exist_ok=True)
    args = ["--game", str(prof.game_folder()), "--exe", prof.exe, "--save", str(save),
            "--guest-root", prof.guest_root, "--log", str(log)]
    if prof.cd_label:
        args += ["--cd-label", prof.cd_label]
    if prof.cd_folder:
        args += ["--cd-folder", prof.cd_folder]
    hosts = [f"seconds={goal.seconds}", f"shots_dir={run_dir}"]
    if goal.frames:
        hosts.append(f"frames={goal.frames}")
    if goal.shots:
        hosts.append("shots=" + ",".join(str(s) for s in goal.shots))
    if goal.input:
        hosts.append(f"input={goal.input}")
    stand_ins = prof.stand_ins_text()
    if stand_ins:
        (run_dir / "stand_ins.txt").write_text(stand_ins, encoding="utf-8")
        hosts.append(f"stand_ins={run_dir / 'stand_ins.txt'}")
    reg = _registry_file(prof, run_dir)
    if reg:
        hosts.append(f"registry={reg}")
    for h in hosts:
        args += ["--host", h]
    cmd = ([str(binary)] if target == "native" else ["node", str(binary)]) + args
    (run_dir / "command.json").write_text(json.dumps({"goal": goal_name, "target": target, "command": cmd}, indent=1))
    start = time.time()
    timed_out = False
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=goal.seconds + 60, cwd=run_dir)
        code, out, err = r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired as e:
        timed_out = True
        code, out, err = None, e.stdout or b"", e.stderr or b""
    (run_dir / "stdout.txt").write_bytes(out)
    (run_dir / "stderr.txt").write_bytes(err)
    result = {"goal": goal_name, "exit_code": code, "timed_out": timed_out, "seconds": round(time.time() - start, 2),
              "run_dir": str(run_dir)}
    (run_dir / "result.json").write_text(json.dumps(result, indent=1))   # the diagnosis reads it
    diag = diagnose_run(run_dir, goal)
    result["diagnosis"] = diag
    (run_dir / "result.json").write_text(json.dumps(result, indent=1))
    if diag["outcome"] == "goal-reached":
        _record_pass(prof, goal_name, run_dir)
    return result


def _record_pass(prof: Profile, goal: str, run_dir: Path) -> None:
    p = prof.work / "goals_passed.json"
    passed = json.loads(p.read_text()) if p.exists() else {}
    passed[goal] = run_dir.name
    p.write_text(json.dumps(passed, indent=1))


def seed(pid: str, addresses: list[int] | None = None, run_no: str | None = None) -> dict:
    """Add guest addresses for the next build to translate. With none given, take the target
    of the last run's dispatch miss: code reached only at run time, which the next build covers."""
    prof = load_profile(pid)
    addrs = list(addresses or [])
    if not addrs:
        run_dir = prof.work / "runs" / f"{int(run_no):04d}" if run_no else last_run_dir(pid)
        cmd = json.loads((run_dir / "command.json").read_text())
        diag = diagnose_run(run_dir, prof.goal(cmd["goal"]))
        if diag["outcome"] == "dispatch-miss" and diag.get("fatal", {}).get("addr"):
            addrs.append(diag["fatal"]["addr"])
    added = prof.add_extra_entries(addrs)
    return {"added": [f"0x{a:08x}" for a in added],
            "extra_entries": [f"0x{a:08x}" for a in prof.extra_entries]}


# ---------------------------------------------------------------- diagnose


def _events(run_dir: Path) -> list[dict]:
    out = []
    log = run_dir / "log.jsonl"
    if log.exists():
        for line in log.read_text(errors="replace").splitlines():
            try:
                out.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return out


def _fatal(run_dir: Path) -> dict | None:
    err = run_dir / "stderr.txt"
    if not err.exists():
        return None
    for line in err.read_text(errors="replace").splitlines():
        if '"event":"fatal"' in line:
            try:
                return json.loads(line)
            except json.JSONDecodeError:
                return {"kind": "unknown", "raw": line}
    return None


def _event_matches(ev: dict, want: str) -> bool:
    kind, _, key = want.partition(":")
    if ev.get("event") != kind:
        return False
    return not key or (isinstance(ev.get("data"), dict) and key in ev["data"])


def diagnose_run(run_dir: Path, goal: Goal | None = None) -> dict:
    events = _events(run_dir)
    fatal = _fatal(run_dir)
    result = json.loads((run_dir / "result.json").read_text()) if (run_dir / "result.json").exists() else {}
    kinds = Counter(e.get("event") for e in events)
    hints = []
    missing_files = [e["data"]["open"] for e in events
                     if e.get("event") == "file" and isinstance(e.get("data"), dict) and e["data"].get("found") is False]
    if missing_files:
        hints.append({"missing_files": sorted(set(missing_files))[:20]})
    missing_reg = [e["data"].get("query") or e["data"].get("open") for e in events
                   if e.get("event") == "registry" and isinstance(e.get("data"), dict) and e["data"].get("found") is False]
    if missing_reg:
        hints.append({"missing_registry": sorted(set(x for x in missing_reg if x))[:20]})
    boxes = [e["data"] for e in events if e.get("event") == "message-box"]
    if boxes:
        hints.append({"message_boxes": boxes[-5:]})
    unsupported_com = [e["data"] for e in events if e.get("event") in ("ddraw", "com") and isinstance(e.get("data"), dict)
                       and (e["data"].get("supported") is False or e["data"].get("class", 1) is None or
                            e["data"].get("found") is False)]
    if unsupported_com:
        hints.append({"unsupported_com": unsupported_com[-10:]})
    shots = sorted(str(p) for p in run_dir.glob("frame_*.ppm"))

    diag = {"outcome": "", "detail": "", "frames": 0, "events": dict(kinds), "hints": hints, "screenshots": shots}
    for e in events:
        if e.get("event") in ("run-end",) and isinstance(e.get("data"), dict):
            diag["frames"] = e["data"].get("frames", 0)
    if goal and goal.expect and all(any(_event_matches(e, w) for e in events) for w in goal.expect):
        diag["outcome"] = "goal-reached"
        diag["detail"] = f"all expected events seen: {goal.expect}"
        return diag
    if fatal:
        kind = fatal.get("kind", "unknown")
        diag["fatal"] = fatal
        detail = fatal.get("detail", "")
        if kind == "unimplemented-import":
            diag["outcome"], diag["detail"] = "unimplemented-import", detail
        elif kind == "unimplemented-method":
            diag["outcome"], diag["detail"] = "unimplemented-method", detail
        elif kind == "dispatch-miss":
            diag["outcome"] = "dispatch-miss"
            diag["detail"] = f"target 0x{fatal.get('addr', 0):08x} from {detail}"
        elif kind == "trap" and detail.startswith("unsupported:"):
            diag["outcome"] = "unsupported-instruction"
            diag["detail"] = f"0x{fatal.get('addr', 0):08x}: {detail[len('unsupported:'):].strip()}"
        else:
            diag["outcome"] = "crash"
            diag["detail"] = f"{kind} at 0x{fatal.get('addr', 0):08x}: {detail}"
        diag["guest_stack"] = [f"0x{a:08x}" for a in fatal.get("stack", [])]
        return diag
    code = result.get("exit_code")
    if isinstance(code, int) and code < 0:
        # Killed by a signal with no fatal event: the host itself crashed, not the guest.
        diag["outcome"] = "crash"
        diag["detail"] = f"the host process was killed by signal {-code} before the guest reported anything"
        return diag
    exits = [e for e in events if e.get("event") == "exit"]
    if exits and not result.get("timed_out"):
        diag["outcome"] = "early-exit"
        diag["detail"] = json.dumps(exits[-1].get("data"))
        return diag
    samples = [e["data"].get("stack", []) for e in events if e.get("event") == "hang-sample" and isinstance(e.get("data"), dict)]
    if samples:
        from collections import Counter as _C
        counts = _C(a for s in samples for a in s[:4])
        diag["hot_return_addresses"] = [f"0x{a:08x} x{n}" for a, n in counts.most_common(8)]
    if result.get("timed_out") or kinds.get("run-end"):
        if not kinds.get("first-frame"):
            diag["outcome"] = "no-frames" if kinds.get("user32") else "hang"
            diag["detail"] = "no frame was presented" if kinds.get("user32") else "no window and no frame"
        else:
            diag["outcome"] = "goal-not-reached"
            diag["detail"] = f"expected {goal.expect if goal else []}"
        return diag
    diag["outcome"] = "unknown"
    diag["detail"] = f"exit code {result.get('exit_code')}"
    return diag


def last_run_dir(pid: str) -> Path:
    prof = load_profile(pid)
    runs = sorted((prof.work / "runs").glob("[0-9]*"))
    if not runs:
        raise FileNotFoundError(f"no runs for {pid}")
    return runs[-1]


# ---------------------------------------------------------------- check


def check(pid: str | None = None, engine_tests: bool = True) -> dict:
    report = {"engine_tests": None, "goals": {}}
    if engine_tests:
        import sys
        r = subprocess.run([sys.executable, "-m", "pytest", "-q", "-x"], cwd=ROOT, capture_output=True, text=True)
        report["engine_tests"] = {"passed": r.returncode == 0, "summary": r.stdout.strip().splitlines()[-1:]}
    if pid:
        prof = load_profile(pid)
        p = prof.work / "goals_passed.json"
        passed = json.loads(p.read_text()) if p.exists() else {}
        first = True
        for goal in passed:
            res = run_goal(pid, goal, rebuild=first)
            first = False
            report["goals"][goal] = res["diagnosis"]["outcome"] == "goal-reached"
    report["regressions"] = [g for g, ok in report["goals"].items() if not ok] + (
        ["engine_tests"] if report["engine_tests"] and not report["engine_tests"]["passed"] else [])
    return report


def compare(before: dict, after: dict) -> str:
    """Is `after` a step forward from `before`? Used after each fix."""
    order = ["hang", "unknown", "crash", "unsupported-instruction", "dispatch-miss", "unimplemented-method",
             "unimplemented-import", "early-exit", "no-frames", "goal-not-reached", "goal-reached"]
    b, a = before.get("outcome", "unknown"), after.get("outcome", "unknown")
    if a == "goal-reached":
        return "goal-reached"
    if b == a and before.get("detail") == after.get("detail"):
        return "same"
    if b == a or order.index(a) >= order.index(b):
        return "progress" if after.get("detail") != before.get("detail") else "same"
    return "regression"

# ---------------------------------------------------------------- status


def status(pid: str) -> dict:
    prof = load_profile(pid)
    passed_file = prof.work / "goals_passed.json"
    passed = json.loads(passed_file.read_text()) if passed_file.exists() else {}
    runs = sorted((prof.work / "runs").glob("[0-9]*")) if (prof.work / "runs").exists() else []
    last = None
    if runs and (runs[-1] / "result.json").exists():
        r = json.loads((runs[-1] / "result.json").read_text())
        last = {"run": runs[-1].name, "goal": r.get("goal"), "outcome": r["diagnosis"]["outcome"],
                "detail": r["diagnosis"]["detail"]}
    goals = [g.name for g in prof.goals()]
    nxt = next((g for g in goals if g not in passed), None)
    return {"game": prof.data["game"].get("name", pid), "goals": goals, "passed": sorted(passed), "next": nxt,
            "runs": len(runs), "last_run": last}
