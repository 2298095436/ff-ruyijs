"""Offline and loopback regressions for ordinary reservation form controls.

No airline traffic, accounts, security scripts or captured sessions are used.
"""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import threading
import time
import traceback
from urllib.parse import parse_qs

from ruyijs import Context


def selection():
    with Context(timeout=20) as ctx:
        ctx.load_page('https://forms.test/', '''<!doctype html><form id=f>
<select id=s name=route><optgroup disabled><option value=blocked>Blocked</option></optgroup>
<option value=first>First</option><option value=second>Second</option></select>
<select id=m name=multi multiple><option value=a>A</option><option value=b>B</option></select>
<select id=list size=4><option value=a>A</option></select>
<select id=text name=text><option>  Alpha \n  Beta  </option></select>
</form>''')
        state = ctx.eval('''(()=>{const s=document.querySelector('#s');return {
            value:s.value,index:s.selectedIndex,flags:Array.from(s.options).map(o=>o.selected),
            data:Array.from(new FormData(document.querySelector('#f')).entries()),
            list:document.querySelector('#list').selectedIndex}})()''')
        assert state['value'] == 'first' and state['index'] == 1, state
        assert state['flags'] == [False, True, False], state
        assert state['data'] == [['route', 'first'], ['text', 'Alpha Beta']], state
        assert state['list'] == -1, state
        ctx.eval("document.querySelector('#s').value='second';void 0")
        assert ctx.eval("document.querySelector('#s').selectedIndex") == 2
        assert ctx.eval("Array.from(new FormData(document.querySelector('#f')).entries())[0]") == ['route', 'second']
        ctx.eval("document.querySelector('#s').selectedIndex=1;void 0")
        assert ctx.eval("document.querySelector('#s').value") == 'first'
        ctx.eval("document.querySelector('#s').value='missing';void 0")
        assert ctx.eval("document.querySelector('#s').selectedIndex") == -1
        assert ctx.eval("new FormData(document.querySelector('#f')).has('route')") is False
        ctx.eval("document.querySelector('#s').selectedIndex=-1;void 0")
        assert ctx.eval("document.querySelector('#s').value") == ''
        ctx.eval("document.querySelector('#s').options[2].selected=true;void 0")
        assert ctx.eval("Array.from(document.querySelector('#s').options).map(o=>o.selected)") == [False, False, True]
        ctx.eval("document.querySelector('#m').options[0].selected=true;document.querySelector('#m').options[1].selected=true;void 0")
        assert ctx.eval("new FormData(document.querySelector('#f')).getAll('multi')") == ['a', 'b']
        ctx.eval("document.querySelector('#m').value='b';void 0")
        assert ctx.eval("new FormData(document.querySelector('#f')).getAll('multi')") == ['b']
        ctx.eval("document.querySelector('#f').reset();void 0")
        assert ctx.eval("document.querySelector('#s').value") == 'first'
        assert ctx.eval("new FormData(document.querySelector('#f')).getAll('multi')") == []
        ctx.eval("document.querySelector('#s').innerHTML='<option value=x>X</option><option value=y>Y</option>';void 0")
        assert ctx.eval("document.querySelector('#s').value") == 'x'
        ctx.eval("document.querySelector('#s').value='y';void 0")
        assert ctx.eval("new FormData(document.querySelector('#f')).get('route')") == 'y'
    return dict(passed=True, defaultSelection=True, setters=True, explicitEmpty=True,
                disabledGroup=True, multiple=True, reset=True, liveOptions=True)


def visibility():
    with Context(timeout=20) as ctx:
        ctx.load_page('https://forms.test/', '''<!doctype html><style>
input{display:block!important;width:120px;height:30px}</style>
<input type=hidden id=hidden name=year value=2026><input id=visible>
<div id=none style="display:none"><input id=child></div>
<div id=empty style="display:block;width:0;height:0"></div>''')
        state = ctx.eval('''(()=>{const info=id=>{const e=document.getElementById(id);return {
            width:e.offsetWidth,height:e.offsetHeight,rects:e.getClientRects().length,
            display:getComputedStyle(e).display}};return {hidden:info('hidden'),visible:info('visible'),
            child:info('child'),empty:info('empty')}})()''')
        assert state['hidden'] == dict(width=0, height=0, rects=0, display='none'), state
        assert state['child']['rects'] == 0, state
        assert state['visible']['width'] > 0 and state['visible']['rects'] == 1, state
        assert state['empty']['rects'] == 1, state
        ctx.eval("document.querySelector('#hidden').type='text';void 0")
        assert ctx.eval("document.querySelector('#hidden').getClientRects().length") == 1
        ctx.eval("document.querySelector('#hidden').type='HiDdEn';void 0")
        assert ctx.eval("document.querySelector('#hidden').getClientRects().length") == 0
        error = ctx.eval('''(()=>{try{document.querySelectorAll(':hidden[name="year"]');return null}
            catch(e){return e.name}})()''')
        assert error == 'SyntaxError', error
    return dict(passed=True, hiddenInputHasNoBox=True, typeMutation=True,
                emptyVisibleBoxPreserved=True, jqueryPseudoRequiresLibrary=True)


def table():
    with Context(timeout=20) as ctx:
        ctx.load_page('https://forms.test/', '''<!doctype html><style>
.airport{display:table;width:320px;border-spacing:0}
.airport>div{display:table-cell}
select{display:inline-block;width:100%;height:39px}
</style><div class=airport><div><select id=dep><option>A</option></select></div>
<div><select id=arr><option>B</option></select></div></div>''')
        state = ctx.eval('''(()=>{const rect=id=>{const r=document.querySelector(id).getBoundingClientRect();
            return {x:r.x,y:r.y,width:r.width,height:r.height}};
            return {dep:rect('#dep'),arr:rect('#arr'),parent:rect('.airport')}})()''')
        assert state['dep']['width'] > 0 and state['arr']['width'] > 0, state
        assert state['dep']['height'] >= 39 and state['arr']['height'] >= 39, state
        assert state['arr']['x'] > state['dep']['x'], state
        assert abs(state['arr']['y'] - state['dep']['y']) < .02, state
        assert state['parent']['height'] >= 39, state
    return dict(passed=True, anonymousTableRow=True, controlsVisible=True, geometry=state)


def post():
    received = []
    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            body = self.rfile.read(int(self.headers.get('Content-Length', 0))).decode()
            received.append(parse_qs(body, keep_blank_values=True))
            content = b'<!doctype html><title>received</title>'
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.send_header('Content-Length', str(len(content)))
            self.end_headers()
            self.wfile.write(content)
        def log_message(self, *_):
            pass
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f'http://127.0.0.1:{server.server_port}'
    try:
        with Context(timeout=20, http_timeout=5) as ctx:
            ctx.configure_clock('system')
            ctx.load_page(base+'/', '<!doctype html><form id=f method=post action="'+base+'/submit">'
                '<select name=departure><option value=AAA>Airport A</option></select>'
                '<select id=arr name=arrival><option value=BBB>Airport B</option><option value=CCC>Airport C</option></select>'
                '<select name=children><option value=0>0</option></select>'
                '<input type=hidden name=year value=2026><button id=submit name=continue value=yes>Continue</button></form>')
            ctx.eval("document.querySelector('#arr').value='CCC';void 0")
            ctx.eval("document.querySelector('#f').requestSubmit(document.querySelector('#submit'));void 0")
            stop = time.monotonic()+10
            while time.monotonic() < stop:
                ctx.advance(20, max_tasks=1000, max_wall_ms=1000)
                if received and ctx.eval("document.title === 'received'"):
                    break
            assert received == [dict(departure=['AAA'], arrival=['CCC'], children=['0'], year=['2026'],
                                     **{'continue': ['yes']})], received
            assert ctx.eval('location.href') == base+'/submit'
            assert ctx.eval('document.title') == 'received'
            posts = [row for row in ctx.net_log() if row['method'] == 'POST']
            assert len(posts) == 1 and posts[0]['status'] == 200, posts
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)
    return dict(passed=True, loopbackPosts=len(received), fields=received[0],
                responseCommitted=True, duplicatePosts=0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = dict(passed=True, targetRequests=0, checks={})
    for name, check in [('selection', selection), ('visibility', visibility), ('table', table), ('post', post)]:
        try:
            report['checks'][name] = check()
        except Exception as error:
            report['passed'] = False
            report['checks'][name] = dict(passed=False, errorType=type(error).__name__,
                                         message=str(error), traceback=traceback.format_exc())
        print(json.dumps(dict(check=name, **report['checks'][name])), flush=True)
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2)+'\n')
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
