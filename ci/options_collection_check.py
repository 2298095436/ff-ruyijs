"""Native select and registry regression checks. No page-side compatibility script."""
import argparse
import json
from pathlib import Path

from ruyijs import Context


CASES = {
    "constructor": """const o=new Option('A','42',true);
        return o.ownerDocument===document && o instanceof HTMLOptionElement &&
          o.defaultSelected && !o.selected && o.value==='42' && o.text==='A' &&
          new Option('B').value==='B' && new Option('C','v',false,true).selected""",
    "registry": """class Elem extends HTMLElement {}
        customElements.define('x-check',Elem);
        return customElements.get('div')===undefined && customElements.get('DIV')===undefined &&
          customElements.get('x-unset')===undefined && customElements.get('x-check')===Elem""",
    "append": """const x=new Option('X','x'); a[0]=x;
        return a===s.options && a instanceof HTMLOptionsCollection &&
          a instanceof HTMLCollection && a[0]===x && a.item(0)===x &&
          x.parentNode===s && a.length===1 && s.length===1 && s.value==='x'""",
    "replace": """const x=new Option('X'), y=new Option('Y');
        s.appendChild(x); a[0]=y;
        return !x.parentNode && s.firstChild===y && a.length===1 && a.item(0)===y""",
    "sparse": """const x=new Option('X'); a[3]=x;
        return a.length===4 && s.children.length===4 && a[3]===x &&
          [...a].map(o=>o.text).join('|')==='|||X'""",
    "delete": """a[0]=new Option('X'); a[1]=new Option('Y'); a[0]=null; a[7]=null;
        return s.length===1 && a[0].text==='Y' && a.item(1)===null""",
    "length": """a.length=3; const first=a[0]; s.length=1;
        return a[0]===first && a.length===1 && s.children.length===1 && a[1]===undefined""",
    "insertion": """const o=new Option('B'), x=new Option('A'), y=new Option('C');
        s.add(o); a.add(x,0); a.add(y,null); s.remove(1); a.remove(-1);
        return a.length===2 && s.item(0)===x && a.item(1)===y &&
          s.item(7)===null && o.parentNode===null""",
    "group": """const g=document.createElement('optgroup'), b=new Option('B');
        g.appendChild(b); s.add(g); a.add(new Option('A'),b); a[1]=new Option('C');
        if (b.parentNode || g.children.length!==2 || g.lastChild.text!=='C') return false;
        a.remove(0); return g.children.length===1 && s.options[0]===g.firstChild""",
    "selectedIndex": """s.append(new Option('A'),new Option('B')); a.selectedIndex=1;
        if (s.selectedIndex!==1 || !a[1].selected || s.value!=='B') return false;
        s.selectedIndex=-1; return a.selectedIndex===-1 && s.value===''""",
    "namedItem": """const x=new Option('X'); x.id='entry'; s.add(x);
        return s.namedItem('entry')===x && a.namedItem('entry')===x &&
          s.namedItem('missing')===null""",
    "descriptor": """a[0]=new Option('A'); const d=Object.getOwnPropertyDescriptor(a,'0');
        a.extra=7; return d.writable && d.enumerable && d.configurable &&
          a.extra===7 && Reflect.deleteProperty(a,'0')===false && a.length===1""",
    "invalid": """let rejected=0;
        try { a[0]=document.createElement('div') } catch(e){if(e.name==='TypeError') rejected++}
        try { a.add(new Option('X'), new Option('Y')) } catch(e){if(e.name==='NotFoundError') rejected++}
        return rejected===2 && a.length===0""",
    "submission": """const f=document.createElement('form'); f.appendChild(s); s.name='choice';
        s.add(new Option('A','a')); s.add(new Option('B','b')); s.options.selectedIndex=1;
        return new FormData(f).get('choice')==='b'""",
}


def script(source):
    return """(()=>{const s=document.createElement('select'), a=s.options;
          """ + source + "\n})()"


def run():
    result = {}
    with Context(timeout=20) as ctx:
        ctx.load_page('https://local.test/options', '<!doctype html><title>Options</title>')
        for name, source in CASES.items():
            try:
                result[name] = ctx.eval(script(source))
            except Exception as exc:
                result[name] = str(exc)[:240]
            print(name, result[name], flush=True)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    results = run()
    if args.output:
        args.output.write_text(json.dumps(results, indent=2) + '\n')
    assert all(value is True for value in results.values()), results
