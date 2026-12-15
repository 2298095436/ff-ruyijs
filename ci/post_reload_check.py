"""Ordinary POST reload keeps its body; GET redirects and URL assignment clear it."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import threading
import time
import traceback
from urllib.parse import parse_qsl

from ruyijs import Context


EXPECTED = [('state', 'one'), ('state', 'two'), ('text', 'alpha beta'), ('continue', 'yes')]


def check_case(kind):
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def respond(self, method):
            body = self.rfile.read(int(self.headers.get('Content-Length', 0))).decode()
            requests.append(dict(method=method, path=self.path, body=body,
                contentType=self.headers.get('Content-Type', '')))
            if self.path.startswith('/redirect-'):
                self.send_response(int(self.path.split('-')[-1]))
                self.send_header('Location', '/destination')
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            content = ('<!doctype html><title>received-' + str(len(requests)) + '</title><p>real local response</p>').encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.send_header('Content-Length', str(len(content)))
            self.end_headers()
            self.wfile.write(content)

        def do_GET(self):
            self.respond('GET')

        def do_POST(self):
            self.respond('POST')

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f'http://127.0.0.1:{server.server_port}'

    def drive(context, generation):
        stop = time.monotonic() + 10
        while time.monotonic() < stop:
            if context.document_generation() > generation and context.eval('document.readyState') == 'complete':
                return
            context.advance(0, max_tasks=1000, max_wall_ms=1000)
        raise TimeoutError('Local navigation did not commit')

    try:
        with Context(timeout=20, http_timeout=5) as context:
            context.configure_clock('system')
            if kind == 'get':
                context.navigate(base + '/destination')
            else:
                action = '/' + kind if kind.startswith('redirect-') else '/submitted'
                context.load_page(base + '/', '<!doctype html><form id=f method=post action="' + action + '">'
                    '<input type=hidden name=state value=one><input type=hidden name=state value=two>'
                    '<input name=text value="alpha beta"><button id=go name=continue value=yes>Continue</button></form>')
                generation = context.document_generation()
                context.eval('document.getElementById("f").requestSubmit(document.getElementById("go"));void 0')
                drive(context, generation)
                assert requests[0]['method'] == 'POST', requests
                assert parse_qsl(requests[0]['body'], keep_blank_values=True) == EXPECTED, requests
            if kind == 'host-load':
                context.load_page(base + '/host-content', '<!doctype html><title>host document</title>')
            generation = context.document_generation()
            history = context.eval('history.length')
            before_count = len(requests)
            expression = 'location.href=location.href;void 0' if kind == 'assign' else 'location.reload();void 0'
            context.eval(expression)
            drive(context, generation)
            assert len(requests) == before_count + 1, requests
            last = requests[-1]
            expected_method = 'POST' if kind in ['post', 'redirect-307', 'redirect-308'] else 'GET'
            assert last['method'] == expected_method, requests
            if expected_method == 'POST':
                assert last['body'] == requests[0]['body'], requests
                assert last['contentType'] == requests[0]['contentType'] == 'application/x-www-form-urlencoded', requests
            else:
                assert last['body'] == '' and last['contentType'] == '', requests
            if kind != 'assign':
                assert context.eval('history.length') == history, (history, context.eval('history.length'))
            if kind.startswith('redirect-'):
                assert last['path'] == '/destination', requests
            if kind == 'host-load':
                assert last['path'] == '/host-content', requests
            return dict(passed=True, finalMethod=last['method'], requestCount=len(requests),
                lastPath=last['path'], bodyRetained=bool(last['body']), singleReload=True)
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = dict(passed=True, targetRequests=0, checks={})
    for kind in ['post', 'get', 'assign', 'host-load', 'redirect-301', 'redirect-302', 'redirect-303', 'redirect-307', 'redirect-308']:
        try:
            report['checks'][kind] = check_case(kind)
        except Exception as error:
            report['passed'] = False
            report['checks'][kind] = dict(passed=False, errorType=type(error).__name__, message=str(error), traceback=traceback.format_exc())
        print(json.dumps(dict(check=kind, **report['checks'][kind])), flush=True)
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        temporary = args.output.with_suffix('.writing')
        temporary.write_text(json.dumps(report, ensure_ascii=False, indent=2))
        temporary.replace(args.output)
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
