#pragma once

#include "graph.h"

namespace ruyijs::bytecode::offline {

inline void Graph::enter(const Event& e, Flow& flow) {
  auto& child = flow.frames.emplace_back();
  if (!(e.record.flags & 4) || !e.frame->caller || flow.frames.size() < 2) return;
  auto& caller = flow.frames[flow.frames.size() - 2];
  if (!caller.last || !caller.called.empty() || !caller.natives.empty()) return;
  auto& node = nodes_[caller.last];
  if (node.unknown != Unknown::None && caller.partialCall.empty()) return;
  auto& s = *e.stream;
  const auto& code = s.script(node.script).code;
  auto& op = s.dict[code[node.pc]].name;
  if (!oneOf(op, {"Call", "CallContent", "CallIgnoresRv", "CallIter", "CallContentIter",
                  "New", "NewContent", "SuperCall"})) return;
  auto inputs = caller.partialCall.empty() ? deps(node) : Edges(caller.partialCall);
  auto argc = load<uint32_t>(e.record.bytes.data() + 20);
  if (inputs.size() < 2 || inputs.size() - 2 < argc) return;
  child.receiver = inputs[1];
  child.direct = true;
  child.args.assign(inputs.begin() + 2, inputs.begin() + 2 + argc);
}

inline void Graph::leave(const Event& e, Flow& flow) {
  auto& f = flow.frames.back();
  if (e.record.flags && f.last) {
    finishCalls(f);
    auto& info = *e.frame;
    auto& op = e.stream->dict[info.entry->code[info.pc]].name;
    result(f.last, e.inputs, op);
    returns_.push_back(f.last);
    if (info.caller && flow.frames.size() > 1) {
      auto& caller = flow.frames[flow.frames.size() - 2];
      if (caller.last) {
        // Direct callees already connect their used arguments to producers.
        if (f.direct && caller.called.empty() && oneOf(op, {"Return", "RetRval"}))
          nodes_[caller.last].count = 0;
        caller.observeReturn(f.last);
      }
    }
  }
  flow.frames.pop_back();
}

inline void Graph::commit(const Event& e, Flow& flow, Activation& f) {
  if (!f.last) return;  // The producing op preceded the window.
  finishCalls(f);
  auto& info = *e.frame;
  auto& op = e.stream->dict[info.entry->code[info.pc]].name;
  auto& mutation = f.mutation;
  if (e.record.flags) {
    nodes_[f.last].unknown = Unknown::Exception;
    nodes_[f.last].constant = false;
  } else {
    result(f.last, e.inputs, op);
    if (oneOf(op, {"Arguments", "Rest"})) {
      auto id = identity(e.inputs);
      auto formals = info.entry->formals;
      if (id && (op != "Rest" || formals)) {
        auto& fields = flow.properties[id];
        fields = {};
        size_t off = op == "Rest" ? formals - 1 : 0;
        for (size_t i = off; i < f.args.size(); ++i)
          if (f.args[i]) fields.put(numericKey(i - off), f.args[i]);
        if (op == "Arguments" && (info.entry->flags & 2)) f.mapped = &fields;
      }
    }
    auto& field = mutation.field;
    switch (mutation.kind) {
      case Mutation::Global: flow.globals[field.key] = f.last; break;
      case Mutation::Binding: flow.bindings[{field.object, mutation.slot}] = f.last; break;
      case Mutation::Write: flow.properties[field.object].put(field.key, f.last); break;
      case Mutation::Delete:
        if (e.inputs.size() == 1 && tagged(e.inputs, Tag::True))
          flow.properties[field.object].erase(field.key);
        break;
      case Mutation::None: break;
    }
  }
  mutation.kind = Mutation::None;
}

inline void Graph::op(const Event& e, Flow& flow, Activation& f) {
  finishCalls(f);
  auto& stack = f.stack;
  require(e.depth <= (1u << 20), "excessive operand stack depth");
  stack.resize(e.depth, 0);
  auto& inputs = scratch_;
  inputs.assign(stack.end() - e.uses, stack.end());
  stack.resize(e.depth - e.uses);
  auto& op = e.opcode->name;
  auto& script = *e.frame->entry;
  auto pc = e.frame->pc;
  uint32_t num = 0;
  std::memcpy(&num, script.code.data() + pc + 1, std::min(4, e.opcode->length - 1));
  auto atom = script.atom(pc);
  auto unknown = Unknown::None;
  const auto missing = trace_.window ? Unknown::WindowInput : Unknown::Stack;
  if ((e.record.flags & 1) || std::find(inputs.begin(), inputs.end(), 0) != inputs.end())
    unknown = missing;
  constexpr uint64_t argBit = 1ULL << 32;
  auto& mutation = f.mutation;
  mutation.kind = Mutation::None;
  if (oneOf(op, {"GetLocal", "GetArg", "GetFrameArg", "RetRval", "GetRval"})) {
    Ref producer = 0;
    if (op == "RetRval" || op == "GetRval") {
      producer = f.result;
    } else {
      bool arg = op != "GetLocal";
      if (op == "GetArg" && f.mapped) producer = f.mapped->get(numericKey(num));
      if (!producer) {
        auto slot = f.slots.find(num | (arg ? argBit : 0));
        if (slot != f.slots.end()) producer = slot->second;
        else if (arg && num < f.args.size()) producer = f.args[num];
      }
    }
    if (producer) inputs.assign(1, producer);
    else unknown = trace_.window ? Unknown::WindowInput : Unknown::Frame;
  } else if (op == "Arguments" || op == "Rest") {
    if (!(trace_.header.options & ObjectIds)) {
      inputs = f.args;
      unknown = Unknown::Container;
    } else if (!f.direct) unknown = Unknown::Indirect;
  } else if (oneOf(op, {"SpreadCall", "SpreadEval", "StrictSpreadEval", "SpreadNew",
                        "SpreadSuperCall"})) {
    if (e.uses > 2) {
      Cursor cur(e.inputs);
      value(cur);
      value(cur);
      Observations writes;
      flow.observe(writes, value(cur));
      inputs.insert(inputs.end(), writes.writes.begin(), writes.writes.end());
    }
    unknown = Unknown::Spread;
  } else if (op == "FunctionThis") {
    if (f.receiver) inputs.assign(1, f.receiver);
    else unknown = Unknown::Receiver;
  } else if (op == "GetActualArg") {
    auto arg = tagged(e.inputs, Tag::Int32) ? load<uint32_t>(e.inputs.data() + 1) : UINT32_MAX;
    if (arg < f.args.size() && f.args[arg]) inputs.push_back(f.args[arg]);
    else unknown = Unknown::Argument;
  } else if (op == "GetGName" || op == "GetName") {
    if (completeString(atom)) {
      auto it = flow.globals.find(stringKey(atom));
      if (it != flow.globals.end()) inputs.assign(1, it->second);
    }
    unknown = Unknown::Name;
  } else if (op == "DupAt") {
    if (num < stack.size() && stack[stack.size() - 1 - num])
      inputs.assign(1, stack[stack.size() - 1 - num]);
    else {
      inputs.clear();
      unknown = missing;
    }
  } else if (op == "GetAliasedVar") {
    auto it = flow.bindings.find({e.environment, e.environment ? e.slot : 0});
    if (it != flow.bindings.end()) inputs.assign(1, it->second);
    else unknown = Unknown::Environment;
  } else if (op == "GetProp" || op == "GetElem") {
    auto key = property(e, num, atom);
    auto it = flow.properties.find(key.object);
    auto producer = it == flow.properties.end() ? 0 : it->second.get(key.key);
    if (producer) inputs.push_back(producer);
    unknown = producer ? Unknown::Observed : Unknown::Heap;
  } else if (oneOf(op, {"GetPropSuper", "GetElemSuper", "GetAliasedDebugVar", "GetImport",
                        "GetBoundName"})) {
    unknown = Unknown::Other;
  } else if ((op == "Pick" || op == "Unpick") && num < stack.size()) {
    auto first = stack.end() - 1 - num;
    std::rotate(first, op == "Pick" ? first + 1 : stack.end() - 1, stack.end());
  }

  // Graph edges omit missing producers. Keep positional holes until direct
  // entry so a window starting inside the actuals cannot shift arguments.
  f.partialCall.clear();
  if (unknown == Unknown::WindowInput && !(e.record.flags & 1) && e.opcode->uses < 0 &&
      e.opcode->extra >= 2)
    f.partialCall = inputs;
  f.last = add(e, inputs, unknown);
  if (op == "SetRval") {
    result(f.last, e.inputs, op);
    f.result = f.last;
  } else if (oneOf(op, {"SetLocal", "InitLexical", "SetArg"})) {
    f.slots[num | (op == "SetArg" ? argBit : 0)] = f.last;
    if (op == "SetArg" && f.mapped) {
      auto key = numericKey(num);
      if (f.mapped->get(key)) f.mapped->put(key, f.last);
    }
  } else if (completeString(atom) && oneOf(op, {"SetGName", "StrictSetGName", "SetName",
                                                "StrictSetName", "InitGLexical"})) {
    mutation = {Mutation::Global, {0, stringKey(atom)}, 0};
  } else if (e.environment && op != "GetAliasedVar") {
    mutation = {Mutation::Binding, {e.environment, {}}, e.slot};
  } else if (oneOf(op, {"InitProp", "InitHiddenProp", "InitLockedProp", "SetProp",
                        "StrictSetProp", "InitElem", "InitHiddenElem", "InitLockedElem",
                        "InitElemArray", "InitElemInc", "SetElem", "StrictSetElem",
                        "DelProp", "StrictDelProp", "DelElem", "StrictDelElem"})) {
    auto field = property(e, num, atom);
    if (field.object) {
      mutation = {op.find("Del") == string::npos ? Mutation::Write : Mutation::Delete,
                  std::move(field), 0};
      if (op.starts_with("Init") && !inputs.empty()) {
        // Initializers keep the receiver, not the latest property writer.
        stack.push_back(inputs[0]);
        if (op == "InitElemInc") stack.push_back(f.last);
        return;
      }
    }
  }
  if (op == "Swap") stack.insert(stack.end(), inputs.rbegin(), inputs.rend());
  else if (op == "Dup" || op == "Dup2") {
    stack.insert(stack.end(), inputs.begin(), inputs.end());
    stack.insert(stack.end(), inputs.begin(), inputs.end());
  } else stack.insert(stack.end(), e.opcode->defs, f.last);
}

inline void Graph::record(const Event& e) {
  auto kind = e.record.kind;
  if (!e.scoped() && kind != Kind::Arguments) return;
  auto& flow = flows_[e.stream->id];
  if (kind == Kind::Enter) return enter(e, flow);
  require(!flow.frames.empty(), "missing graph frame");
  auto& f = flow.frames.back();
  switch (kind) {
    case Kind::Op: return op(e, flow, f);
    case Kind::Result: return commit(e, flow, f);
    case Kind::Leave: return leave(e, flow);
    case Kind::Native: {
      auto& call = f.natives.emplace_back();
      // Copy before adding: the graph's edge vector can move on growth.
      scratch_.clear();
      if (f.last) {
        auto inputs = deps(nodes_[f.last]);
        scratch_.assign(inputs.begin(), inputs.end());
      }
      call.node = add(e, scratch_, Unknown::Native, true);
      Cursor cur(e.inputs);
      call.name = copyBytes(value(cur));
      if (!e.record.flags) flow.observe(call.inputs, value(cur));
      break;
    }
    case Kind::Arguments: {
      auto id = e.record.body().get<uint32_t>();
      if (!id || f.natives.empty() || e.stream->natives.empty() ||
          id != e.stream->natives.back().id) break;
      Cursor cur(e.inputs);
      while (cur.left()) flow.observe(f.natives.back().inputs, value(cur));
      break;
    }
    case Kind::NativeEnd: {
      require(!f.natives.empty(), "missing graph native");
      auto& call = f.natives.back();
      auto ref = call.node;
      if (ref) {
        extend(ref, call.inputs.writes);
        extend(ref, call.calls);
        auto& node = nodes_[ref];
        if (!e.record.flags) node.unknown = Unknown::NativeException;
        save(node, e.record.flags ? e.inputs : Bytes{}, call.name);
      }
      f.natives.pop_back();
      if (f.last && ref) f.observeReturn(ref);
      break;
    }
    default: break;
  }
}

inline void Graph::end(Trace& t) {
  require(t.status == "complete", "slicing requires a complete recording");
  require(t.header.options & Force, "slicing requires INTERPRET=1 to exclude unobserved JIT segments");
  if (t.window) {
    for (auto& [sid, flow] : flows_) {
      auto& frames = t.streams.at(sid).frames;
      for (size_t i = 0; i < flow.frames.size(); ++i) {
        auto& f = flow.frames[i];
        finishCalls(f);
        if (f.last && frames.at(i).pending > 0)
          nodes_[f.last].unknown = Unknown::WindowResult;
        for (auto& call : f.natives) {
          if (!call.node) continue;
          auto& n = nodes_[call.node];
          n.unknown = Unknown::WindowResult;
          extend(call.node, call.inputs.writes);
          extend(call.node, call.calls);
          save(n, {}, call.name);
        }
      }
    }
  }
  flows_.clear();
}

}  // namespace ruyijs::bytecode::offline
