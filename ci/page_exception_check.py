"""Page event delivery and the independent Python diagnostic contract."""
import argparse
import json
from pathlib import Path

from ruyijs import Context, JSError


URL = 'https://local.test/events'
LISTENERS = """<!doctype html><title>Events</title><body><script>
window.seen = [];
window.rejections = [];
window.addEventListener('error', e => {
  seen.push({valid:e instanceof ErrorEvent && e.isTrusted && !e.bubbles && e.cancelable,
    message:e.message, type:e.error && e.error.name, file:e.filename, line:e.lineno,
    identity:e.error === window.original});
  e.preventDefault();
});
window.addEventListener('unhandledrejection', e => {
  rejections.push({valid:e instanceof PromiseRejectionEvent && e.isTrusted && e.cancelable &&
    !e.bubbles, identity:e.promise===window.rejected && e.reason===window.reason,
    message:String(e.reason)});
  e.preventDefault();
});
</script>"""


def exercise(code='', action=None):
    errors = []
    with Context(timeout=20) as ctx:
        def invoke(callback):
            try:
                callback()
            except JSError as exc:
                errors.append({'name': exc.name, 'message': exc.message[:250]})

        invoke(lambda: ctx.load_page(URL, LISTENERS + code))
        if action:
            invoke(lambda: ctx.eval(action))
        for _ in range(3):
            invoke(lambda: ctx.advance(20, max_tasks=50, max_wall_ms=500))
        state = ctx.eval('({seen: window.seen, rejected: window.rejections})')
        return dict(state, host=errors)


def run():
    rows = {
        'runtime': exercise('<script>throw (window.original = new TypeError("page-error"))</script>'),
        'syntax': exercise('<script>const twice=1</script><script>const twice=2</script>'),
        'host': exercise(action='throw new RangeError("host-error")'),
        'timer': exercise('<script>setTimeout(()=>{throw new Error("timer-error")},1)</script>'),
        'rejection': exercise("""<script>
            window.reason=new Error("rejected-here"); window.rejected=Promise.reject(reason);
            </script>"""),
        'caught': exercise("""<script>
            const p=Promise.reject('handled'); Promise.resolve().then(()=>p.catch(()=>{}));
            </script>"""),
        'reentrant': exercise("""<script>
            addEventListener('unhandledrejection', e=>{
              if(e.reason==='first') { window.second.catch(()=>{}); Promise.reject('last'); }
            });
            Promise.reject('first'); window.second=Promise.reject('second'); Promise.reject('third');
            </script>"""),
    }
    first = rows['runtime']
    checks = {
        'runtime': (len(first['seen']) == 1 and first['seen'][0]['valid'] and
                    first['seen'][0]['identity'] and first['seen'][0]['type'] == 'TypeError' and
                    'page-error' in first['seen'][0]['message'] and first['seen'][0]['line'] > 0 and
                    first['seen'][0]['file'] == URL and first['host'] and
                    first['host'][0]['name'] == 'TypeError'),
        'syntax': (len(rows['syntax']['seen']) == 1 and rows['syntax']['seen'][0]['valid'] and
                   rows['syntax']['seen'][0]['type'] == 'SyntaxError' and rows['syntax']['host'] and
                   rows['syntax']['host'][0]['name'] == 'SyntaxError'),
        'host': (not rows['host']['seen'] and rows['host']['host'] and
                 rows['host']['host'][0]['name'] == 'RangeError'),
        'timer': (rows['timer']['host'] and 'timer-error' in rows['timer']['host'][0]['message']),
        'rejection': (len(rows['rejection']['rejected']) == 1 and rows['rejection']['host'] and
                      rows['rejection']['rejected'][0]['valid'] and
                      rows['rejection']['rejected'][0]['identity'] and
                      'rejected-here' in rows['rejection']['host'][0]['message']),
        'caught': not rows['caught']['rejected'] and not rows['caught']['host'],
        'reentrant': [x['message'] for x in rows['reentrant']['rejected']] == ['first', 'third', 'last'],
    }
    return {'checks': {k: bool(v) for k, v in checks.items()}, 'rows': rows}


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = run()
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + '\n')
    print(report['checks'], flush=True)
    failures = {k: report['rows'][k] for k, v in report['checks'].items() if not v}
    if failures:
        raise AssertionError(failures)
