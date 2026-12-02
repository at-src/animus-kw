"""Command-line entry point: `animus <command> ...`."""

import argparse
import sys

from . import __version__


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="animus", description="Port 32-bit Windows games to the browser.")
    parser.add_argument("--version", action="version", version=f"animus {__version__}")
    sub = parser.add_subparsers(dest="command", metavar="<command>")

    p = sub.add_parser("survey", help="check whether an executable can be ported")
    p.add_argument("path", help="game folder or executable")
    p.add_argument("--json", action="store_true", help="print the report as JSON")
    p.set_defaults(run=_cmd_survey)

    p = sub.add_parser("analyse", help="find functions in an executable and write image.json")
    p.add_argument("exe", help="the game executable")
    p.add_argument("-o", "--out", default="image.json", help="output path (default image.json)")
    p.add_argument("--entry", action="append", type=lambda s: int(s, 0), default=[],
                   help="an extra function entry point (repeatable); hex with 0x")
    p.set_defaults(run=_cmd_analyse)

    return parser


def _cmd_analyse(args) -> int:
    from .analyse import write_image_json

    data = write_image_json(args.exe, args.out, extra_entries=args.entry)
    print(f"{len(data['functions'])} functions, {len(data['errors'])} decode errors -> {args.out}")
    return 0


def _cmd_survey(args) -> int:
    from .survey import run_survey_command

    return run_survey_command(args.path, as_json=args.json)


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not getattr(args, "run", None):
        parser.print_help()
        return 1
    return args.run(args)


if __name__ == "__main__":
    sys.exit(main())
