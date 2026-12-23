"""Linux keypath regression checks for a source build or installed wheel."""

import argparse
from collections import Counter
from contextlib import contextmanager
import json
import os
from pathlib import Path
import tempfile
import time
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
            assert row["kind"] == "resume" and row["name"] in (
                "event", "http", "mutation", "intersection", "resize"), row
            assert rows[trigger - 1]["trace_id"] == row["trace_id"], row
        if row["kind"] == "necko.send":
            assert row["request_id"] == index, row
        elif (row["kind"], row["name"]) == ("resume", "http"):
            assert row["request_id"] == trigger, row
            if trigger:
                send = rows[trigger - 1]
                assert send["kind"] == "necko.send" and send["parent_span_id"] == parent, row
        else:
            assert row["request_id"] == 0, row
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
    with session(directory / "default", TRACE=None, FILE=None, SCRIPTS=None) as ctx:
        assert not any(key.startswith(PREFIX) for key in os.environ)
        assert ctx.shell.name == "js" and ctx.eval("JSON.stringify(42)", filename=TARGET) == "42"
        assert ctx.peek_api_log() == []
        assert "ruyijs-keypath" not in Path(f"/proc/{ctx._process.pid}/maps").read_text()
    for flag in (None, "0", "false"):
        path = directory / f"off-{flag}"
        with session(path, TRACE=flag) as ctx:
            assert ctx.shell.name == "js"
            assert ctx.eval("Date.now() > 0", filename=TARGET)
            assert ctx.peek_api_log() == []
            maps = Path(f"/proc/{ctx._process.pid}/maps").read_text()
            assert "ruyijs-keypath" not in maps
            assert b"RUYIJS_KEYPATH_" not in ctx.shell.read_bytes()
        assert not path.exists()
    for case, opts in [
        ("miss", {"SCRIPTS": "*/other.js"}),
        ("empty", {"SCRIPTS": ""}),
        ("no-file", {"FILE": None}),
        ("no-scripts", {"SCRIPTS": None}),
        ("future", {"START_MS": 600000}),
        ("invalid", {"MAX_EVENTS": -1}),
        ("invalid-payloads", {"PAYLOADS": "true"}),
    ]:
        path = directory / case
        with session(path, **opts) as ctx:
            if case in ("empty", "no-file", "no-scripts"):
                assert ctx.shell.name == "js"
            assert ctx.eval("eval('1+1')", filename=TARGET) == 2
        assert not path.exists()
    path = directory / "foreign-only.jsonl"
    with session(path) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.ignored = 0;
            eval("Math.random()");
            new Function("return Date.now()")();
            Promise.resolve().then(() => setTimeout(() => { navigator.language; ++ignored }, 1));
            const w = new Worker(URL.createObjectURL(new Blob(["postMessage(JSON.stringify(42))"])));
            w.onmessage = e => { ignored += JSON.parse(e.data); w.terminate() };
            void 0;
        """, filename=NOISE)
        ctx.advance(3000, max_tasks=10000, max_wall_ms=6000)
        assert ctx.eval("ignored") == 43
    assert not path.exists()
    explicit = directory / "explicit.jsonl"
    with settings(explicit), Context(shell=ctx.shell.with_name("js"), timeout=10) as stock:
        assert stock.shell.name == "js" and stock.eval("JSON.stringify(1)", filename=TARGET) == "1"
    assert not explicit.exists()


def check_debug_monitor(directory):
    snapshots = []
    for flag in (None, "1"):
        path = directory / f"debug-{flag}.jsonl"
        with settings(path, TRACE=flag), Context(mode="debug", timeout=10) as ctx:
            process = ctx._process
            ctx.clear_api_log()
            ctx.eval("navigator.language; document.title; void 0", filename=TARGET)
            ctx.eval("navigator.vendor; void 0", filename=NOISE)
            rows = ctx.get_api_log()
            assert rows and not ctx.peek_api_log()
            snapshots.append(rows)
        assert ctx.closed and process.returncode == 0
        if flag:
            names = {r["name"] for r in events(path)}
            assert "Navigator.language" in names and "Navigator.vendor" not in names
        else:
            assert not path.exists()
    assert snapshots[0] == snapshots[1], snapshots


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
            const objectUrl = URL.createObjectURL(body);
            URL.revokeObjectURL(objectUrl + '#not-the-registered-url');
            window.w = new Worker(objectUrl + '#entry');
            URL.revokeObjectURL(objectUrl);
            w.onmessage = e => { done.push(Number(e.data)); w.terminate() };
        """)
        result = ctx.load_page(ORIGIN, '<script src="/target.js"></script><script src="/noise.js"></script>')
        assert result["scripts"] == 2, result
        ctx.advance(3000, max_tasks=10000, max_wall_ms=6000)
        assert ctx.eval("later()")
        result = ctx.eval("[done.sort().join(''), ignored]")
        assert result == ["12345", 3], result
        assert ctx.peek_api_log() == []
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
                               ("resume", "microtask"), ("schedule", "microtask"), ("derive", "eval")],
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
            void 0;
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


def check_modules_and_strings(directory):
    path = directory / "module.jsonl"
    with session(path, SCRIPTS=TARGET + ",<document-start>") as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.set_document_start_script("window.work = []; navigator.language;")
        ctx.put_resource(TARGET, """
            import {one} from './noise.js';
            work.push(one);
            setTimeout("eval('navigator.platform; work.push(2)')", 1);
            setTimeout(() => { document.title; work.push(3) }, 2);
        """)
        ctx.put_resource(NOISE, """
            export const one = 1;
            navigator.vendor;
            setTimeout(() => { navigator.appCodeName; work.push(4) }, 3);
        """)
        ctx.load_page(ORIGIN, '<script type="module" src="/target.js"></script>')
        ctx.advance(20, max_tasks=100, max_wall_ms=1000)
        assert ctx.eval("work") == [1, 2, 3, 4]
    rows = events(path)
    roots = {r["url"]: r["trace_id"] for r in rows if not r["parent_span_id"]}
    assert set(roots) == {TARGET, "<document-start>"}, rows
    assert not any(r["name"] in ("Navigator.vendor", "Navigator.appCodeName") for r in rows)
    assert any(r["name"] == "Navigator.language" and r["trace_id"] == roots["<document-start>"]
               for r in rows)
    read, = [r for r in rows if r["name"] == "Navigator.platform"]
    assert read["trace_id"] == roots[TARGET]
    assert ancestry(rows, read) == [("derive", "eval"), ("script", "child"),
                                   ("resume", "timeout"), ("schedule", "timeout"), ("script", "root")]


def check_window(directory):
    # A logical page clock must have no effect on the recorder's wall budget.
    path = directory / "expired.jsonl"
    with session(path, DURATION_MS=1500, READS="Navigator.*") as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.hit = false;
            navigator.language;
            setTimeout(() => { navigator.vendor; hit = true }, 1);
        """, filename=TARGET)
        time.sleep(1.55)
        ctx.advance(10, max_tasks=100, max_wall_ms=1000)
        assert ctx.eval("navigator.productSub; hit", filename=TARGET)
    rows = events(path)
    assert all(row["us"] < 1500000 for row in rows)
    assert [r["name"] for r in rows if r["kind"] == "read"] == ["Navigator.language"]
    assert all(r["kind"] != "resume" for r in rows)
    assert any(r["kind"] == "schedule" and r["name"] == "timeout" for r in rows)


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


def check_reused_eval_and_rejection(directory):
    path = directory / "hot-eval.jsonl"
    with session(path, NO_ION=1) as ctx:
        ctx.eval("""
            window.runs = 0;
            function sharedEval() { eval("++runs; Date.now(); Math.random()") }
            for (let i = 0; i < 2000; i++) sharedEval();
        """, filename=NOISE)
        ctx.eval("""
            sharedEval();
            Promise.resolve().then(() => {
                eval("throw new Error('synthetic')");
            }).catch(() => queueMicrotask(() => { navigator.language; sharedEval() }));
            void 0;
        """, filename=TARGET)
        assert ctx.eval("""
            for (let i = 0; i < 200; i++) sharedEval();
            queueMicrotask(() => { navigator.vendor; sharedEval() });
            runs;
        """, filename=NOISE) == 2202
        assert ctx.eval("runs", filename=NOISE) == 2203
    rows = events(path)
    names = Counter(row["name"] for row in rows)
    assert names["eval"] == 3 and names["Date.now"] == names["Math.random"] == 2, names
    assert not names["Navigator.vendor"]
    read, = [r for r in rows if r["name"] == "Navigator.language"]
    assert ancestry(rows, read) == [
        ("resume", "microtask"), ("schedule", "microtask"), ("resume", "promise"),
        ("schedule", "promise"), ("resume", "promise"), ("schedule", "promise"),
        ("script", "root")]


def check_interleaved_origins(directory):
    path = directory / "interleaved.jsonl"
    other = ORIGIN + "second.js"
    with session(path, SCRIPTS=TARGET + "," + other) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.seen = [];
            window.pending = new Promise(r => { window.release = r });
            addEventListener("tick", () => { navigator.vendor; seen.push("noise") });
            void 0;
        """, filename=NOISE)
        ctx.eval("""
            pending.then(() => setTimeout(() => {
                document.title;
                dispatchEvent(new Event("tick"));
                seen.push("first");
            }, 1));
            void 0;
        """, filename=TARGET)
        ctx.eval("""
            addEventListener("tick", () => {
                eval('queueMicrotask(() => { navigator.language; seen.push("second") })');
            });
        """, filename=other)
        ctx.eval("release()", filename=NOISE)
        ctx.advance(10, max_tasks=100, max_wall_ms=1000)
        assert ctx.eval("seen") == ["noise", "first", "second"]
    rows = events(path)
    roots = {r["url"]: r["trace_id"] for r in rows if not r["parent_span_id"]}
    assert set(roots) == {TARGET, other}
    assert all(r["name"] != "Navigator.vendor" for r in rows)
    first, = [r for r in rows if r["name"] == "Document.title"]
    second, = [r for r in rows if r["name"] == "Navigator.language"]
    assert first["trace_id"] == roots[TARGET] and second["trace_id"] == roots[other]
    assert ancestry(rows, first) == [
        ("resume", "timeout"), ("schedule", "timeout"), ("resume", "promise"),
        ("schedule", "promise"), ("script", "root")]
    assert ancestry(rows, second) == [
        ("resume", "microtask"), ("schedule", "microtask"), ("derive", "eval"),
        ("resume", "event"), ("schedule", "event"), ("script", "root")]
    assert all(r["trigger_span_id"] == 0 for r in rows)


def check_observer_batches(directory):
    # A single delivery microtask can dispatch several callbacks. Neither
    # the first mutation nor the first callback owns the entire batch.
    path = directory / "observers.jsonl"
    with session(path) as ctx:
        ctx.eval("""
            window.hits = [];
            window.node = document.createElement('div');
            new MutationObserver(() => { navigator.vendor; hits.push('noise') })
              .observe(node, {attributes: true});
        """, filename=NOISE)
        ctx.eval("""
            new MutationObserver(() => {
              navigator.language;
              queueMicrotask(() => { document.title; hits.push('target') });
            }).observe(node, {attributes: true});
            new ResizeObserver(() => { navigator.platform; hits.push('resize') }).observe(node);
            new IntersectionObserver(() => { navigator.appVersion; hits.push('intersection') }).observe(node);
            Promise.resolve().then(() => node.setAttribute('title', 'first'));
            void 0;
        """, filename=TARGET)
        ctx.eval("node.setAttribute('title', 'second')", filename=NOISE)
        assert ctx.eval("hits.sort()") == ["intersection", "noise", "noise", "resize", "target", "target"]
    rows = events(path)
    assert not any(row["name"] == "Navigator.vendor" for row in rows)
    for name, kind, count in [("Navigator.language", "mutation", 2),
                              ("Navigator.platform", "resize", 1),
                              ("Navigator.appVersion", "intersection", 1)]:
        reads = [row for row in rows if row["name"] == name]
        assert len(reads) == count, reads
        for read in reads:
            assert ancestry(rows, read) == [("resume", kind), ("schedule", kind), ("script", "root")]
    deliveries = [r for r in rows if (r["kind"], r["name"]) == ("resume", "mutation")]
    assert deliveries[0]["trigger_span_id"] > 0 and not deliveries[1]["trigger_span_id"]
    assert ancestry(rows, rows[deliveries[0]["trigger_span_id"] - 1]) == [
        ("schedule", "microtask"), ("resume", "promise"), ("schedule", "promise"), ("script", "root")]
    assert [ancestry(rows, r)[:3] for r in rows if r["name"] == "Document.title"] == [
        [("resume", "microtask"), ("schedule", "microtask"), ("resume", "mutation")]] * 2


def check_handler_replacement(directory):
    path = directory / "replace.jsonl"
    with session(path) as ctx:
        ctx.eval("""
            window.order = [];
            window.first = document.createElement("button");
            window.second = document.createElement("button");
            first.onclick = () => order.push("old");
            first.addEventListener("click", () => order.push("after"));
            window.onmessage = () => order.push("old");
            void 0;
        """, filename=NOISE)
        ctx.eval("""
            first.onclick = () => { navigator.language; order.push("new") };
            second.onclick = () => { navigator.platform; order.push("other") };
            window.onmessage = () => { document.title; order.push("message") };
            window.exported = () => { navigator.userAgent; order.push("export") };
            eval('[1,2,3]');
        """, filename=TARGET)
        ctx.eval("""
            first.dispatchEvent(new Event("click"));
            dispatchEvent(new Event("message"));
            first.onclick = () => { navigator.vendor; order.push("noise") };
            window.onmessage = () => { navigator.productSub; order.push("noise") };
            first.dispatchEvent(new Event("click"));
            second.dispatchEvent(new Event("click"));
            dispatchEvent(new Event("message"));
            window.onmessage = exported;
            dispatchEvent(new Event("message"));
        """, filename=NOISE)
        assert ctx.eval("order") == ["new", "after", "message", "noise", "after", "other", "noise", "export"]
    rows = events(path)
    assert sum(r["kind"] == "derive" and r["name"] == "eval" for r in rows) == 1
    assert sum(r["kind"] == "resume" and r["name"] == "event" for r in rows) == 4
    assert all(r["name"] not in ("Navigator.vendor", "Navigator.productSub") for r in rows)
    for name in ["Navigator.language", "Navigator.platform", "Navigator.userAgent", "Document.title"]:
        read, = [r for r in rows if r["name"] == name]
        assert ancestry(rows, read) == [("resume", "event"), ("schedule", "event"), ("script", "root")]


def check_listener_object(directory):
    path = directory / "listeners.jsonl"
    with session(path) as ctx:
        ctx.eval("""
            window.reads = 0;
            window.steps = [];
            window.next = () => { navigator.vendor; steps.push(0) };
            const object = { get handleEvent() { ++reads; return next } };
            addEventListener("object", object);
        """, filename=NOISE)
        assert ctx.eval("reads") == 0
        ctx.eval("""
            dispatchEvent(new Event("object"));
            next = new Function("navigator.platform; steps.push(1)");
            void 0;
        """, filename=TARGET)
        ctx.eval("""
            dispatchEvent(new Event("object"));
            next = () => { navigator.productSub; steps.push(2) };
            dispatchEvent(new Event("object"));
        """, filename=NOISE)
        assert ctx.eval("[reads, steps]") == [3, [0, 1, 2]]
    rows = events(path)
    read, = [r for r in rows if r["name"] == "Navigator.platform"]
    assert not any(r["name"] in ("Navigator.vendor", "Navigator.productSub") for r in rows)
    assert read["name"] == "Navigator.platform"
    assert ancestry(rows, read) == [("resume", "event"), ("schedule", "event"),
                                    ("derive", "Function"), ("script", "root")]


def check_port_replacement(directory):
    path = directory / "port-replace.jsonl"
    with session(path) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.channel = new MessageChannel();
            window.values = [];
            channel.port1.onmessage = () => values.push("old");
            void 0;
        """, filename=NOISE)
        ctx.eval("""
            channel.port1.onmessage = e => { navigator.platform; values.push(e.data) };
            void 0;
        """, filename=TARGET)
        ctx.eval('channel.port2.postMessage("target")', filename=NOISE)
        ctx.advance(10, max_tasks=100, max_wall_ms=1000)
        ctx.eval("""
            channel.port1.onmessage = e => { navigator.vendor; values.push(e.data) };
            channel.port2.postMessage("noise");
        """, filename=NOISE)
        ctx.advance(10, max_tasks=100, max_wall_ms=1000)
        assert ctx.eval("values") == ["target", "noise"]
    rows = events(path)
    leaf, = [r for r in rows if r["name"] == "Navigator.platform"]
    assert ancestry(rows, leaf) == [("resume", "event"), ("schedule", "event"), ("script", "root")]
    assert not any(r["name"] == "Navigator.vendor" for r in rows)


def check_port_fifo(directory):
    path = directory / "port-fifo.jsonl"
    with session(path) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.channel = new MessageChannel();
            window.values = [];
            channel.port1.onmessage = e => { navigator.language; values.push(e.data) };
            window.post = n => channel.port2.postMessage(n);
            post(1);
        """, filename=TARGET)
        ctx.eval("channel.port2.postMessage(2); post(3)", filename=NOISE)
        ctx.advance(10, max_tasks=100, max_wall_ms=1000)
        assert ctx.eval("values") == [1, 2, 3]
    rows = events(path)
    delivered = [r for r in rows if (r["kind"], r["name"]) == ("resume", "event")]
    assert [bool(r["trigger_span_id"]) for r in delivered] == [True, False, True], rows
    assert all(rows[r["trigger_span_id"] - 1]["name"] == "message"
               for r in delivered if r["trigger_span_id"])
    assert sum(r["name"] == "Navigator.language" for r in rows) == 3


def check_exported_callbacks(directory):
    path = directory / "exported.jsonl"
    with session(path) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.finished = [];
            window.timerFn = new Function("navigator.platform; finished.push(1)");
            window.eventFn = () => { document.title; finished.push(2) };
            window.microFn = () => { navigator.language; finished.push(3) };
            window.thenFn = eval("() => { navigator.hardwareConcurrency; finished.push(4) }");
            window.catchFn = () => { document.URL; finished.push(5) };
            setTimeout(new Function("navigator.appVersion; finished.push(7)"), 2);
            Promise.resolve().then(new Function("document.readyState; finished.push(8)"));
        """, filename=TARGET)
        ctx.eval("""
            function foreign() { navigator.vendor; finished.push(6) }
            setTimeout(timerFn.bind(null), 1);
            addEventListener("ping", eventFn.bind(null).bind(null));
            dispatchEvent(new Event("ping"));
            queueMicrotask(microFn.bind(null));
            Promise.resolve().then(thenFn.bind(null), foreign);
            Promise.reject().then(foreign, catchFn);
            Promise.resolve().then(foreign, catchFn);
            Promise.reject().then(thenFn, foreign);
            void 0;
        """, filename=NOISE)
        ctx.advance(10, max_tasks=100, max_wall_ms=1000)
        assert ctx.eval("finished.sort().join('')") == "123456678"
    rows = events(path)
    assert not any(r["name"] == "Navigator.vendor" for r in rows)
    assert sum(r["kind"] == "schedule" for r in rows) == 7
    for name, task, derived in [
        ("Navigator.platform", "timeout", "Function"),
        ("Document.title", "event", None),
        ("Navigator.language", "microtask", None),
        ("Navigator.hardwareConcurrency", "promise", "eval"),
        ("Document.URL", "promise", None),
        ("Navigator.appVersion", "timeout", "Function"),
        ("Document.readyState", "promise", "Function"),
    ]:
        leaf, = [r for r in rows if r["name"] == name]
        expected = [("resume", task), ("schedule", task)]
        if derived:
            expected.append(("derive", derived))
        assert ancestry(rows, leaf) == expected + [("script", "root")], leaf


def check_worker_roundtrip(directory):
    path = directory / "roundtrip.jsonl"
    with session(path, MAX_EVENTS=80, PAYLOADS=1) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.put_resource(TARGET, """
            window.answer = 0;
            const worker = new Worker(URL.createObjectURL(new Blob([
              'onmessage = e => Promise.resolve(e.data).then(n => postMessage(JSON.stringify(n + 1)))'
            ])));
            worker.onmessage = e => {
                window.answer = JSON.parse(e.data);
                new TextEncoder().encode(e.data);
                worker.terminate();
            };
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
    worker, main = [r for r in rows if "payload" in r]
    assert worker["name"] == "JSON.stringify" and worker["pid"] != rows[0]["pid"]
    assert main["name"] == "TextEncoder.encode" and main["pid"] == rows[0]["pid"]
    assert worker["payload"] == main["payload"] == "42"
    assert worker["length"] == main["length"] == 2


def check_worker_replacement(directory):
    path = directory / "worker-replace.jsonl"
    with session(path) as ctx:
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        ctx.eval("""
            window.response = 0;
            window.worker = new Worker(URL.createObjectURL(new Blob([
              'onmessage = e => { postMessage(JSON.stringify(e.data)) }'
            ])));
            worker.onmessage = () => { response = -1 };
            void 0;
        """, filename=TARGET)
        ctx.eval("""
            worker.onmessage = e => { navigator.vendor; response = JSON.parse(e.data); worker.terminate() };
            worker.postMessage(42);
        """, filename=NOISE)
        ctx.advance(3000, max_tasks=10000, max_wall_ms=6000)
        assert ctx.eval("response") == 42
    rows = events(path)
    assert any(r["name"] == "JSON.stringify" and r["pid"] != rows[0]["pid"] for r in rows)
    assert not any(r["name"] in ("Navigator.vendor", "JSON.parse") for r in rows)


def check_payloads(directory):
    for flag in (None, 0):
        path = directory / f"metadata-{flag}.jsonl"
        with session(path, PAYLOADS=flag) as ctx:
            ctx.eval("new TextEncoder().encode(JSON.stringify('metadata-only')); 1", filename=TARGET)
        assert "metadata-only" not in path.read_text()
        rows = events(path)
        assert [r["name"] for r in rows] == ["root", "JSON.stringify", "TextEncoder.encode"]
        assert all("payload" not in r and "length" not in r for r in rows)

    path = directory / "payloads.jsonl"
    with session(path, PAYLOADS=1) as ctx:
        ctx.eval("encodeURI(JSON.stringify('unselected'))", filename=NOISE)
        result = ctx.eval(r"""
            const enc = new TextEncoder();
            let calls = 0;
            const text = JSON.stringify({get x() { ++calls; return 'A"\n\\\0\u4e2d\ud83d\ude00' },
                                         y: 42}, ['x'], 2);
            enc.encode({toString() { ++calls; return text }});
            enc.encodeInto('a\0\n"\\\ud800z', new Uint8Array(1));
            enc.encode();
            encodeURI({toString() { ++calls; return 'x y/\u4e2d' }});
            encodeURIComponent('abc?x=1');
            btoa('\u00ff\0');
            JSON.parse(text);
            [text, calls];
        """, filename=TARGET)
        text, calls = result
        assert calls == 3 and json.loads(text) == {"x": 'A"\n\\\0\u4e2d\U0001f600'}
        assert ctx.eval("""
            let caught = 0;
            try { JSON.stringify(1n) } catch(e) { caught += e.name === 'TypeError' }
            try { enc.encode({toString() { throw 42 }}) } catch(e) { caught += e === 42 }
            JSON.stringify(undefined) === undefined && caught === 2;
        """, filename=TARGET)
    rows = events(path)
    assert "unselected" not in path.read_text()
    captured = [r for r in rows if "payload" in r]
    assert [(r["name"], r["payload"]) for r in captured] == [
        ("JSON.stringify", text), ("TextEncoder.encode", text),
        ("TextEncoder.encodeInto", 'a\0\n"\\\ud800z'), ("TextEncoder.encode", ""),
        ("encodeURI", "x y/\u4e2d"), ("encodeURIComponent", "abc?x=1"), ("btoa", "\u00ff\0")]
    for row in captured:
        assert row["length"] == len(row["payload"].encode("utf-16-le", "surrogatepass")) // 2
        assert row["parent_span_id"] == 1
    assert [r["name"] for r in rows if "payload" not in r] == [
        "root", "JSON.parse", "root", "JSON.stringify", "TextEncoder.encode", "JSON.stringify"]

    path = directory / "payload-sampling.jsonl"
    with session(path, PAYLOADS=1, BOUNDARY_EVERY=2) as ctx:
        assert ctx.eval("""
            JSON.stringify({toJSON() { JSON.stringify('inner'); return 'outer' }});
            encodeURI('last');
        """, filename=TARGET) == "last"
    assert [r.get("payload") for r in events(path)] == [None, '"outer"', "last"]


def check_encoder_errors(directory):
    path = directory / "encoder-errors.jsonl"
    with session(path, PAYLOADS=1) as ctx:
        assert ctx.eval(r"""
            let calls = 0;
            const errors = [];
            try {
                btoa({toString() { ++calls; return 'a\u4e2d' + 'z'.repeat(4096) }});
            } catch (e) { errors.push(e.name) }
            try { encodeURIComponent('\ud800') } catch (e) { errors.push(e.name) }
            try { btoa({toString() { ++calls; throw 42 }}) } catch (e) { errors.push(e) }
            [calls, ...errors, btoa('ok')];
        """, filename=TARGET) == [2, "InvalidCharacterError", "URIError", 42, "b2s="]
    root, invalid, uri, failed, valid = events(path)
    assert [(r["name"], r.get("length"), r.get("payload")) for r in (invalid, uri, failed, valid)] == [
        ("btoa", 4098, "a\u4e2d" + "z" * 4096), ("encodeURIComponent", 1, "\ud800"),
        ("btoa", None, None), ("btoa", 2, "ok")]
    assert "length" not in failed and "payload" not in failed
    assert all(r["parent_span_id"] == root["span_id"] for r in (invalid, uri, failed, valid))


def check_large_payloads(directory):
    path = directory / "stringify-encode.jsonl"
    with session(path, PAYLOADS=1) as ctx:
        size = ctx.eval(r"""
            const text = JSON.stringify({body: 'A\u4e2d\ud83d\ude00\n"\0'.repeat(65536), end: 42});
            new TextEncoder().encode(text).length;
        """, filename=TARGET)
    root, serialized, encoded = events(path, limit=8 * 1024 * 1024)
    expected = json.dumps({"body": 'A\u4e2d\U0001f600\n"\0' * 65536, "end": 42},
                          ensure_ascii=False, separators=(",", ":"))
    assert size == len(expected.encode("utf-8"))
    assert [serialized["name"], encoded["name"]] == ["JSON.stringify", "TextEncoder.encode"]
    for row in (serialized, encoded):
        assert row["parent_span_id"] == root["span_id"]
        assert row["payload"] == expected and row["length"] == len(expected.encode("utf-16-le")) // 2

    path = directory / "long.jsonl"
    n = 9 * 1024 * 1024
    with session(path, PAYLOADS=1) as ctx:
        assert ctx.eval(f"JSON.stringify('x'.repeat({n})).length", filename=TARGET) == n + 2
        ctx.eval("encodeURI('after')", filename=TARGET)
    root, large, other, after = events(path, limit=n + 4096)
    assert large["length"] == n + 2 and large["payload"] == '"' + "x" * n + '"'
    assert large["parent_span_id"] == root["span_id"]
    assert after["parent_span_id"] == other["span_id"] and after["payload"] == "after"
    for size, count in [(512, 100), (1024, 10000)]:
        path = directory / f"payload-cap-{size}.jsonl"
        with session(path, PAYLOADS=1, MAX_BYTES=size) as ctx:
            assert ctx.eval(f"new TextEncoder().encode('\\0'.repeat({count})).length",
                            filename=TARGET) == count
        assert [r["name"] for r in events(path, limit=size, reason="bytes")] == ["root"]
    path = directory / "payload-event-cap.jsonl"
    with session(path, PAYLOADS=1, MAX_EVENTS=3) as ctx:
        assert ctx.eval("encodeURI('ok'); JSON.stringify('x'.repeat(50000)).length",
                        filename=TARGET) == 50002
    rows = events(path, max_count=3, reason="events")
    assert [r.get("payload") for r in rows] == [None, "ok"]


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
        "root", "Navigator.language", "microtask", "microtask", "Navigator.platform"]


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
        for test in (check_disabled, check_debug_monitor, check_chains, check_derived_and_pending,
                     check_modules_and_strings, check_window, check_shared_callsite,
                     check_reused_eval_and_rejection, check_interleaved_origins,
                     check_observer_batches, check_handler_replacement,
                     check_listener_object, check_port_replacement, check_port_fifo, check_exported_callbacks,
                     check_worker_roundtrip, check_worker_replacement,
                     check_payloads, check_encoder_errors, check_large_payloads, check_limits,
                     check_jit, check_engine):
            test(directory)
            print(test.__name__, "passed", flush=True)


if __name__ == "__main__":
    main()
