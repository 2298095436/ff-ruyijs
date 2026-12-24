#pragma once

#include "graph.h"

namespace ruyijs::bytecode::offline {

inline bool callOp(string_view op) {
  return oneOf(op, {"Call", "CallContent", "CallIgnoresRv", "CallIter", "CallContentIter",
                    "New", "NewContent", "SuperCall"});
}

// Use only a matching invocation of the target. A getter invoked while
// collecting apply's actuals, or a callback under a different native, must
// never acquire the wrapper's argument slots.
inline bool forward(Flow& flow, Boundary& outer, uint32_t argc, Bytes receiver,
                    Ref& thisArg, Refs& args) {
  if (!outer.node || !outer.positional || outer.constructing || outer.invoked ||
      !outer.calls.empty() || className(outer.receiver) != "Function" ||
      !(outer.is("call") || outer.is("apply"))) return false;
  outer.invoked = true;
  auto actual = outer.argument(0);
  if (outer.argc ? !std::equal(actual.begin(), actual.end(), receiver.begin(), receiver.end())
                 : !tagged(receiver, Tag::Undefined)) return false;
  if (outer.is("call")) {
    if (argc != (outer.argc ? outer.argc - 1 : 0)) return false;
    if (argc) args.assign(outer.args.begin() + 1, outer.args.end());
  } else if (argc) {
    auto array = outer.argument(1);
    if (!oneOf(className(array), {"Array", "Arguments"}) || argc > (1u << 20)) return false;
    auto it = flow.properties.find(identity(array));
    if (it == flow.properties.end()) return false;
    args.resize(argc);
    for (uint32_t i = 0; i < argc; ++i) args[i] = it->second.get(numericKey(i));
  }
  if (!outer.args.empty()) thisArg = outer.args.front();
  return true;
}

inline void Graph::native(const Event& e, Flow& flow, Activation& f) {
  Boundary call;
  Cursor cur(e.inputs);
  call.name = copyBytes(value(cur));
  call.receiver = copyBytes(value(cur));
  call.constructing = e.record.flags;
  call.argc = load<uint32_t>(e.record.bytes.data() + 12);
  if (!call.constructing) flow.observe(call.inputs, call.receiver);
  scratch_.clear();
  if (!f.natives.empty() && !call.constructing &&
      forward(flow, f.natives.back(), call.argc, call.receiver, call.thisArg, call.args)) {
    call.positional = true;
    f.natives.back().forwarded = true;
    scratch_.push_back(call.thisArg);
    scratch_.insert(scratch_.end(), call.args.begin(), call.args.end());
  } else if (f.last) {
    auto& n = nodes_[f.last];
    auto inputs = f.partialCall.empty() ? deps(n) : Edges(f.partialCall);
    scratch_.assign(inputs.begin(), inputs.end());
    auto& op = e.stream->dict[e.frame->entry->code[n.pc]];
    if (f.natives.empty() && f.called.empty() && callOp(op.name) &&
        inputs.size() == size_t(call.argc) + op.extra) {
      call.positional = true;
      call.thisArg = inputs[1];
      call.args.assign(inputs.begin() + 2, inputs.begin() + 2 + call.argc);
    }
  }
  call.node = add(e, scratch_, Unknown::Native, true);
  f.natives.push_back(std::move(call));
}

inline void Graph::nativeEnd(const Event& e, Flow& flow, Activation& f) {
  require(!f.natives.empty(), "missing graph native");
  auto& call = f.natives.back();
  auto ref = call.node;
  if (ref) {
    auto& node = nodes_[ref];
    if (e.record.flags && call.forwarded && call.calls.size() == 1) {
      node.count = 0;
      node.unknown = Unknown::None;
      if (f.natives.size() == 1 && f.last) nodes_[f.last].count = 0;
    } else {
      extend(ref, call.inputs.writes);
      if (!e.record.flags) node.unknown = Unknown::NativeException;
    }
    extend(ref, call.calls);
    save(node, e.record.flags ? e.inputs : Bytes{}, call.name);
  }
  f.natives.pop_back();
  if (f.last && ref) f.observeReturn(ref);
}

}  // namespace ruyijs::bytecode::offline
