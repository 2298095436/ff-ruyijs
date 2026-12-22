"""Compare the same local page with a stock shell and a selected trace."""
import argparse
from collections import Counter
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import tempfile
import threading
import time
from urllib.parse import urlsplit

from keypath_check import ancestry, events, settings
from ruyijs import Context


PAGE = """<!doctype html><title>Loopback</title>
<script src="/noise.js"></script><script src="/target.js?private=fixture"></script>"""
NOISE = """
window.noise = 0;
navigator.vendor;
addEventListener("signal", () => { navigator.appCodeName; ++noise });
Promise.resolve().then(() => setTimeout(() => {
  navigator.productSub;
  fetch("/noise").then(r => r.text()).then(() => { ++noise });
}, 0));
"""
TARGET = """
window.result = [document.title, typeof navigator.userAgent];
window.inputs = [];
performance.now(); Math.random(); Date.now();
addEventListener("signal", () => {
  document.URL;
  result.push("event");
});
eval(`Promise.resolve().then(() => setTimeout(() => {
  result.push("timer");
  dispatchEvent(new Event("signal"));
  const text = new Function('return JSON.stringify({n:42})')();
  new TextEncoder().encode(text);
  for (const path of ["/one", "/two"]) {
    fetch(path + "?private=fixture").then(r => r.text()).then(t => inputs.push(t));
  }
}, 1))`);
"""
ROUTES = {
    "/": ("text/html", PAGE),
    "/noise.js": ("application/javascript", NOISE),
    "/target.js": ("application/javascript", TARGET),
    "/one": ("text/plain", "first"),
    "/two": ("text/plain", "second"),
    "/noise": ("text/plain", "other"),
}


class Handler(BaseHTTPRequestHandler):
    timeout = 2

    def do_GET(self):
        path = urlsplit(self.path).path
        self.server.seen.append(path)
        if path not in ROUTES:
            self.send_error(404)
            return
        mime, source = ROUTES[path]
        body = source.encode()
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def run_page(base, mode, path):
    options = {"TRACE": "1" if mode in ("on", "filtered") else None,
               "SCRIPTS": base + "/target.js*", "MAX_EVENTS": 128, "MAX_BYTES": 24576}
    if mode == "filtered":
        options["REQUESTS"] = base + "/one*"
    start = time.monotonic()
    with settings(path, **options), Context(timeout=12, http_timeout=6, http_read_timeout=4) as ctx:
        process = ctx._process
        shell = ctx.shell.name
        ctx.navigate(base + "/")
        for _ in range(100):
            ctx.advance(50, max_tasks=1000, max_wall_ms=300)
            if ctx.eval('document.readyState === "complete" && window.noise === 2 && window.inputs?.length === 2'):
                break
            if time.monotonic() - start > 10:
                break
        state = ctx.eval("[document.readyState, window.result, window.inputs?.sort(), window.noise]")
        assert state == ["complete", ["Loopback", "string", "timer", "event"], ["first", "second"], 2], state
        before_close = time.monotonic()
    assert ctx.closed and process.returncode == 0, process.returncode
    return dict(mode=mode, state=state, shell=shell, exit_code=process.returncode, closed=ctx.closed,
                close_ms=round((time.monotonic() - before_close) * 1000, 2),
                elapsed_ms=round((time.monotonic() - start) * 1000, 2))


def validate(path, base, mode):
    rows = events(path, limit=24576, max_count=128)
    assert rows[0]["url"] == base + "/target.js"
    assert {r["trace_id"] for r in rows} == {1}
    raw = path.read_text()
    for marker in ["private", "fixture", "/noise", "Navigator.vendor", "Navigator.appCodeName",
                   "Navigator.productSub"]:
        assert marker not in raw, marker
    requests = [r for r in rows if r["kind"] == "necko.send"]
    expected = {base + "/one"} if mode == "filtered" else {base + "/one", base + "/two"}
    assert len(requests) == len(expected) and {r["url"] for r in requests} == expected, requests
    assert all(r["request_id"] == r["span_id"] and r["name"] == "GET" for r in requests)
    assert len({r["request_id"] for r in requests}) == len(expected)
    encoded = next(r for r in rows if r["name"] == "JSON.stringify")
    assert ancestry(rows, encoded)[:2] == [("derive", "Function"), ("resume", "timeout")]
    delivered = next(r for r in rows if (r["kind"], r["name"]) == ("resume", "event"))
    assert delivered["trigger_span_id"] > 0
    sender = rows[delivered["trigger_span_id"] - 1]
    assert (sender["kind"], sender["name"]) == ("resume", "timeout"), sender
    for request in requests:
        chain = ancestry(rows, request)
        assert chain == [("schedule", "http"), ("resume", "timeout"), ("schedule", "timeout"),
                         ("resume", "promise"), ("schedule", "promise"),
                         ("derive", "eval"), ("script", "root")], chain
    assert {"Function", "JSON.stringify", "Date.now", "performance.now", "Math.random",
            "Document.URL", "TextEncoder.encode"} <= {r["name"] for r in rows}
    return dict(count=len(rows), bytes=path.stat().st_size,
                kinds=Counter(r["kind"] for r in rows), requests=requests)


def run(directory, baseline):
    reports = []
    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        base = f"http://127.0.0.1:{server.server_port}"
        server.timeout = 0.1
        server.seen = []
        stop = threading.Event()

        def serve():
            for _ in range(1200):
                if stop.is_set():
                    break
                server.handle_request()

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        try:
            for mode in (["baseline"] if baseline else ["off", "on", "filtered"]):
                path = directory / (mode + ".jsonl")
                server.seen.clear()
                report = run_page(base, mode, path)
                report["seen"] = sorted(server.seen)
                assert report["seen"] == sorted(ROUTES), report
                if mode in ("off", "baseline"):
                    assert report["shell"] == "js" and not path.exists()
                else:
                    assert report["shell"] == "js-keypath"
                    report["trace"] = validate(path, base, mode)
                reports.append(report)
                print(json.dumps(report), flush=True)
        finally:
            stop.set()
            thread.join(timeout=4)
            assert not thread.is_alive()
    (directory / "summary.json").write_text(json.dumps(reports, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--output", type=Path, help="new directory to retain evidence")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        if args.output:
            args.output.mkdir(parents=True)
        run(args.output or Path(temp), args.baseline)
