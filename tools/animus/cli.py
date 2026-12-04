"""Command-line entry point: `animus <command> ...`."""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

from . import __version__


def _hex(s: str) -> int:
    return int(s, 0)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="animus", description="Port 32-bit Windows games to the browser.")
    parser.add_argument("--version", action="version", version=f"animus {__version__}")
    sub = parser.add_subparsers(dest="command", metavar="<command>")

    p = sub.add_parser("survey", help="check whether an executable can be ported")
    p.add_argument("path", help="game folder or executable")
    p.add_argument("--json", action="store_true", help="print the report as JSON")
    p.set_defaults(run=_cmd_survey)

    p = sub.add_parser("init", help="create a profile for a game folder on this machine")
    p.add_argument("folder", help="the installed game folder")
    p.add_argument("--id", required=True, help="profile id (lower case, no spaces)")
    p.add_argument("--exe", help="the game executable inside the folder (default: picked by the survey)")
    p.add_argument("--name", help="display name")
    p.set_defaults(run=_cmd_init)

    p = sub.add_parser("analyse", help="find functions in an executable and write image.json")
    p.add_argument("exe", help="the game executable")
    p.add_argument("-o", "--out", default="image.json", help="output path (default image.json)")
    p.add_argument("--entry", action="append", type=_hex, default=[], help="an extra function entry point")
    p.set_defaults(run=_cmd_analyse)

    p = sub.add_parser("translate", help="translate an executable's functions to C")
    p.add_argument("exe", help="the game executable")
    p.add_argument("-o", "--out", default="gen", help="output folder (default gen)")
    p.add_argument("--entry", action="append", type=_hex, default=[], help="an extra function entry point")
    p.set_defaults(run=_cmd_translate)

    p = sub.add_parser("build", help="analyse, translate and compile a profile's game")
    p.add_argument("id")
    p.add_argument("--target", choices=["native", "node", "web"], default="native")
    p.set_defaults(run=_cmd_build)

    p = sub.add_parser("run", help="run a goal headless and diagnose the result")
    p.add_argument("id")
    p.add_argument("--goal", default="entry")
    p.add_argument("--target", choices=["native", "node"], default="native")
    p.add_argument("--no-build", action="store_true", help="reuse the last build")
    p.set_defaults(run=_cmd_run)

    p = sub.add_parser("diagnose", help="diagnose a run (default: the last one)")
    p.add_argument("id")
    p.add_argument("--run", dest="run_no", help="run number")
    p.set_defaults(run=_cmd_diagnose)

    p = sub.add_parser("scaffold", help="add a host stub for a missing import")
    p.add_argument("import_name", help="dll!Name, as a diagnosis reports it")
    p.add_argument("--id", help="profile whose image.json gives the argument count")
    p.add_argument("--args", type=int, help="argument count, when it cannot be read from the game")
    p.set_defaults(run=_cmd_scaffold)

    p = sub.add_parser("seed", help="add addresses for the next build to translate (default: the last run's dispatch miss)")
    p.add_argument("id")
    p.add_argument("addr", nargs="*", type=_hex, help="guest addresses; omit to use the last run")
    p.add_argument("--run", dest="run_no", help="run number (default: the last run)")
    p.set_defaults(run=_cmd_seed)

    p = sub.add_parser("learn", help="record a fix in the learned-fix log")
    p.add_argument("--symptom", required=True)
    p.add_argument("--change", required=True)
    p.add_argument("--test", required=True, help="the test that covers the fix")
    p.add_argument("--file", action="append", default=[])
    p.add_argument("--tag", action="append", default=[])
    p.set_defaults(run=_cmd_learn)

    p = sub.add_parser("lookup", help="search the learned-fix log, then local knowledge sources")
    p.add_argument("query", nargs="+")
    p.set_defaults(run=_cmd_lookup)

    p = sub.add_parser("check", help="rerun the engine tests and every goal a game has passed")
    p.add_argument("id", nargs="?")
    p.add_argument("--no-tests", action="store_true")
    p.set_defaults(run=_cmd_check)

    p = sub.add_parser("status", help="goals passed, the next goal and the last run")
    p.add_argument("id")
    p.set_defaults(run=_cmd_status)

    p = sub.add_parser("setup", help="install the toolchains into third_party/ (Emscripten, Node helpers)")
    p.set_defaults(run=_cmd_setup)

    p = sub.add_parser("serve", help="serve a profile's browser build")
    p.add_argument("id")
    p.add_argument("--port", type=int, default=8080)
    p.set_defaults(run=_cmd_serve)

    return parser


def _print(obj) -> None:
    print(json.dumps(obj, indent=2, default=str))


def _cmd_survey(args) -> int:
    from .survey import run_survey_command

    return run_survey_command(args.path, as_json=args.json)


def _cmd_init(args) -> int:
    from .profile import create_profile
    from .survey import survey

    folder = Path(args.folder)
    exe = args.exe
    reports = survey(str(folder))
    if not exe:
        exes = [r for r in reports if not r.is_dll and r.verdict != "STOP"]
        if not exes:
            print("no portable executable found; run `animus survey` for details")
            return 1
        exe = os.path.relpath(exes[0].path, folder)
    report = next((r for r in reports if os.path.samefile(r.path, folder / exe)), None)
    if report and report.verdict == "STOP":
        print(f"{exe}: STOP: " + "; ".join(report.reasons))
        return 1
    prof = create_profile(args.id, folder, exe, args.name)
    _print({"profile": str(prof.dir), "exe": exe, "sha256": prof.sha256,
            "verdict": report.verdict if report else None, "goals": [g.name for g in prof.goals()]})
    return 0


def _cmd_analyse(args) -> int:
    from .analyse import write_image_json

    data = write_image_json(args.exe, args.out, extra_entries=args.entry)
    print(f"{len(data['functions'])} functions, {len(data['errors'])} decode errors -> {args.out}")
    return 0


def _cmd_translate(args) -> int:
    from .analyse import analyse_pe
    from .pe import PEFile
    from .x86.translate import program_from_analysis, translate_program

    pe = PEFile.load(args.exe)
    analyser = analyse_pe(pe, extra_entries=args.entry)
    program, functions = program_from_analysis(pe, analyser)
    files, stats = translate_program(program, functions)
    os.makedirs(args.out, exist_ok=True)
    for name, text in files.items():
        with open(os.path.join(args.out, name), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    print(f"{stats['functions']} functions, {stats['instructions']} instructions, {len(files)} files -> {args.out}")
    if stats["unsupported"]:
        top = sorted(stats["unsupported"].items(), key=lambda kv: -kv[1])[:15]
        print("unsupported: " + ", ".join(f"{k} x{v}" for k, v in top))
    return 0


def _cmd_build(args) -> int:
    from .agent import build_profile
    from .profile import load_profile

    print(build_profile(load_profile(args.id), args.target))
    return 0


def _cmd_run(args) -> int:
    from .agent import run_goal

    result = run_goal(args.id, args.goal, args.target, rebuild=not args.no_build)
    _print(result)
    return 0 if result["diagnosis"]["outcome"] == "goal-reached" else 1


def _cmd_diagnose(args) -> int:
    from .agent import diagnose_run, last_run_dir
    from .profile import load_profile

    prof = load_profile(args.id)
    run_dir = prof.work / "runs" / f"{int(args.run_no):04d}" if args.run_no else last_run_dir(args.id)
    cmd = json.loads((run_dir / "command.json").read_text())
    goal = prof.goal(cmd["goal"])
    _print(diagnose_run(run_dir, goal))
    return 0


def _cmd_scaffold(args) -> int:
    from .profile import load_profile
    from .scaffold import scaffold

    if "!" not in args.import_name:
        print("expected dll!Name")
        return 2
    dll, name = args.import_name.split("!", 1)
    image = load_profile(args.id).work / "build" / "gen" / "image.json" if args.id else None
    _print(scaffold(dll, name, image, args.args))
    return 0


def _cmd_seed(args) -> int:
    from .agent import seed

    _print(seed(args.id, args.addr, args.run_no))
    return 0


def _cmd_learn(args) -> int:
    from .knowledge import record_fix

    try:
        _print(record_fix(args.symptom, args.change, args.test, args.file, args.tag))
    except ValueError as e:
        print(e)
        return 2
    return 0


def _cmd_lookup(args) -> int:
    from .knowledge import lookup

    _print(lookup(" ".join(args.query)))
    return 0


def _cmd_check(args) -> int:
    from .agent import check

    report = check(args.id, engine_tests=not args.no_tests)
    _print(report)
    return 1 if report["regressions"] else 0


def _cmd_status(args) -> int:
    from .agent import status

    _print(status(args.id))
    return 0


def _cmd_setup(args) -> int:
    from .setup import setup

    return setup()


def _cmd_serve(args) -> int:
    from .web import serve

    return serve(args.id, args.port)


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not getattr(args, "run", None):
        parser.print_help()
        return 1
    return args.run(args)


if __name__ == "__main__":
    sys.exit(main())
