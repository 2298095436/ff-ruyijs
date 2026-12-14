"""Offline and loopback checks for top-level document identity."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import threading
import time

from ruyijs import Context, Engine


def documents():
    with Context(timeout=20) as ctx:
        assert ctx.document_generation() == 0
        ctx.configure_clock("logical", epoch_ms=1700000000000)
        url = "https://local.test/doc"
        ctx.load_page(url, "<title>One</title>")
        assert ctx.document_generation() == 1
        ctx.load_page(url, '<title>One</title><iframe srcdoc="<b>child</b>"></iframe>')
        ctx.advance(50)
        assert ctx.eval("document.querySelector('iframe').contentDocument.body.textContent") == "child"
        assert ctx.document_generation() == 2
        ctx.eval("location.hash = 'section'; void 0")
        ctx.advance(50)
        assert ctx.eval("location.hash") == "#section"
        assert ctx.document_generation() == 2
        return dict(initial=0, hostLoads=2, childAndHashUnchanged=True)


def submissions():
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            body = self.rfile.read(int(self.headers["Content-Length"])).decode()
            requests.append((self.path, body))
            status = int(self.path[1:])
            data = (b'<title>Results</title><main id="success">Ready</main>' if status == 200
                    else b'<title>Results</title><main id="error">Rejected</main>' if status == 403
                    else b'')
            self.send_response(status)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, *_):
            pass

    results = []
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for code in (200, 204, 205, 403):
                url = f"http://127.0.0.1:{server.server_port}/{code}"
                with Context(timeout=20, http_timeout=5) as ctx:
                    ctx.configure_clock("system")
                    ctx.load_page(url, '<title>Results</title><form method="post">'
                                  '<button id="go" name="item" value="A">Show</button></form>')
                    before = ctx.document_generation()
                    ctx.click('document.querySelector("#go")', hold_ms=0)
                    assert before == ctx.document_generation()
                    end = time.monotonic() + 8
                    while True:
                        ctx.advance(20, max_tasks=1, max_wall_ms=1000)
                        posts = [r for r in ctx.net_log() if r["method"] == "POST"]
                        if posts and posts[0]["status"]:
                            break
                        if time.monotonic() > end:
                            raise TimeoutError(f"Missing loopback response {code}")
                    assert len(posts) == 1 and posts[0]["status"] == code
                    assert posts[0]["url"] == url and not posts[0]["matched"]
                    assert ctx.document_generation() == before
                    assert ctx.eval("document.title") == "Results"
                    assert ctx.eval("!!document.getElementById('go')")
                    ctx.advance(50, max_tasks=1000, max_wall_ms=1000)
                    changed = ctx.document_generation() - before
                    assert changed == int(code in (200, 403)), (changed, code)
                    assert ctx.eval("location.href") == url
                    assert ctx.eval("!!document.getElementById('success')") == (code == 200)
                    assert ctx.eval("!!document.getElementById('error')") == (code == 403)
                    assert ctx.eval("!!document.getElementById('go')") == (code in (204, 205))
                    results.append(dict(status=code, generationDelta=changed))
        finally:
            server.shutdown()
            thread.join(timeout=2)
    assert requests == [(f"/{n}", "item=A") for n in (200, 204, 205, 403)], requests
    return results


def isolation():
    with Engine(timeout=40) as engine:
        with engine.context(timeout=20) as first, engine.context(timeout=20) as second:
            url = "https://local.test/inline"
            first.put_resource(url, "<title>Only</title>")
            first.navigate(url)
            assert first.eval("document.title") == "Only"
            assert first.document_generation() == 1
            assert second.document_generation() == 0
    return dict(contexts=2, isolated=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = dict(documents=documents(), submissions=submissions(), engine=isolation(), passed=True)
    data = json.dumps(report, indent=2)
    if args.output:
        args.output.write_text(data + "\n", encoding="utf-8")
    print(data)


if __name__ == "__main__":
    main()
