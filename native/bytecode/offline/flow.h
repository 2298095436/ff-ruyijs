#pragma once

#include "native.h"

namespace ruyijs::bytecode::offline {

inline void Graph::enter(const Event& e, Flow& flow) {
  auto& child = flow.frames.emplace_back();
  if (!(e.record.flags & 1) || (e.record.flags & 2)) return;
  auto argc = child.argc = load<uint32_t>(e.record.bytes.data() + 20);
  if (!e.frame->caller && argc == 1) {
    auto it = trace_.tasks.find(e.frame->parent);
    if (it != trace_.tasks.end() && it->second.resume && it->second.name == "promise") {
      auto writer = flow.scheduled.find(it->second.parent);
      if (writer != flow.scheduled.end()) {
        child.asyncWriter = writer->second;
        flow.scheduled.erase(writer);
      }
    }
  }
  if (!e.frame->caller || flow.frames.size() < 2) return;
  auto& caller = flow.frames[flow.frames.size() - 2];
  if (!caller.natives.empty()) {
    auto& call = caller.natives.back();
    child.gap = Unknown::NativeGap;
    auto receiver = e.record.bytes.subspan(24);
    if (applyGetter(flow, call, argc, receiver)) {
      child.applyGetter = true;
      child.receiver = call.args[1];
    } else if (forward(flow, call, argc, receiver, child.receiver, child.args, child.expanded))
      child.forwarded = child.direct = true;
    applyCut(child, *e.stream, e.frame->id);
    return;
  }
  if (!caller.called.empty()) return;
  if (caller.spreadArray && (trace_.header.options & Natives) &&
      flow.spreadArgs(caller, argc, child.receiver, child.args, child.expanded)) {
    child.spread = child.direct = true;
    return;
  }
  if (!(e.record.flags & 4)) {
    applyCut(child, *e.stream, e.frame->id);
    return;
  }
  if (!caller.last) {
    if (caller.checkpoint) child.gap = Unknown::WindowInput;
    return;
  }
  auto& node = nodes_[caller.last];
  if (node.unknown != Unknown::None && caller.partialCall.empty()) return;
  auto& s = *e.stream;
  const auto& code = s.script(node.script).code;
  auto& op = s.dict[code[node.pc]].name;
  if (!callOp(op)) return;
  auto inputs = caller.partialCall.empty() ? deps(node) : Edges(caller.partialCall);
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
        if (f.applyGetter) {
          auto& reads = *caller.natives.back().reads;
          if (reads.next == 1) reads.count = arrayLength(e.inputs);
          else reads.slots.push_back(f.last);
        }
        // Direct callees already connect their used arguments to producers.
        if (f.direct && caller.called.empty() && oneOf(op, {"Return", "RetRval"})) {
          if (f.forwarded) caller.natives.back().forwarded = true;
          else {
            nodes_[caller.last].count = 0;
            // With a complete return, only slots actually read by the
            // callee can make the result depend on a preceding operand.
            if (f.spread || !caller.partialCall.empty()) nodes_[caller.last].unknown = Unknown::None;
          }
        }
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
    if (auto id = identity(e.inputs); id && oneOf(op, {"NewArray", "NewObject", "NewInit"})) {
      auto& fields = flow.properties[id];
      fields.own = true;
      if (op == "NewArray") fields.length = 0;
    }
    if (oneOf(op, {"Arguments", "Rest"})) {
      auto id = identity(e.inputs);
      auto formals = info.entry->formals;
      if (id && (op != "Rest" || formals)) {
        auto& fields = flow.properties[id];
        fields = {};
        // The container was created here. Even at a checkpoint the count
        // is known for nonempty calls, with gaps recorded per position.
        fields.own = f.direct || f.argc;
        size_t off = op == "Rest" ? formals - 1 : 0;
        bool mapped = op == "Arguments" && (info.entry->flags & 2);
        if (op == "Arguments") {
          fields.argumentsLength = true;
          fields.arrayLikeLength = f.argc;
        }
        if (op == "Rest") fields.length = f.argc > off ? f.argc - off : 0;
        size_t count = f.argc <= (1u << 20) ? f.argc : f.args.size();
        for (size_t i = off; i < count; ++i) {
          if (i >= f.args.size() || !available(f.args[i])) {
            auto slot = f.slots.find(argumentSlot | i);
            bool cut = (i < f.args.size() && f.args[i] == outside) ||
                       (slot != f.slots.end() && slot->second == outside);
            fields.missing(i - off, cut ? Unknown::WindowInput : f.gap);
            continue;
          }
          auto key = numericKey(i - off);
          auto range = f.expanded.at(i);
          auto child = f.forwarded || f.spread
                           ? (i < f.actualObjects.size() ? f.actualObjects[i] : 0)
                           : identity(valuesOf(nodes_[f.args[i]]));
          fields.put(key, f.args[i], child);
          if (range) fields.argument(key, range);
          if (mapped && i < formals) fields.mapped(key, true);
        }
        if (mapped) f.mapped = &fields;
      }
    }
    auto& field = mutation.field;
    switch (mutation.kind) {
      case Mutation::Global: flow.globals[field.key] = f.last; break;
      case Mutation::Binding: flow.bindings[{field.object, mutation.slot}] = f.last; break;
      case Mutation::EntryRead:
        flow.materialize(flow.properties.at(field.object), field.key, e.inputs);
        break;
      case Mutation::ViewRead: {
        // A typed element can never contain undefined. Keep the base
        // and index, discarding the speculative read of an absent byte.
        if (tagged(e.inputs, Tag::Undefined)) {
          auto& node = nodes_[f.last];
          auto& read = accesses_.at(f.last);
          observedStores_[f.last].push_back(read.store);
          accesses_.erase(f.last);
          reads_.erase(f.last);
          node.count = mutation.slot;
          node.unknown = mutation.inputGap;
          summaries_[f.last] = "TypedArray.outOfBounds";
        }
        break;
      }
      case Mutation::LengthRead: {
        auto& fields = flow.properties.at(field.object);
        auto& node = nodes_[f.last];
        if (fields.length != unknownLength && fields.length == natural(e.inputs)) {
          summaries_[f.last] = "Array.length";
          if (node.unknown == Unknown::Heap && fields.own) node.unknown = Unknown::None;
          auto source = fields.lengthSource;
          if (available(source)) extend(f.last, Edges(&source, 1));
          else if (source == outside) node.unknown = Unknown::WindowInput;
        }
        break;
      }
      case Mutation::Hole: {
        // A trailing elision extends the array without defining an own key.
        auto& fields = flow.properties[field.object];
        auto index = indexKey(field.key);
        fields.grow(index, mutation.keySource);
        break;
      }
      case Mutation::Getter: {
        auto& fields = flow.properties[field.object];
        if (field.truncatedLength) fields.own = false;
        else fields.getter(field.key);
        break;
      }
      case Mutation::Write: {
        if (field.truncatedLength) {
          auto& fields = flow.properties[field.object];
          fields.partial.push_back({field.key, field.truncatedLength, f.last, mutation.child,
                                    op != "InitHiddenProp" && op != "InitHiddenElem"});
          break;
        }
        if (auto v = flow.memory.find(field.object); mutation.indexedView && v) {
          auto i = indexKey(field.key);
          if (i != unknownLength) {
            if (i < v->length() && v->covers(i * v->width, v->width)) {
              flow.memory.stores[v->store].write(v->offset + i * v->width, v->width, f.last);
              access(f.last, v->bytes == unknownLength ? "possible_write" : "write",
                     field.object, *v, i * v->width, v->width);
            }
            break;
          }
        }
        auto& fields = flow.properties[field.object];
        if (!fields.writable(field.key) && !op.starts_with("Init")) break;
        bool hiddenLength = false;
        if (lengthKey(field.key)) {
          if (fields.length != unknownLength) {
            fields.truncate(mutation.length);
            fields.lengthSource = f.last;
          } else fields.arrayLikeLength = mutation.length;
          hiddenLength = fields.argumentsLength && !fields.get(field.key);
        } else if (fields.length != unknownLength)
          fields.grow(indexKey(field.key), mutation.keySource);
        fields.put(field.key, f.last, mutation.child, mutation.keySource);
        if (hiddenLength || op == "InitHiddenProp" || op == "InitHiddenElem")
          fields.enumerable(field.key, false);
        break;
      }
      case Mutation::Delete:
        if (!field.truncatedLength && e.inputs.size() == 1 && tagged(e.inputs, Tag::True)) {
          auto& fields = flow.properties[field.object];
          flow.detachArgument(fields, field.key);
          fields.erase(field.key);
        }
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
  stack.resize(e.depth, f.checkpoint && !f.last ? outside : 0);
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
  if (std::find(inputs.begin(), inputs.end(), outside) != inputs.end())
    unknown = Unknown::WindowInput;
  if ((e.record.flags & 1) || std::find(inputs.begin(), inputs.end(), 0) != inputs.end())
    unknown = Unknown::Stack;
  auto& mutation = f.mutation;
  mutation.kind = Mutation::None;
  f.spreadArray = 0;
  if (oneOf(op, {"GetLocal", "GetArg", "GetFrameArg", "RetRval", "GetRval"})) {
    Ref producer = 0;
    ArgumentRange expanded;
    if (op == "RetRval" || op == "GetRval") {
      producer = f.result;
    } else {
      bool arg = op != "GetLocal";
      if (op == "GetArg" && f.mapped) {
        auto key = numericKey(num);
        if (f.mapped->mapped(key)) {
          producer = f.mapped->get(key);
          if (auto range = f.mapped->argument(key)) expanded = *range;
        }
      }
      if (!producer) {
        auto slot = f.slots.find(num | (arg ? argumentSlot : 0));
        if (slot != f.slots.end()) producer = slot->second;
        else if (arg && num < f.args.size()) {
          producer = f.args[num];
          expanded = f.expanded.at(num);
        }
      }
    }
    if (expanded) {
      unknown = withGap(unknown, argumentBytes(Ref(nodes_.size()), *expanded.bytes,
                                               expanded.offset, 1, inputs));
    } else if (available(producer)) inputs.assign(1, producer);
    else if (producer == outside)
      unknown = Unknown::WindowInput;
    else if (op == "GetArg" || op == "GetFrameArg")
      unknown = num < f.argc ? f.gap : Unknown::Frame;
    else unknown = Unknown::Frame;
  } else if (op == "Arguments" || op == "Rest") {
    if (!(trace_.header.options & ObjectIds)) {
      inputs = f.args;
      unknown = Unknown::Container;
    } else if (!f.direct && !f.argc && f.gap != Unknown::WindowInput) unknown = f.gap;
  } else if (oneOf(op, {"SpreadCall", "SpreadEval", "StrictSpreadEval", "SpreadNew",
                        "SpreadSuperCall"})) {
    if (e.uses > 2) {
      Cursor cur(e.inputs);
      value(cur);
      value(cur);
      auto array = value(cur);
      if (op == "SpreadCall" && className(array) == "Array") {
        f.spreadArray = identity(array);
        f.spreadReceiver = inputs[1];
      }
      Observations writes;
      flow.observe(writes, array);
      inputs.insert(inputs.end(), writes.writes.begin(), writes.writes.end());
    }
    unknown = Unknown::Spread;
  } else if (op == "FunctionThis") {
    if (auto& range = f.expanded.receiver; range) {
      unknown = argumentBytes(Ref(nodes_.size()), *range.bytes, range.offset, 1, inputs);
    } else if (available(f.receiver)) inputs.assign(1, f.receiver);
    else unknown = f.receiver == outside ? Unknown::WindowInput : f.gap;
  } else if (op == "GetActualArg") {
    auto arg = tagged(e.inputs, Tag::Int32) ? load<uint32_t>(e.inputs.data() + 1) : UINT32_MAX;
    if (auto range = f.expanded.at(arg); arg < f.args.size() && range) {
      unknown = withGap(unknown, argumentBytes(Ref(nodes_.size()), *range.bytes,
                                               range.offset, 1, inputs));
    } else if (arg < f.args.size() && available(f.args[arg])) inputs.push_back(f.args[arg]);
    else if ((arg < f.args.size() && f.args[arg] == outside) ||
             (arg < f.argc && f.slots.contains(arg | argumentSlot) &&
              f.slots.at(arg | argumentSlot) == outside)) unknown = Unknown::WindowInput;
    else unknown = arg < f.argc ? f.gap : Unknown::Argument;
  } else if (op == "GetGName" || op == "GetName") {
    if (completeString(atom)) {
      auto it = flow.globals.find(stringKey(atom));
      if (it != flow.globals.end()) inputs.assign(1, it->second);
    }
    unknown = Unknown::Name;
  } else if (op == "DupAt") {
    if (num < stack.size() && available(stack[stack.size() - 1 - num]))
      inputs.assign(1, stack[stack.size() - 1 - num]);
    else {
      inputs.clear();
      unknown = num < stack.size() && stack[stack.size() - 1 - num] == outside
                    ? Unknown::WindowInput : Unknown::Stack;
    }
  } else if (op == "GetAliasedVar") {
    auto it = flow.bindings.find({e.environment, e.environment ? e.slot : 0});
    if (it != flow.bindings.end()) inputs.assign(1, it->second);
    else unknown = Unknown::Environment;
  } else if (op == "GetProp" || op == "GetElem") {
    auto key = property(e, num, atom);
    auto v = flow.memory.find(key.object);
    auto i = v && !key.truncatedLength ? indexKey(key.key) : unknownLength;
    if (v && i != unknownLength && elementWidth(className(e.inputs))) {
      auto start = i * v->width;
      auto ref = Ref(nodes_.size());
      if (!v->covers(start, v->width)) {
        observedStores_[ref].push_back(v->store);
        summaries_[ref] = "TypedArray.outOfBounds";
      } else {
        if (v->bytes == unknownLength) {
          auto count = std::count_if(inputs.begin(), inputs.end(), available);
          mutation = {Mutation::ViewRead, {}, uint32_t(count)};
          mutation.inputGap = unknown;
        }
        bool known = readBytes(flow, ref, *v, start, v->width, inputs);
        access(ref, "read", key.object, *v, start, v->width);
        if (!known && unknown == Unknown::None) unknown = Unknown::NativeGap;
      }
    } else {
      auto it = flow.properties.find(key.object);
      auto producer = it == flow.properties.end() || key.truncatedLength ? 0 : it->second.get(key.key);
      if (it != flow.properties.end() && className(e.inputs) == "Array" &&
          !key.truncatedLength && lengthKey(key.key)) {
        mutation = {Mutation::LengthRead, std::move(key), 0};
        if (unknown == Unknown::None) unknown = Unknown::Heap;
      } else if (auto a = producer ? it->second.argument(key.key) : nullptr) {
        unknown = withGap(unknown, argumentBytes(Ref(nodes_.size()), *a->bytes,
                                                 a->offset, 1, inputs));
      } else {
        if (producer && it->second.entry(key.key)) mutation = {Mutation::EntryRead, key};
        if (producer) inputs.push_back(producer);
        if (unknown == Unknown::None)
          unknown = !producer ? Unknown::Heap : it->second.own ? Unknown::None : Unknown::Observed;
        if (it != flow.properties.end()) {
          if (!producer && unknown == Unknown::Heap && !key.truncatedLength) {
            auto reason = it->second.missing(key.key);
            if (reason != Unknown::None) unknown = reason;
          }
          auto length = key.truncatedLength ? key.truncatedLength : key.key.size() / 2;
          for (auto& p : it->second.partial)
            if (p.writer > producer && p.matches(key.key, length)) {
              inputs.push_back(p.writer);
              if (unknown == Unknown::None) unknown = Unknown::Observed;
            }
          if (key.truncatedLength && key.truncatedLength <= kPreview)
            it->second.each([&](const string& name, Ref ref, uint64_t) {
              if (name.size() / 2 == length && name.starts_with(key.key)) inputs.push_back(ref);
            });
        }
      }
    }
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
    f.slots[num | (op == "SetArg" ? argumentSlot : 0)] = f.last;
    if (op == "SetArg" && f.mapped) {
      auto key = numericKey(num);
      if (f.mapped->mapped(key)) f.mapped->put(key, f.last, identity(e.inputs));
    }
  } else if (completeString(atom) && oneOf(op, {"SetGName", "StrictSetGName", "SetName",
                                                "StrictSetName", "InitGLexical"})) {
    mutation = {Mutation::Global, {0, stringKey(atom)}, 0};
  } else if (e.environment && op != "GetAliasedVar") {
    mutation = {Mutation::Binding, {e.environment, {}}, e.slot};
  } else if (oneOf(op, {"InitProp", "InitHiddenProp", "InitLockedProp", "SetProp",
                        "StrictSetProp", "InitPropGetter", "InitElemGetter",
                        "InitElem", "InitHiddenElem", "InitLockedElem",
                        "InitElemArray", "InitElemInc", "SetElem", "StrictSetElem",
                        "DelProp", "StrictDelProp", "DelElem", "StrictDelElem"})) {
    auto field = property(e, num, atom);
    if (className(e.inputs) == "Arguments") f.argumentsModified = true;
    if (!field.object && identity(e.inputs)) {
      flow.properties[identity(e.inputs)].own = false;
    }
    if (field.object) {
      mutation = {op.find("Del") == string::npos ? Mutation::Write : Mutation::Delete,
                  std::move(field), 0};
      if (op.ends_with("Getter")) mutation.kind = Mutation::Getter;
      if (mutation.kind == Mutation::Write) {
        if (op.find("Elem") != string::npos && inputs.size() >= 3)
          mutation.keySource = inputs[1];
        Cursor cur(e.inputs);
        Bytes last;
        while (cur.left()) last = value(cur);
        if ((op == "InitElemArray" || op == "InitElemInc") && tagged(last, Tag::Magic))
          mutation.kind = Mutation::Hole;
        mutation.child = identity(last);
        mutation.length = !mutation.field.truncatedLength && lengthKey(mutation.field.key)
                              ? arrayLength(last) : unknownLength;
        mutation.indexedView = elementWidth(className(e.inputs)) != 0;
      }
      if (op.starts_with("Init") && !inputs.empty()) {
        // Initializers keep the receiver, not the latest property writer.
        stack.push_back(inputs[0]);
        // The post-incremented index depends on the original index, never
        // on the value just stored into the previous spread element.
        if (op == "InitElemInc") stack.push_back(inputs.size() > 1 ? inputs[1] : 0);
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
  if (kind == Kind::Task) return schedule(e, flows_[e.stream->id]);
  if (!e.scoped() && kind != Kind::Arguments) return;
  auto& flow = flows_[e.stream->id];
  if (kind == Kind::Enter) return enter(e, flow);
  require(!flow.frames.empty(), "missing graph frame");
  auto& f = flow.frames.back();
  switch (kind) {
    case Kind::Op: return op(e, flow, f);
    case Kind::Result: return commit(e, flow, f);
    case Kind::Leave: return leave(e, flow);
    case Kind::Native: return native(e, flow, f);
    case Kind::Arguments: {
      auto body = e.record.body();
      auto id = body.get<uint32_t>();
      // An apply or spread writer can return its container (InitElemArray),
      // a length (push), or a descriptor status. The callee's actuals are
      // authoritative for object identity; keep the original writer edge.
      if (id == e.stream->top().id && (f.forwarded || f.spread) &&
          (trace_.header.options & ObjectIds)) {
        auto i = body.get<uint32_t>();
        Cursor values(e.inputs);
        while (values.left() && i < f.args.size()) {
          if (auto object = identity(value(values))) {
            if (f.actualObjects.empty()) f.actualObjects.resize(f.args.size());
            f.actualObjects[i] = object;
          }
          ++i;
        }
        break;
      }
      if (f.asyncWriter && id == e.stream->top().id && className(e.inputs) == "ArrayBuffer") {
        auto buffer = identity(e.inputs);
        if (buffer && !flow.memory.find(buffer)) {
          auto& v = flow.memory.buffer(buffer);
          flow.memory.stores[buffer].write(0, maxBytes, f.asyncWriter);
          access(f.asyncWriter, "async_result", buffer, v, 0, unknownLength);
          f.args = {f.asyncWriter};
        }
        f.asyncWriter = 0;
      }
      if (!id || f.natives.empty() || e.stream->natives.empty() ||
          id != e.stream->natives.back().id) break;
      auto& call = f.natives.back();
      if (!call.node) break;
      call.actuals.insert(call.actuals.end(), e.inputs.begin(), e.inputs.end());
      Cursor cur(e.inputs);
      while (cur.left()) flow.observe(call.inputs, value(cur));
      break;
    }
    case Kind::NativeEnd: return nativeEnd(e, flow, f);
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
  for (auto& [sid, flow] : flows_)
    for (auto& [id, store] : flow.memory.stores)
      if (store.buffer) buffers_[{sid, id}] = store.buffer;
  flows_.clear();
}

}  // namespace ruyijs::bytecode::offline
