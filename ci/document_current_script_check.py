"""Borrowed currentScript getters follow the receiver's Document owner."""
import json

from ruyijs import Context


FRAME = '''<!doctype html><title>frame</title><script id="frame-script">
const get = Object.getOwnPropertyDescriptor(parent.Document.prototype, 'currentScript').get;
const local = document.currentScript, borrowed = get.call(document);
parent.__duringFrame = {same: local === borrowed, id: borrowed.id,
                       owner: borrowed.ownerDocument === document};
</script>'''
READ = '''(()=>{
  const other = f.contentWindow, doc = other.document;
  const topGet = Object.getOwnPropertyDescriptor(Document.prototype, 'currentScript').get;
  const frameGet = Object.getOwnPropertyDescriptor(other.Document.prototype, 'currentScript').get;
  const call = (get, value) => {try {return {ok:true, value:get.call(value) === null};}
                              catch(e) {return {ok:false, name:e.name};}};
  return {duringFrame:window.__duringFrame,
    topOwn:call(topGet, document), frameOwn:call(frameGet, doc),
    topOnFrame:call(topGet, doc), frameOnTop:call(frameGet, document),
    detached:call(topGet, document.implementation.createHTMLDocument('detached')),
    badObject:call(topGet, {}), badNode:call(topGet, document.body),
    badNull:call(topGet, null), badWindow:call(frameGet, window)};
})()'''
TOP_SCRIPT = '''(()=>{
  const get = Object.getOwnPropertyDescriptor(f.contentWindow.Document.prototype, 'currentScript').get;
  const own = document.currentScript, foreign = get.call(document);
  window.__duringTop = {same:own === foreign, id:foreign.id, owner:foreign.ownerDocument === document};
  window.__pageOriginIsolation = c.contentDocument === null;
})()'''
EXPECTED_NULL = {'ok': True, 'value': True}
EXPECTED_ERROR = {'ok': False, 'name': 'TypeError'}


def main():
    with Context(timeout=30) as ctx:
        ctx.put_resource('https://current-script.test/frame', FRAME)
        ctx.put_resource('https://other.current-script.test/frame', '<!doctype html><p>cross origin</p>')
        ctx.load_page('https://current-script.test/', '''<!doctype html><iframe id=f src="/frame"></iframe>
<iframe id=c src="https://other.current-script.test/frame"></iframe>''')
        for _ in range(6):
            ctx.advance(10, max_tasks=100)
        got = ctx.eval(READ)
        for key in ['topOwn', 'frameOwn', 'topOnFrame', 'frameOnTop', 'detached']:
            assert got[key] == EXPECTED_NULL, (key, got[key])
        for key in ['badObject', 'badNode', 'badNull', 'badWindow']:
            assert got[key] == EXPECTED_ERROR, (key, got[key])
        assert got['duringFrame'] == {'same': True, 'id': 'frame-script', 'owner': True}, got
        ctx.eval('''const s=document.createElement('script');s.id='top-script';s.textContent='''
                 + json.dumps(TOP_SCRIPT) + ''';document.head.appendChild(s);void 0''')
        assert ctx.eval('__duringTop') == {'same': True, 'id': 'top-script', 'owner': True}
        assert ctx.eval('__pageOriginIsolation') is True
        assert ctx.eval('document.currentScript === null && f.contentDocument.currentScript === null') is True
        assert ctx.eval('6*7') == 42
    assert ctx.closed and ctx._process.returncode == 0
    print('ok currentScript: cross-realm nulls, real script identity/owner both directions, '
          'invalid receiver brands and page same-origin isolation')


if __name__ == '__main__':
    main()
