"""Inspect a RUYIBC recording without starting a JS engine."""

import argparse
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from . import Trace
from ._native import Session


def _emit(value):
    print(json.dumps(value, ensure_ascii=True, allow_nan=False, separators=(",", ":")))


def _vault(trace, directory):
    directory.mkdir(mode=0o700)
    manifest = {"sources": [], "tasks": list(trace.tasks.values()), "scripts": [],
                "sites": trace.sites, "callers": list(trace.callers.values())}
    for source in trace.sources.values():
        row = source.metadata()
        if source.encoding != "missing":
            row["file"] = f"source-{source.id}.bin"
            with (directory / row["file"]).open("xb") as f:
                f.write(source.data)
        manifest["sources"].append(row)
    for (stream, ident), script in trace.scripts.items():
        name = f"script-{stream}-{ident}.bytecode"
        with (directory / name).open("xb") as f:
            f.write(script.code)
        row = {k: getattr(script, k) for k in script.__slots__ if k != "code"}
        manifest["scripts"].append(dict(row, file=name, stream=stream))
    with (directory / "manifest.json").open("x", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2, ensure_ascii=True)
        f.write("\n")


def _positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def _selection(p, *, listing=False):
    p.add_argument("--index", type=Path, help="use this sidecar (window selectors try FILE.rbi, "
                                             "then a temporary index)")
    p.add_argument("--stream", type=_positive, help="stream id (required for multi-stream ranges)")
    p.add_argument("--task", type=_positive, help="task id or its scheduling parent")
    p.add_argument("--frame", type=_positive, help="invocation id within a stream")
    p.add_argument("--script", type=_positive, help="script id within a stream")
    p.add_argument("--function", help="exact function name in the recording")
    if listing:
        p.add_argument("--tasks", action="store_true", help="only task entry frames")
        p.add_argument("--min-ops", type=int)
        p.add_argument("--max-ops", type=int)
        p.add_argument("--limit", type=int, default=20, help="top calls by inclusive JSOp count")
    else:
        p.add_argument("--occurrence", type=_positive, help="1-based matching invocation in entry order")
        p.add_argument("--first", type=_positive, help="first original event id, inclusive")
        p.add_argument("--last", type=_positive, help="last original event id, inclusive")
        p.add_argument("--start-op", type=_positive, help="1-based JSOp ordinal within this stream")
        p.add_argument("--count", type=_positive, help="number of JSOps from --start-op")


def _execute(command, path, **args):
    if command == "lineage":
        session = Session()
        session.run("summary", path)
        sys.stdout.buffer.write(session.query("lineage", args["id"]) + b"\n")
        return
    if command == "vault":
        trace = Trace(path)
        trace.summary()
        if trace.window:
            raise ValueError("use the original .rbc for the complete Script Vault and lineage")
        _vault(trace, args["directory"])
        return

    if command in {"index", "extract"}:
        output = args.pop("output")
        dest = args.pop("destination")
        if output and dest:
            raise ValueError("choose only one output path")
        if command == "extract" and not (output or dest):
            raise ValueError("provide a new window output path")
        args["output"] = output or dest or path.with_suffix(".rbi")
    call = any(args.get(k) is not None for k in ("task", "frame", "script", "function"))
    events = bool(args.get("first") or args.get("last"))
    ops = bool(args.get("start_op") or args.get("count"))
    if call + events + ops > 1:
        raise ValueError("choose one of a call, an event range or a JSOp range")
    if ops and not (args.get("start_op") and args.get("count")):
        raise ValueError("use --start-op together with --count")
    if events and args.get("last") and (args.get("first") or 1) > args["last"]:
        raise ValueError("--first must be no greater than --last")
    if args.get("occurrence") and not call:
        raise ValueError("--occurrence requires a call or task")
    if command == "extract" and not (call or events or ops):
        raise ValueError("choose a call, task or range to extract")
    if command == "windows" or call or events or ops or (command != "events" and args.get("stream")):
        if args.get("partial"):
            raise ValueError("--allow-partial requires a recording without window selectors")
        if args.get("index") is None:
            sidecar = path.with_suffix(".rbi")
            if not sidecar.exists() and not sidecar.is_symlink():
                with TemporaryDirectory(prefix="ruyijs-bytecode-") as tmp:
                    args["index"] = Path(tmp) / "trace.rbi"
                    Session().run("index", path, output=args["index"])
                    return _native(command, path, args)
            args["index"] = sidecar
    _native(command, path, args)


def _native(command, path, args):
    session = Session()
    write = sys.stdout.buffer.write
    if command == "events":
        for batch in session.events(path, **args):
            write(batch)
    elif command in {"taint", "slice"}:
        sink, sources, fold = args.pop("sink"), args.pop("input"), args.pop("fold", False)
        session.run("graph", path, **args)
        if command == "slice":
            for batch in session.batches(command, sink, sources, fold):
                write(batch)
        else:
            write(session.query(command, sink, sources) + b"\n")
    else:
        data = session.run(command, path, **args)
        if command in {"index", "extract"}:
            _emit(dict(json.loads(data), output=str(args["output"])))
        else:
            write(data + b"\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    def command(name, description):
        p = commands.add_parser(name, help=description)
        p.add_argument("file", type=Path)
        return p

    index = command("index", "validate a recording and build a new .rbi sidecar")
    windows = command("windows", "list calls and task entry frames from the index")
    _selection(windows, listing=True)
    extract = command("extract", "export a standalone .rbw with original event ids")
    for p in (index, extract):
        p.add_argument("destination", type=Path, nargs="?", help="new output path")
        p.add_argument("-o", "--output", type=Path, help="new output path")
    _selection(extract)

    summary = command("summary", "validate and count events")
    summary.add_argument("--allow-partial", dest="partial", action="store_true", help="report a partial prefix")
    _selection(summary)
    events = command("events", "decode a stream of events as JSON lines")
    events.add_argument("--kind", action="append", help="include this record kind (repeatable)")
    events.add_argument("--op", action="append", help="include this JSOp (repeatable)")
    events.add_argument("--limit", type=int)
    _selection(events)
    vault = command("vault", "extract original sources, lineage manifest and script bytes")
    vault.add_argument("directory", type=Path, help="new private output directory")
    lineage = command("lineage", "walk parents of a source or task")
    lineage.add_argument("id", type=_positive)
    hot = command("hotspots", "rank observed branch dispatch sites")
    hot.add_argument("--min-hits", type=int, default=3)
    hot.add_argument("--limit", type=int)
    _selection(hot)
    for name, help_text in (("slice", "extract dynamic IR for a sink"),
                            ("taint", "walk data dependencies backwards")):
        p = command(name, help_text)
        _selection(p)
        p.add_argument("--sink", type=_positive, help="op/native index, default last successful return "
                                                     "or last node in a window without returns")
        p.add_argument("--input", type=_positive, action="append", default=[], help="source index (repeatable)")
        p.add_argument("--max-nodes", type=_positive, default=1_000_000)
        if name == "slice":
            p.add_argument("--fold", action="store_true")

    args = vars(parser.parse_args())
    path = args.pop("file")
    try:
        _execute(path=path, **args)
    except BrokenPipeError:
        sys.stdout.close()
    except (OSError, ValueError, KeyError) as exc:
        parser.exit(2, f"{path}: {exc}\n")


if __name__ == "__main__":
    main()
