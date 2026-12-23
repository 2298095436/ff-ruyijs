"""Measure the Linux offline CLI on a private, local RUYIBC recording."""

import argparse
from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import shutil
from statistics import median
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import perf_counter

from ruyijs.bytecode._native import library


def measure(directory, metrics, name, *args, capture=False):
    command = [sys.executable, "-B", "-m", "ruyijs.bytecode", *map(str, args)]
    with (directory / "result").open("w+b") as output:
        start = perf_counter()
        with subprocess.Popen(command, stdout=output) as child:
            _, status, usage = os.wait4(child.pid, 0)
            child.returncode = os.waitstatus_to_exitcode(status)
            elapsed = perf_counter() - start
            if child.returncode:
                raise subprocess.CalledProcessError(child.returncode, command)
        metrics[name].append((elapsed, usage.ru_maxrss, usage.ru_inblock))
        output.seek(0)
        if capture:
            return json.load(output)
        digest = hashlib.sha256()
        for chunk in iter(lambda: output.read(1 << 20), b""):
            digest.update(chunk)
        return digest.digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--stream", type=int)
    select = parser.add_mutually_exclusive_group()
    select.add_argument("--frame", type=int)
    select.add_argument("--task", type=int)
    select.add_argument("--start-op", type=int)
    parser.add_argument("--count", type=int, default=500_000)
    parser.add_argument("--sink", type=int)
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--cold-copy", action="store_true",
                        help="request eviction of a private copy before each full scan")
    args = parser.parse_args()
    if sys.platform != "linux" or args.repeat < 1:
        parser.error("requires Linux and --repeat >= 1")
    library()  # Compile a checkout once, outside the CLI timings.
    with TemporaryDirectory(prefix="ruyijs-input-") as tmp:
        path = args.file
        if args.cold_copy:
            path = Path(tmp) / "copy.rbc"
            with args.file.open("rb") as src, path.open("xb") as dst:
                shutil.copyfileobj(src, dst, 1 << 20)
                dst.flush()
                os.fsync(dst.fileno())
        benchmark(args, path)


def benchmark(args, path):
    choose = ["--stream", args.stream] if args.stream else []
    if args.frame:
        choose.extend(["--frame", args.frame])
    elif args.task:
        choose.extend(["--task", args.task])
    else:
        choose.extend(["--start-op", args.start_op or 1, "--count", args.count])
    sink = ["--sink", args.sink] if args.sink else []
    metrics = defaultdict(list)
    report = {"bytes": path.stat().st_size, "repeat": args.repeat,
              "cold_copy": args.cold_copy, "selection": choose}
    for _ in range(args.repeat):
        with TemporaryDirectory(prefix="ruyijs-bench-") as tmp:
            directory = Path(tmp)
            sidecar, window = directory / "trace.rbi", directory / "window.rbw"

            def run(name, *cmd, capture=False):
                if args.cold_copy and name in ("summary", "index", "hotspots"):
                    with path.open("rb") as src:
                        os.posix_fadvise(src.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
                return measure(directory, metrics, name, *cmd, capture=capture)

            summary = run("summary", "summary", path, capture=True)
            indexed = run("index", "index", path, "-o", sidecar, capture=True)
            indexed.pop("output")
            if summary != indexed:
                raise ValueError("index summary differs from sequential scan")
            source = [path, "--index", sidecar]
            run("windows", "windows", *source, "--limit", 20)
            full = run("hotspots", "hotspots", path)
            if full != run("indexed_hotspots", "hotspots", *source):
                raise ValueError("indexed hotspots differ from sequential scan")
            info = run("extract", "extract", *source, *choose, "-o", window, capture=True)
            counts = run("window_summary", "summary", window, capture=True)
            if (counts["events"] != info["events"] or counts["counts"].get("op", 0) != info["ops"]
                    or not counts["window"]):
                raise ValueError("window counts disagree")
            if args.frame is None and args.task is None and info["ops"] != args.count:
                raise ValueError("instruction count differs from selection")
            for cmd, extra in (("hotspots", []), ("taint", sink), ("slice", [*sink, "--fold"])):
                direct = run("direct_" + cmd, cmd, *source, *choose, *extra)
                separate = run("window_" + cmd, cmd, window, *extra)
                if direct != separate:
                    raise ValueError(f"{cmd} differs between indexed and standalone windows")
            report.update(events=summary["events"], ops=summary["counts"]["op"],
                          blocks=summary["blocks"], streams=summary["streams"],
                          window_first=info["first"], window_last=info["last"],
                          index_bytes=sidecar.stat().st_size, window_bytes=window.stat().st_size,
                          window_ops=info["ops"], window_events=info["events"])
    report["cli"] = {}
    for name, rows in metrics.items():
        seconds, rss, reads = zip(*rows)
        report["cli"][name] = dict(median_s=round(median(seconds), 4), peak_kib=max(rss),
                                   seconds=[round(t, 4) for t in seconds], input_blocks_512=list(reads))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
