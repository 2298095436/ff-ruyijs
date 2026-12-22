"""Linux keypath regression checks for a source build or installed wheel."""

import argparse
from collections import Counter
from contextlib import contextmanager
import json
import os
from pathlib import Path
import tempfile
from unittest.mock import patch

from ruyijs import Context, Engine


PREFIX = "RUYIJS_KEYPATH_"
ORIGIN = "https://offline.invalid/"
TARGET = ORIGIN + "target.js"
NOISE = ORIGIN + "noise.js"
HOT = """(() => {
  function step(x) { return x + 1 }
  let n = 0;
  for (let i = 0; i < 100000; ++i) n = step(n);
  return n;
})()"""


@contextmanager
def settings(path, **options):
    values = {"TRACE": "1", "FILE": str(path), "SCRIPTS": "*/target.js", **options}
    with patch.dict(os.environ):
        for key in list(os.environ):
            if key.startswith(PREFIX) or key == "RUYIJS_SHELL":
                del os.environ[key]
        os.environ.update({PREFIX + k: str(v) for k, v in values.items() if v is not None})
        yield


@contextmanager
def session(path, **options):
    with settings(path, **options), Context(timeout=10) as ctx:
        process = ctx._process
        yield ctx
    assert ctx.closed and process.returncode == 0, process.returncode


def events(path, *, limit=8 * 1024 * 1024, max_count=50000, reason=None):
    assert 0 < path.stat().st_size <= limit
    assert path.stat().st_mode & 0o077 == 0
    rows = [json.loads(line) for line in path.read_text().splitlines()]
    assert 0 < len(rows) <= max_count
    if reason:
        assert rows.pop() == {"kind": "truncated", "reason": reason}
    for index, row in enumerate(rows, 1):
        assert row["span_id"] == index, row
        parent = row["parent_span_id"]
        assert 0 <= parent < index, row
        trigger = row["trigger_span_id"]
        assert 0 <= trigger < index, row
        if trigger:
            assert (row["kind"], row["name"]) == ("resume", "event"), row
            assert rows[trigger - 1]["trace_id"] == row["trace_id"], row
        if parent:
            assert rows[parent - 1]["trace_id"] == row["trace_id"], row
        else:
            assert row["kind"] == "script" and row["trace_id"] == index, row
        if row["kind"] == "resume":
            scheduled = rows[parent - 1]
            assert scheduled["kind"] == "schedule" and row["name"] == scheduled["name"], row
    return rows


def ancestry(rows, row):
    chain = []
    while row["parent_span_id"]:
        row = rows[row["parent_span_id"] - 1]
        chain.append((row["kind"], row["name"]))
    return chain


def check_disabled(directory):
    for flag in (None, "0", "false"):
        path = directory / f"off-{flag}"
        with session(path, TRACE=flag) as ctx:
            assert ctx.shell.name == "js"
            assert ctx.eval("Date.now() > 0", filename=TARGET)
            maps = Path(f"/proc/{ctx._process.pid}/maps").read_text()
            assert "ruyijs-keypath" not in maps
            assert b"RUYIJS_KEYPATH_" not in ctx.shell.read_bytes()
        assert not path.exists()
    for case, opts in [
        ("miss", {"SCRIPTS": "*/other.js"}),
        ("empty", {"SCRIPTS": ""}),
        ("future", {"START_MS": 600000}),
        ("invalid", {"MAX_EVENTS": -1}),
    ]:
        path = directory / case
        with session(path, **opts) as ctx:
            assert ctx.eval("eval('1+1')", filename=TARGET) == 2
        assert not path.exists()


def check_chains(directory):
    path = directory / "chains.jsonl"
    with session(path) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.put_resource(TARGET, """
            window.done = [];
            navigator.userAgent; document.title; performance.now(); Date.now();
            new Date(); Math.random(); crypto.getRandomValues(new Uint8Array(1));
            JSON.stringify({}); new TextEncoder().encode('x'); atob(btoa('x'));
            eval('queueMicrotask(() => setTimeout(() => {navigator.platform; done.push(1)}, 10))');
            window.later = new Function('return navigator.language');
            addEventListener('signal', () => { document.URL; done.push(2) });
            window.pending = new Promise(resolve => { window.finish = resolve });
            pending.then(() => { navigator.hardwareConcurrency; done.push(3) });
            (async () => { await pending; document.readyState; done.push(4) })();
            window.body = new Blob(["Promise.resolve().then(() => postMessage(JSON.stringify(5)))"]);
        """)
        ctx.put_resource(NOISE, """
            navigator.vendor; window.ignored = 0;
            addEventListener('signal', () => { navigator.appCodeName; ignored++ });
            dispatchEvent(new Event('signal'));
            finish();
            Promise.resolve().then(() => { navigator.appName; ignored++ });
            setTimeout(() => {navigator.productSub; ignored++}, 10);
            window.w = new Worker(URL.createObjectURL(body));
            w.onmessage = e => { done.push(Number(e.data)); w.terminate() };
        """)
        result = ctx.load_page(ORIGIN, '<script src="/target.js"></script><script src="/noise.js"></script>')
        assert result["scripts"] == 2, result
        ctx.advance(3000, max_tasks=10000, max_wall_ms=6000)
        assert ctx.eval("later()")
        result = ctx.eval("[done.sort().join(''), ignored]")
        assert result == ["12345", 3], result
    rows = events(path)
    assert {r["trace_id"] for r in rows} == {1}
    assert rows[0]["url"] == TARGET
    names = {r["name"] for r in rows}
    assert not names.intersection({"Navigator.vendor", "Navigator.appCodeName",
                                   "Navigator.appName", "Navigator.productSub"})
    assert {"Navigator.userAgent", "Document.title", "performance.now", "Date.now",
            "new Date", "Math.random", "crypto.getRandomValues", "JSON.stringify",
            "TextEncoder.encode", "atob", "btoa"} <= names, names
    assert "ion.disabled" not in names
    expected = {
        "Navigator.language": [("derive", "Function")],
        "Navigator.platform": [("resume", "timeout"), ("schedule", "timeout"),
                               ("resume", "promise"), ("schedule", "promise"), ("derive", "eval")],
        "Document.URL": [("resume", "event")],
        "Navigator.hardwareConcurrency": [("resume", "promise")],
        "Document.readyState": [("resume", "promise")],
    }
    for name, chain in expected.items():
        assert any(r["name"] == name and ancestry(rows, r)[:len(chain)] == chain for r in rows), name
    worker = [r for r in rows if r["pid"] != rows[0]["pid"] and r["name"] == "JSON.stringify"]
    assert len(worker) == 1
    assert ancestry(rows, worker[0]) == [
        ("resume", "promise"), ("schedule", "promise"), ("script", "child"),
        ("resume", "worker"), ("schedule", "worker"), ("derive", "blob"), ("script", "root")]
    print("Script and worker chains", Counter(r["kind"] for r in rows))


def check_derived_and_pending(directory):
    path = directory / "derived.jsonl"
    with session(path) as ctx:
        ctx.eval("""
            window.unrelated = new Promise(res => { window.resolveNoise = res });
            unrelated.then(() => { navigator.vendor; window.noise = 1 });
        """, filename=NOISE)
        ctx.eval("""
            resolveNoise();
            new Function('return JSON.parse(JSON.stringify(1))')();
            (0, eval)('decodeURIComponent(encodeURIComponent("a b"))');
            new TextDecoder().decode(new TextEncoder().encode(decodeURI(encodeURI("x"))));
            Promise.resolve().then(() => navigator.language).then(() => {
              document.title;
              return Promise.resolve(7);
            }).then(x => { window.answer = x });
        """, filename=TARGET)
        assert ctx.eval("[answer, noise]") == [7, 1]
    rows = events(path)
    names = {r["name"] for r in rows}
    assert "Navigator.vendor" not in names
    assert {"TextEncoder.encode", "TextDecoder.decode", "encodeURI", "decodeURI"} <= names
    for name, source in (("JSON.stringify", "Function"), ("JSON.parse", "Function"),
                         ("encodeURIComponent", "eval"), ("decodeURIComponent", "eval")):
        row = next(r for r in rows if r["name"] == name)
        assert ancestry(rows, row) == [("derive", source), ("script", "root")], row
    second = next(r for r in rows if r["name"] == "Document.title")
    assert ancestry(rows, second) == [
        ("resume", "promise"), ("schedule", "promise"), ("resume", "promise"),
        ("schedule", "promise"), ("script", "root")]


def check_shared_callsite(directory):
    path = directory / "shared.jsonl"
    with session(path) as ctx:
        ctx.eval("""
            window.calls = 0;
            function shared() { eval('navigator.vendor; calls++') }
            function bridge() { shared() }
            addEventListener("nested", () => { navigator.productSub; bridge() });
        """, filename=NOISE)
        ctx.eval("""
            window.reenter = () => bridge();
            bridge();
            dispatchEvent(new Event("nested"));
            navigator.language;
        """, filename=TARGET)
        assert ctx.eval("shared(); reenter(); shared(); calls", filename=NOISE) == 5
    rows = events(path)
    # All five calls share the same direct eval site. Only the target and
    # its exported function, called later through two helpers, own this read.
    reads = [row for row in rows if row["name"] == "Navigator.vendor"]
    assert len(reads) == 2, rows
    assert all(ancestry(rows, r) == [("derive", "eval"), ("script", "root")] for r in reads)
    assert any(r["name"] == "Navigator.language" for r in rows)
    assert all(r["name"] != "Navigator.productSub" for r in rows)


def check_worker_roundtrip(directory):
    path = directory / "roundtrip.jsonl"
    with session(path, MAX_EVENTS=80) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.put_resource(TARGET, """
            window.answer = 0;
            const worker = new Worker(URL.createObjectURL(new Blob([
              'onmessage = e => Promise.resolve(e.data).then(n => postMessage(JSON.stringify(n + 1)))'
            ])));
            worker.onmessage = e => { window.answer = JSON.parse(e.data); worker.terminate() };
            worker.postMessage(41);
        """)
        ctx.load_page(ORIGIN, '<script src="/target.js"></script>')
        ctx.advance(3000, max_tasks=10000, max_wall_ms=6000)
        assert ctx.eval("answer") == 42
    rows = events(path, max_count=80)
    sent = [r for r in rows if (r["kind"], r["name"]) == ("schedule", "worker.message")]
    received = [r for r in rows if (r["kind"], r["name"]) == ("resume", "worker.message")]
    assert len(sent) == len(received) == 2, rows
    assert len({r["trace_id"] for r in rows}) == 1
    for start, end in zip(sent, received):
        assert start["span_id"] == end["parent_span_id"] and start["pid"] != end["pid"]
        assert any(r["trigger_span_id"] == end["span_id"] and r["pid"] == end["pid"] for r in rows)
    assert received[-1]["pid"] == rows[0]["pid"]
    assert all(r["name"] not in ("timeout", "WorkerGlobalScope.isSecureContext") for r in rows)
    assert {"JSON.stringify", "JSON.parse"} <= {r["name"] for r in rows}


def check_limits(directory):
    for reason, count, size in [("events", 5, 4096), ("events", 1, 64),
                                ("bytes", 100, 500), ("bytes", 100, 64)]:
        path = directory / f"cap-{count}-{size}.jsonl"
        with session(path, MAX_EVENTS=count, MAX_BYTES=size) as ctx:
            assert ctx.eval("for(let i=0;i<20000;i++) Date.now();42", filename=TARGET) == 42
            assert ctx.eval("21 * 2", filename=TARGET) == 42
        rows = events(path, limit=size, max_count=count, reason=reason)
        if reason == "events":
            assert len(rows) == count - 1
    path = directory / "sample.jsonl"
    with session(path, SAMPLE_EVERY=2) as ctx:
        for name in ["userAgent", "vendor", "platform"]:
            ctx.eval(f"navigator.{name}", filename=TARGET)
    rows = events(path)
    assert len({r["trace_id"] for r in rows}) == 2
    assert [r["name"] for r in rows if r["name"].startswith("Navigator.")] == [
        "Navigator.userAgent", "Navigator.platform"]
    path = directory / "leaves.jsonl"
    with session(path, READS="Navigator.*", BOUNDARY_EVERY=2) as ctx:
        ctx.eval("document.title; navigator.language; Date.now(); "
                 "queueMicrotask(() => { navigator.platform })", filename=TARGET)
    assert [r["name"] for r in events(path)] == [
        "root", "Navigator.language", "promise", "promise", "Navigator.platform"]


def check_jit(directory):
    path = directory / "jit.jsonl"
    with session(path, NO_ION=1) as ctx:
        assert ctx.eval(HOT, filename=NOISE) == 100000
        assert ctx.eval(HOT, filename=TARGET) == 100000
    rows = events(path)
    assert rows[0]["url"] == TARGET
    assert any(r["kind"] == "jit" and r["name"] == "ion.disabled" for r in rows)
    assert all(r["trace_id"] == 1 for r in rows)
    path = directory / "inline.jsonl"
    with session(path) as ctx:
        assert ctx.eval("for(let i=0;i<500;i++){Date.now();Math.random()} 42", filename=TARGET) == 42
    counts = Counter(r["name"] for r in events(path))
    assert counts["Date.now"] == counts["Math.random"] == 500, counts
    assert not counts["ion.disabled"]


def check_engine(directory):
    path = directory / "engine.jsonl"
    with settings(path), Engine(timeout=10) as engine:
        with engine.context() as first, engine.context() as second:
            first.eval("navigator.language", filename=TARGET)
            second.eval("navigator.vendor", filename=NOISE)
            second.eval("navigator.platform", filename=TARGET)
    rows = events(path)
    assert len({r["trace_id"] for r in rows}) == 2
    assert [r["name"] for r in rows if r["name"].startswith("Navigator.")] == [
        "Navigator.language", "Navigator.platform"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, help="new directory for retained JSONL files")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        directory = args.output or Path(temp)
        if args.output:
            directory.mkdir(parents=True)
        for test in (check_disabled, check_chains, check_derived_and_pending,
                     check_shared_callsite, check_worker_roundtrip,
                     check_limits, check_jit, check_engine):
            test(directory)
            print(test.__name__, "passed", flush=True)


if __name__ == "__main__":
    main()
