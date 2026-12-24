"""Run local synthetic regressions with an explicitly selected js-bytecode shell."""

from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from ruyijs import Context, Engine, get_runtime_path
from ruyijs.bytecode import Analysis, FormatError, IncompleteTrace, Index, Trace, dispatchers

ROOT = "https://offline.invalid/demo.js"
OTHER = "https://offline.invalid/other.js"
PREFIX = "RUYIJS_BYTECODE_"


class BytecodeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shell = (Path(os.environ["RUYIJS_SHELL"]).resolve() if "RUYIJS_SHELL" in os.environ
                     else get_runtime_path() / "dist/js-bytecode")
        if cls.shell.name != "js-bytecode" or not cls.shell.is_file():
            raise RuntimeError("set RUYIJS_SHELL to the isolated js-bytecode executable")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name)
        self.path = self.directory / "trace.rbc"

    @contextmanager
    def settings(self, path=None, *, jsonl=None, **options):
        settings = {"TRACE": 1, "FILE": path or self.path, "SCRIPTS": "*/demo.js", "STATS": 1, **options}
        with patch.dict(os.environ):
            for name in list(os.environ):
                if name.startswith((PREFIX, "RUYIJS_KEYPATH_")):
                    del os.environ[name]
            os.environ.update({PREFIX + k: str(v) for k, v in settings.items() if v is not None})
            if jsonl:
                opts = {"TRACE": 1, "FILE": self.directory / "old.jsonl", **jsonl}
                os.environ.update({"RUYIJS_KEYPATH_" + k: str(v) for k, v in opts.items()})
            yield

    @contextmanager
    def record(self, path=None, **options):
        with self.settings(path, **options), Context(shell=self.shell, timeout=15) as ctx:
            process = ctx._process
            yield ctx
        self.assertEqual(process.returncode, 0)

    def read(self, path=None):
        trace = Trace(path or self.path)
        rows = list(trace)
        self.assertEqual(trace.status, "complete")
        self.assertEqual(trace.path.stat().st_mode & 0o077, 0)
        return trace, rows

    @unittest.skipIf("RUYIJS_SHELL" in os.environ, "explicit shell override")
    def test_installed_routing(self):
        for active, jsonl, name in ((0, None, "js"), (0, {"SCRIPTS": ROOT}, "js-keypath"),
                                   (1, None, "js-bytecode"), (1, {"SCRIPTS": ROOT}, "js-bytecode")):
            with self.settings(TRACE=active, jsonl=jsonl):
                with Context() as ctx:
                    self.assertEqual(ctx.shell, self.shell.with_name(name))
                    self.assertEqual(ctx.eval("3*14", filename=ROOT), 42)
                self.assertEqual(self.path.exists(), bool(active))
                self.path.unlink(missing_ok=True)
                (self.directory / "old.jsonl").unlink(missing_ok=True)
        with self.settings(), Engine() as engine:
            self.assertEqual(engine.shell, self.shell)
            with engine.context() as ctx:
                self.assertEqual(ctx.eval("21+21", filename=ROOT), 42)
        self.read()

    def test_opt_in(self):
        for options in ({"TRACE": 0}, {"FILE": None}, {"SCRIPTS": None}, {"NATIVE": "yes"},
                        {"INTERPRET": 0, "SEED": 1},
                        {"SCRIPTS": "*/other.js"}, {"MAX_BYTES": -1}, {"SEED": 2**64}):
            with self.subTest(options=options), self.record(**options) as ctx:
                self.assertEqual(ctx.eval("eval('40 + 2')", filename=ROOT), 42)
                if options.get("TRACE") == 0:
                    maps = Path(f"/proc/{ctx._process.pid}/maps").read_text()
                    self.assertNotIn("/memfd:ruyijs-bytecode", maps)
            self.assertFalse(self.path.exists())
        self.path.write_bytes(b"do not overwrite")
        with self.record() as ctx:
            self.assertEqual(ctx.eval("40 + 2", filename=ROOT), 42)
        self.assertEqual(self.path.read_bytes(), b"do not overwrite")

    def test_channels(self):
        with self.settings(self.directory / "old.jsonl", jsonl={"SCRIPTS": ROOT}):
            with self.assertRaisesRegex(ValueError, "must be different"):
                with Context(shell=self.shell):
                    self.fail("same-path configuration started a shell")
        self.assertFalse((self.directory / "old.jsonl").exists())
        alias = self.directory / "alias.rbc"
        alias.symlink_to(self.path)
        with self.record(alias) as ctx:
            self.assertEqual(ctx.eval("42", filename=ROOT), 42)
        self.assertFalse(self.path.exists())
        with self.record(jsonl={"SCRIPTS": OTHER, "PAYLOADS": 1}) as ctx:
            maps = Path(f"/proc/{ctx._process.pid}/maps").read_text()
            self.assertIn("/memfd:ruyijs-bytecode", maps)
            self.assertIn("/memfd:ruyijs-keypath", maps)
            ctx.eval("JSON.stringify(40)", filename=ROOT)
            ctx.eval("JSON.stringify(42)", filename=OTHER)
        trace, rows = self.read()
        self.assertEqual([s.url for s in trace.sources.values()], [ROOT])
        self.assertIn("40", [r["value"] for r in rows if r["kind"] == "native_end"])
        path = self.directory / "old.jsonl"
        lines = [json.loads(row) for row in path.read_text().splitlines()]
        self.assertEqual([row["kind"] for row in lines], ["script", "serialize"])
        self.assertEqual(lines[-1]["payload"], "42")
        path.unlink()
        with self.record(self.directory / "window", jsonl={"SCRIPTS": ROOT, "START_MS": 100000}) as ctx:
            ctx.eval("JSON.stringify(42)", filename=ROOT)
        self.assertFalse(path.exists())
        self.read(self.directory / "window")

    def test_jit_caller_and_borrowed_callee(self):
        with self.record() as ctx:
            self.assertEqual(ctx.eval("""
                function shared(x){ return (x+5)|0 }
                function warm(){let n=0; for(let i=0;i<100000;i++) n=shared(i); return n}
                warm()""", filename=OTHER), 100004)
            self.assertEqual(ctx.eval("function selected(x){return shared(x)+3} selected(34)",
                                      filename=ROOT), 42)
            self.assertEqual(ctx.eval("""
                function driver(){let v=0; for(let i=0;i<2500;i++) v=selected(i); return v}
                driver()""", filename="driver.js"), 2507)
            self.assertEqual(ctx.eval("warm()", filename=OTHER), 100004)
        t, rows = self.read()
        self.assertEqual([s.origin for s in t.sources.values()], ["root", "chain"])
        self.assertEqual(Counter(e["op"] for e in rows if e["kind"] == "op")["Add"], 5002)
        stats, = t.stats.values()
        self.assertEqual(stats["selected_jit"], 0)
        self.assertGreater(stats["osr"] + stats["baseline_interpreter"] + stats["ion"], 0)
        self.assertEqual(sum(e["kind"] == "enter" for e in rows), 5003)

    def test_chain_disabled_cold_and_hot(self):
        with self.record(CHAIN=0, SEED=23) as ctx:
            ctx.eval("""
                function foreign(n) {
                  Math.random();
                  return eval("n+1");
                }
            """, filename=OTHER)
            self.assertEqual(ctx.eval("foreign(3)", filename=ROOT), 4)
            ctx.eval("for(let i=0;i<7000;i++) foreign(i)", filename=OTHER)
            self.assertEqual(ctx.eval("foreign(41)", filename=ROOT), 42)
            value = ctx.eval("Math.random()", filename=ROOT)
        t, rows = self.read()
        self.assertEqual({s.url for s in t.sources.values()}, {ROOT})
        self.assertEqual([r["name"] for r in rows if r["kind"] == "native"], ["random"])
        stats, = t.stats.values()
        self.assertGreater(stats["baseline_interpreter"] + stats["baseline_compiler"] + stats["ion"], 0)
        with self.record(self.directory / "reference", SEED=23) as ctx:
            self.assertEqual(ctx.eval("Math.random()", filename=ROOT), value)

    def test_osr_and_opt_out(self):
        for force in (1, 0):
            path = self.directory / str(force)
            with self.record(path, INTERPRET=force) as ctx:
                result = ctx.eval("let n=0; for(let i=0;i<5000;i++){n+=1} n", filename=ROOT)
                self.assertEqual(result, 5000)
            trace, rows = self.read(path)
            stats, = trace.stats.values()
            loops = sum(e.get("op") == "LoopHead" for e in rows)
            if force:
                self.assertEqual(stats["selected_jit"], 0)
                self.assertEqual(loops, 5001)
                self.assertEqual(sum(e.get("op") == "JumpIfFalse" for e in rows), 5001)
            else:
                self.assertGreater(stats["selected_jit"], 0)
                self.assertLess(loops, 5000)
                with self.assertRaisesRegex(FormatError, "INTERPRET=1"):
                    Analysis(Trace(path))

    def test_native_boundaries(self):
        arguments = ",".join(map(str, range(300)))
        with self.record() as ctx:
            self.assertEqual(ctx.eval("""
                let read=0;
                const proxy=new Proxy({},{get(){ read++; return undefined }});
                Object.is(proxy,proxy);
                try {decodeURIComponent('%zz')} catch(e) {}
                new Date(100);
                JSON.stringify({get x(){ read++; return 1 }});
                Math.max(""" + arguments + ") + read", filename=ROOT), 300)
        trace, rows = self.read()
        calls = {r["name"]: r for r in rows if r["kind"] == "native" and isinstance(r["name"], str)}
        results = {r["id"]: r for r in rows if r["kind"] == "native_end"}
        self.assertFalse(results[calls["decodeURIComponent"]["id"]]["ok"])
        self.assertIn("new_target", calls["Date"])
        self.assertEqual(results[calls["stringify"]["id"]]["value"], '{"x":1}')
        self.assertEqual(calls["max"]["argc"], 300)
        actual = [x for row in rows if row["kind"] == "arguments" and row["id"] == calls["max"]["id"]
                  for x in row["values"]]
        self.assertEqual(actual, list(range(300)))
        self.assertEqual(results[calls["max"]["id"]]["value"], 299)
        self.assertTrue(any(r.get("error") for r in rows))
        self.assertTrue(trace.options["native"])

    def test_native_callback_dependencies(self):
        with self.record(OBJECT_IDS=1) as ctx:
            answer = ctx.eval("""
                function render(a,b,c) {
                    return JSON.stringify({get x(){return a+1}, get y(){return b+2}});
                }
                render(40,40,40)
            """, filename=ROOT)
        self.assertEqual(answer, '{"x":41,"y":42}')
        graph = Analysis(Trace(self.path))
        args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:3]
        native, = [n for n in graph.nodes.values() if n.op == "Native" and n.operand == "stringify"]
        self.assertEqual(graph.taint(native.index, sources=args)["reached"], args[:2])
        self.assertEqual(graph.taint(sources=args)["reached"], args[:2])
        self.assertEqual([graph.nodes[i].values for i in native.deps if graph.nodes[i].op == "Return"],
                         [(41,), (42,)])

    def test_vault(self):
        code = """const f = new Function("n", "return eval('n + 4')");
            eval('[1,2,3]'); eval('["\\u4e2d"]'); f(38)
            /*""" + ("a" * 50000) + "*/"
        with self.record() as ctx:
            self.assertEqual(ctx.eval(code, filename=ROOT), 42)
        t, _ = self.read()
        root, = [s for s in t.sources.values() if s.origin == "root"]
        self.assertEqual(root.text, code)
        nested, = [s for s in t.sources.values() if s.origin == "eval"]
        self.assertEqual(nested.text, "n + 4")
        self.assertEqual([s["origin"] for s in t.lineage(nested.id)], ["eval", "Function", "root"])
        self.assertEqual([s.text for s in t.sources.values() if s.origin == "eval.literal"],
                         ["[1,2,3]", '["\u4e2d"]'])
        self.assertGreater(t.blocks, 4)
        with self.record(self.directory / "no-source", VAULT=0, NATIVE=0) as ctx:
            ctx.eval("Math.sqrt(4) /* private-marker */", filename=ROOT)
        t, rows = self.read(self.directory / "no-source")
        self.assertNotIn("native", {r["kind"] for r in rows})
        self.assertFalse(any(s.data for s in t.sources.values()))

    def test_shared_source_lineage(self):
        names = [f"https://offline.invalid/{n}/demo.js" for n in range(3)]
        with self.record() as ctx:
            ctx.eval("""
                function shared(n) {
                    if (n) return shared(n-1);
                    return eval("20+1") + new Function("return 21")();
                }
            """, filename=OTHER)
            for name in names:
                self.assertEqual(ctx.eval("shared(2)", filename=name), 42)
        t, rows = self.read()
        self.assertEqual(sum(s.url == OTHER for s in t.sources.values()), 1)
        ops = {(r["stream"], r["frame"], r["pc"]): r["op"] for r in rows if r["kind"] == "op"}
        for origin, opcode in (("eval", "Eval"), ("Function", "New")):
            chains = [list(t.lineage(s.id)) for s in t.sources.values() if s.origin == origin]
            self.assertEqual([chain[-1]["url"] for chain in chains], names)
            for derived, shared, root in chains:
                self.assertEqual(shared["url"], OTHER)
                self.assertEqual(shared["parent"], root["id"])
                for node, op in ((derived, opcode), (shared, "Call")):
                    site = node["site"]
                    self.assertEqual(ops[site["stream"], site["frame"], site["pc"]], op)

    def test_failed_dynamic_compilation(self):
        with self.record() as ctx:
            self.assertEqual(ctx.eval("""
                try { eval("const broken = ") } catch(e) {}
                try { new Function("throw ???") } catch(e) {}
                42
            """, filename=ROOT), 42)
        t, _ = self.read()
        root, bad_eval, bad_function = t.sources.values()
        self.assertEqual((bad_eval.parent, bad_function.parent), (root.id, root.id))
        self.assertEqual(bad_eval.text, "const broken = ")
        self.assertIn("throw ???", bad_function.text)
        self.assertTrue(bad_eval.failed and bad_function.failed)
        self.assertEqual({s.source for s in t.scripts.values()}, {root.id})

    def test_identity_and_binding(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                function make(x){let val=x;return function(){return val}}
                function f(x,y){
                  const a={}, b={};
                  a.k=make(x); b.k=make(y);
                  a[0]=x; b[0]=y;
                  return a.k()+a[0];
                }
                f(21,21)
            """, filename=ROOT), 42)
        t, rows = self.read()
        self.assertTrue(t.options["object_ids"])
        self.assertEqual(len({r["binding"] for r in rows if r.get("op") == "InitAliasedLexical"}), 2)
        stores = [r for r in rows if r.get("op") == "SetElem"]
        self.assertNotEqual(stores[0]["inputs"][0]["id"], stores[1]["inputs"][0]["id"])
        graph = Analysis(Trace(self.path))
        args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
        self.assertEqual(graph.taint(sources=args)["reached"], args[:1])
        closure = next(n for n in graph.nodes.values() if n.op == "GetAliasedVar")
        self.assertEqual(graph.taint(closure.index, sources=args)["reached"], args[:1])
        active = graph.backwards()
        self.assertIn(stores[0]["index"], active)
        self.assertNotIn(stores[1]["index"], active)

    def test_field_dependencies(self):
        cases = [
            ("return {x:a,y:b}.x", 42, [0]),
            ("let o={x:b}; o.x=a; return o.x", 42, [0]),
            ("return [a,b][1]", 42, [1]),
            ("let o={x:b,y:b}; o.x=a; return JSON.stringify(o)", '{"x":42,"y":42}', [0, 1]),
            ("let o={x:a,y:b}; delete o.x; return JSON.stringify(o)", '{"y":42}', [1]),
            ("let o={x:{y:a,z:b}};delete o.x.y;return JSON.stringify(o)", '{"x":{"z":42}}', [1]),
            ("let o={x:{y:b}};o.x.y=a;return JSON.stringify(o)", '{"x":{"y":42}}', [0]),
            ("let o={x:a};Object.defineProperty(o,'x',{value:b});return o.x", 42, [1]),
            ("let o={x:a};Object.assign(o,{x:b});return o.x", 42, [1]),
            ("return Object.assign({},{x:a,y:b}).x", 42, [0]),
            ("return Object.assign({x:a},{y:b}).x", 42, [0]),
            ("return JSON.stringify(Object.assign({},{x:a,y:b}),['y'])", '{"y":42}', [1]),
            ("let v=new Uint8Array([a,b]);v[0]=b;return JSON.stringify({...v},['0'])",
             '{"0":42}', [1]),
            ("let v=new Uint8Array([a,b]);let o=Object.assign({},v);v[1]=a;return o[1]", 42, [1]),
            ("let v=new Uint8Array([a,b]);v[1]=a;return Object.values(v)[1]", 42, [0]),
            ("let v=new Uint8Array([a,b]);return Object.keys(v).join()", "0,1", []),
            ("let v=new Uint8Array([a,b]);let s=Object.values(v);v[0]=b;return s[0]", 42, [0]),
            ("let v=new Uint8Array([a]);v.extra=b;return Object.values(v).pop()", 42, [1]),
            ("let v=new Uint8Array([a,b]);return Object.entries(v)[1][1]", 42, [1]),
            ("return Object.entries({x:a,y:b})[1][1]", 42, [1]),
            ("return Object.entries({x:a,y:b})[1][0]", "y", []),
            ("return Object.entries({[a]:b})[0][0]", "42", [0]),
            ("return Object.entries({x:a,2:b}).pop()[1]", 42, [0]),
            ("let o={x:a,y:b};let pairs=Object.entries(o);o.x=b;return pairs.shift()[1]",
             42, [0]),
            ("let pairs=Object.entries({x:a,y:b});pairs[0]=[0,b];return pairs[0][1]", 42, [1]),
            ("let pairs=Object.entries({x:a,y:b});pairs[0][1]=b;return pairs[0][1]", 42, [1]),
            ("return Object.entries({x:a,y:{z:b}}).slice(1)[0][1].z", 42, [1]),
            ("return JSON.stringify(Object.entries({x:a,y:b}).slice(1))", '[["y",42]]', [1]),
            ("let o={x:a,y:b};return {...o}.y", 42, [1]),
            ("let o={x:b};return JSON.stringify({x:a,...o})", '{"x":42}', [1]),
            ("let o={x:a,y:b};let {x,...rest}=o;return JSON.stringify(rest)", '{"y":42}', [1]),
            ("let o={x:a,y:b};let {['x']:z,...rest}=o;return rest.y", 42, [1]),
            ("let o={x:a};Object.defineProperty(o,'y',{value:b});return JSON.stringify({...o})",
             '{"x":42}', [0]),
            ("return JSON.stringify({x:a,y:b},['y'])", '{"y":42}', [1]),
            ("return JSON.stringify.call(null,{x:a,y:b},['y'])", '{"y":42}', [1]),
            ("return JSON.stringify.apply(undefined,[{x:a,y:b},['y']])", '{"y":42}', [1]),
            ("return JSON.stringify({0:a,1:b,length:1})", '{"0":42,"1":42,"length":1}', [0, 1]),
            ("let k=['x'];k[0]='y';return JSON.stringify({x:a,y:b},k)", '{"y":42}', [1]),
            ("return JSON.stringify({x:a,y:{x:a,z:b}},['y','z'])", '{"y":{"z":42}}', [1]),
            ("return JSON.stringify([{x:a,y:b}],['y'])", '[{"y":42}]', [1]),
            ("return JSON.stringify({x:a,y:b},[])", '{}', []),
            ("return Object.keys({x:a,y:b}).join()", "x,y", []),
            ("let o={[a]:b};o[a]=b;return Object.keys(o).pop()", "42", [0]),
            ("let o={x:a,y:b};delete o.x;o.x=a;return Object.values(o).pop()", 42, [0]),
            ("return Object.values({x:a,2:b})[0]", 42, [1]),
            ("return Object.values({x:a,2:b}).slice(1).join()", "42", [0]),
            ("let v=[a,,b];v.length=3;return Object.keys(v).join()", "0,2", []),
            ("return Object.values([,a,b])[0]", 42, [0]),
            ("return Object.values([void 0,a,b])[1]", 42, [0]),
            ("return Object.values([a,,b])[1]", 42, [1]),
            ("return Object.values([...[], ,a,b])[0]", 42, [0]),
            ("let v=[a,,];v.pop();return v.pop()", 42, [0]),
            ("let v=[a,,];v.push(b);return v.join('!')", "42!!42", [0,1]),
            ("function pick(x,y){return y}return pick.apply(null,[,b])", 42, [1]),
            ("let o={y:b};Object.defineProperty(o,'x',{value:a});return Object.values(o).pop()",
             42, [1]),
            ("return JSON.stringify(Object.values({...{z:{x:a},a:b}}).shift())", '{"x":42}', [0]),
            ("function f(x,y){return y}return f.apply(null,Object.values({x:a,y:b}))", 42, [1]),
            ("let o={x:a};Object.defineProperty(o,'y',{value:b});return JSON.stringify(o,['y'])",
             '{"y":42}', [1]),
            ("return JSON.stringify(new Uint8Array([a,b]),[1])", '{"1":42}', [1]),
            ("let v=new Uint8Array([a,b]);v[0]=b;return v.join('')", "4242", [1]),
            ("return new Uint8Array([a,b]).subarray(1).join(a)", "42", [1]),
            ("let o={x:a};Object.defineProperty(o,'x',{writable:false});o.x=b;return o.x", 42, [0]),
            ("let o={x:a};Object.defineProperty(o,'x',{value:undefined});return JSON.stringify(o)",
             '{}', []),
            ("let v=[a,b];Object.defineProperty(v,'length',{value:1});return v.pop()", 42, [0]),
            ("let v=[a,b];Object.defineProperty(v,'0',{value:b});return v.join('')", "4242", [1]),
            ("let v=[a,b];Object.assign(v,{0:b});return v[0]", 42, [1]),
            ("let v=[a,b];Object.assign(v,{length:1});return v.pop()", 42, [0]),
            ("let v=[a];Object.assign(v,{length:1,1:b});return v.join()", "42", [0]),
            ("let v=[a];Object.assign(v,{length:0},{0:b});return JSON.stringify(v)", "[42]", [1]),
            ("let o={};Object.assign(o,{0:a,1:b,length:1});return Array.prototype.pop.call(o)", 42, [0]),
            ("let v=[a,b];v.length='1';return v.pop()", 42, [0]),
            ("let v=new Uint8Array([a,b]);Object.defineProperty(v,0,{value:b});return v[0]", 42, [1]),
            ("let v=new Uint8Array([a,b]);Object.assign(v,{0:b});return v[0]", 42, [1]),
            ("let o={x:a};Object.defineProperty(o,'y',{value:b});return JSON.stringify(o)",
             '{"x":42}', [0]),
            ("let o={x:a};Object.defineProperty(o,'y',{value:b});return o.y", 42, [1]),
            ("let o={x:a};Object.defineProperty(o,'y',{value:b,enumerable:true});return JSON.stringify(o)",
             '{"x":42,"y":42}', [0, 1]),
            ("let o={x:a,y:b};Object.defineProperty(o,'y',{enumerable:false});return JSON.stringify(o)",
             '{"x":42}', [0]),
            ("let o={x:a};Object.defineProperty(o,'y',{value:b});return JSON.stringify(Object.assign({},o))",
             '{"x":42}', [0]),
            ("let v=new Uint8Array(2);v[0]=a;v[1]=b;return JSON.stringify({v})",
             '{"v":{"0":42,"1":42}}', [0, 1]),
            ("let v=new Uint8Array([a,b]);return JSON.stringify({v:v.subarray(1)})", '{"v":{"0":42}}', [1]),
            ("let v=new Uint8Array([a,b]);v[0]=b;return JSON.stringify(v)", '{"0":42,"1":42}', [1]),
            ("let v=new Uint8Array([a,b]);return JSON.stringify([v.subarray(0,1),v.subarray(1)])",
             '[{"0":42},{"0":42}]', [0, 1]),
            ("return [a,b].pop()", 42, [1]),
            ("return Array.of(a,b).pop()", 42, [1]),
            ("return Array.of.apply(null,[a,b]).pop()", 42, [1]),
            ("return Array.prototype.pop.call(arguments)", 42, [1]),
            ("return Array.prototype.pop.call({0:a,1:b,length:1})", 42, [0]),
            ("return Array.prototype.join.call({0:a,1:b,length:1},b)", "42", [0]),
            ("return Array.prototype.join.call({0:a,1:b,length:0})", "", []),
            ("arguments.length=1;return Array.prototype.join.call(arguments,b)", "42", [0]),
            ("arguments.length=1;return JSON.stringify(arguments)", '{"0":42,"1":42}', [0, 1]),
            ("Array.prototype.pop.call(arguments);return Array.prototype.pop.call(arguments)",
             42, [0]),
            ("Array.prototype.pop.call(arguments);arguments[1]=a;return b", 42, [1]),
            ("return Array.of(b).join('-')", "42", [1]),
            ("return [a,b].slice(-1).join('')", "42", [1]),
            ("let v=[a,b];let s=v.slice(0,1);v[0]=b;return s.pop()", 42, [0]),
            ("return String.fromCharCode(b).charCodeAt(0,a)", 42, [1]),
            ("let v=[a,b];v.reverse();return v.pop()", 42, [0]),
            ("let v=[a,b];v.reverse().pop();return v.join('')", "42", [1]),
            ("let v=[a,b];v.splice(1,1);return v.pop()", 42, [0]),
            ("let v=[a,b];return v.splice(0,1).pop()", 42, [0]),
            ("let v=[a];v.splice(0,0,b);return v.shift()", 42, [1]),
            ("let v=[a,b];v.splice(-2,1);return v.join()", "42", [1]),
            ("let v=[a,b];v.splice(0,undefined,b);return v.shift()", 42, [1]),
            ("let v=[a,b];return v.splice(-1).join()", "42", [1]),
            ("let v=[a,b];v.splice();return v.pop()", 42, [1]),
            ("let v=[a,b];v.fill(b);return v.join()", "42,42", [1]),
            ("let v=[a,b];v.copyWithin(0,1);return v.shift()", 42, [1]),
            ("return [a].concat(b).pop()", 42, [1]),
            ("return [a].concat([b]).shift()", 42, [0]),
            ("return JSON.stringify([a].concat([{x:b}]).slice(1))", '[{"x":42}]', [1]),
            ("return [a].join(b)", "42", [0]),
            ("let v=[a,b]; v.pop(); return v.join('')", "42", [0]),
            ("let v=[a]; v.x=b; return v.join('-')", "42", [0]),
            ("let v=[]; v.push(a); v.push(b); v.pop(); return v.pop()", 42, [0]),
            ("let v=[]; v.push(b,a); return v.pop()", 42, [0]),
            ("let v=[]; return v.push(a,b)", 2, []),
            ("let v=[]; v.length=a; return v.unshift(b)", 43, [0]),
            ("let v=[a,0]; v.length=b-41; return JSON.stringify(v)", "[42]", [0,1]),
            ("let v=[a,0]; v.length=b-41; return JSON.stringify({v})", '{"v":[42]}', [0,1]),
            ("let v=[a,0]; v.length=b-41; return JSON.stringify(new Uint8Array(v))",
             '{"0":42}', [0,1]),
            ("let keys=[];keys.push('y');return JSON.stringify({x:a,y:b},keys)", '{"y":42}', [1]),
            ("let v=[a,b]; v.length=1; return JSON.stringify(v)", "[42]", [0]),
            ("let v=[a]; v.unshift(b); return v.shift()", 42, [1]),
            ("return encodeURIComponent(String.fromCharCode.apply(null,[b]))", "*", [1]),
            ("return String.fromCharCode(a,b)", "**", [0,1]),
            ("return String.fromCharCode(...[a,b])", "**", [0,1]),
        ]
        for i, (body, expected, sources) in enumerate(cases):
            path = self.directory / f"field-{i}"
            with self.subTest(body=body), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("function f(a,b){" + body + "} f(42,42)", filename=ROOT),
                                 expected)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
            self.assertEqual(graph.taint(sources=args)["reached"], [args[k] for k in sources], body)

    def test_array_length_sources(self):
        cases = (
            ("let v=[a,b];v.pop();return v.length", 1, []),
            ("let v=[];v.push(a,b);v.shift();v.unshift(a);return v.length", 2, []),
            ("let v=[a,b];v.length=a;v.push(b);return v['length']", 42, [0]),
            ("let v=[];v.length=a;v[b]=a;return v.length", 43, [1]),
            ("let v=[];v.length=a;v[2]=b;return v.length", 41, [0]),
            ("let v=[a,b];v.splice(1,1);return v.length", 1, []),
            ("let v=[];v.length=b;v.splice(0,a);return v.length", 1, [0,1]),
            ("let v=[];Object.defineProperty(v,'length',{value:b});v.pop();return v.length", 41, [1]),
            ("let v=[];Object.assign(v,{length:b});v.push(a);return v.length", 43, [1]),
            ("let v=[];Object.assign(v,{length:a});Object.assign(v,{[b]:a});return v.length", 43, [1]),
            ("let v=[b];v.length=a;return v.concat([]).length", 41, [0]),
            ("let v=[b];v.length=a;return [].concat(v).length", 41, [0]),
        )
        for i, (body, expected, positions) in enumerate(cases):
            path = self.directory / f"array-length-{i}"
            with self.subTest(body=body), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("function f(a,b){" + body + "} f(41,42)", filename=ROOT), expected)
            g = Analysis(Trace(path))
            args = [n.index for n in g.nodes.values() if n.op == "Int8"][:2]
            read = [n for n in g.nodes.values() if n.summary == "Array.length"][-1]
            self.assertFalse(read.opaque, body)
            self.assertEqual(g.taint(sources=args)["reached"], [args[i] for i in positions], body)

    def test_incomplete_property_list(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("""
                const k="this-key-is-too-long-for-a-complete-preview";
                const obj={x:41,[k]:42};
                JSON.stringify(obj,[k])
            """, filename=ROOT)
        graph = Analysis(Trace(self.path))
        summary, = [r for r in graph.nodes.values() if r.summary == "JSON.stringify"]
        self.assertEqual(summary.opaque, "native_gap")

    def test_partial_property_names(self):
        # The two names share the full preview and length. Neither can
        # prove that a previous candidate was overwritten.
        prefix = "abcdefghijklmnopqrstuvwx"
        cases = [
            ("let o={x:a,[k]:b};return JSON.stringify(o)", [0, 1], "native_gap"),
            ("let o={x:a,[k]:b};return JSON.stringify(o,['x'])", [0], ""),
            ("let o={x:a,[k]:b};return o.x", [0], ""),
            ("let o={[k]:a,[j]:b};return o[k]", [0, 1], "heap read"),
            ("let o={[k]:a,[k+'x']:b};return o[k]", [0], "heap read"),
            ("let o={[k]:a,[j]:b};delete o[k];return o[j]", [0, 1], "heap read"),
            ("let o={[k]:{x:a},y:b};return JSON.stringify({...o})", [0, 1], "native_gap"),
            ("let o={x:a};Object.assign(o,{[k]:b});return o[k]", [1], "heap read"),
            ("let o={x:a};Object.defineProperty(o,k,{value:b,enumerable:true});"
             "return JSON.stringify(o)", [0, 1], "native_gap"),
        ]
        for i, (body, expected, reason) in enumerate(cases):
            path = self.directory / f"partial-{i}"
            with self.subTest(body=body), self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval(f"function f(a,b){{const k='{prefix}A',j='{prefix}B';{body}}} f(41,42)",
                         filename=ROOT)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
            self.assertEqual(graph.taint(sources=args)["reached"], [args[k] for k in expected], body)
            rows = [r for r in graph.slice() if r.get("summary") == "JSON.stringify" or
                    r["op"] in ("GetElem", "GetProp")]
            self.assertEqual(rows[-1].get("unknown", ""), reason, body)

    def test_arguments_and_rest(self):
        cases = [
            ("(a,b){return arguments[1]}", "(42,42)", [1]),
            ("(a,b){arguments[0]=b; return a}", "(42,42)", [1]),
            ("(a,b){'use strict'; arguments[0]=b; return a}", "(42,42)", [0]),
            ("(a,b){a=b; return arguments[0]}", "(42,42)", [1]),
            ("(a,b){'use strict'; a=b; return arguments[0]}", "(42,42)", [0]),
            ("(a,b){arguments[1]=a;delete arguments[1];return b}", ".apply(null,[42,42])", [0]),
            ("(a,b){arguments[1]=a;delete arguments[1];arguments[1]=42;return b}",
             ".call(null,42,42)", [0]),
            ("(a,b){delete arguments[1];arguments[1]=a;b=42;return arguments[1]}",
             ".call(null,42,42)", [0]),
            ("(a,b){Object.defineProperty(arguments,1,{writable:false});b=a;return arguments[1]}",
             ".apply(null,[42,42])", [1]),
            ("(a,b){Object.defineProperty(arguments,1,{value:a,writable:false});return b}",
             ".apply(null,[42,42])", [0]),
            ("(a,b){delete arguments[1];arguments[1]=a;return b}",
             ".apply(null,new Uint8Array([42,42]))", [1]),
            ("(a,...rest){return rest[0]}", "(42,42)", [1]),
            ("(a,b){return a+b}", "(...[21,21])", [0, 1]),
        ]
        for i, (body, call, sources) in enumerate(cases):
            path = self.directory / f"arguments-{i}"
            with self.subTest(body=body), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("function f" + body + " f" + call, filename=ROOT), 42)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
            self.assertEqual(graph.taint(sources=args)["reached"], [args[k] for k in sources], body)

    def test_missing_formal_is_not_mapped(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertTrue(ctx.eval("""
                function f(a,b) { arguments[1]=a; return b===undefined }
                f.call(null,42)
            """, filename=ROOT))
        graph = Analysis(Trace(self.path))
        missing = [n for n in graph.nodes.values() if n.op == "GetArg"][-1]
        self.assertEqual(missing.opaque, "unmodeled_frame_input")
        self.assertFalse(missing.deps)

    def test_indirect_call_slots(self):
        cases = (
            ("function f(x,y){return y} f.call(42,42,42)", [2]),
            ("function f(x,y){return y} f.apply(42,[42,42])", [2]),
            ("function f(x,y){return y} Reflect.apply(f,42,[42,42])", [2]),
            ("function f(x,y){return y} Reflect.apply.call(Reflect,f,42,[42,42])", [2]),
            ("function f(x){'use strict';return this} Reflect.apply(f,42,[42])", [0]),
            ("function f(x,y){return y} Reflect.apply(f,42,new Uint8Array([42,42]))", [2]),
            ("function f(x,y){return y} f.apply(42,Array.of(42,42))", [2]),
            ("function f(x,y){return y} f.apply(42,[42,42,42].slice(1))", [3]),
            ("function f(x){'use strict';return this} f.apply(42,[42].slice())", [0]),
            ("function f(x,y){return y} f(...[42,42])", [1]),
            ("function f(x,y){return y} f.call(...[42,42,42])", [2]),
            ("function f(x,y){return y} f.apply(...[42,[42,42]])", [2]),
            ("function f(x,y){return y} f.call(null,...[42,42])", [1]),
            ("function f(x,y){'use strict';return this} f.call(...[42,42,42])", [0]),
            ("function f(x,y){return y} f.apply(42,{0:42,1:42,length:2})", [2]),
            ("function f(x){'use strict';return this} f.apply(42,[42,42])", [0]),
            ("function f(x){'use strict';return this} f.call(42,42,42)", [0]),
            ("function f(x,y){return x} function g(a,b){return f.apply(42,arguments)} g(42,42)", [0]),
            ("function f(x,y){return y} function g(a,b){a=b;return f.apply(42,arguments)} g(42,42)", [1]),
            ("function f(x,y){return x} const a=[42,42];a[0]=42;f.apply(null,a)", [2]),
            ("function f(){return arguments[1]} f.apply(42,[42,42])", [2]),
            ("function f(...args){return args[1]} f.call(42,42,42)", [2]),
            ("function f(a,b){return b} let v=new Uint8Array(2);v[0]=42;v[1]=42;f.apply(null,v)", [1]),
            ("function f(a,b){return b} f.apply(null,new Uint8Array([42,42]))", [1]),
            ("function f(){return arguments[1]} f.apply(null,new Uint8Array([42,42]))", [1]),
            ("function f(a,...rest){return rest[0]} f.apply(null,new Uint8Array([42,42]))", [1]),
            ("function f(a,b){b=a;return b} f.apply(null,new Uint8Array([42,42]))", [0]),
            ("let v=new Uint8Array([42,42]);function f(a,b){v[1]=42;return b} f.apply(null,v)", [1]),
            ("function f(a,b){return b} function g(){return f.apply(null,arguments)} "
             "g.apply(null,new Uint8Array([42,42]))", [1]),
            ("function f(a){return a} function g(x,...r){return f.apply(null,r)} "
             "g.apply(null,new Uint8Array([42,42]))", [1]),
            ("function f(a,b){return b} function g(){arguments[0]=42;return f.apply(null,arguments)} "
             "g.apply(null,new Uint8Array([42,42]))", [1]),
            ("function f(a,b){return a} function g(){arguments[0]=42;return f.apply(null,arguments)} "
             "g.apply(null,new Uint8Array([42,42]))", [2]),
            ("function f(x){'use strict';return this} "
             "Function.prototype.call.apply(f,new Uint8Array([42,42]))", [0]),
            ("function f(x){return x} Function.prototype.call.apply(f,new Uint8Array([42,42]))", [1]),
            ("function f(){return arguments[134]} f.call(null," + "42,"*134 + "42)", [134]),
        )
        for i, (code, used) in enumerate(cases):
            path = self.directory / f"indirect-{i}"
            with self.subTest(code=code), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval(code, filename=ROOT), 42)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8" and n.values == (42,)]
            self.assertEqual(graph.taint(sources=args)["reached"], [args[k] for k in used], code)

    def test_typed_apply_ranges(self):
        for n, expr in enumerate(("x", "arguments[0]", "String.fromCharCode.apply(null,wide)",
                                  "get.apply(null,arguments)", "String.fromCharCode.apply(null,arguments)")):
            path = self.directory / f"wide-{n}"
            with self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval("""
                    const bytes=new Uint8Array(6), wide=new Uint16Array(bytes.buffer,2,1);
                    bytes[1]=42; bytes[2]=42; bytes[3]=42;
                    function get(value){return value}
                    function f(x) { return """ + expr + """ }
                    f.apply(null,wide)
                """, filename=ROOT)
            g = Analysis(Trace(path))
            writes = [r.index for r in g.nodes.values() if r.op == "SetElem"]
            self.assertEqual(len(writes), 3)
            self.assertEqual(g.taint(sources=writes)["reached"], writes[1:])
            read, = [r for r in g.slice() if r.get("memory", {}).get("kind") == "read"]
            self.assertEqual((read["memory"]["offset"], read["memory"]["bytes"]), (2, 2))
            self.assertNotIn("unknown", read)

    def test_typed_argument_snapshots(self):
        cases = [
            ("r.pop()", 1), ("r.shift()", 0), ("r.slice(1).join('')", 1),
            ("JSON.stringify(r.slice(1))", 1), ("JSON.stringify(r.slice(0,1))", 0),
            ("JSON.stringify({...r},['1'])", 1),
            ("Array.of.apply(null,r).pop()", 1),
            ("new Uint8Array(r)[1]", 1), ("new Uint8Array(r.slice(1))[0]", 1),
            ("Uint16Array.from(r)[0]", 0),
            ("(()=>{let v=[];v.push.apply(v,r);return v.pop()})()", 1),
            ("(()=>{let v=new Uint16Array(2);v.set(r);return v[1]})()", 1),
        ]
        for i, (expr, slot) in enumerate(cases):
            path = self.directory / f"snapshot-{i}"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval("""
                    const bytes=new Uint8Array([42,42,42,42]);
                    function f(...r) {
                      bytes.fill(43);
                      return """ + expr + """
                    }
                    f.apply(null,new Uint16Array(bytes.buffer))
                """, filename=ROOT)
            graph = Analysis(Trace(path))
            src = [n.index for n in graph.nodes.values() if n.op == "Int8" and n.values in ((42,), (43,))]
            self.assertEqual(len(src), 5)
            self.assertEqual(graph.taint(sources=src)["reached"], src[slot*2:slot*2+2], expr)

    def test_frame_gap_reasons(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("""
                function missing(a,b){return b}
                function actual(a){return a}
                function replacer(k,v){return v}
                missing(42); JSON.stringify({a:1},replacer); actual.call(null,42)
            """, filename=ROOT)
        index = Index(self.path)
        index.build()
        for trace in (Trace(self.path), index.trace(first=1)):
            g = Analysis(trace)
            args = [n for n in g.nodes.values() if n.op in ("GetArg", "GetFrameArg")]
            self.assertEqual(args[0].opaque, "unmodeled_frame_input")
            self.assertIn("native_gap", [n.opaque for n in args])
            self.assertFalse(args[-1].opaque)
            self.assertNotIn("window input", [n.opaque for n in args])
        missing = args[0].index
        path = self.directory / "missing.rbw"
        index.extract(path, first=missing)
        for trace in (Trace(path), index.trace(first=missing)):
            self.assertEqual(Analysis(trace).nodes[missing].opaque, "unmodeled_frame_input")
        last = [n.index for n in g.nodes.values() if n.op == "Int8"][-1]
        cut = Analysis(index.trace(first=last+1))
        arg, = [n for n in cut.nodes.values() if n.op == "GetArg"]
        self.assertEqual(arg.opaque, "window input")

    def test_apply_without_ids(self):
        for i, expr in enumerate(("f.apply(null,[41,42])", "g(41,42)", "f.call(null,41,42)")):
            path = self.directory / f"literal-{i}"
            with self.record(path, OBJECT_IDS=0) as ctx:
                self.assertEqual(ctx.eval("""
                    function f(a,b){return b}
                    function g(){return f.apply(null,arguments)}
                """ + expr, filename=ROOT), 42)
            g = Analysis(Trace(path))
            src = [n.index for n in g.nodes.values() if n.op == "Int8"]
            self.assertEqual(g.taint(sources=src)["reached"], src[1:])

    def test_forwarded_window_evidence(self):
        for name, invocation in (("call", "f.call(42,41,42)"), ("apply", "f.apply(42,[41,42])")):
            path = self.directory / name
            with self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("""
                    function f(x,y,z) { 'use strict'; return this+y+(z===undefined); }
                """ + invocation, filename=ROOT), 85)
            rows = list(Trace(path))
            whole = Analysis(Trace(path))
            receiver, arg, missing = [r for r in whole.nodes.values()
                                      if r.op in ("FunctionThis", "GetArg", "GetFrameArg")]
            self.assertTrue(receiver.deps and arg.deps)
            self.assertEqual(missing.opaque, "unmodeled_frame_input")
            index = Index(path)
            index.build()
            starts = [e["index"] for e in rows if e.get("op") == "Call" or
                      e["kind"] in ("native", "arguments") or (e["kind"] == "enter" and e["caller"])]
            for start in starts + [receiver.index, arg.index]:
                window = self.directory / f"{name}-{start}.rbw"
                index.extract(window, first=start)
                for t in (index.trace(first=start), Trace(window)):
                    cut = Analysis(t)
                    for r in (receiver, arg):
                        if r.index >= start:
                            self.assertEqual(cut.nodes[r.index].opaque, "window input", (name, start, r))
                            self.assertFalse(cut.nodes[r.index].deps)
                    self.assertEqual(cut.nodes[missing.index].opaque, "unmodeled_frame_input")

    def test_evaluation_straddling_window_start(self):
        for i, expr in enumerate((
            "const v=[41,42]; (()=>0)(); f.apply(40,v)",
            "f.apply(40,{get 0(){return 41},1:42,length:2})",
            "f.apply(40,{get length(){return 2},0:41,get 1(){return 42}})",
            "f.apply(40,[41,42].slice())",
            "Reflect.apply(f,40,[41,42])",
            "f.call(null,...[41,42])",
            "f.apply(40,new Uint8Array([40,41,42]).slice(1))",
        )):
            path = self.directory / f"straddle-{i}.rbc"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("function f(x,y){'use strict';return y} " + expr,
                                          filename=ROOT), 42)
            index = Index(path)
            index.build()
            trace, events = self.read(path)
            frame, = [e["frame"] for e in events if e["kind"] == "enter" and
                      trace.scripts[e["stream"], e["script"]].name == "f"]
            nodes = list(Analysis(Trace(path)).nodes.values())
            arg, = [n for n in nodes if n.frame == frame and n.op in ("GetArg", "GetFrameArg")]
            writer, = arg.deps
            first = next(n.index for n in nodes if n.op == "Int8" and n.values == (41,))
            for start in (first, writer, writer + 1, arg.index):
                out = self.directory / f"straddle-{i}-{start}.rbw"
                if not out.exists():
                    index.extract(out, first=start)
                for selection in (index.trace(first=start), Trace(out)):
                    actual = Analysis(selection).nodes[arg.index]
                    self.assertEqual(actual.opaque, "window input" if start > writer else "",
                                     (expr, start, actual))
                    self.assertEqual(actual.deps, () if start > writer else (writer,))

    def test_split_typed_argument_window(self):
        for i, expr in enumerate(("f.apply(null,wide)", "String.fromCharCode.apply(null,wide)",
                                  "g.apply(null,wide)", "h.call.apply(h,wide)")):
            path = self.directory / f"split-{i}.rbc"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval("""
                    function f(x) { return x }
                    function g(...r) { return r.pop() }
                    function h() { 'use strict'; return this }
                    const bytes=new Uint8Array(6), wide=new Uint16Array(bytes.buffer,2,1);
                    bytes[1]=41; bytes[3]=42; bytes[2]=43;
                """ + expr, filename=ROOT)
            graph = Analysis(Trace(path))
            writes = [n.index for n in graph.nodes.values() if n.op == "SetElem"]
            self.assertEqual(len(writes), 3)
            read, = [n for n in graph.nodes.values() if (n.memory or {}).get("kind") == "read"]
            self.assertEqual(set(read.deps) & set(writes), set(writes[1:]))
            idx = Index(path)
            idx.build()
            for start in (writes[1], writes[2], writes[2] + 1):
                window = self.directory / f"split-{i}-{start}.rbw"
                idx.extract(window, first=start)
                for trace in (idx.trace(first=start), Trace(window)):
                    part = Analysis(trace)
                    node = part.nodes[read.index]
                    live = [w for w in writes[1:] if w >= start]
                    self.assertEqual([w for w in node.deps if w in writes], live[::-1], (expr, start))
                    self.assertEqual(node.opaque, "window input" if len(live) < 2 else "", (expr, start))
                    self.assertEqual(part.taint(read.index, sources=live)["reached"], live)
                    if live:
                        self.assertEqual(node.memory, read.memory)

    def test_project_split_typed_arguments(self):
        for k, expr in enumerate(("new Uint16Array(r)[i]", "Object.assign(new Uint16Array(2),r)[i]",
                                  "JSON.stringify({...r},[i])", "r.slice(i,i+1).join()")):
            path = self.directory / f"typed-slots-{k}"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval("""
                    function f(...r) {
                        for (let i=0;i<2;i++) globalThis.out = """ + expr + """;
                    }
                    const bytes=new Uint8Array(4), wide=new Uint16Array(bytes.buffer);
                    bytes[0]=41; bytes[1]=42; bytes[2]=43; bytes[3]=44;
                    f.apply(null,wide)
                """, filename=ROOT)
            full = Analysis(Trace(path))
            writes = [n.index for n in full.nodes.values() if n.op == "SetElem"]
            sinks = [n.index for n in full.nodes.values() if n.op == "SetProp" and n.operand == "out"]
            self.assertEqual((len(writes), len(sinks)), (4, 2))
            idx = Index(path)
            idx.build()
            out = self.directory / f"typed-slots-{k}.rbw"
            idx.extract(out, first=writes[1])
            for trace in (idx.trace(first=writes[1]), Trace(out)):
                part = Analysis(trace)
                for i, sink in enumerate(sinks):
                    t = part.taint(sink, sources=writes[1:])
                    self.assertEqual(t["reached"], writes[2:] if i else writes[1:2], (expr, i))
                    rows = list(part.slice(sink, stop_at=writes[1:]))
                    self.assertEqual(any(r.get("unknown") == "window input" and r["id"] not in writes
                                         for r in rows), not i, (expr, i, rows))

    def test_native_argument_window_evidence(self):
        for i, expr in enumerate(("String.fromCharCode(41,42)",
                                  "String.fromCharCode.call(null,41,42)",
                                  "String.fromCharCode.apply(null,[41,42])",
                                  "String.fromCharCode.apply(null,new Uint8Array([41,42]))",
                                  "String.fromCharCode.apply(null,[,42])",
                                  "btoa.call(null,'A',42)")):
            path = self.directory / f"native-actuals-{i}"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval(expr, filename=ROOT)
            idx = Index(path)
            idx.build()
            full = Analysis(Trace(path))
            nodes = list(full.nodes.values())
            target, = [n for n in nodes if n.summary in ("String.fromCharCode", "btoa")]
            hole = "[,42]" in expr
            self.assertEqual(target.opaque, "native_gap" if hole else "")
            starts = [n.index for n in nodes if n.op == "Call" or n.op == "Native" and
                      n.operand in ("call", "apply", "fromCharCode", "btoa")]
            last = next(n.index for n in nodes if n.op == "Int8" and n.values == (42,))
            if "Uint8Array" not in expr:
                starts.append(last)
            for start in starts:
                dest = self.directory / f"native-actuals-{i}-{start}.rbw"
                idx.extract(dest, first=start)
                for trace in (idx.trace(first=start), Trace(dest)):
                    g = Analysis(trace)
                    actual = g.nodes[target.index]
                    self.assertEqual(actual.summary, target.summary, (expr, start))
                    reason = "native_gap" if hole and start == last else "window input"
                    self.assertEqual(actual.opaque, reason, (expr, start, actual))
                    self.assertTrue(all(d >= start for d in actual.deps))
                    if start == last:
                        reached = g.taint(target.index, sources=[last])["reached"]
                        self.assertEqual(reached, [] if "btoa" in expr else [last], expr)

    def test_unused_native_argument_outside_window(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                function f() {
                    const v=[]; v[1]=42; v[0]='A';
                    return btoa.apply(null,v)
                }
                f()
            """, filename=ROOT), "QQ==")
        idx = Index(self.path)
        idx.build()
        nodes = list(Analysis(Trace(self.path)).nodes.values())
        first = next(n.index for n in nodes if n.op == "String" and n.values == ("A",))
        target = next(n.index for n in nodes if n.summary == "btoa")
        path = self.directory / "unused.rbw"
        idx.extract(path, first=first)
        for trace in (idx.trace(first=first), Trace(path)):
            g = Analysis(trace)
            self.assertFalse(g.nodes[target].opaque)
            self.assertEqual(g.taint(target, sources=[first])["reached"], [first])

    def test_receiver_without_container_identity(self):
        with self.record(OBJECT_IDS=0) as ctx:
            self.assertEqual(ctx.eval("""
                function f(x){'use strict';return this+x}
                const args=[42];f.apply(41,args)
            """, filename=ROOT), 83)
        g = Analysis(Trace(self.path))
        this, arg = [n for n in g.nodes.values() if n.op in ("FunctionThis", "GetArg")]
        self.assertFalse(this.opaque)
        self.assertEqual(g.nodes[this.deps[0]].values, (41,))
        self.assertEqual(arg.opaque, "native_gap")
        idx = Index(self.path)
        idx.build()
        part = Analysis(idx.trace(first=this.index))
        self.assertEqual(part.nodes[this.index].opaque, "window input")
        self.assertEqual(part.nodes[arg.index].opaque, "native_gap")

    def test_apply_getter_slots(self):
        # The getter at index 1 changes both neighbors. Slot 0 is already
        # materialized, while slot 2 must see the updated property.
        for i, (expr, expected) in enumerate((("this", 41), ("x", 42), ("y", 43), ("z", 44))):
            path = self.directory / f"apply-getter-{i}"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("""
                    function f(x,y,z) { 'use strict'; return """ + expr + """ }
                    f.apply(41, {
                        get length() { return 3 },
                        0:42, get 1() { this[0]=45; this[2]=44; return 43 }, 2:46
                    })
                """, filename=ROOT), expected)
            graph = Analysis(Trace(path))
            nodes = list(graph.nodes.values())
            values = {r.values[0]:r.index for r in nodes
                      if r.op == "Int8" and 41 <= r.values[0] <= 46}
            self.assertEqual(len(values), 6)
            self.assertEqual(graph.taint(sources=values.values())["reached"], [values[expected]])
            call, = [r for r in nodes if r.summary == "Function.apply"]
            self.assertEqual(len(call.deps), 1)
            slot = [r for r in nodes if r.op in ("FunctionThis", "GetArg", "GetFrameArg")][-1]
            self.assertTrue(slot.deps)
            self.assertFalse(slot.opaque)
            index = Index(path)
            index.build()
            out = self.directory / f"getter-{i}.rbw"
            index.extract(out, first=slot.index)
            for trace in (index.trace(first=slot.index), Trace(out)):
                self.assertEqual(Analysis(trace).nodes[slot.index].opaque, "window input")

    def test_apply_array_getter(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                function f(x,y){return y}
                const args=[41,42];
                Object.defineProperty(args, 1, { get(){return 43} });
                f.apply(args,args)
            """, filename=ROOT), 43)
        graph = Analysis(Trace(self.path))
        values = {r.values[0]:r.index for r in graph.nodes.values()
                  if r.op == "Int8" and r.values[0] in (41,42,43)}
        self.assertEqual(graph.taint(sources=values.values())["reached"], [values[43]])

    def test_callback_is_not_a_cut_argument(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("JSON.stringify({x:42},function replace(k,v){return v})", filename=ROOT)
        index = Index(self.path)
        index.build()
        whole = Analysis(Trace(self.path))
        args = [r for r in whole.nodes.values() if r.op == "GetArg"]
        self.assertTrue(args)
        for a in args:
            self.assertEqual(a.opaque, "native_gap")
            self.assertEqual(Analysis(index.trace(first=a.index)).nodes[a.index].opaque, "native_gap")

    def test_materialized_argument_values(self):
        # An InitElemArray node returns the entire array. The actual value
        # forwarded at that position may be a primitive or a nested object.
        for i, (expr, values, expected, used) in enumerate((
            ("r.pop()", "[42,42]", 42, [1]),
            ("r.reverse().pop()", "[42,42]", 42, [0]),
            ("Array.prototype.pop.call(arguments)", "[42,42]", 42, [1]),
            ("JSON.stringify(r.slice(1))", "[{x:42},{y:42}]", '[{"y":42}]', [1]),
            ("JSON.stringify(r.pop())", "[{x:42},{y:42}]", '{"y":42}', [1]),
            ("JSON.stringify(arguments[1])", "[{x:42},{y:42}]", '{"y":42}', [1]),
            ("r.pop()", "{0:42,1:42,length:2}", 42, [1]),
        )):
            path = self.directory / f"actual-{i}"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                code = "function f(...r){return " + expr + "} f.apply(null," + values + ")"
                self.assertEqual(ctx.eval(code, filename=ROOT), expected)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8" and n.values == (42,)]
            self.assertEqual(len(args), 2)
            self.assertEqual(graph.taint(sources=args)["reached"], [args[n] for n in used], expr)
            self.assertFalse(any(r.get("unknown") for r in graph.slice() if r.get("summary")), expr)

    def test_materialized_argument_window(self):
        cases = [
            ("function f(){return arguments[1]} f.call(null,41,42)", "Arguments", "GetElem"),
            ("function f(...r){return r[1]} f.apply(null,[41,42])", "Rest", "GetElem"),
            ("function f(x,...r){return r.pop()} f.call(null,41,42)", "Rest", "Array.pop"),
            ("function f(...r){return r.slice(1).pop()} f.apply(null,[41,42])", "Rest", "Array.pop"),
            ("function f(...r){return r.reverse().pop()} f.call(null,42,41)", "Rest", "Array.pop"),
            ("function f(...r){r.unshift(3);return r.pop()} f.call(null,41,42)", "Rest", "Array.pop"),
            ("function f(...r){r.shift();return r.pop()} f.call(null,41,42)", "Rest", "Array.pop"),
            ("function f(...r){return +r.join('')} f.apply(null,[4,2])", "Rest", "Array.join"),
            ("function f(){return +Array.prototype.join.call(arguments,'')} f.call(null,4,2)",
             "Arguments", "Array.join"),
            ("function f(...r){return +JSON.stringify(r).slice(1,-1)} f.call(null,42)",
             "Rest", "JSON.stringify"),
            ("function f(){return +JSON.stringify(arguments).slice(5,-1)} f.call(null,42)",
             "Arguments", "JSON.stringify"),
        ]
        for i, (code, container, target) in enumerate(cases):
            path = self.directory / f"materialized-{i}"
            with self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval(code, filename=ROOT), 42)
            index = Index(path)
            index.build()
            full = Analysis(Trace(path))
            nodes = list(full.nodes.values())
            read, = [n for n in nodes if target in (n.op, n.summary)]
            self.assertFalse(read.opaque)
            starts = [next(n.index for n in nodes if n.op == container),
                      next(n.index for n in nodes if n.op == "Native" and n.operand in ("apply", "call"))]
            for start in starts:
                dest = self.directory / f"materialized-{i}-{start}.rbw"
                index.extract(dest, first=start)
                for view in (index.trace(first=start), Trace(dest)):
                    part = Analysis(view)
                    self.assertEqual(part.nodes[read.index].opaque, "window input", code)
                    self.assertTrue(all(d >= start for d in part.nodes[read.index].deps))

    def test_projected_argument_gaps(self):
        expressions = (
            "new Uint8Array(r)[i]",
            "new Uint16Array(r).slice()[i]",
            "(()=>{let a=new Uint8Array(3);a.set(r,1);return a[1+i]})()",
            "({...r})[i]",
            "JSON.stringify({...r},[i])",
            "JSON.stringify(arguments,[i])",
            "r.slice(i,i+1).join()",
            "r.slice().reverse()[1-i]",
            "Array.of.apply(null,r)[i]",
        )
        for k, expr in enumerate(expressions):
            path = self.directory / f"project-{k}"
            with self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval("""function f(...r) {
                    for (let i=0;i<2;++i) {
                        globalThis.out = """ + expr + """;
                    }
                } f.call(null,41,42)""", filename=ROOT)
            index = Index(path)
            index.build()
            g = Analysis(Trace(path))
            keep = next(n.index for n in g.nodes.values() if n.op == "Int8" and n.values == (42,))
            sinks = [n.index for n in g.nodes.values() if n.op == "SetProp" and n.operand == "out"]
            self.assertEqual(len(sinks), 2)
            dest = self.directory / f"project-{k}.rbw"
            index.extract(dest, first=keep)
            for trace in (index.trace(first=keep), Trace(dest)):
                part = Analysis(trace)
                for i, sink in enumerate(sinks):
                    rows = list(part.slice(sink))
                    gaps = [r['id'] for r in rows if r.get('unknown') == "window input"]
                    self.assertEqual(bool(gaps), i == 0, (expr, i, rows))
                    self.assertEqual([r["id"] for r in rows if r.get("unknown")],
                                     part.taint(sink)["unknown"])
                    self.assertEqual(keep in part.backwards(sink), i == 1, (expr, i))

    def test_missing_and_retained_container_slots(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("""
                function f(){return arguments[1]}
                f.call(null,41,42);
                JSON.stringify(42, function replacer(){return arguments[1]})
            """, filename=ROOT)
        index = Index(self.path)
        index.build()
        nodes = list(Analysis(Trace(self.path)).nodes.values())
        keep = next(n.index for n in nodes if n.op == "Int8" and n.values == (42,))
        read, callback = [n for n in nodes if n.op == "GetElem"]
        for start in (1, keep):
            g = Analysis(index.trace(first=start))
            self.assertFalse(g.nodes[read.index].opaque)
            self.assertIn(keep, g.nodes[read.index].deps)
            self.assertEqual(g.nodes[callback.index].opaque, "native_gap")
        self.assertEqual(Analysis(index.trace(first=keep + 2)).nodes[read.index].opaque, "window input")

    def test_checkpoint_slot_evidence(self):
        with self.record() as ctx:
            ctx.eval("""
                function run(x) {
                  let saved=x+1;
                  for (let i=0;i<12000;++i) {}
                  return saved+x;
                }
                run(41)
            """, filename=ROOT)
        g = Analysis(Trace(self.path))
        local = [n.index for n in g.nodes.values() if n.op == "GetLocal"][-1]
        arg = [n.index for n in g.nodes.values() if n.op == "GetArg"][-1]
        index = Index(self.path)
        index.build()
        path = self.directory / "after.rbw"
        index.extract(path, first=local)
        for t in (Trace(path), index.trace(first=local)):
            part = Analysis(t)
            for i in (local, arg):
                self.assertEqual(part.nodes[i].opaque, "window input")
                self.assertTrue(g.nodes[i].deps)

    def test_forwarded_slots_across_checkpoints(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("""
                function run(x, missing) {
                    'use strict';
                    for (let i=0;i<12000;++i) {}
                    return this + x + (missing === undefined);
                }
                run.apply(1, [41]);
                run.call(1, 41);
                JSON.stringify(42, function replace(k, v) {
                    for (let i=0;i<12000;++i) {}
                    return v;
                })
            """, filename=ROOT)
        index = Index(self.path)
        index.build()
        whole = Analysis(Trace(self.path))
        slots = [n for n in whole.nodes.values() if n.op in ("FunctionThis", "GetArg", "GetFrameArg")]
        self.assertEqual(len(slots), 7)
        reasons = ["window input", "window input", "unmodeled_frame_input"] * 2 + ["native_gap"]
        for slot, reason in zip(slots, reasons):
            query = dict(first=slot.index, last=slot.index + 1)
            path = self.directory / f"late-{slot.index}.rbw"
            index.extract(path, **query)
            for trace in (index.trace(**query), Trace(path)):
                part = Analysis(trace)
                self.assertEqual(bool(slot.deps), reason == "window input")
                self.assertEqual(part.nodes[slot.index].opaque, reason)
                self.assertFalse(part.nodes[slot.index].deps)

    def test_backing_store(self):
        cases = (
            ("x[0]=a; x[1]=b; return y[0]", [0, 1]),
            ("x[0]=a; x[1]=b; return y[1]", []),
            ("y[1]=a; x[2]=b; return x[3]", [0]),
            ("y[1]=a; x[2]=b; return y[1]", [0, 1]),
            ("y[1]=a; x[2]=b; return x[2]", [1]),
            ("x[1]=a; x[2]=b; return x.subarray(1,3)[1]", [1]),
            ("x[1]=a; x[2]=b; return x.subarray(-7,-5)[1]", [1]),
            ("x[0]=a; let z=x.slice(0,1); x[0]=b; return z[0]", [0]),
            ("x[1]=a; let z=new Uint8Array(x); x[1]=b; return z[1]", [0]),
            ("x[0]=a; x.set([b],0); return y[0]", [1]),
            ("y[0]=a; x.fill(b,0,2); return y[0]", [1]),
            ("x[0]=a; x.set(new Uint8Array([b]),1); return y[0]", [0, 1]),
            ("x[1]=a; new DataView(buf).setUint16(3,b); return x[1]", [1]),
            ("x[1]=a; x[2]=b; return new DataView(buf,2).getUint16(1)", [0, 1]),
            ("let z=new Uint8Array(8);z[0]=b;x[0]=a;return new Uint8Array(z.buffer)[0]", [1]),
            ("x[0]=a;buf[2]=b;return x[0]", [0]),
            ("x[0]=a;new DataView(buf)[2]=b;return x[0]", [0]),
            ("x[0]=a;x[1]=b;x.copyWithin(0,1,2);return x[0]", [1]),
            ("x[0]=a;x[7]=b;x.reverse();return x[0]", [1]),
            ("x[0]=a;x[7]=b;let z=x.toReversed();x[7]=a;return z[0]", [1]),
            ("x[0]=a;x[7]=b;x.toReversed();return x[0]", [0]),
            ("x[0]=a;x[1]=b;return new Uint8Array(y.toReversed().buffer)[6]", [0]),
            ("x[0]=a;x[1]=b;return new Uint8Array(y.toReversed().buffer)[7]", [1]),
            ("x[0]=a;x[1]=b;return new Uint8Array({0:x[0],1:x[1],length:2})[1]", [1]),
            ("x.set({0:a,1:b,length:2},3);return x[3]", [0]),
            ("x.set({0:a,1:b,length:1},3);return x[4]", []),
            ("x.set(arguments,1);return x[2]", [1]),
            ("return new Uint8Array(arguments)[1]", [1]),
            ("arguments[0]=b;return new Uint8Array(arguments)[0]", [1]),
            ("x[0]=a;x[1]=b;y.reverse();return x[6]", [0]),
            ("x[0]=a;x[1]=b;y.reverse();return x[7]", [1]),
            ("x[0]=a;x[1]=b;y.reverse();return y[3]", [0, 1]),
            ("x[0]=a;x[3]=b;y.reverse();return new DataView(buf).getUint16(7)", [0, 1]),
            ("x.set([a,b],1);x.subarray(1,3).reverse();return x[1]", [1]),
            ("return new Uint8Array([a,b]).reverse()[1]", [0]),
            ("let z=new Uint8Array([a,b]);z.sort();return z[0]", [0, 1]),
            ("let z=new Uint8Array(8);z[7]=a;x[7]=b;return new Uint8Array(z.subarray(0,2).buffer)[7]", [0]),
            ("return new Uint8Array([a,b])[0]", [0]),
            ("return Uint8Array.from([a,b])[1]", [1]),
            ("return new Uint8Array(Uint16Array.from([a,b]).buffer)[1]", [0]),
            ("return Array.prototype.join.call(new Uint8Array([a,b]).subarray(1))", [1]),
            ("let z=new Uint8Array([a,b]);z[1]=a;return z[1]", [0]),
            ("let z=new Uint8Array([a,b]),t=new Uint8Array(z);t[0]=b;return t[0]", [1]),
            ("let z=new Uint8Array([a,b]),t=z.slice();t.fill(b);return t[1]", [1]),
            ("return new Uint8Array(new Uint8Array([a,b]).buffer.transfer())[1]", [1]),
            ("return new Uint8Array(new Uint8Array([a,b]).buffer.transfer(1))[0]", [0]),
            ("return new Uint8Array(new Uint8Array([a,b]).buffer.transferToFixedLength(3))[2]", []),
            ("let z=new Uint8Array([a,b]);let t=z.buffer.transfer();return new Uint8Array(t)[0]", [0]),
            ("let z=new Uint8Array([a,b]);return new Uint8Array([z[1],z[0]])[1]", [0]),
            ("let z=new Uint8Array([a,b]);x.set([z[1],z[0]]);return x[0]", [1]),
            ("let z=new Uint8Array([a,b]);x.set([z[1],z[0]]);return x[0]+x[1]", [0, 1]),
            ("let z=new TextEncoder().encode('abc');z[0]=a;z[1]=b;return new Uint8Array(z)[1]", [1]),
            ("let z=new TextEncoder().encode('abc');z[0]=a;z[1]=b;x.set(z,2);return x[3]", [1]),
            ("let z=new TextEncoder().encode('abc');z[0]=a;z[1]=b;return z.subarray(1)[0]", [1]),
            ("x.set([a,b],1);return x[2]", [1]),
            ("x.set([a,b]);return x[0]+x[1]", [0, 1]),
            ("x[0]=a;x[1]=b;return new Uint8Array(x)[1]", [1]),
            ("x[0]=a;x[1]=b;return new Uint8Array(x).subarray(1)[0]", [1]),
            ("x[0]=a;x[1]=b;let z=x.slice();x[1]=a;return z[1]", [1]),
            ("x[0]=a;x[1]=b;return new Uint32Array(x)[0]", [0]),
            ("x[0]=a;x[1]=b;return new Uint32Array(y)[0]", [0, 1]),
            ("x.set(new Uint16Array([a,b]));return x[1]", [1]),
            ("x.set([a,b]);x.copyWithin(1,0,2);return x[2]", [1]),
            ("x.set([a,b]);x[0]=b;return y[0]", [1]),
            ("x.set([a,b]);return new DataView(buf).getUint8(2)", [0]),
            ("Object.assign(x,{0:a,2:b});return x[0]", [0]),
            ("let v=new Uint8Array([a,b]);v[1]=a;return Object.assign(x,v)[1]", [0]),
            ("let v=new Uint8Array([a,b]);Object.assign(y,v);v.fill(a);return y[1]", [1]),
            ("let v=new Uint8Array([a,b]);Object.assign(x,v,{0:b});return x[0]", [1]),
            ("x[0]=a;x[1]=b;Object.assign(x.subarray(3),x.subarray(0,2));return x[4]", [1]),
            ("x[0]=a;x[1]=b;Object.assign(x.subarray(1),x.subarray(0,2));return x[2]", [0,1]),
            ("Object.assign(x,{0:a,2:b});return x[2]", [1]),
            ("Object.assign(x,{0:a,2:b});return x[1]", []),
            ("Object.assign(y,{1:a,2:b});return x[3]", [0]),
            ("Object.assign(y,{1:a},{1:b});return x[2]", [1]),
            ("Object.defineProperty(y,1,{value:b});x[3]=a;return x[2]", [1]),
            ("return new Uint8Array([a],b)[0]", [0]),
            ("let v=new Uint8Array(1,b);v[0]=a;return v[0]", [0]),
            ("x[0]=a;return x.subarray(0,1,b)[0]", [0]),
            ("x[0]=a;return x.slice(0,1,b)[0]", [0]),
            ("x.set([a],0,b);return x[0]", [0]),
            ("x.fill(a,0,1,b);return x[0]", [0]),
            ("x[1]=a;x.copyWithin(0,1,2,b);return x[0]", [0]),
            ("let v=new DataView(buf);v.setUint8(0,a,b);return v.getUint8(0,b)", [0]),
            ("let v=new DataView(buf);v.setUint16(0,a,b);return v.getUint16(0,b)", [0,1]),
        )
        for i, (body, sources) in enumerate(cases):
            path = self.directory / f"alias-{i}"
            with self.subTest(case=body), self.record(path, OBJECT_IDS=1) as ctx:
                ctx.eval("""function f(a,b) {
                    const buf=new ArrayBuffer(12);
                    const x=new Uint8Array(buf,2,8), y=new Uint16Array(buf,2,4);
                    """ + body + "} f(41,42)", filename=ROOT)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8" and n.values in ((41,), (42,))]
            self.assertEqual(graph.taint(sources=args)["reached"], [args[k] for k in sources], body)
            mem = [r["memory"] for r in graph.slice() if "memory" in r]
            self.assertTrue(any(x["kind"] in ("read", "read_range") for x in mem), body)
            if ".from(" in body:
                init, = [r for r in graph.slice() if r.get("summary") == "TypedArray.from"]
                self.assertEqual(init["memory"]["kind"], "native_write")
            if i == 0:
                self.assertEqual([(x["offset"], x["bytes"]) for x in mem if x["kind"] == "write"],
                                 [(2, 1), (3, 1)])
                self.assertEqual(len({x["buffer"] for x in mem}), 1)

    def test_metadata_and_copy_inputs(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                function f(a,b) {
                  let x=new Uint8Array([a,b]), y=new Uint8Array(x);
                  return y.length+y.byteOffset+y.buffer.byteLength;
                }
                f(41,42)
            """, filename=ROOT), 4)
        g = Analysis(Trace(self.path))
        args = [n.index for n in g.nodes.values() if n.op == "Int8"]
        self.assertEqual(g.taint(sources=args)["reached"], [])
        copy = [n for n in g.nodes.values() if n.summary == "TypedArray.copy"][-1]
        self.assertEqual(g.taint(copy.index, sources=args)["reached"], args)

    def test_unknown_encoded_length(self):
        # The v1 string preview cannot determine the encoded length. The
        # observed index is still enough to select its source byte.
        cases = (
            ("new Uint8Array(v)", 1, 42),
            ("new Uint16Array(v)", 1, 42),
            ("v.slice()", 1, 42),
            ("v.slice(1,undefined)", 0, 42),
            ("v.subarray(1)", 0, 43),
            ("v.subarray(1).slice()", 0, 42),
            ("new Uint8Array(v.buffer.slice(1))", 0, 42),
        )
        for i, (expr, index, expected) in enumerate(cases):
            path = self.directory / f"open-ended-{i}"
            with self.subTest(expr=expr), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("""
                    function f(a,b,c) {
                        let v=new TextEncoder().encode('abcdefghijklmnopqrstuvwxyz');
                        v[0]=a; v[1]=b;
                        let result=""" + expr + """;
                        v[1]=c;
                        return result[""" + str(index) + """];
                    }
                    f(41,42,43)
                """, filename=ROOT), expected)
            graph = Analysis(Trace(path))
            writes = [n.index for n in graph.nodes.values() if n.op == "SetElem"]
            self.assertEqual(len(writes), 3)
            self.assertEqual(graph.taint(sources=writes)["reached"], [writes[expected-41]], expr)
            rows = list(graph.slice(fold=True))
            self.assertTrue(any(r.get("memory", {}).get("kind") == "read" for r in rows))
            self.assertTrue(all("bytes" not in r["memory"] for r in rows
                                if r.get("memory", {}).get("kind") == "native_write"))

    def test_out_of_bounds_with_unknown_length(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("""
                function f(a,i) {
                    const v=new TextEncoder().encode('abcdefghijklmnopqrstuvwxyz');
                    v[i]=a;
                    return v[i];
                }
                f(41,99)
            """, filename=ROOT)
        graph = Analysis(Trace(self.path))
        value, index = [n.index for n in graph.nodes.values() if n.op == "Int8"]
        read, = [r for r in graph.slice() if r["op"] == "GetElem"]
        self.assertNotIn("memory", read)
        self.assertEqual(read["summary"], "TypedArray.outOfBounds")
        self.assertEqual(graph.taint(sources=[value, index])["reached"], [index])
        write, = [n for n in graph.nodes.values() if n.op == "SetElem"]
        self.assertEqual(write.memory["kind"], "possible_write")

    def test_encoded_byte_ranges(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval(r"""
                function f(a,b) {
                  const enc=new TextEncoder();
                  const v=new Uint8Array(10);
                  v[2]=a; v[5]=b;
                  const s="\u4e2d\ud83d\ude00\ud800";
                  const n=enc.encode(s).length;
                  const result=enc.encodeInto(s,v.subarray(2,8));
                  return [n,result.read,result.written,v[2],v[5]];
                }
                f(41,42)
            """, filename=ROOT), [10, 1, 3, 228, 42])
        g = Analysis(Trace(self.path))
        nodes = list(g.nodes.values())
        args = [n.index for n in nodes if n.op == "Int8" and n.values in ((41,), (42,))]
        encode, into = [n for n in nodes if n.summary.startswith("TextEncoder.")]
        self.assertEqual(encode.memory["bytes"], 10)
        self.assertEqual((into.memory["kind"], into.memory["offset"], into.memory["bytes"]),
                         ("native_write", 2, 3))
        head, tail = [n for n in nodes if n.op == "GetElem"]
        self.assertEqual(g.taint(head.index, sources=[*args, into.index])["reached"], [into.index])
        self.assertEqual(g.taint(tail.index, sources=[*args, into.index])["reached"], args[1:])
        for key in ("read", "written"):
            result, = [n for n in nodes if n.op == "GetProp" and n.operand == key]
            self.assertIn(into.index, result.deps)

    def test_encoding_and_buffer_copy(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                let a=new TextEncoder().encode("abc");
                let b=new Uint8Array(a.subarray(0,2));
                let c=new Uint8Array(b.buffer);
                String.fromCharCode(c[0],c[1])
            """, filename=ROOT), "ab")
        g = Analysis(Trace(self.path))
        rows = list(g.slice())
        writes = [r for r in rows if r.get("memory", {}).get("kind") == "native_write"]
        self.assertEqual([r["operand"] for r in writes], ["encode", "Uint8Array"])
        reads = [r for r in rows if r.get("memory", {}).get("kind") == "read"]
        self.assertEqual(len(reads), 2)
        for r in reads:
            self.assertIn(writes[1]["id"], r["inputs"])
            self.assertEqual(r["memory"]["buffer"], writes[1]["memory"]["buffer"])
            self.assertNotIn("unknown", r)

    def test_char_code_concat(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                function run() {
                    let a=new Uint8Array(64), s='';
                    a.fill(65);
                    for(let i=0; i<a.length; i++) s+=String.fromCharCode(a[i]);
                    return s;
                }
                run()
            """, filename=ROOT), "A"*64)
        g = Analysis(Trace(self.path))
        raw = list(g.slice())
        folded = list(g.slice(fold=True))
        run, = [r for r in folded if r["op"] == "CharCodeConcat"]
        self.assertEqual((run["count"], run["memory"]["offset"], run["memory"]["bytes"]), (64, 0, 64))
        self.assertLess(len(folded), len(raw)//4)
        for op in ("GetElem", "Native", "Add", "GetLocal"):
            ids = [r["id"] for r in raw if r["op"] == op]
            stop = ids[len(ids)//2]
            rows = list(g.slice(stop_at=[stop], fold=True))
            visible = {r["id"]:r["op"] for r in rows}
            self.assertEqual(visible[stop], "Input")
            self.assertTrue(all(i in visible for r in rows for i in r["inputs"]))
            self.assertEqual(set(visible), g.backwards(stop_at=[stop], fold=True))
        self.assertEqual(list(g.slice()), raw)

    def test_forwarded_char_code_concat(self):
        for i, body in enumerate((
                "let code=a[i]; const ch=String.fromCharCode(code); s+=ch",
                "s=s.concat(String.fromCharCode(a[i]))",
                "s+=String.fromCharCode.call(null,a[i])",
                "s+=String.fromCharCode.apply(null,[a[i]])",
                "s+=Function.prototype.call.call(String.fromCharCode,null,a[i])")):
            path = self.directory / f"forwarded-code-{i}"
            with self.subTest(body=body), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("""
                    function run() {
                        const a=new Uint8Array([65,66,67,68,69,70,71]); let s='>';
                        for(let i=0;i<a.length;i++){""" + body + """}
                        return s;
                    }
                    run()
                """, filename=ROOT), ">ABCDEFG")
            graph = Analysis(Trace(path))
            raw = list(graph.slice())
            run, = [r for r in graph.slice(fold=True) if r["op"] == "CharCodeConcat"]
            self.assertEqual((run["count"], run["memory"]["bytes"]), (7, 7))
            for kind in ("GetElem", "InitLexical", "InitElemArray", "Native", "Call", "NewArray",
                         "FunctionThis", "GetActualArg", "ToString", "Return", "Add", "Zero"):
                ids = [r["id"] for r in raw if r["op"] == kind]
                if not ids:
                    continue
                stop = ids[len(ids)//2]
                visible = {r["id"]: r["op"] for r in graph.slice(stop_at=[stop], fold=True)}
                self.assertEqual(visible.get(stop), "Input", (body, kind))

    def test_custom_concat_is_not_folded(self):
        with self.record(OBJECT_IDS=1) as ctx:
            self.assertEqual(ctx.eval("""
                function concat(s, ch) { return ch + s }
                function run() {
                    const a = new Uint8Array([65,66,67,68]);
                    let s = '>';
                    for (let i=0; i<a.length; i++) s=concat(s,String.fromCharCode(a[i]));
                    return s;
                }
                run()
            """, filename=ROOT), "DCBA>")
        g = Analysis(Trace(self.path))
        self.assertFalse(any(r["op"] == "CharCodeConcat" for r in g.slice(fold=True)))

    def test_char_code_sources(self):
        for expr, field, expected in (("a[i]", "start_index", 0), ("i+65", "start_code", 65)):
            path = self.directory / field
            with self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("""
                    function run() {
                        const a=[65,66,67,68];let s='';
                        for(let i=0;i<4;i++) s+=String.fromCharCode(""" + expr + """);
                        return s;
                    }
                    run()
                """, filename=ROOT), "ABCD")
            g = Analysis(Trace(path))
            run, = [r for r in g.slice(fold=True) if r["op"] == "CharCodeConcat"]
            self.assertEqual((run["count"], run[field]), (4, expected))
            self.assertNotIn("memory", run)

    def test_promise_buffer_provenance(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.eval("""
                crypto.subtle.digest('SHA-256',new Uint8Array([43])).then(function consume(buffer) {
                    globalThis.n = new Uint8Array(buffer)[0];
                }); 1
            """, filename=ROOT)
        g = Analysis(Trace(self.path))
        writer, = [r for r in g.nodes.values() if r.op == "Native" and r.operand == "digest"]
        read, = [r for r in g.nodes.values() if r.op == "GetElem"]
        self.assertIn(writer.index, read.deps)
        ir = {r["id"]:r for r in g.slice(read.index)}
        self.assertEqual(ir[writer.index]["memory"]["kind"], "async_result")
        self.assertEqual(ir[writer.index]["memory"]["object"], ir[read.index]["memory"]["buffer"])
        index = Index(self.path)
        index.build()
        window = Analysis(index.trace(function="consume"))
        self.assertEqual(window.nodes[read.index].opaque, "native_gap")
        self.assertNotIn(writer.index, window.backwards(read.index))

    def test_determinism(self):
        def run(seed, name):
            path = self.directory / name
            with self.record(path, SEED=seed) as ctx:
                ctx.configure_clock("logical", epoch_ms=1700000000000)
                ctx.eval("Math.random()", filename=OTHER)
                result = ctx.eval("JSON.stringify([Date.now(),Math.random(),Math.random()])", filename=ROOT)
            t, _ = self.read(path)
            self.assertEqual(t.seed, seed)
            return json.loads(result)
        a = run(0, "a")
        self.assertEqual(a[0], 1700000000000)
        self.assertEqual(a, run(0, "b"))
        self.assertNotEqual(a, run(2**64 - 1, "c"))

    def test_seed_outlives_writer(self):
        def values(budget):
            path = self.directory / str(budget)
            with self.record(path, MAX_BYTES=budget, SEED=77) as ctx:
                end = ctx.eval("""
                    function r(){return Math.random()}
                    let a=0; for(let i=0;i<12000;i++) a=r(); a
                """, filename=ROOT)
                next_value = ctx.eval("Math.random()", filename=ROOT)
            return end, next_value
        self.assertEqual(values(2000), values(20_000_000))
        with self.assertRaisesRegex(IncompleteTrace, "budget"):
            list(Trace(self.directory / "2000"))

    def test_random_control_is_independent(self):
        def run(name, insert):
            with self.record(self.directory / name, SEED=77) as ctx:
                ctx.configure_random("0000000000000001", "0000000000000002")
                first = ctx.eval("Math.random()", filename=OTHER)
                if insert:
                    ctx.eval("Math.random()", filename=ROOT)
                return first, ctx.eval("Math.random()", filename=OTHER)
        self.assertEqual(run("plain", False), run("insert", True))

    def test_seed_after_handler_replacement(self):
        def value(budget):
            path = self.directory / str(budget)
            with self.record(path, MAX_BYTES=budget, SEED=123) as ctx:
                ctx.eval("""
                    let got=0, button=document.createElement("button");
                    function foreign(){got=Math.random()}
                    button.onclick=()=>1; void 0
                """, filename=OTHER)
                ctx.eval("for(let i=0;i<12000;++i) void i", filename=ROOT)
                ctx.eval("button.onclick=foreign; void 0", filename=ROOT)
                return ctx.eval("button.click(); got", filename=OTHER)
        expected = value(20_000_000)
        self.assertGreater(expected, 0)
        self.assertEqual(value(48), expected)
        with self.assertRaisesRegex(IncompleteTrace, "budget"):
            list(Trace(self.directory / "48"))

    def test_worker_import(self):
        with self.record() as ctx:
            ctx.configure_clock("logical", epoch_ms=1700000000000)
            ctx.load_page("https://offline.invalid/", "<title>Test</title>")
            headers = [("Content-Type", "text/javascript")]
            worker = "importScripts('/helper.js'); postMessage(helper(41))"
            helper = "function helper(x){return eval('x+1')}"
            ctx.put_resource("https://offline.invalid/worker.js", worker, headers=headers)
            ctx.put_resource("https://offline.invalid/helper.js", helper, headers=headers)
            ctx.eval("""
                let answer=0;
                const w=new Worker("/worker.js");
                w.onmessage=e=>{answer=e.data;w.terminate()};
                w.onerror=()=>answer=-1;void 0
            """, filename=ROOT)
            for _ in range(40):
                ctx.advance(100, max_tasks=1000, max_wall_ms=500)
                if ctx.eval("answer"):
                    break
            self.assertEqual(ctx.eval("answer"), 42)
            self.assertEqual([r["matched"] for r in ctx.net_log()], [True, True])
        t, rows = self.read()
        self.assertEqual(len({r["pid"] for r in rows}), 2)
        nested, = [s for s in t.sources.values() if s.origin == "eval"]
        lineage = [s for s in t.lineage(nested.id) if "origin" in s]
        result = subprocess.check_output([sys.executable, "-m", "ruyijs.bytecode", "lineage",
                                          self.path, str(nested.id)], timeout=30)
        self.assertEqual(json.loads(result), list(t.lineage(nested.id)))
        self.assertEqual([s["origin"] for s in lineage], ["eval", "import", "worker", "root"])
        self.assertEqual([t.sources[s["id"]].text for s in lineage[:3]], ["x+1", helper, worker])
        index = Index(self.path)
        index.build()
        part = self.directory / "worker.rbw"
        index.extract(part, stream=nested.stream, function="helper")
        view = Trace(part)
        self.assertEqual(view.summary()["streams"], 1)
        self.assertEqual(list(view.streams), [nested.stream])
        for s in lineage:
            self.assertEqual(view.sources[s["id"]].metadata(), t.sources[s["id"]].metadata())
            self.assertFalse(view.sources[s["id"]].data)
        self.assertNotIn(worker.encode(), part.read_bytes())
        self.assertNotIn(worker.encode(), index.index.read_bytes())
        with self.assertRaisesRegex(FormatError, "original"):
            list(view.lineage(nested.id))

    def test_worker(self):
        body = "onmessage=e=>Promise.resolve(e.data).then(n=>postMessage(eval('n+1')))"
        for dual in (False, True):
            path = self.directory / f"worker-{dual}"
            with self.record(path, jsonl={"SCRIPTS": ROOT} if dual else None) as ctx:
                ctx.configure_clock("logical", epoch_ms=1700000000000)
                ctx.eval(f"globalThis.sourceBlob = new Blob([{json.dumps(body)}]); void 0", filename=ROOT)
                ctx.eval("""
                    globalThis.answer = 0;
                    const url = URL.createObjectURL(sourceBlob);
                    const w = new Worker(url + '#fragment');
                    w.onmessage = e => {answer=e.data; w.terminate()};
                    w.postMessage(41);
                    URL.revokeObjectURL(url);
                """, filename=OTHER)
                for _ in range(40):
                    ctx.advance(100, max_tasks=1000, max_wall_ms=500)
                    if ctx.eval("answer"):
                        break
                self.assertEqual(ctx.eval("answer"), 42)
            t, rows = self.read(path)
            self.assertEqual(len({r["pid"] for r in rows}), 2)
            blob, = [s for s in t.sources.values() if s.origin == "blob"]
            worker, = [s for s in t.sources.values() if s.origin == "worker"]
            nested, = [s for s in t.sources.values() if s.origin == "eval"]
            self.assertEqual(blob.data, body.encode())
            self.assertEqual(worker.text, body)
            self.assertEqual(nested.text, "n+1")
            self.assertEqual([s["origin"] for s in t.lineage(nested.id) if "origin" in s],
                             ["eval", "worker", "blob", "root"])
            if dual:
                events = (self.directory / "old.jsonl").read_text().splitlines()
                self.assertEqual(len({json.loads(s)["pid"] for s in events}), 2)

    def test_async_and_exceptions(self):
        with self.record() as ctx:
            ctx.configure_clock("logical", epoch_ms=1700000000000)
            ctx.eval("""
                function* g(){ yield 23; yield 19 }
                let [x,y] = g();
                try {throw new RangeError()} catch(e) {x+=y}
                async function work(){return await x}
                work().then(v=>setTimeout(()=>globalThis.answer=eval('v+1'),1));
            """, filename=ROOT)
            ctx.advance(50, max_tasks=100)
            self.assertEqual(ctx.eval("answer"), 43)
        t, rows = self.read()
        resumes = {r["frame"] for r in rows if r.get("resume")}
        self.assertEqual(resumes, {r["frame"] for r in rows if r.get("op") == "AfterYield"})
        self.assertTrue(any(r.get("resume") and t.scripts[r["stream"], r["script"]].name == "work"
                            for r in rows))
        self.assertTrue(any(r.get("error") for r in rows))
        self.assertTrue({"timeout", "promise"} <= {x["name"] for x in t.tasks.values()})

    def test_concurrent_streams(self):
        def work(i):
            with engine.context() as ctx:
                return ctx.eval(f"let n={i}; for(let i=0;i<1000;++i) n++; n", filename=ROOT)
        with self.settings(), Engine(shell=self.shell, timeout=20) as engine:
            with ThreadPoolExecutor(max_workers=4) as pool:
                self.assertEqual(list(pool.map(work, range(4))), list(range(1000, 1004)))
        t = Trace(self.path)
        values = [r["value"] for r in t if r["kind"] == "leave"]
        self.assertEqual(sorted(values), list(range(1000, 1004)))
        self.assertEqual(len(t.streams), 4)
        self.assertEqual(len(t.sources), 4)
        self.assertTrue(all(not st["selected_jit"] for st in t.stats.values()))
        index = Index(self.path)
        index.build()
        with self.assertRaisesRegex(FormatError, "stream"):
            index.extract(self.directory / "all.rbw", start_op=1, count=1)
        for call in index.windows():
            path = self.directory / f'stream-{call["stream"]}.rbw'
            index.extract(path, stream=call["stream"], frame=call["frame"])
            view = index.trace(stream=call["stream"], frame=call["frame"])
            self.assertEqual(view.summary()["streams"], 1)
            self.assertEqual(list(view.streams), [call["stream"]])
            expected = (r for r in Trace(self.path) if r["stream"] == call["stream"]
                        and call["first"] <= r["index"] <= call["last"])
            self.assertEqual(list(Trace(path)), list(expected))

    def test_index_tasks_and_call_windows(self):
        with self.record(OBJECT_IDS=1) as ctx:
            ctx.configure_clock("logical", epoch_ms=1700000000000)
            ctx.eval("""
                function calc(x) { return Math.max(7, x + 1) }
                function later() { return calc(41) }
                calc(10); calc(20); setTimeout(later, 3)
            """, filename=ROOT)
            ctx.advance(50, max_tasks=10)
        trace, rows = self.read()
        index = Index(self.path)
        summary = index.build()
        self.assertEqual(summary, Trace(self.path).summary())
        self.assertEqual(summary, index.trace().summary())
        self.assertEqual(list(index.trace()), rows)
        self.assertEqual(Analysis(index.trace()).taint(), Analysis(Trace(self.path)).taint())
        with self.assertRaisesRegex(FormatError, "max_nodes"):
            Analysis(index.trace(), max_nodes=1)
        self.assertEqual(index.index.stat().st_mode & 0o077, 0)
        calls = index.windows(function="calc")
        self.assertEqual(len(calls), 3)
        self.assertEqual(index.windows(script=calls[0]["script"]), calls)
        target = sorted(calls, key=lambda c: c["first"])[1]
        with self.assertRaisesRegex(FormatError, "multiple"):
            index.extract(self.directory / "bad.rbw", function="calc")
        window = self.directory / "call.rbw"
        info = index.extract(window, function="calc", occurrence=2)
        self.assertEqual(info["ops"], target["ops"])
        self.assertEqual(window.stat().st_mode & 0o077, 0)
        expected = rows[target["first"] - 1:target["last"]]
        self.assertEqual(expected[0]["kind"], "enter")
        self.assertEqual(expected[-1]["kind"], "leave")
        self.assertEqual(expected[-1]["value"], 21)
        self.assertEqual(list(index.trace(frame=target["frame"])), expected)
        self.assertEqual(list(Trace(window)), expected)
        task, = [c for c in index.windows(tasks=True) if c["name"] == "later"]
        self.assertEqual(task["task_phase"], "resume")
        self.assertEqual(trace.tasks[task["task"]]["parent"], task["task_parent"])
        self.assertEqual(index.windows(task=task["task_parent"]), [task])
        nested, = index.windows(task=task["task"], function="calc")
        self.assertEqual(nested["caller"], task["frame"])
        task_file = self.directory / "task.rbw"
        index.extract(task_file, task=task["task"])
        self.assertEqual(list(Trace(task_file)), rows[task["first"] - 1:task["last"]])
        direct = Analysis(index.trace(task=task["task_parent"]))
        self.path.unlink()
        index.index.unlink()
        standalone = Analysis(Trace(task_file))
        self.assertEqual(direct.trace.scripts, standalone.trace.scripts)
        self.assertEqual(direct.trace.sources, standalone.trace.sources)
        self.assertEqual(direct.trace.tasks, standalone.trace.tasks)
        sid = task["stream"]
        self.assertEqual(direct.trace.streams[sid].opcodes, standalone.trace.streams[sid].opcodes)
        self.assertEqual(direct.taint(), standalone.taint())
        self.assertEqual(list(direct.slice(fold=True)), list(standalone.slice(fold=True)))
        self.assertEqual(standalone.nodes[standalone.returns[-1]].values, (42,))
        self.assertTrue(standalone.trace.window)

    def test_window_starts_inside_call_operands(self):
        with self.record() as ctx:
            ctx.eval("function take(x,y){return y+1} take(37,37)", filename=ROOT)
        index = Index(self.path)
        index.build()
        full = Analysis(Trace(self.path))
        x, y = [n.index for n in full.nodes.values() if n.op == "Int8"]
        for start in (x, y):
            path = self.directory / f"args-{start}.rbw"
            index.extract(path, first=start)
            for trace in (index.trace(first=start), Trace(path)):
                graph = Analysis(trace)
                get, = [node for node in graph.nodes.values() if node.op == "GetArg"]
                self.assertEqual(get.deps, (y,))
                self.assertFalse(any(r.get("unknown") == "window input" for r in graph.slice()))
                self.assertEqual(graph.taint(sources=[i for i in (x, y) if i >= start])["reached"], [y])
                self.assertEqual(graph.nodes[graph.returns[-1]].values, (38,))
        cut = Analysis(index.trace(first=y + 1))
        get, = [node for node in cut.nodes.values() if node.op == "GetArg"]
        self.assertEqual(get.opaque, "window input")
        self.assertFalse(get.deps)

    def test_seek_restart_and_graph_cursors(self):
        with self.record() as ctx:
            ctx.eval("""
                function run(n) {
                    let x = 0;
                    for (let i = 0; i < n; ++i) x += i % 2 ? 9 : 1;
                    return x;
                }
                run(4200)
            """, filename=ROOT)
        index = Index(self.path)
        info = index.build()
        self.assertGreater(info["blocks"], 64)
        self.assertEqual(dispatchers(Trace(self.path)), dispatchers(index.trace()))
        start = info["counts"]["op"] - 3000
        path = self.directory / "restart.rbw"
        window = index.extract(path, start_op=start, count=2000)
        expected = [r for r in Trace(self.path) if window["first"] <= r["index"] <= window["last"]]
        self.assertEqual(expected, list(Trace(path)))
        self.assertEqual(sum(r["kind"] == "op" for r in expected), 2000)
        self.assertEqual(expected[0]["kind"], "op")
        self.assertEqual(dispatchers(Trace(path)), dispatchers(index.trace(first=window["first"],
                                                                          last=window["last"])))
        graph = Analysis(Trace(path))
        self.assertEqual(len(graph.nodes), 2000)
        it = graph.nodes.values()
        first = next(it)
        self.assertEqual(first, graph.nodes[first.index])
        self.assertEqual(graph.taint(first.index)["sink"], first.index)
        self.assertEqual(sum(1 for _ in it), len(graph.nodes) - 1)
        self.assertEqual(list(graph.nodes), [e["index"] for e in expected if e["kind"] == "op"])
        self.assertTrue(any(n.opaque == "window input" for n in graph.nodes.values()))
        with self.assertRaisesRegex(FormatError, "exceeds"):
            Analysis(Trace(path), max_nodes=1999)
        with self.assertRaisesRegex(ValueError, "source"):
            graph.taint(first.index, sources=[1])
        self.assertEqual(graph.taint()["sink"], list(graph.nodes)[-1])

    def test_early_iterator_shutdown(self):
        with self.record() as ctx:
            ctx.eval("let n=0; for(let i=0;i<1500;i++) n+=i; n", filename=ROOT)
        index = Index(self.path)
        info = index.build()
        path = self.directory / "cancel.rbw"
        index.extract(path, first=1)
        self.assertGreater(info["blocks"], 8)
        views = [Trace(self.path), index.trace(first=1), Trace(path)]
        cursors = [iter(t) for t in views]
        for _ in range(3):
            first = next(cursors[0])
            self.assertEqual(next(cursors[1]), first)
            self.assertEqual(next(cursors[2]), first)
        for view, it in zip(views, cursors):
            self.assertEqual(view.status, "reading")
            it.close()
            self.assertEqual(view.status, "cancelled")
            with self.assertRaises(RuntimeError):
                _ = view.scripts
        # Exit with live iterators and no explicit close. A daemon producing
        # ctypes callbacks could still be calling Python at interpreter exit.
        program = """
import sys
import threading
from ruyijs.bytecode import Index, Trace
path, window = sys.argv[1:]
before = threading.enumerate()
live = [iter(t) for t in (Trace(path), Index(path).trace(first=1), Trace(window))]
assert all(next(it)['index'] == 1 for it in live)
assert threading.enumerate() == before
"""
        subprocess.run([sys.executable, "-B", "-c", program, self.path, path],
                       timeout=15, check=True)
        truncated = self.directory / "no-footer.rbc"
        truncated.write_bytes(self.path.read_bytes()[:-16])
        tail = iter(Trace(truncated))
        self.assertEqual(next(tail)["index"], 1)
        with self.assertRaisesRegex(IncompleteTrace, "missing footer"):
            for _ in tail:
                pass

    def test_budget_and_corrupt_files(self):
        with self.record(MAX_BYTES=40000) as ctx:
            self.assertEqual(ctx.eval("let x=0; for(let i=0;i<10000;i++) ++x; x", filename=ROOT), 10000)
        self.assertLessEqual(self.path.stat().st_size, 40000)
        with self.assertRaisesRegex(IncompleteTrace, "budget"):
            list(Trace(self.path))
        trace = Trace(self.path, allow_partial=True)
        self.assertTrue(list(trace))
        self.assertEqual(trace.status, "budget")
        with self.assertRaisesRegex(FormatError, "complete recording"):
            Analysis(Trace(self.path, allow_partial=True))
        index = Index(self.path)
        with self.assertRaisesRegex(IncompleteTrace, "budget"):
            index.build()
        self.assertFalse(index.index.exists())
        self.assertFalse(list(self.directory.glob("*.tmp-*")))
        data = self.path.read_bytes()
        for i, content in enumerate((data[:5], data[:-2], data[:8] + b"\xff" + data[9:],
                                     data[:48] + b"\x00\x00" + data[50:],
                                     data[:44] + struct.pack("<I", 6) + data[48:])):
            path = self.directory / f"bad-{i}"
            path.write_bytes(content)
            with self.assertRaises(FormatError):
                list(Trace(path))

    def test_malformed_frame_and_arguments(self):
        with self.record() as ctx:
            self.assertEqual(ctx.eval("Math.max(40,42)", filename=ROOT), 42)
        self.read()
        data = self.path.read_bytes()
        size, = struct.unpack_from("<I", data, 32)
        pos = 48
        locations = {}
        while pos < 48 + size:
            length, kind, _ = struct.unpack_from("<HBB", data, pos)
            locations.setdefault(kind, pos + 4)
            pos += length
        for name, address, value, error in (
            ("parent", locations[6] + 12, 0xffffffff, "missing frame parent"),
            ("args", locations[10] + 8, 3, "missing argument chunk"),
            ("extra", locations[12] + 4, 1, "unexpected argument chunk"),
        ):
            path = self.directory / name
            damaged = bytearray(data)
            struct.pack_into("<I", damaged, address, value)
            path.write_bytes(damaged)
            with self.assertRaisesRegex(FormatError, error):
                list(Trace(path, allow_partial=True))

    def test_cut_inside_native_and_arguments(self):
        with self.record() as ctx:
            args = ",".join(map(str, range(2000)))
            self.assertEqual(ctx.eval(f"Math.max({args})", filename=ROOT), 1999)
        _, rows = self.read()
        index = Index(self.path)
        index.build()
        call = next(r for r in rows if r["kind"] == "native" and r["name"] == "max")
        i = call["index"]
        last = next(r["index"] for r in rows[i:] if r["kind"] == "native_end")
        self.assertGreater(last - i, 10)
        for pos, (first, end) in enumerate([(i, i), (i + 2, last), (i - 1, last + 1)]):
            path = self.directory / f"inside-{pos}.rbw"
            index.extract(path, first=first, last=end)
            self.assertEqual(list(Trace(path)), rows[first - 1:end])
            direct = Analysis(index.trace(first=first, last=end))
            standalone = Analysis(Trace(path))
            self.assertEqual(list(direct.nodes.values()), list(standalone.nodes.values()))
            if end == i:
                self.assertEqual(standalone.nodes[i].opaque, "window result unavailable")
                self.assertEqual(standalone.nodes[i].operand, "max")
            if first > i:
                self.assertEqual(len(standalone.nodes), 0)

    def test_index_integrity_and_exclusive_output(self):
        with self.record() as ctx:
            ctx.eval("function f(x){return x+1} f(5)", filename=ROOT)
        index = Index(self.path)
        index.build()
        path = self.directory / "window.rbw"
        index.extract(path, function="f")
        old_index = index.index.read_bytes()
        old_window = path.read_bytes()
        link = self.directory / "alias"
        link.symlink_to(path)
        for out in (path, link, index.index, self.path):
            with self.assertRaises(OSError):
                index.extract(out, function="f")
        with self.assertRaises(OSError):
            index.build()
        self.assertEqual(old_window, path.read_bytes())
        self.assertEqual(old_index, index.index.read_bytes())
        self.assertTrue(link.is_symlink())
        for kwargs in ({"frame": 2, "first": 1}, {"start_op": 1}, {"first": 5, "last": 4},
                       {"start_op": 10, "count": 10000}, {"task": 999999},
                       {"function": "f", "occurrence": 2}, {}):
            dest = self.directory / "failed"
            with self.assertRaises(FormatError):
                index.extract(dest, **kwargs)
            self.assertFalse(dest.exists())
        for offset in (0, len(old_window) // 2, -1):
            window = bytearray(old_window)
            window[offset] ^= 1
            path.write_bytes(window)
            with self.assertRaises(FormatError):
                Trace(path).summary()
        for offset in (0, 152, -1):
            damaged = bytearray(old_index)
            damaged[offset] ^= 1
            index.index.write_bytes(damaged)
            with self.assertRaises(FormatError):
                index.windows()
        index.index.write_bytes(old_index)
        path.write_bytes(old_window)
        self.assertTrue(index.windows())
        copy = self.directory / "copy.rbc"
        shutil.copyfile(self.path, copy)
        archived = Index(copy)
        shutil.copyfile(index.index, archived.index)
        os.utime(copy, (900, 900))
        self.assertEqual(archived.windows(), index.windows())
        self.assertEqual(list(archived.trace(function="f")), list(Trace(path)))
        os.utime(self.path, (1000, 1000))
        self.assertEqual(index.trace().summary(), archived.trace().summary())
        changed = bytearray(copy.read_bytes())
        changed[changed.index(ROOT.encode()) + 3] ^= 1
        copy.write_bytes(changed)
        os.utime(copy, (900, 900))
        with self.assertRaisesRegex(FormatError, "stale index"):
            archived.trace().summary()
        self.assertFalse(list(self.directory.glob("*.tmp-*")))

    def test_window_cli(self):
        with self.record() as ctx:
            ctx.eval("function f(x){return x+1} f(7)", filename=ROOT)
        output = self.directory / "small.rbw"

        def run(command, *args, path=self.path):
            data = subprocess.check_output([sys.executable, "-m", "ruyijs.bytecode",
                                            command, path, *args], timeout=30)
            return [json.loads(line) for line in data.splitlines()]

        transient, = run("windows", "--function", "f")
        self.assertFalse(self.path.with_suffix(".rbi").exists())
        summary, = run("index")
        self.assertEqual(summary["events"], Trace(self.path).summary()["events"])
        windows, = run("windows", "--function", "f")
        self.assertEqual(windows, transient)
        call, = windows
        args = ["--frame", str(call["frame"])]
        info, = run("extract", *args, "-o", output)
        self.assertEqual(info["ops"], call["ops"])
        self.assertEqual(run("events", *args), run("events", path=output))
        self.assertEqual(len(run("events", "--op", "Return", "--limit", "1", path=output)), 1)
        self.assertEqual(run("hotspots", *args), run("hotspots", path=output))
        self.assertEqual(run("taint", *args), run("taint", path=output))
        self.assertEqual(run("slice", *args, "--fold"), run("slice", "--fold", path=output))
        self.assertEqual(run("summary", path=output)[0]["window"], True)
        for opts, msg in ((("--start-op", "1"), "--count"),
                          (("--first", "3", "--last", "2"), "--last"),
                          (("--occurrence", "2"), "requires"),
                          (("--task", "1", "--first", "2"), "choose one")):
            bad = subprocess.run([sys.executable, "-m", "ruyijs.bytecode", "summary",
                                  self.directory / "missing.rbc", *opts],
                                 capture_output=True, text=True, timeout=10)
            self.assertEqual(bad.returncode, 2)
            self.assertIn(msg, bad.stderr)
            self.assertNotIn("Traceback", bad.stderr)

    def test_analysis_and_cli(self):
        with self.record() as ctx:
            self.assertEqual(ctx.eval("""
                function calc(a,b){
                  let x=0;
                  for(let i=0;i<12;i++) {
                    switch(i%4) {
                      case 0: x+=a; break;
                      case 1: x+=3; break;
                      case 2: x*=5; break;
                      case 3: x-=1; break;
                    }
                  }
                  return x+4;
                }
                calc(2,2)
            """, filename=ROOT), 748)
        hot = dispatchers(Trace(self.path))[0]
        self.assertEqual((hot["op"], hot["hits"], len(hot["targets"])), ("TableSwitch", 12, 4))
        graph = Analysis(Trace(self.path))
        args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
        self.assertEqual(graph.taint(sources=args)["reached"], args[:1])
        full = list(graph.slice())
        folded = list(graph.slice(fold=True))
        kept = list(graph.slice(stop_at=args, fold=True))
        self.assertLess(len(folded), len(full))
        self.assertTrue(any(n.get("constant") == 748 for n in folded))
        self.assertEqual([n["id"] for n in kept if n["op"] == "Input"], args[:1])
        self.assertIn("Mul", {n["op"] for n in kept})
        for cmd in ("events", "summary", "hotspots", "taint", "slice", "vault"):
            extra = [self.directory / "vault"] if cmd == "vault" else []
            result = subprocess.run([sys.executable, "-m", "ruyijs.bytecode", cmd, self.path, *extra],
                                    capture_output=True, text=True, check=True, timeout=15)
            for row in result.stdout.splitlines():
                json.loads(row)
        manifest = json.loads((self.directory / "vault/manifest.json").read_text())
        self.assertEqual(manifest["sources"][0]["url"], ROOT)


if __name__ == "__main__":
    unittest.main(verbosity=2)
