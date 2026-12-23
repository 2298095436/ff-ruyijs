"""Run local synthetic regressions with an explicitly selected js-bytecode shell."""

from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from ruyijs import Context, Engine, get_runtime_path
from ruyijs.bytecode import Analysis, FormatError, IncompleteTrace, Trace, dispatchers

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
        ]
        for i, (body, expected, sources) in enumerate(cases):
            path = self.directory / f"field-{i}"
            with self.subTest(body=body), self.record(path, OBJECT_IDS=1) as ctx:
                self.assertEqual(ctx.eval("function f(a,b){" + body + "} f(42,42)", filename=ROOT),
                                 expected)
            graph = Analysis(Trace(path))
            args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
            self.assertEqual(graph.taint(sources=args)["reached"], [args[k] for k in sources], body)

    def test_arguments_and_rest(self):
        cases = [
            ("(a,b){return arguments[1]}", "(42,42)", [1]),
            ("(a,b){arguments[0]=b; return a}", "(42,42)", [1]),
            ("(a,b){'use strict'; arguments[0]=b; return a}", "(42,42)", [0]),
            ("(a,b){a=b; return arguments[0]}", "(42,42)", [1]),
            ("(a,b){'use strict'; a=b; return arguments[0]}", "(42,42)", [0]),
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
        self.assertEqual([s["origin"] for s in lineage], ["eval", "import", "worker", "root"])
        self.assertEqual([t.sources[s["id"]].text for s in lineage[:3]], ["x+1", helper, worker])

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
