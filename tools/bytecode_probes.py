"""Firefox 160 instrumentation for the isolated js-bytecode build."""

from generate import replace_once
from keypath import engine_units, instrument


def interpreter(source):
    def replace(anchor, code):
        nonlocal source
        source = replace_once(source, anchor, code)

    def after(anchor, code):
        replace(anchor, anchor + "\n" + code)

    def before(anchor, code):
        replace(anchor, code + "\n" + anchor)

    native = "  bool ok = native(cx, args.length(), args.base());"
    replace(native, """\
  uint32_t nativeId = ruyijs::bytecode::NativeEnter(args);
  bool ok = native(cx, args.length(), args.base());
  if (nativeId) ruyijs::bytecode::NativeLeave(nativeId, args, ok);""")

    # Calls and generator resumes can push a frame in the same activation.
    after("  InterpreterActivation activation(state, cx, entryFrame);", "  bool recording;")
    # A top-level generator/async resume restores its frame (and sets
    # isResumingGenerator) only after the activation was constructed.
    before("    if (!probes::EnterScript(cx, script, script->function(), entryFrame)) {",
           "    recording = ruyijs::bytecode::Enter(entryFrame);")
    before("    if (!entryFrame->prologue(cx)) {",
           "    recording = ruyijs::bytecode::Enter(entryFrame);")
    before("      if (!REGS.fp()->prologue(cx)) {",
           "      recording = ruyijs::bytecode::Enter(REGS.fp(), true);")
    after("        SET_SCRIPT(generatorScript);",
          "        recording = ruyijs::bytecode::Enter(REGS.fp());")
    before("        activation.popInlineFrame(REGS.fp());",
           "        recording = ruyijs::bytecode::Leave(REGS.fp(), interpReturnOK);")
    after("leave_on_safe_point:", "  ruyijs::bytecode::Leave(REGS.fp(), interpReturnOK);")
    before("  switch (HandleError(cx, REGS)) {",
           "  if (recording) ruyijs::bytecode::Error();")

    # Dispatch after the interrupt pseudo-op, exactly once per real op.
    before("    DISPATCH_TO(*REGS.pc | activation.opMask()); \\",
           "    if (recording && !activation.opMask()) ruyijs::bytecode::Dispatch(REGS); \\")
    before("      DISPATCH_TO(op);", "      if (recording) ruyijs::bytecode::Dispatch(REGS);")
    # Do not fuse a comparison and conditional jump in recorded code.
    replace("    if (diff_ <= 1) {", "    if (!recording && diff_ <= 1) {")
    replace("      if (jit::IsBaselineInterpreterEnabled()) {",
            "      if (jit::IsBaselineInterpreterEnabled() && !ruyijs::bytecode::Interpret(script)) {")
    before("            GeckoProfilerBaselineOSRMarker osr(cx, wasProfiler);",
           "            ruyijs::bytecode::JitEntry(script, true);")
    return source


def promise(source):
    source = replace_once(source, "    TraceSpan,", "    TraceSpan,\n    TraceSource,")
    for method in ("initFixedSlot", "setFixedSlot"):
        anchor = f"    {method}(TraceSpan, Int32Value(int32_t(link.span)));"
        source = replace_once(source, anchor,
                              anchor + f"\n    {method}(TraceSource, Int32Value(int32_t(link.source)));")
    return replace_once(source, "uint32_t(getFixedSlot(TraceSpan).toInt32())};",
                        "uint32_t(getFixedSlot(TraceSpan).toInt32()),\n"
                        "            uint32_t(getFixedSlot(TraceSource).toInt32())};")


def patch_unit(name, source):
    def after(anchor, code):
        nonlocal source
        source = replace_once(source, anchor, anchor + "\n" + code)

    if name == "Interpreter.cpp":
        return interpreter(source)
    if name == "Jit.cpp":
        after("EnterJitStatus js::jit::MaybeEnterJit(JSContext* cx, RunState& state) {", """\
  if (ruyijs::bytecode::Interpret(state.script())) return EnterJitStatus::NotEntered;""")
        after("    JitActivation activation(cx);", """\
    ruyijs::bytecode::JitEntry(state.script(), false);
    // JIT code does not push a C++ interpreter frame. Mask the caller's
    // selection across an unselected JIT callee when CHAIN is disabled.
    ruyijs::bytecode::JitScope bytecodeScope(state.script());""")
    elif name == "BaselineJIT.cpp":
        after("bool jit::CanBaselineInterpretScript(JSScript* script) {", """\
  if (ruyijs::bytecode::Selected(script->scriptSource()->id())) return false;""")
    elif name == "Stencil.cpp":
        # Eager hints can set jitCodeRaw before the embedding sees the script.
        after("    script = fn->nonLazyScript();\n\n"
              "    // Only eagerly baseline compile functions with hints unless aggressive\n"
              "    // strategy is set.", "    if (ruyijs::bytecode::SkipEager(script)) continue;")
    else:
        source = instrument(name, source)
        if name == "Promise.cpp":
            return promise(source)
        if name == "Eval.cpp":
            after("        cx, frontend::CompileEvalScript(cx, options, srcBuf, enclosing, env));",
                  "    if (!script) ruyijs::bytecode::FailedDynamic(linearStr, true);")
            after("    if (ejr == EvalJSONResult::Success) ruyijs::keypath::EvalLiteral();",
                  "    if (ejr == EvalJSONResult::Success) ruyijs::bytecode::Literal(linearStr);")
            source = replace_once(source, """\
    if (ruyijs::keypath::Selected(callerScript->scriptSource()->id()) ||
        !ruyijs::keypath::Current()) {""", """\
    if (!ruyijs::bytecode::Current() &&
        (ruyijs::keypath::Selected(callerScript->scriptSource()->id()) ||
         !ruyijs::keypath::Current().trace)) {""")
            source = replace_once(source, """\
  ruyijs::keypath::Scope keypathEval(ruyijs::keypath::Derive(
      esg.script()->scriptSource()->id(), "eval"));""", """\
  auto parent = ruyijs::keypath::Derive(esg.script()->scriptSource()->id(), "eval");
  parent.source = ruyijs::bytecode::Derived(esg.script(), "eval");
  ruyijs::keypath::Scope keypathEval(parent);""")
        if name == "JSFunction.cpp":
            after("      protoKey = JSProto_Function;\n    }\n  }",
                  "  if (!fun) ruyijs::bytecode::FailedDynamic(functionText, false);")
            after('    ruyijs::keypath::Derive(funScript->scriptSource()->id(), "Function");',
                  '    ruyijs::bytecode::Derived(funScript, "Function");')
        if name == "Ion.cpp":
            after("bool CanIonCompileScript(JSContext* cx, JSScript* script) {",
                  "  if (ruyijs::bytecode::Selected(script->scriptSource()->id())) return false;")
        if name == "TrialInlining.cpp":
            after("bool TrialInliner::canInline(JSContext* cx, JSScript* script,\n"
                  "                             HandleScript caller, BytecodeLocation loc) {",
                  "  if (ruyijs::bytecode::Selected(script->scriptSource()->id())) return false;")
        if name == "Math.cpp":
            after("double js::math_random_impl(JSContext* cx) {",
                  "  double value;\n  if (ruyijs::bytecode::Random(value)) return value;")
    return source


def bytecode_units(donor, directory):
    extra = {"vm": {"Interpreter.cpp"}, "jit": {"Jit.cpp", "BaselineJIT.cpp"},
             "frontend": {"Stencil.cpp"}}
    return engine_units(donor, directory, extra=extra, transform=patch_unit,
                        preamble='#include "bytecode/recorder.h"\n')
