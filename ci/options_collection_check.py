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
    "constructorDefaults": """const o=new Option('a',undefined,false,true);
        if (!o.selected || o.hasAttribute('value') || o.value!=='a') return false;
        o.defaultSelected=true; o.defaultSelected=false;
        if (o.selected) return false;
        o.selected=true; o.defaultSelected=true; o.defaultSelected=false;
        return o.selected && Option.length===0 && Object.getPrototypeOf(o)===Option.prototype""",
    "selectionAfterAdd": """const x=new Option('A');s.add(x);s.selectedIndex=-1;
        s.add(new Option('B')); if (s.selectedIndex!==0 || s.value!=='A') return false;
        x.remove();return x.selected && s.value==='B' && s.selectedOptions.length===1""",
    "selectedBefore": """const x=new Option('A','a',true,true), y=new Option('B','b',false,true);
        s.add(x);a.add(y,0);return a[0]===y && s.value==='b' && y.selected && !x.selected""",
    "optionsByName": """const x=new Option('X');x.id='byID';x.setAttribute('name','byName');
        s.add(x);if (a.byID!==x || a.byName!==x || a.namedItem('byName')!==x) return false;
        x.id='afterRename';x.setAttribute('name','length');
        if (a.byID || a.byName || a.afterRename!==x || a.length!==1) return false;
        x.remove();return a.afterRename===undefined""",
    "moveExisting": """const x=new Option('x'),y=new Option('y'),z=new Option('z');
        s.append(x,y,z);a[0]=z;return a.length===2 && a[0]===z && a[1]===y && x.parentNode===null""",
    "foreignDocument": """const doc=document.implementation.createHTMLDocument('other');
        const o=doc.createElement('option');o.text='external';a[0]=o;
        return a[0]===o && o.ownerDocument===document && o.parentNode===s && s.value==='external'""",
    "indexedDescriptor": """const o=new Option('O');Object.defineProperty(a,'0',{value:o});
        const d=Object.getOwnPropertyDescriptor(a,'0');
        return a.length===1 && a[0]===o && d.enumerable && d.writable && d.configurable""",
    "nonIndex": """a['01']=3; a['-1']=4; a['1.0']=5; a[0]=new Option('a');
        return a.length===1 && a['01']===3 && a['-1']===4 && a['1.0']===5 && a[0].text==='a'""",
    "position": """const g=document.createElement('optgroup'), x=new Option('X');
        g.appendChild(x); s.add(new Option('A')); s.add(g);
        if (x.index!==1 || a.item(1)!==x) return false;
        a.add(new Option('B'),0); if (x.index!==2) return false;
        x.remove(); return x.index===0 && a.length===2""",
    "liveSelection": """const live=s.selectedOptions, x=new Option('X'), y=new Option('Y');
        if (!(live instanceof HTMLCollection) || live.length!==0) return false;
        s.add(x); s.add(y);
        if (live!==s.selectedOptions || live[0]!==x || live.length!==1) return false;
        a.selectedIndex=1; if (live[0]!==y || live.item(0)!==y) return false;
        s.value='X'; if (live[0]!==x) return false;
        a.selectedIndex=-1; return !live.length && !live[0] && !x.selected && !y.selected""",
    "multipleReset": """const f=document.createElement('form'); f.appendChild(s); s.multiple=true;
        const x=new Option('x','X',true,true), y=new Option('y','Y'); s.add(x); s.add(y);
        const live=s.selectedOptions; y.selected=true;
        if (live.length!==2 || live[0]!==x || live[1]!==y) return false;
        x.selected=false; if (live[0]!==y || live.length!==1) return false;
        f.reset(); return live.length===1 && live[0]===x && !y.selected && a.selectedIndex===0""",
    "documentNamed": """const f=document.createElement('form'); f.id='byID'; f.name='byName';
        document.body.appendChild(f);
        try {
          return document.byName===f && document.byID===undefined &&
            document.forms.byID===f && document.forms.byName===f && document.forms.namedItem('byName')===f;
        } finally { f.remove() }""",
    "formRename": """const f=document.createElement('form'), forms=document.forms;
        f.name='oldEntry'; f.id='oldID'; document.body.appendChild(f);
        try {
          if (forms.oldEntry!==f || document.oldEntry!==f || forms.oldID!==f) return false;
          f.name='newEntry'; f.id='newID';
          if (forms.oldEntry || forms.oldID || document.oldEntry || forms.newID!==f ||
              forms.newEntry!==f || document.newEntry!==f) return false;
          f.remove(); return !forms.newEntry && !forms.newID && !document.newEntry && !forms.length;
        } finally { f.remove() }""",
    "formDuplicates": """const x=document.createElement('form'), y=document.createElement('form');
        x.name=y.name='repeatedForm'; document.body.append(x,y);
        try {
          const group=document.repeatedForm;
          if (!(group instanceof HTMLCollection) || group.length!==2 || group[0]!==x ||
              group[1]!==y || document.forms.repeatedForm!==x) return false;
          x.remove();
          return group.length===1 && group[0]===y && document.repeatedForm===y && document.forms.repeatedForm===y;
        } finally { x.remove(); y.remove() }""",
    "formAttributePaths": """const forms=document.forms, f=document.createElement('form');
        document.body.appendChild(f);
        try {
          f.setAttribute('NAME','firstEntry'); f.setAttributeNS(null,'id','entryId');
          if (document.firstEntry!==f || forms.firstEntry!==f || forms.entryId!==f) return false;
          f.setAttributeNS(null,'name','nextEntry');
          if (document.firstEntry || forms.firstEntry || document.nextEntry!==f ||
              forms.nextEntry!==f || forms.namedItem('nextEntry')!==f) return false;
          f.setAttribute('data-label','changed'); f.removeAttributeNS(null,'id');
          if (forms.entryId || document.nextEntry!==f || forms[0]!==f) return false;
          f.toggleAttribute('name', false);
          if (document.nextEntry || forms.nextEntry || forms.namedItem('nextEntry')) return false;
          f.name='lastEntry'; if (document.lastEntry!==f || forms.lastEntry!==f) return false;
          f.removeAttributeNS(null,'name');
          return forms===document.forms && !document.lastEntry && !forms.lastEntry && forms.length===1;
        } finally { f.remove() }""",
    "nestedForms": """const forms=document.forms, host=document.createElement('section');
        const box=document.createElement('div'), f=document.createElement('form');
        f.name='nestedEntry'; box.append(f); document.body.appendChild(host);
        try {
          if (forms.length || document.nestedEntry) return false;
          host.append(box);
          if (document.nestedEntry!==f || forms.nestedEntry!==f || forms.length!==1) return false;
          host.appendChild(document.createTextNode('text'));
          box.setAttribute('data-key','value'); f.setAttribute('NAME','renamedEntry');
          if (document.nestedEntry || forms.nestedEntry || document.renamedEntry!==f) return false;
          host.textContent='clear';
          if (forms.length || document.renamedEntry) return false;
          host.appendChild(box);
          if (forms[0]!==f || document.renamedEntry!==f) return false;
          host.replaceChildren(document.createElement('span'));
          return !forms.length && !document.renamedEntry && !forms.renamedEntry;
        } finally { host.remove() }""",
    "adoptedForms": """const forms=document.forms, other=document.implementation.createHTMLDocument('x');
        const remote=other.forms, f=other.createElement('form'); f.name='movedEntry';
        other.body.appendChild(f);
        try {
          if (remote.length!==1 || forms.length || document.movedEntry) return false;
          document.body.appendChild(f);
          if (remote.length || !forms.length || document.movedEntry!==f || forms[0]!==f) return false;
          other.body.appendChild(f);
          return remote[0]===f && remote.movedEntry===f && !forms.length && !document.movedEntry;
        } finally { f.remove() }""",
    "documentOverrides": """const forms=document.forms, f=document.createElement('form');
        f.name='forms'; document.body.appendChild(f);
        try {
          if (document.forms!==f || forms.namedItem('forms')!==f) return false;
          f.remove(); return document.forms===forms && !forms.length;
        } finally { f.remove() }""",
    "numericFormName": """const f=document.createElement('form'); f.name='123';
        document.body.appendChild(f);
        try {
          if (document['123']!==f || document.forms[123] || document.forms.namedItem('123')!==f) return false;
          f.name='456'; return !document['123'] && document['456']===f;
        } finally { f.remove() }""",
    "mixedDocumentName": """const f=document.createElement('form'), im=document.createElement('img');
        f.name=im.name='formPic'; document.body.append(f,im);
        try {
          const group=document.formPic;
          if (!(group instanceof HTMLCollection) || group.length!==2 || group[0]!==f || group[1]!==im ||
              document.forms.length!==1 || document.forms.formPic!==f) return false;
          im.remove(); if (group.length!==1 || document.formPic!==f) return false;
          document.body.prepend(im);
          // Firefox retains insertion order after reinsertion; Chromium uses tree order.
          if (document.formPic!==group || group.length!==2 ||
              !Array.from(group).includes(im) || !Array.from(group).includes(f)) return false;
          f.remove(); return group.length===1 && document.formPic===im && !document.forms.formPic;
        } finally { f.remove(); im.remove() }""",
    "documentNameDescriptor": """const f=document.createElement('form'); f.name='namedDesc';
        document.body.append(f);
        try {
          const d=Object.getOwnPropertyDescriptor(document,'namedDesc');
          if (!d || !d.enumerable || !d.configurable || d.writable || d.value!==f ||
              Reflect.deleteProperty(document,'namedDesc') || document.namedDesc!==f) return false;
          f.remove(); if ('namedDesc' in document) return false;
          Object.defineProperty(document,'namedDesc',{configurable:true,value:42});
          return document.namedDesc===42 && Reflect.deleteProperty(document,'namedDesc');
        } finally { f.remove(); delete document.namedDesc }""",
    "documentObjectNames": """const obj=document.createElement('object'), f=document.createElement('form');
        obj.id=f.name='objectGroup'; obj.setAttribute('name','objectGroup'); document.body.append(obj,f);
        try {
          const group=document.objectGroup;
          if (group.length!==2 || group[0]!==obj || group[1]!==f) return false;
          obj.removeAttribute('name'); if (group.length!==2 || group[0]!==obj) return false;
          obj.id='otherId'; return document.otherId===obj && document.objectGroup===f && group.length===1;
        } finally { obj.remove(); f.remove() }""",
    "optionOwnNames": """const x=new Option('X'),y=new Option('Y'); x.id='ident'; y.id='second';
        x.setAttribute('name','nick'); y.setAttribute('name','nick'); a.extra=7; s.append(x,y);
        if (Object.keys(a).join()!=='0,1,extra' ||
            Object.getOwnPropertyNames(a).join()!=='0,1,nick,ident,second,extra') return false;
        x.id='renamed'; y.setAttribute('name','item');
        return !a.ident && a.renamed===x && typeof a.item==='function' &&
          Object.getOwnPropertyNames(a).join()==='0,1,nick,renamed,second,extra'""",
    "optionDeleteName": """const x=new Option('X'); x.id='delName'; s.add(x);
        if (Reflect.deleteProperty(a,'delName') || Reflect.set(a,'delName',7) || a.delName!==x) return false;
        x.remove(); return Reflect.deleteProperty(a,'delName') && !a.delName""",
    "optionDefineName": """const x=new Option('X'); x.id='defName'; s.add(x);
        if (Reflect.defineProperty(a,'defName',{value:12,configurable:true}) || a.defName!==x) return false;
        x.id='otherName';
        return Reflect.defineProperty(a,'defName',{value:12,configurable:true}) &&
          a.defName===12 && a.otherName===x && Reflect.deleteProperty(a,'defName')""",
    "formCollisions": """const f=document.createElement('form'); f.name='item'; f.id='length';
        const forms=document.forms; document.body.appendChild(f);
        try {
          if (typeof forms.item!=='function' || forms.length!==1 || forms.namedItem('item')!==f) return false;
          Object.defineProperty(document,'ownMarker',{value:47,configurable:true});
          f.name='ownMarker'; void document.forms.length;
          f.name='changedName'; return document.ownMarker===47 && document.changedName===f;
        } finally { f.remove(); delete document.ownMarker }""",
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
