"""Generate the optional Linux shell's SpiderMonkey probes.

Use the pinned donor's unified units and flags. The generated objects precede
libjs_static.a at link time, so the corresponding archive members are not
extracted. Neither the donor checkout nor the cached build is modified.
"""

import re
import shlex

from generate import replace_once
from provenance import write_if_changed


def instrument(name, source):
    def after(anchor, extra):
        nonlocal source
        source = replace_once(source, anchor, anchor + "\n" + extra)

    def before(anchor, extra):
        nonlocal source
        source = replace_once(source, anchor, extra + "\n" + anchor)

    if name == "Promise.cpp":
        # Existing OptionalHostDefinedData requires an incumbent global. Use
        # dedicated non-GC slots instead, leaving the queue and realm intact.
        after("    OptionalHostDefinedData,", "    TraceId,\n    TraceSpan,")
        before("  JSObject* allocationStack() const {", """\
  void captureKeypath() {
    auto link = ruyijs::keypath::Current();
    initFixedSlot(TraceId, Int32Value(int32_t(link.trace)));
    initFixedSlot(TraceSpan, Int32Value(int32_t(link.span)));
  }

  void enqueueKeypath(JSObject* handler) {
    auto link = ruyijs::keypath::EnqueuePromise(keypathLink(), handler);
    setFixedSlot(TraceId, Int32Value(int32_t(link.trace)));
    setFixedSlot(TraceSpan, Int32Value(int32_t(link.span)));
  }

  ruyijs::keypath::Link keypathLink() const {
    return {uint32_t(getFixedSlot(TraceId).toInt32()),
            uint32_t(getFixedSlot(TraceSpan).toInt32())};
  }
""")
        after("  job->initAllocationStack(stack);", "  job->captureKeypath();")
        before("  return reaction;\n}\n\nstatic bool IsPromiseSpecies", "  reaction->captureKeypath();")
        before("static bool EnqueueJob(JSContext* cx, MicroTaskQueueElement::Kind kind,\n"
               "                       JSObject* job) {", """\
static JSObject* KeypathHandler(JSObject* task) {
  if (!task->is<PromiseReactionRecord>()) return nullptr;
  auto selected = task->as<PromiseReactionRecord>().handler();
  return selected.isObject() ? &selected.toObject() : nullptr;
}
""")
        after("static bool EnqueueJob(JSContext* cx, MicroTaskQueueElement::Kind kind,\n"
              "                       JSObject* job) {", """\
  JSObject* keypathJob = UncheckedUnwrap(job);
  if (keypathJob->is<MicroTaskEntry>()) {
    keypathJob->as<MicroTaskEntry>().enqueueKeypath(KeypathHandler(keypathJob));
  }""")
        before("  switch (MicroTaskQueueElement::Kind(task_.kind())) {\n"
               "    case MicroTaskQueueElement::Kind::PromiseReaction:\n"
               "      MOZ_ASSERT(unwrappedTask->is<PromiseReactionRecord>());", """\
  ruyijs::keypath::Scope keypathJob(
      unwrappedTask->as<MicroTaskEntry>().keypathLink(),
      ruyijs::execution_scheduling::PromiseJobKind(KeypathHandler(unwrappedTask)));""")
    elif name == "Eval.cpp":
        before("    return ejr == EvalJSONResult::Success;",
               "    if (ejr == EvalJSONResult::Success) ruyijs::keypath::EvalLiteral();")
        # Never apply the selected script's IC / Ion policy to a cached eval
        # that a shared, unselected function may reuse for other callers.
        source = replace_once(source, "    esg.lookupInEvalCache(linearStr, callerScript, pc);", """\
    if (ruyijs::keypath::Selected(callerScript->scriptSource()->id()) ||
        !ruyijs::keypath::Current()) {
      esg.lookupInEvalCache(linearStr, callerScript, pc);
    }""")
        before("  return ExecuteKernel(cx, esg.script(), env, NullFramePtr() /* evalInFrame */,", """\
  ruyijs::keypath::Scope keypathEval(ruyijs::keypath::Derive(
      esg.script()->scriptSource()->id(), "eval"));""")
    elif name == "JSFunction.cpp":
        after("  RootedScript funScript(cx, JS_GetFunctionScript(cx, fun));", """\
  if (funScript) {
    ruyijs::keypath::Derive(funScript->scriptSource()->id(), "Function");
  }""")
    elif name == "Ion.cpp":
        after("bool CanIonCompileScript(JSContext* cx, JSScript* script) {", """\
  if (script->canIonCompile() &&
      ruyijs::keypath::DisableIon(script->scriptSource()->id())) {
    script->disableIon();
    ruyijs::keypath::NoteIonDisabled(script->scriptSource()->id());
    return false;
  }""")
    elif name == "TrialInlining.cpp":
        after("bool TrialInliner::canInline(JSContext* cx, JSScript* script,\n"
              "                             HandleScript caller, BytecodeLocation loc) {", """\
  if (ruyijs::keypath::DisableIon(script->scriptSource()->id())) {
    return false;
  }""")
    elif name == "CacheIR.cpp":
        for op in ("DateNow", "DateConstructor", "MathRandom"):
            # new Date(value) doesn't read the clock and can stay inlined.
            condition = "argsLength() == 0 && " if op == "DateConstructor" else ""
            after(f"AttachDecision InlinableNativeIRGenerator::tryAttach{op}() {{", """\
  if (""" + condition + """ruyijs::keypath::Selected(script()->scriptSource()->id())) {
    return AttachDecision::NoAction;
  }""")
    elif name == "Date.cpp":
        after("static bool date_now(JSContext* cx, unsigned argc, Value* vp) {",
              '  ruyijs::keypath::Boundary("time", "Date.now");')
        before("    return ToDateString(cx, args, NowAsMillis(cx));",
               '    ruyijs::keypath::Boundary("time", "Date");')
        before("    return DateNoArguments(cx, args);",
               '    ruyijs::keypath::Boundary("time", "new Date");')
    elif name == "JSON.cpp":
        after("bool json_parse(JSContext* cx, unsigned argc, Value* vp) {",
              '  ruyijs::keypath::Boundary("serialize", "JSON.parse");')
        after("bool json_stringify(JSContext* cx, unsigned argc, Value* vp) {",
              '  ruyijs::keypath::StringBoundary keypathText("serialize", "JSON.stringify");')
        before("    args.rval().setString(str);\n  } else {\n    args.rval().setUndefined();",
               "    keypathText.Capture(str);")
    else:
        hooks = {
            "String.cpp": [("str_decodeURI", "decode", "decodeURI"),
                           ("str_decodeURI_Component", "decode", "decodeURIComponent")],
            "Math.cpp": [("math_random", "random", "Math.random")],
        }
        for fn, kind, label in hooks[name]:
            after(f"bool {fn}(JSContext* cx, unsigned argc, Value* vp) {{",
                  f'  ruyijs::keypath::Boundary("{kind}", "{label}");')
        if name == "String.cpp":
            for fn, label, reserved in (("str_encodeURI", "encodeURI", "js_isUriReservedPlusPound"),
                                        ("str_encodeURI_Component", "encodeURIComponent", "nullptr")):
                after(f"bool {fn}(JSContext* cx, unsigned argc, Value* vp) {{",
                      f'  ruyijs::keypath::StringBoundary keypathText("encode", "{label}");')
                before(f"  return Encode(cx, str, {reserved}, args.rval());",
                       "  keypathText.Capture(str);")
    return source


def callbacks_unit(root, directory):
    directory.mkdir(exist_ok=True, parents=True)
    # Keep the stock task diagnostics' __FILE__ and __LINE__ unchanged.
    path = root / "src/execution_scheduling/callbacks.cpp"
    source = replace_once(path.read_text(), "void State::CheckpointJobs() {", """\
const char* TraceTaskKind(Kind kind) { return KindName(kind); }
void State::CheckpointJobs() {
  keypath::Scope checkpointScope({});""")
    source = replace_once(source, "    if (trace.enabled()) TraceHandler(", """\
    keypath::Scope callbackScope(callback->parent, KindName(callback->kind));
    if (trace.enabled()) TraceHandler(""")
    source = replace_once(source, """\
  return source.init(cx, characters.twoByteChars(), characters.length(), JS::SourceOwnership::Borrowed) &&
         JS::Evaluate(cx, options, source, result);""", """\
  if (!source.init(cx, characters.twoByteChars(), characters.length(), JS::SourceOwnership::Borrowed))
    return false;
  JS::RootedScript compiled(cx, JS::Compile(cx, options, source));
  keypath::Scope timerScope(keypath::Script(compiled, "ruyijs:timer", keypath::Current()));
  return compiled && JS_ExecuteScript(cx, compiled, result);""")
    write_if_changed(directory / "callbacks.cpp", source)


def engine_units(donor, directory, *, extra=None, transform=instrument, preamble=""):
    wanted = {"builtin": {"Date.cpp", "Math.cpp", "JSON.cpp", "Promise.cpp", "Eval.cpp", "String.cpp"},
              "jit": {"CacheIR.cpp", "Ion.cpp", "TrialInlining.cpp"},
              "vm": {"JSFunction.cpp"}}
    for group, names in (extra or {}).items():
        wanted.setdefault(group, set()).update(names)
    pattern = re.compile(r'^#include "([^"]+\.cpp)"', re.M)
    result = []
    directory.mkdir(exist_ok=True, parents=True)
    for group, names in wanted.items():
        obj = donor.obj / "js/src" / group
        flags = []
        for line in (obj / "backend.mk").read_text().splitlines():
            if line.startswith("COMPUTED_CXXFLAGS +="):
                flags.extend(shlex.split(line.split("+=", 1)[1]))
        if not flags or any("$(" in flag for flag in flags):
            raise ValueError(f"unexpected donor compile flags for {group}")
        for unified in sorted(obj.glob("Unified*.cpp")):
            text = unified.read_text()
            includes = [(obj / name).resolve() for name in pattern.findall(text)]
            if not any(path.name in names for path in includes):
                continue
            generated = {}
            for path in includes:
                if path.name not in names:
                    continue
                names.remove(path.name)
                patched = directory / path.name
                write_if_changed(patched, transform(path.name, path.read_text()))
                generated[path] = patched

            def include(match):
                path = (obj / match[1]).resolve()
                return f'#include "{generated.get(path, path)}"'

            merged = pattern.sub(include, text)
            unit = directory / unified.name
            # The donor builds with hidden visibility. Its exported forward
            # declarations must precede the standalone recorder header.
            write_if_changed(unit, '#include "js/TypeDecls.h"\n#include "runtime/keypath.h"\n' + preamble + merged)
            result.append((unit, flags))
        for name in sorted(names.copy()):
            if f"CPPSRCS += $(srcdir)/{name}\n" not in (obj / "backend.mk").read_text():
                continue
            names.remove(name)
            path = donor.src / "js/src" / group / name
            unit = directory / name
            write_if_changed(unit, preamble + transform(name, path.read_text()))
            result.append((unit, flags))
        if names:
            raise ValueError(f"missing donor sources in {group}: {sorted(names)}")
    return result
