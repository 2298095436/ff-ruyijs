"""Compare the same local page with a stock shell and a selected trace."""
import argparse
from collections import Counter
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time
from unittest.mock import patch
from urllib.parse import urlsplit

from keypath_check import PREFIX, ancestry, events, settings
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
  const xhr = new XMLHttpRequest();
  xhr.open("GET", "/xhr?private=fixture");
  xhr.onload = () => {
    navigator.appVersion;
    inputs.push(xhr.responseText);
  };
  xhr.send();
  for (const path of ["/one", "/redirect"]) {
    fetch(path + "?private=fixture").then(r => r.text()).then(t => {
      if (t === "first") navigator.language;
      else navigator.platform;
      inputs.push(t);
    });
  }
}, 1))`);
"""
ROUTES = {
    "/": ("text/html", PAGE),
    "/noise.js": ("application/javascript", NOISE),
    "/target.js": ("application/javascript", TARGET),
    "/one": ("text/plain", "first"),
    "/redirect": ("text/plain", ""),
    "/two": ("text/plain", "second"),
    "/xhr": ("text/plain", "third"),
    "/noise": ("text/plain", "other"),
}


class Handler(BaseHTTPRequestHandler):
    timeout = 2

    def do_GET(self):
        path = urlsplit(self.path).path
        self.server.seen.append(path)
        self.server.wire.append((self.requestline, tuple(self.headers.raw_items())))
        if path not in ROUTES:
            self.send_error(404)
            return
        mime, source = ROUTES[path]
        body = source.encode()
        self.send_response(302 if path == "/redirect" else 200)
        if path == "/redirect":
            self.send_header("Location", "/two?private=fixture")
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def run_page(base, mode, path):
    traced = mode in ("on", "filtered")
    options = ({"SCRIPTS": base + "/target.js*", "MAX_EVENTS": 128, "MAX_BYTES": 24576}
               if traced else {"TRACE": None, "FILE": None, "SCRIPTS": None})
    if mode == "filtered":
        options["REQUESTS"] = base + "/one*"
    start = time.monotonic()
    with settings(path, **options), Context(timeout=12, http_timeout=6, http_read_timeout=4) as ctx:
        process = ctx._process
        shell = ctx.shell.name
        if not traced:
            assert not any(k.startswith(PREFIX) for k in os.environ)
            assert "ruyijs-keypath" not in Path(f"/proc/{process.pid}/maps").read_text()
        ctx.navigate(base + "/")
        for _ in range(100):
            ctx.advance(50, max_tasks=1000, max_wall_ms=300)
            if ctx.eval('document.readyState === "complete" && window.noise === 2 && window.inputs?.length === 3'):
                break
            if time.monotonic() - start > 10:
                break
        state = ctx.eval("[document.readyState, window.result, window.inputs?.sort(), window.noise]")
        expected = ["complete", ["Loopback", "string", "timer", "event"], ["first", "second", "third"], 2]
        assert state == expected, (state, [(r["url"], r["status"]) for r in ctx.net_log()])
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
    expected = {base + "/one"} if mode == "filtered" else {
        base + "/one", base + "/redirect", base + "/two", base + "/xhr"}
    assert len(requests) == len(expected) and {r["url"] for r in requests} == expected, requests
    assert all(r["request_id"] == r["span_id"] and r["name"] == "GET" for r in requests)
    assert len({r["request_id"] for r in requests}) == len(expected)
    if mode == "filtered":
        assert all(url not in raw for url in ("/redirect", "/two", "/xhr"))
    completions = [r for r in rows if (r["kind"], r["name"]) == ("resume", "http")]
    assert len(completions) == 3, completions
    for leaf, suffix in [("Navigator.language", "/one"), ("Navigator.platform", "/two")]:
        read = next(r for r in rows if r["name"] == leaf)
        while read["parent_span_id"] and read not in completions:
            read = rows[read["parent_span_id"] - 1]
        assert read in completions, (leaf, read)
        matching = [r["request_id"] for r in requests if r["url"] == base + suffix]
        assert read["request_id"] == (matching[0] if matching else 0), read
    encoded = next(r for r in rows if r["name"] == "JSON.stringify")
    assert ancestry(rows, encoded)[:2] == [("derive", "Function"), ("resume", "timeout")]
    xhr = next(r for r in rows if r["name"] == "Navigator.appVersion")
    xhr_event = rows[xhr["parent_span_id"] - 1]
    assert (xhr_event["kind"], xhr_event["name"]) == ("resume", "event")
    assert xhr_event["trigger_span_id"] > 0
    xhr_completion = rows[xhr_event["trigger_span_id"] - 1]
    # Arrived posts a separate XHR delivery task on the JS thread.
    while xhr_completion["parent_span_id"] and xhr_completion not in completions:
        xhr_completion = rows[xhr_completion["parent_span_id"] - 1]
    assert xhr_completion in completions, xhr_completion
    xhr_sends = [r for r in requests if r["url"] == base + "/xhr"]
    assert xhr_completion["request_id"] == (xhr_sends[0]["request_id"] if xhr_sends else 0)
    listener = next(r for r in rows if r["name"] == "Document.URL")
    delivered = rows[listener["parent_span_id"] - 1]
    assert (delivered["kind"], delivered["name"]) == ("resume", "event")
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


def run(directory, baseline, baseline_python=None):
    reports = []
    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        base = f"http://127.0.0.1:{server.server_port}"
        server.timeout = 0.1
        server.seen = []
        server.wire = []
        stock_wire = None
        stop = threading.Event()

        def serve():
            for _ in range(1200):
                if stop.is_set():
                    break
                server.handle_request()

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        try:
            modes = [] if baseline else ["off", "on", "filtered"]
            if baseline or baseline_python:
                modes.insert(0, "baseline")
            for mode in modes:
                path = directory / (mode + ".jsonl")
                server.seen.clear()
                server.wire.clear()
                if mode == "baseline" and baseline_python:
                    # Use the old package and its own native runtime on the
                    # exact same origin. Do not write bytecode to that install.
                    args = [str(baseline_python), "-B", "-E", str(Path(__file__).resolve()),
                            "--control", base]
                    result = subprocess.run(args, capture_output=True, text=True, timeout=25)
                    assert result.returncode == 0, result.stderr
                    report = json.loads(result.stdout)
                else:
                    report = run_page(base, mode, path)
                if reports:
                    for key in ("state", "closed", "exit_code"):
                        assert reports[0][key] == report[key], (key, report)
                report["seen"] = sorted(server.seen)
                assert report["seen"] == sorted(ROUTES), report
                # Compare in memory. Do not publish headers as test evidence.
                wire = sorted(server.wire)
                if stock_wire is None:
                    stock_wire = wire
                assert wire == stock_wire, "request line or headers changed with trace enabled"
                report["matches_stock_requests"] = True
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
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--baseline", action="store_true")
    modes.add_argument("--baseline-python", type=Path,
                       help="Python from a separate venv with the stock wheel installed")
    modes.add_argument("--control", help=argparse.SUPPRESS)
    parser.add_argument("--output", type=Path, help="new directory to retain evidence")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp, patch.dict(os.environ):
        # Match ci/linux/build.sh. Both wheels must resolve their own helper
        # libraries and never inherit a developer's Python or proxy override.
        for key in ("LD_LIBRARY_PATH", "RUYIJS_NECKO_PYTHON", "NECKO_CORE_LIBRARY",
                    "http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY"):
            os.environ.pop(key, None)
        if args.control:
            origin = urlsplit(args.control)
            assert args.control == f"http://127.0.0.1:{origin.port}"
            print(json.dumps(run_page(args.control, "baseline", Path(temp) / "baseline.jsonl")))
            raise SystemExit(0)
        if args.output:
            args.output.mkdir(parents=True)
        run(args.output or Path(temp), args.baseline, args.baseline_python)
