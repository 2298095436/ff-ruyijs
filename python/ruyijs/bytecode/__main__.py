"""Inspect a RUYIBC recording without starting a JS engine."""

import argparse
from collections import Counter
import json
from pathlib import Path

from . import Analysis, Trace, dispatchers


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    def command(name, description):
        p = commands.add_parser(name, help=description)
        p.add_argument("file", type=Path)
        return p

    summary = command("summary", "validate and count events")
    summary.add_argument("--allow-partial", action="store_true", help="report a partial prefix")
    events = command("events", "decode a stream of events as JSON lines")
    events.add_argument("--kind", action="append", help="include this record kind (repeatable)")
    events.add_argument("--op", action="append", help="include this JSOp (repeatable)")
    events.add_argument("--stream", type=int)
    events.add_argument("--limit", type=int)
    vault = command("vault", "extract original sources, lineage manifest and script bytes")
    vault.add_argument("directory", type=Path, help="new private output directory")
    lineage = command("lineage", "walk parents of a source or task")
    lineage.add_argument("id", type=int)
    hot = command("hotspots", "rank observed branch dispatch sites")
    hot.add_argument("--min-hits", type=int, default=3)
    for name, help_text in (("slice", "extract dynamic IR for a sink"),
                            ("taint", "walk data dependencies backwards")):
        p = command(name, help_text)
        p.add_argument("--sink", type=int, help="op/native index, default last successful return")
        p.add_argument("--input", type=int, action="append", default=[], help="source index (repeatable)")
        p.add_argument("--max-nodes", type=int, default=1_000_000)
        if name == "slice":
            p.add_argument("--fold", action="store_true")

    args = parser.parse_args()
    trace = Trace(args.file, allow_partial=getattr(args, "allow_partial", False))
    try:
        if args.command == "summary":
            counts = Counter()
            ops = Counter()
            for event in trace:
                counts[event["kind"]] += 1
                if event["kind"] == "op":
                    ops[event["op"]] += 1
            _emit({"status": trace.status, "options": trace.options, "seed": trace.seed,
                   "blocks": trace.blocks, "streams": len(trace.streams), "counts": counts,
                   "top_ops": ops.most_common(20), "stats": trace.stats})
        elif args.command == "events":
            count = 0
            for e in trace:
                if ((args.kind and e["kind"] not in args.kind) or
                        (args.op and e.get("op") not in args.op) or
                        (args.stream and e["stream"] != args.stream)):
                    continue
                if args.limit is None or count < args.limit:
                    _emit(e)
                    count += 1
        elif args.command == "hotspots":
            _emit(dispatchers(trace, min_hits=args.min_hits))
        elif args.command in {"vault", "lineage"}:
            for _ in trace:
                pass
            if args.command == "vault":
                _vault(trace, args.directory)
            else:
                _emit(list(trace.lineage(args.id)))
        else:
            graph = Analysis(trace, max_nodes=args.max_nodes)
            if args.command == "taint":
                _emit(graph.taint(args.sink, sources=args.input))
            else:
                for row in graph.slice(args.sink, stop_at=args.input, fold=args.fold):
                    _emit(row)
    except (OSError, ValueError, KeyError) as exc:
        parser.exit(2, f"{args.file}: {exc}\n")


if __name__ == "__main__":
    main()
