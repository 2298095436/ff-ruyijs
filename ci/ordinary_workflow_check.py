"""Synthetic loopback booking/card/cancellation flow; never accesses an airline."""
import argparse
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import html
import json
from pathlib import Path
import secrets
import threading
import time
from urllib.parse import parse_qs

from ruyijs import Context


def run_case(scenario):
    requests = []
    reservation = dict(token=None, active=False, creations=0, cancellations=0)

    def form(page, action, fields=''):
        return ('<!doctype html><title>'+page+'</title><style>'
            'input,button,select{display:inline-block;width:140px;height:30px}'
            '</style><main id="'+page+'"><form method="post" action="'+action+'">'
            + fields + '<button id="next" type="submit" name="continue" value="yes">'
            'Continue</button></form></main>').encode()

    class Handler(BaseHTTPRequestHandler):
        def send(self, body, status=200):
            self.send_response(status)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            requests.append(dict(method='GET', path=self.path))
            if self.path != '/':
                return self.send(b'not found', 404)
            self.send(form('query', '/query',
                '<select name="departure"><option value="AAA">Airport A</option></select>'
                '<select name="arrival"><option value="BBB">Airport B</option></select>'
                '<select name="children"><option value="0">0</option></select>').replace(
                    b'<title>query</title>', b'<title>fare</title>'))

        def do_POST(self):
            fields = parse_qs(self.rfile.read(int(self.headers.get('Content-Length', 0))).decode(),
                              keep_blank_values=True)
            requests.append(dict(method='POST', path=self.path, fields=fields))
            if self.path == '/query':
                if scenario == 'denied':
                    return self.send(b'<!doctype html><title>rejected</title><main id="rejected">Denied</main>', 403)
                if scenario == 'interstitial':
                    return self.send(b'<!doctype html><title>fare</title><main id="fare">Verification required</main>')
                if fields.get('departure') != ['AAA'] or fields.get('children') != ['0']:
                    return self.send(b'incomplete query', 400)
                return self.send(form('fare', '/fare', '<input type="hidden" name="fare" value="fixture">'))
            if self.path == '/fare':
                return self.send(form('passenger', '/passenger', '<input id="passenger-field" name="passenger">'))
            if self.path == '/passenger':
                if fields.get('passenger') != ['Fixture']:
                    return self.send(b'incomplete passenger', 400)
                return self.send(form('contact', '/contact', '<input id="contact-field" name="contact">'))
            if self.path == '/contact':
                if fields.get('contact') != ['fixture@example.invalid']:
                    return self.send(b'incomplete contact', 400)
                return self.send(form('confirm', '/create', '<input type="hidden" name="confirm" value="fixture">'))
            if self.path == '/create':
                reservation['creations'] += 1
                if reservation['token']:
                    return self.send(b'duplicate creation', 409)
                reservation.update(token=secrets.token_hex(16), active=True)
                token = html.escape(reservation['token'])
                return self.send(form('complete', '/card', '<input type="hidden" name="reservation" value="'+token+'">'))
            if self.path in {'/card', '/cancel'}:
                if not reservation['active'] or fields.get('reservation') != [reservation['token']]:
                    return self.send(b'not an owned active reservation', 409)
                if self.path == '/card':
                    token = html.escape(reservation['token'])
                    controls = ''.join('<input name="'+name+'" value="">' for name in
                        ['cardNumber', 'securityCode', 'firstName', 'lastName', 'month', 'year'])
                    return self.send(form('inputcard', '/cancel',
                        '<input type="hidden" name="reservation" value="'+token+'">'+controls))
                reservation['cancellations'] += 1
                reservation['active'] = False
                return self.send(b'<!doctype html><title>cancelcomplete</title><main id="cancelcomplete">Cancelled</main>')
            self.send(b'unknown operation', 404)

        def log_message(self, *_):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f'http://127.0.0.1:{server.server_port}'
    steps = []
    try:
        with Context(timeout=15, http_timeout=5) as ctx:
            ctx.configure_clock('system')
            ctx.navigate(base+'/')

            def submit_once(path, expected):
                before = sum(row['method'] == 'POST' and row['path'] == path for row in requests)
                if before:
                    raise RuntimeError('This business operation was already sent: '+path)
                generation = ctx.document_generation()
                ctx.click('document.getElementById("next")', hold_ms=0)
                stop = time.monotonic()+5
                while time.monotonic() < stop:
                    ctx.advance(20, max_tasks=1000, max_wall_ms=1000)
                    posts = [row for row in ctx.net_log() if row['method'] == 'POST' and row['url'] == base+path]
                    if len(posts) > 1:
                        raise RuntimeError('Duplicate POST: '+path)
                    if not posts or not posts[0]['status']:
                        continue
                    status = posts[0]['status']
                    if status != 200 or posts[0].get('error'):
                        steps.append(dict(path=path, status=status, stopped=True, reason='response'))
                        return False
                    delta = ctx.document_generation() - generation
                    if not delta or ctx.eval("document.readyState") != 'complete':
                        continue
                    if delta != 1 or ctx.eval('location.href') != base+path:
                        raise RuntimeError('Unexpected destination or document count at '+path)
                    selector = 'main#'+expected
                    if expected != 'cancelcomplete':
                        selector += ' form button#next:not([disabled])'
                    if expected == 'fare':
                        selector = 'main#fare form[action="/fare"] input[name="fare"]'
                    if not ctx.eval('!!document.querySelector('+json.dumps(selector)+')'):
                        steps.append(dict(path=path, status=status, stopped=True, reason='missing-controls'))
                        return False
                    steps.append(dict(path=path, status=status, document=expected, generationDelta=delta))
                    return True
                raise TimeoutError('No transition; operation was not resubmitted: '+path)

            if not submit_once('/query', 'fare'):
                expected = {'denied': (403, 'response'), 'interstitial': (200, 'missing-controls')}
                assert (steps[0]['status'], steps[0]['reason']) == expected[scenario], steps
                assert reservation['creations'] == reservation['cancellations'] == 0
            else:
                assert scenario == 'complete'
                assert submit_once('/fare', 'passenger')
                ctx.type('Fixture', target='document.getElementById("passenger-field")', interval_ms=0)
                state = ctx.eval('({value:document.getElementById("passenger-field").value,active:document.activeElement?.id,fields:Array.from(new FormData(document.querySelector("form")).entries())})')
                assert state['value'] == 'Fixture', state
                assert submit_once('/passenger', 'contact')
                ctx.type('fixture@example.invalid', target='document.getElementById("contact-field")', interval_ms=0)
                assert ctx.eval('document.getElementById("contact-field").value') == 'fixture@example.invalid'
                assert submit_once('/contact', 'confirm')
                assert submit_once('/create', 'complete')
                assert submit_once('/card', 'inputcard')
                card = ctx.eval('Array.from(document.querySelectorAll("#inputcard input:not([type=hidden])")).map(e=>({name:e.name,value:e.value}))')
                assert len(card) == 6 and all(field['value'] == '' for field in card), card
                assert submit_once('/cancel', 'cancelcomplete')
                assert not reservation['active'] and reservation['creations'] == reservation['cancellations'] == 1
            counts = Counter(row['path'] for row in requests if row['method'] == 'POST')
            paths = ['/query', '/fare', '/passenger', '/contact', '/create', '/card', '/cancel']
            expected_paths = paths if scenario == 'complete' else ['/query']
            assert [row['path'] for row in requests] == ['/'] + expected_paths, counts
            assert counts == Counter(expected_paths), counts
            return dict(passed=True, synthetic=True, targetRequests=0, physicalContexts=1,
                deniedQuery=scenario == 'denied', steps=steps, creations=reservation['creations'],
                blankCardReached=scenario == 'complete', cancellations=reservation['cancellations'],
                activeReservations=int(reservation['active']), paymentSubmissions=0,
                businessPostCounts=dict(counts))
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = dict(passed=True, synthetic=True, checks={})
    for name in ('complete', 'denied', 'interstitial'):
        report['checks'][name] = run_case(name)
        print(json.dumps(dict(check=name, **report['checks'][name])), flush=True)
    if args.output:
        args.output.write_text(json.dumps(report, indent=2)+'\n')


if __name__ == '__main__':
    main()
