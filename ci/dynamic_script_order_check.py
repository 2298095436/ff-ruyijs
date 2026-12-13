"""Dynamic async=false dependencies execute in insertion order over loopback."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import threading
import time

from ruyijs import Context


def run():
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            requests.append(self.path)
            mode, name = self.path.strip('/').split('/')
            if name == 'first.js':
                time.sleep(.4)
            code = {
                'first.js': "window.library={value:42};order.push('first')",
                'second.js': "order.push('second:'+String(window.library?.value))",
                'third.js': "order.push('third')",
            }[name].encode()
            self.send_response(404 if mode == 'failed' and name == 'first.js' else 200)
            self.send_header('Content-Type', 'text/javascript')
            self.send_header('Content-Length', str(len(code)))
            self.end_headers()
            self.wfile.write(code)

        def log_message(self, *_):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f'http://127.0.0.1:{server.server_port}'
    report = dict(passed=True, targetRequests=0, checks={})
    try:
        for mode in ['ordered', 'async', 'failed']:
            with Context(timeout=15, http_timeout=5) as ctx:
                ctx.configure_clock('system')
                ctx.load_page(base+'/', '<!doctype html><script>'
                    'window.order=[];window.loads=[];window.failures=[];'
                    'for(const name of ["first","second","third"]){'
                    'const s=document.createElement("script");'
                    + ('' if mode == 'async' else 's.async=false;')
                    + 's.src="/'+mode+'/"+name+".js";'
                    's.onload=()=>loads.push(name);s.onerror=()=>failures.push(name);'
                    'document.head.appendChild(s)}</script>')
                stop = time.monotonic()+5
                while time.monotonic() < stop:
                    ctx.advance(20, max_tasks=1000, max_wall_ms=1000)
                    if ctx.eval('loads.length+failures.length') == 3:
                        break
                state = ctx.eval('({order,loads,failures})')
                if mode == 'ordered':
                    assert state == dict(order=['first', 'second:42', 'third'],
                        loads=['first', 'second', 'third'], failures=[]), state
                elif mode == 'async':
                    assert state['order'][-1] == 'first', state
                    assert set(state['order'][:-1]) == {'second:undefined', 'third'}, state
                    assert not state['failures'], state
                else:
                    assert state == dict(order=['second:undefined', 'third'],
                        loads=['second', 'third'], failures=['first']), state
                rows = ctx.net_log()
                assert len(rows) == 3 and all(row['method'] == 'GET' for row in rows), rows
                report['checks'][mode] = dict(passed=True, state=state, requests=len(rows))
                print(json.dumps(dict(check=mode, **report['checks'][mode])), flush=True)
        assert len(requests) == 9, requests
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = run()
    if args.output:
        args.output.write_text(json.dumps(report, indent=2)+'\n')


if __name__ == '__main__':
    main()
