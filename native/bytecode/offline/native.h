#pragma once

#include "binary.h"

namespace ruyijs::bytecode::offline {

inline bool arrayMethod(const Boundary& call) {
  return className(call.receiver) == "Array" &&
         (call.is("push") || call.is("pop") || call.is("shift") || call.is("unshift") ||
          call.is("join") || call.is("reverse") || call.is("slice") ||
          call.is("splice") || call.is("concat"));
}

// Freeze indexed values before an object operation. A view may be changed
// via any alias before the result of the enumeration is actually consumed.
inline const Fields* enumerableSource(Flow& flow, Bytes object, Ref owner, Fields& snapshot) {
  auto id = identity(object);
  auto it = flow.properties.find(id);
  if (!elementWidth(className(object))) {
    if (!oneOf(className(object), {"Object", "Array", "Arguments"}) ||
        it == flow.properties.end() || !it->second.own) return nullptr;
    return &it->second;
  }
  auto* view = flow.memory.find(id);
  if (!view || !view->indexed || view->length() > (1u << 20)) return nullptr;
  auto data = ArgumentBytes::snapshot(flow.memory, id, *view, view->length());
  snapshot.own = true;
  for (size_t i = 0; i < view->length(); ++i) {
    auto key = numericKey(i);
    snapshot.put(key, owner);
    snapshot.argument(key, {data, i});
  }
  if (it != flow.properties.end()) {
    auto& fields = it->second;
    if (fields.hasAccessors || !fields.partial.empty()) return nullptr;
    fields.ordered([&](const string& key, Ref writer, uint64_t child) {
      if (indexKey(key) != unknownLength || !fields.enumerable(key)) return;
      snapshot.put(key, writer, child, fields.keySource(key));
    });
  }
  return &snapshot;
}

// JSON.stringify uses a replacer array as a property list at every object
// level. Recover the element value, not the result of the array initializer
// (the latter is the array itself). Never filter on a truncated preview.
inline void Graph::propertyList(const Flow& flow, uint64_t id, PropertyList& list,
                                Observations& inputs) const {
  auto it = flow.properties.find(id);
  if (it == flow.properties.end()) {
    list.complete = false;
    return;
  }
  auto& fields = it->second;
  size_t count = 0;
  fields.each([&](const string& key, Ref ref, uint64_t) {
    if (indexKey(key) >= fields.length) return;
    ++count;
    if (inputs.seen.insert(ref).second) inputs.writes.push_back(ref);
    auto& n = nodes_[ref];
    auto d = deps(n);
    auto value = valuesOf(n);
    if (n.native) {
      auto summary = summaries_.find(ref);
      if (summary != summaries_.end() && summary->second == "Object.defineProperty" &&
          d.size() == 4)
        value = valuesOf(nodes_[d[3]]);
      else list.complete = false;
    } else {
      auto& s = trace_.streams.at(n.stream);
      auto& op = s.dict[s.script(n.script).code[n.pc]].name;
      if (oneOf(op, {"InitElemArray", "InitElem", "InitElemInc"}) && !d.empty())
        value = valuesOf(nodes_[d.back()]);
    }
    auto field = keyOf(1, value);
    if (field.object) list.names.insert(std::move(field.key));
    else if (value.empty() || tagged(value, Tag::String) || tagged(value, Tag::Double) ||
             tagged(value, Tag::Magic) || !className(value).empty()) list.complete = false;
  });
  if (!fields.own || count != fields.length) list.complete = false;
}

inline void Graph::summarized(Boundary& call, string_view name, Edges refs, Unknown gap) {
  auto& node = nodes_[call.node];
  summaries_[call.node] = name;
  node.unknown = gap;
  node.count = 0;
  // 'refs' is owned by the caller, not the graph's growable edge pool.
  require(refs.size() <= UINT32_MAX - edges_.size(), "too many graph edges");
  node.first = uint32_t(edges_.size());
  for (auto ref : refs) {
    if (available(ref)) edges_.push_back(ref);
    else node.unknown = withGap(node.unknown, ref == outside ? Unknown::WindowInput : Unknown::NativeGap);
  }
  node.count = uint32_t(edges_.size() - node.first);
}

inline bool Graph::array(const Event& e, Flow& flow, Boundary& call) {
  auto id = identity(call.receiver);
  bool borrowed = oneOf(className(call.receiver), {"Object", "Arguments"}) &&
                  (call.is("pop") || call.is("join"));
  if (!id || !(arrayMethod(call) || borrowed) || !call.positional) return false;
  auto& fields = flow.properties[id];
  if (borrowed && (!fields.own || fields.arrayLikeLength > UINT32_MAX)) return false;
  if (!call.calls.empty()) {
    return false;
  }
  auto putArgument = [&](Fields& dest, uint32_t index, size_t i, Bytes arg) {
    auto key = numericKey(index);
    if (available(call.args[i])) {
      dest.put(key, call.args[i], identity(arg));
      if (auto range = call.expanded.at(i)) dest.argument(key, range);
    } else {
      dest.erase(key);
      dest.missing(index, call.args[i] == outside ? Unknown::WindowInput : Unknown::NativeGap);
    }
  };
  if (call.is("push") || call.is("unshift")) {
    auto end = natural(e.inputs);
    if (end > UINT32_MAX || end < call.argc) return false;
    if (fields.length != unknownLength && fields.length != end - call.argc) fields = {};
    bool known = fields.length != unknownLength;
    if (call.is("unshift") && call.argc) fields.shift(call.argc);
    fields.length = end;
    auto start = call.is("push") ? end - call.argc : 0;
    Cursor cur(call.actuals);
    // The slots consume the arguments. The native return is the new
    // length, independent of the values stored in those slots.
    for (size_t i = 0; i < call.argc; ++i) putArgument(fields, start + i, i, value(cur));
    Refs refs{call.thisArg};
    if (fields.lengthSource) refs.push_back(fields.lengthSource);
    summarized(call, call.is("push") ? "Array.push" : "Array.unshift", refs,
               known ? Unknown::None : Unknown::NativeGap);
    return true;
  }
  auto& length = borrowed ? fields.arrayLikeLength : fields.length;
  auto lengthName = string("l\0e\0n\0g\0t\0h\0", 12);
  auto lengthWriter = borrowed ? fields.get(lengthName) : fields.lengthSource;
  if (call.is("join")) {
    Observations elements;
    bool known = collect(flow, call.node, elements, id, true);
    Refs refs{call.thisArg};
    if (lengthWriter) refs.push_back(lengthWriter);
    if (!call.args.empty() && length > 1) refs.push_back(call.args.front());
    refs.insert(refs.end(), elements.writes.begin(), elements.writes.end());
    summarized(call, "Array.join", refs, elements.reason(known));
    return true;
  }
  if (length == unknownLength) return false;
  if (call.is("concat")) {
    auto dest = identity(e.inputs);
    if (!dest || dest == id || className(e.inputs) != "Array" || !fields.own) return false;
    Fields result;
    result.length = length;
    result.own = true;
    fields.copyRange(result, 0, length, 0);
    Refs refs{call.thisArg};
    if (lengthWriter) refs.push_back(lengthWriter);
    Cursor cur(call.actuals);
    for (size_t i = 0; i < call.argc; ++i) {
      auto arg = value(cur);
      if (className(arg) == "Array") {
        auto it = flow.properties.find(identity(arg));
        if (it == flow.properties.end() || !it->second.own ||
            it->second.length > UINT32_MAX - result.length) return false;
        auto start = result.length;
        it->second.copyRange(result, 0, it->second.length, start);
        result.length = start + it->second.length;
        refs.push_back(call.args[i]);
        if (it->second.lengthSource) refs.push_back(it->second.lengthSource);
      } else {
        if (!className(arg).empty() || result.length >= UINT32_MAX) return false;
        putArgument(result, result.length, i, arg);
      }
    }
    flow.properties[dest] = std::move(result);
    summarized(call, "Array.concat", refs);
    return true;
  }
  if (call.is("slice") || call.is("splice")) {
    bool splice = call.is("splice");
    auto dest = identity(e.inputs);
    // The optimized ignored-return splice need not allocate a result.
    if (splice && className(e.inputs) != "Array" && e.frame->pc != noPc &&
        e.stream->dict[e.frame->entry->code[e.frame->pc]].name == "CallIgnoresRv") dest = 0;
    else if (!dest || dest == id || className(e.inputs) != "Array") return false;
    if (!fields.own) return false;
    auto first = relativeIndex(call.argument(0), fields.length, 0);
    if (first == unknownLength) return false;
    uint64_t last;
    if (splice) {
      auto count = call.argc < 2 ? (call.argc ? length - first : 0) : optionalIndex(call.argument(1), 0);
      if (count == unknownLength) return false;
      last = first + std::min(count, length - first);
    } else {
      last = relativeIndex(call.argument(1), fields.length, fields.length);
      if (last == unknownLength) return false;
      last = std::max(first, last);
    }
    if (dest) {
      Fields result;
      result.length = last - first;
      result.own = true;
      fields.copyRange(result, first, last, 0);
      flow.properties[dest] = std::move(result);
    }
    if (splice) {
      auto added = call.argc > 2 ? call.argc - 2 : 0;
      Fields tail;
      auto end = first + added + (length - last);
      fields.copyRange(tail, last, length, 0);
      fields.truncate(first);
      Cursor cur(call.actuals);
      for (size_t i = 0; i < call.argc; ++i) {
        auto arg = value(cur);
        if (i >= 2) putArgument(fields, first + i - 2, i, arg);
      }
      tail.copyRange(fields, 0, UINT32_MAX, first + added);
      fields.length = end;
      fields.lengthSource = call.node;
    }
    Refs refs{call.thisArg};
    if (lengthWriter) refs.push_back(lengthWriter);
    refs.insert(refs.end(), call.args.begin(), call.args.begin() + std::min<size_t>(2, call.argc));
    summarized(call, splice ? "Array.splice" : "Array.slice", refs);
    return true;
  }
  if (call.is("reverse")) {
    if (identity(e.inputs) != id) return false;
    fields.shift(0, true);
    summarized(call, "Array.reverse", Edges(&call.thisArg, 1),
               fields.own ? Unknown::None : Unknown::NativeGap);
    return true;
  }
  auto key = numericKey(call.is("shift") || !length ? 0 : length - 1);
  auto ref = length ? fields.get(key) : 0;
  if (ref) flow.materialize(fields, key, e.inputs);
  auto child = fields.child(key);
  bool known = !length || (ref && child == identity(e.inputs));
  auto gap = !ref && length ? fields.missing(key) : Unknown::None;
  Refs refs{call.thisArg};
  if (lengthWriter) refs.push_back(lengthWriter);
  if (ref && known) {
    if (auto a = fields.argument(key)) {
      gap = argumentBytes(call.node, *a->bytes, a->offset, 1, refs);
      known = gap == Unknown::None;
    } else refs.push_back(ref);
  }
  if (length) {
    if (call.is("shift")) fields.shift(-1);
    else {
      if (borrowed) flow.detachArgument(fields, key);
      fields.erase(key);
      --length;
    }
  }
  summarized(call, call.is("pop") ? "Array.pop" : "Array.shift", refs,
             known ? Unknown::None : gap != Unknown::None ? gap : Unknown::NativeGap);
  return true;
}

inline bool Graph::summarize(const Event& e, Flow& flow, Boundary& call) {
  if (array(e, flow, call)) return true;
  if (auto id = identity(call.receiver); id && className(call.receiver) == "Array" &&
      (arrayMethod(call) || call.is("sort") || call.is("fill") || call.is("copyWithin"))) {
    flow.observe(call.inputs, call.receiver);
    if (!call.is("join") && !call.is("slice") && !call.is("concat")) flow.properties[id] = {};
    return false;
  }
  if (call.calls.empty() && binary(e, flow, call)) return true;
  // Constructors consuming an iterable first materialize a list in the
  // self-hosted helper. Its own writes are the values actually copied.
  if (call.constructing && call.calls.size() == 1 && elementWidth(className(e.inputs))) {
    auto& ret = nodes_[call.calls.front()];
    auto& script = e.stream->script(ret.script);
    auto list = valuesOf(ret);
    if (!ret.native && (script.flags & 1) && named(script.name, "IterableToList") &&
        e.stream->dict[script.code[ret.pc]].name == "Return" && className(list) == "Array" &&
        identity(list) && binary(e, flow, call, identity(list))) return true;
  }
  if (!call.positional || !call.calls.empty()) {
    if (call.copyProperties || call.is("assign")) {
      if (auto id = identity(call.argument(0))) flow.properties[id] = {};
    }
    return false;
  }
  if (call.is("DefineProperty") && call.argc == 6 && tagged(e.inputs, Tag::True)) {
    auto target = call.argument(0);
    auto type = className(target);
    if (!oneOf(type, {"Object", "Array", "Arguments"}) && !elementWidth(type)) return false;
    auto key = observedKey(identity(target), call.argument(1));
    if (!key.object) return false;
    auto& fields = flow.properties[key.object];
    // SpiderMonkey's self-hosted DefineProperty passes the descriptor
    // flags followed by the value/getter and the setter. For data fields
    // an absent value leaves both slots undefined, including writable-only
    // updates. An explicit value (even undefined) has a null setter.
    auto flags = natural(call.argument(2));
    constexpr uint32_t data = 0x100, accessor = 0x200, visible = 1, hidden = 8;
    constexpr uint32_t write = 4, readOnly = 32;
    bool hasValue = (flags & (data | accessor)) == data && tagged(call.argument(4), Tag::Null);
    if (key.truncatedLength) {
      if (!hasValue || !available(call.args[3])) {
        fields.own = false;
        return false;
      }
      fields.partial.push_back({key.key, key.truncatedLength, call.node,
                                identity(call.argument(3)), !(flags & hidden)});
      summarized(call, "Object.defineProperty", Edges(call.args).first(4), Unknown::NativeGap);
      return true;
    }
    if (auto i = indexKey(key.key); elementWidth(type) && i != unknownLength) {
      auto v = flow.memory.find(key.object);
      if (!v || !v->covers(i * v->width, v->width)) return false;
      if (hasValue) {
        flow.memory.stores[v->store].write(v->offset + i * v->width, v->width, call.node);
        access(call.node, "native_write", key.object, *v, i * v->width, v->width);
      }
      summarized(call, "Object.defineProperty", Edges(call.args).first(hasValue ? 4 : 3));
      return true;
    }
    bool enumerable = (flags & visible) || (!(flags & hidden) && fields.enumerable(key.key));
    bool writable = (flags & write) || (!(flags & readOnly) && fields.get(key.key) &&
                                       fields.writable(key.key));
    if (!(flags & accessor) && !hasValue && fields.get(key.key)) {
      if (!writable) flow.detachArgument(fields, key.key);
      fields.enumerable(key.key, enumerable);
      fields.writable(key.key, writable);
      summarized(call, "Object.defineProperty", Edges(call.args).first(3));
      return true;
    }
    if (!hasValue || !available(call.args[3])) {
      flow.detachArgument(fields, key.key);
      if ((flags & accessor) && className(call.argument(3)) == "Function" &&
          (indexKey(key.key) != unknownLength || lengthKey(key.key))) {
        fields.getter(key.key);
        return false;
      }
      fields.erase(key.key);
      fields.own = false;
      return false;
    }
    if (lengthKey(key.key)) {
      if (type == "Array") {
        fields.truncate(arrayLength(call.argument(3)));
        fields.lengthSource = call.node;
      } else fields.arrayLikeLength = arrayLength(call.argument(3));
    } else if (type == "Array") fields.grow(indexKey(key.key), call.args[1]);
    fields.put(key.key, call.node, identity(call.argument(3)), call.args[1]);
    if (!writable) flow.detachArgument(fields, key.key);
    fields.enumerable(key.key, enumerable);
    fields.writable(key.key, writable);
    summarized(call, "Object.defineProperty", Edges(call.args).first(4));
    return true;
  }
  auto dest = call.argument(0);
  auto targetId = identity(dest);
  if (call.is("ToObject") && call.argc == 1 && targetId && identity(e.inputs) == targetId) {
    summarized(call, "ToObject", call.args);
    return true;
  }
  if (targetId && (call.is("keys") || call.is("values") || call.is("entries")) &&
      identity(e.inputs) && className(e.inputs) == "Array" &&
      (className(call.receiver) == "Function" || tagged(call.receiver, Tag::Null) ||
       tagged(call.receiver, Tag::Undefined))) {
    Fields indexed;
    auto source = enumerableSource(flow, dest, call.node, indexed);
    if (!source) return false;
    auto& fields = *source;
    if (!fields.own || fields.hasAccessors || !fields.partial.empty() || !fields.missing().empty())
      return false;
    bool keys = call.is("keys"), entries = call.is("entries");
    Fields result;
    result.own = true;
    result.length = 0;
    fields.ordered([&](const string& key, Ref writer, uint64_t child) {
      if (!fields.enumerable(key) || (className(dest) == "Array" && lengthKey(key))) return;
      auto slot = numericKey(result.length);
      if (entries) {
        auto keyRef = fields.keySource(key);
        auto range = fields.argument(key);
        result.put(slot, call.node);
        result.entry(slot, {keyRef ? keyRef : call.node, writer, child,
                            range ? *range : ArgumentRange{}});
      } else if (keys) {
        auto source = fields.keySource(key);
        if (source == outside) result.missing(result.length, Unknown::WindowInput);
        else result.put(slot, source ? source : call.node);
      } else {
        result.put(slot, writer, child);
        if (auto range = fields.argument(key)) result.argument(slot, *range);
        if (auto pair = fields.entry(key)) result.entry(slot, *pair);
      }
    });
    flow.properties[identity(e.inputs)] = std::move(result);
    if (elementWidth(className(dest)))
      observedStores_[call.node].push_back(flow.memory.find(targetId)->store);
    summarized(call, keys ? "Object.keys" : entries ? "Object.entries" : "Object.values",
               Edges(call.args).first(1));
    return true;
  }
  if (targetId && ((call.is("assign") && identity(e.inputs) == targetId &&
                    (oneOf(className(dest), {"Object", "Array"}) || elementWidth(className(dest)))) ||
                   (call.copyProperties && className(dest) == "Object" &&
                    tagged(e.inputs, Tag::Undefined)))) {
    auto& target = flow.properties[targetId];
    auto* view = flow.memory.find(targetId);
    const Fields* excluded = nullptr;
    if (call.copyProperties && call.argc == 3) {
      auto it = flow.properties.find(identity(call.argument(2)));
      if (it == flow.properties.end() || !it->second.own || !it->second.partial.empty()) {
        target = {};
        return false;
      }
      excluded = &it->second;
    }
    std::map<uint64_t, Ref> elements;
    std::map<uint64_t, ArgumentRange> ranges;
    Cursor cur(call.actuals);
    value(cur);
    Refs refs = call.args;
    for (size_t i = 1; i < (call.copyProperties ? 2u : call.argc); ++i) {
      auto src = value(cur);
      if (identity(src) == targetId || tagged(src, Tag::Null) || tagged(src, Tag::Undefined))
        continue;
      // Object.assign performs interleaved Get and Set. On overlapping
      // views later source elements can see earlier destination writes.
      auto* from = flow.memory.find(identity(src));
      if (view && from && from->indexed && view->store == from->store &&
          (view->bytes == unknownLength || from->bytes == unknownLength ||
           (view->offset < from->offset + from->bytes && from->offset < view->offset + view->bytes))) {
        target = {};
        readBytes(flow, call.node, *from, 0, from->bytes == unknownLength
                      ? maxBytes - from->offset : from->bytes, call.inputs.writes);
        possibleWrite(flow, call, targetId);
        return false;
      }
      Fields indexed;
      auto source = enumerableSource(flow, src, call.node, indexed);
      if (!source) {
        target = {};
        if (view) possibleWrite(flow, call, targetId);
        return false;
      }
      if (from && from->indexed) observedStores_[call.node].push_back(from->store);
      if (!view) {
        for (auto [index, reason] : source->missing()) {
          auto key = numericKey(index);
          if (excluded && excluded->get(key)) continue;
          target.erase(key);
          target.missing(index, reason);
        }
      } else if (!source->missing().empty()) {
        possibleWrite(flow, call, targetId);
        return false;
      }
      for (auto& p : source->partial) {
        if (!p.enumerable) continue;
        target.partial.push_back(p);
        refs.push_back(p.writer);
      }
      bool setLength = false;
      source->ordered([&](const string& key, Ref writer, uint64_t child) {
        if (!source->enumerable(key) || (excluded && excluded->get(key)) ||
            (className(src) == "Array" && lengthKey(key))) return;
        if (auto i = indexKey(key); view && i != unknownLength) {
          if (view->covers(i * view->width, view->width)) {
            elements[i] = writer;
            if (auto range = source->argument(key)) ranges[i] = *range;
            else ranges.erase(i);
          }
        } else {
          if (lengthKey(key)) {
            setLength = true;
            if (className(dest) == "Array") target.lengthSource = writer;
          } else if (className(dest) == "Array") target.grow(i, source->keySource(key));
          target.put(key, writer, child, source->keySource(key));
          if (auto range = source->argument(key)) target.argument(key, *range);
          if (auto pair = source->entry(key)) target.entry(key, *pair);
        }
      });
      if (setLength) {
        // Enumerable array indices precede string keys in each source.
        // Apply length last, even if the field table iterates it first.
        auto length = source->arrayLikeLength;
        if (className(dest) == "Array") {
          if (length > UINT32_MAX) {
            target = {};
            return false;
          }
          target.truncate(length);
          target.enumerable(string("l\0e\0n\0g\0t\0h\0", 12), false);
        } else {
          target.arrayLikeLength = length;
        }
      }
    }
    bool known = target.partial.empty();
    auto slotGap = Unknown::None;
    if (!elements.empty()) {
      auto& copy = transfers_[call.node];
      copy.context = std::count_if(call.args.begin(), call.args.end(), available);
      copy.toWidth = view->width;
      copy.offset = elements.begin()->first;
      for (auto [i, writer] : elements) {
        flow.memory.stores[view->store].write(view->offset + i * view->width,
                                              view->width, call.node);
        copy.ranges.push_back({i, i + 1, writer});
        if (auto it = ranges.find(i); it != ranges.end()) {
          auto& arg = it->second;
          bool cut = false;
          if (!arg.bytes->read(arg.offset, 1, [&](uint64_t, uint64_t, Ref r) {
                refs.push_back(r);
              }, &cut))
            slotGap = withGap(slotGap, cut ? Unknown::WindowInput : Unknown::NativeGap);
        } else refs.push_back(writer);
      }
      if (!ranges.empty()) arraySources_[call.node] = std::move(ranges);
      // Sparse numeric keys do not imply a write to the holes.
      bool contiguous = elements.rbegin()->first + 1 - copy.offset == elements.size();
      access(call.node, "native_write", targetId, *view, copy.offset * view->width,
             contiguous ? elements.size() * view->width : unknownLength);
    }
    std::sort(refs.begin() + call.args.size(), refs.end());
    // A normal assignment returns the target. Its current field writers
    // are consumed separately by reads and serialization.
    if (!view && known) refs.resize(1);
    summarized(call, call.copyProperties ? "CopyDataProperties" : "Object.assign", refs,
               known ? Unknown::None : Unknown::NativeGap);
    if (slotGap != Unknown::None) {
      auto& reason = nodes_[call.node].unknown;
      transferBase_[call.node] = reason;
      reason = withGap(reason, slotGap);
    }
    return true;
  }
  bool unbound = tagged(call.receiver, Tag::Null) || tagged(call.receiver, Tag::Undefined);
  bool arrayOf = call.is("of") && (className(call.receiver) == "Function" || unbound);
  if ((call.is("Array") || call.is("std_Array") || arrayOf) && identity(e.inputs) &&
      className(e.inputs) == "Array") {
    auto& fields = flow.properties[identity(e.inputs)];
    fields.own = true;
    auto length = !arrayOf && call.argc == 1 ? natural(call.argument(0)) : unknownLength;
    if (length != unknownLength) fields.length = length;
    else {
      fields.length = call.argc;
      Cursor cur(call.actuals);
      for (size_t i = 0; i < call.argc; ++i) {
        auto child = identity(value(cur));
        auto key = numericKey(i);
        if (available(call.args[i])) {
          fields.put(key, call.args[i], child);
          if (auto range = call.expanded.at(i)) fields.argument(key, range);
        } else fields.missing(i, call.args[i] == outside ? Unknown::WindowInput : Unknown::NativeGap);
      }
    }
    summarized(call, arrayOf ? "Array.of" : "Array",
               length == unknownLength ? Edges{} : Edges(call.args));
    return true;
  }
  if (call.is("charCodeAt") && tagged(call.receiver, Tag::String) &&
      (tagged(e.inputs, Tag::Int32) || tagged(e.inputs, Tag::Double)) &&
      className(call.argument(0)).empty()) {
    Refs refs{call.thisArg};
    if (!call.args.empty()) refs.push_back(call.args.front());
    summarized(call, "String.charCodeAt", refs);
    return true;
  }
  if (call.is("fromCharCode") && tagged(e.inputs, Tag::String) &&
      load<uint32_t>(e.inputs.data()+1) == call.argc) {
    Cursor cur(call.actuals);
    while (cur.left()) if (!className(value(cur)).empty()) return false;
    if (!call.expanded.direct && call.expanded.slots.empty()) {
      summarized(call, "String.fromCharCode", call.args);
      return true;
    }
    Refs refs;
    auto gap = Unknown::None;
    for (size_t i = 0; i < call.argc;) {
      auto range = call.expanded.at(i);
      if (!range) {
        refs.push_back(call.args[i++]);
        continue;
      }
      size_t end = call.expanded.direct ? call.argc : i + 1;
      while (end < call.argc) {
        auto next = call.expanded.at(end);
        if (next.bytes != range.bytes || next.offset != range.offset + end - i) break;
        ++end;
      }
      gap = withGap(gap, argumentBytes(call.node, *range.bytes, range.offset, end - i, refs,
                                       !i && end == call.argc));
      i = end;
    }
    summarized(call, "String.fromCharCode", refs, gap);
    return true;
  }
  if (call.is("stringify") && (className(call.receiver) == "JSON" || unbound) && call.argc &&
      (tagged(e.inputs, Tag::String) || tagged(e.inputs, Tag::Undefined))) {
    auto first = call.argument(0);
    Observations data;
    PropertyList list;
    auto replacer = call.argument(1);
    bool filtered = className(replacer) == "Array";
    if (filtered) propertyList(flow, identity(replacer), list, data);
    bool known = className(first).empty() ||
                 (identity(first) && collect(flow, call.node, data, identity(first), false,
                                             filtered ? &list : nullptr));
    Refs refs(call.args.begin(), call.args.begin() + std::min<size_t>(3, call.args.size()));
    std::sort(data.writes.begin(), data.writes.end());
    refs.insert(refs.end(), data.writes.begin(), data.writes.end());
    if (!list.complete || (!filtered && !className(replacer).empty())) known = false;
    summarized(call, "JSON.stringify", refs, data.reason(known));
    return true;
  }
  if (call.argc && tagged(call.argument(0), Tag::String) && tagged(e.inputs, Tag::String)) {
    for (string_view name : {"btoa", "atob", "encodeURIComponent", "decodeURIComponent",
                             "encodeURI", "decodeURI"}) {
      if (!call.is(name)) continue;
      summarized(call, name, Edges(call.args).first(1));
      return true;
    }
  }
  return false;
}

inline void appendActuals(const Fields& fields, Refs& args, ExpandedArguments& expanded,
                          size_t end) {
  for (size_t i = args.size(); i < end; ++i) {
    auto key = numericKey(i);
    auto writer = fields.get(key);
    if (!writer && fields.missing(key) == Unknown::WindowInput) writer = outside;
    args.push_back(writer);
    if (auto range = fields.argument(key)) expanded.set(i, *range);
  }
}

// CreateListFromArrayLike reads length, then each slot exactly once. A
// getter may replace earlier or later slots while that list is being built.
inline bool applyGetter(Flow& flow, Boundary& outer, uint32_t argc, Bytes receiver) {
  if (argc || !outer.node || !outer.positional || outer.constructing || outer.invoked ||
      !outer.applies() || className(outer.receiver) != "Function" || outer.args.size() < 2 ||
      outer.calls.size() != (outer.reads ? outer.reads->getters : 0)) return false;
  auto array = outer.argument(1);
  auto id = identity(array);
  if (!id || id != identity(receiver) ||
      !oneOf(className(array), {"Object", "Array", "Arguments"})) return false;
  auto it = flow.properties.find(id);
  if (it == flow.properties.end() || !it->second.own) return false;
  auto& fields = it->second;
  auto key = fields.nextGetter(outer.reads ? outer.reads->next : 0);
  if (key > (1u << 20)) return false;
  if (!outer.reads) {
    outer.reads = std::make_unique<ApplyReads>();
    outer.reads->count = fields.length != unknownLength ? fields.length : fields.arrayLikeLength;
  }
  auto& reads = *outer.reads;
  if (key && (key > reads.count || reads.count > (1u << 20))) return false;
  if (key) appendActuals(fields, reads.slots, reads.expanded, key - 1);
  reads.next = key + 1;
  ++reads.getters;
  return true;
}

// Use only a matching invocation of the target. A getter invoked while
// collecting apply's actuals, or a callback under a different native, must
// never acquire the wrapper's argument slots.
inline bool forward(Flow& flow, Boundary& outer, uint32_t argc, Bytes receiver,
                    Ref& thisArg, Refs& args, ExpandedArguments& expanded) {
  if (!outer.node || !outer.positional || outer.constructing || outer.invoked ||
      outer.calls.size() != (outer.reads ? outer.reads->getters : 0) ||
      className(outer.receiver) != "Function" ||
      !(outer.is("call") || outer.applies())) return false;
  outer.invoked = true;
  auto actual = outer.argument(0);
  if (outer.argc ? !std::equal(actual.begin(), actual.end(), receiver.begin(), receiver.end())
                 : !tagged(receiver, Tag::Undefined)) return false;
  if (outer.is("call") && argc != (outer.argc ? outer.argc - 1 : 0)) return false;
  if (outer.reads && (outer.reads->count != argc || outer.reads->slots.size() > argc))
    return false;
  // The receiver is independent of apply's argument container. Keep its
  // producer even when the array or its earlier writes are unavailable.
  if (!outer.args.empty()) {
    thisArg = outer.args.front();
    expanded.receiver = outer.expanded.at(0);
  }
  if (outer.is("call")) {
    if (argc) args.assign(outer.args.begin() + 1, outer.args.end());
    if (outer.expanded.direct || !outer.expanded.slots.empty())
      for (size_t i = 0; i < argc; ++i)
        if (auto range = outer.expanded.at(i + 1)) expanded.set(i, range);
  } else if (argc) {
    auto array = outer.argument(1);
    auto id = identity(array);
    if (argc > (1u << 20)) return false;
    if (!id && outer.literal.size() == argc) {
      args = std::move(outer.literal);
    } else if (auto view = flow.memory.find(id); view && elementWidth(className(array))) {
      if (view->length() != unknownLength && view->length() != argc) return false;
      auto size = uint64_t(argc) * view->width;
      if (!view->covers(0, size)) return false;
      expanded.direct = ArgumentBytes::snapshot(flow.memory, id, *view, argc);
      args.resize(argc);
      for (auto [first, last, writer] : expanded.direct->ranges) {
        auto start = (first - view->offset) / view->width;
        auto end = (last - 1 - view->offset) / view->width + 1;
        std::fill(args.begin() + start, args.begin() + end, writer);
      }
    } else {
      if (!oneOf(className(array), {"Array", "Arguments", "Object"})) return false;
      auto it = flow.properties.find(id);
      if (it == flow.properties.end()) return false;
      if (className(array) == "Object" && !it->second.own) return false;
      if (outer.reads) {
        if (it->second.nextGetter(outer.reads->next) <= argc) return false;
        args = std::move(outer.reads->slots);
        expanded = std::move(outer.reads->expanded);
      }
      appendActuals(it->second, args, expanded, argc);
    }
  }
  return true;
}

// Without stable ids, only use an unbroken chain of literal initializers
// or this activation's own, unmodified arguments object.
inline void Graph::literalArgs(const Event& e, const Activation& f, Boundary& call) const {
  if (call.args.size() < 2 || !call.applies()) return;
  auto ref = call.args[1];
  bool local = false;
  Refs literal;
  while (available(ref)) {
    auto& node = nodes_[ref];
    if (node.frame != e.frame->id || node.native) return;
    auto& code = e.frame->entry->code;
    auto& op = e.stream->dict[code[node.pc]];
    auto inputs = deps(node);
    if (!local && op.name == "InitElemArray" && inputs.size() == 2 && op.length == 5) {
      auto i = load<uint32_t>(code.data() + node.pc + 1);
      if (i > (1u << 20)) return;
      if (literal.empty()) literal.resize(i+1);
      if (i >= literal.size() || literal[i]) return;
      literal[i] = inputs.back();
    } else if (op.name == "Arguments" && f.direct && !f.argumentsModified) {
      call.literal = f.args;
      if (e.frame->entry->flags & 2) {
        for (size_t i = 0; i < call.literal.size(); ++i) {
          auto it = f.slots.find(i | argumentSlot);
          if (it != f.slots.end()) call.literal[i] = it->second;
        }
      }
      return;
    } else if (op.name == "NewArray") {
      if (std::find(literal.begin(), literal.end(), 0) == literal.end())
        call.literal = std::move(literal);
      return;
    } else if (oneOf(op.name, {"GetLocal", "SetLocal", "CheckLexical"}) && inputs.size() == 1)
      local = true;
    else return;
    if (inputs.front() >= ref) break;
    ref = inputs.front();
  }
}

inline void Graph::native(const Event& e, Flow& flow, Activation& f) {
  Boundary call;
  Cursor cur(e.inputs);
  call.name = copyBytes(value(cur));
  call.receiver = copyBytes(value(cur));
  call.constructing = e.record.flags;
  call.argc = load<uint32_t>(e.record.bytes.data() + 12);
  if (!call.constructing && !arrayMethod(call)) flow.observe(call.inputs, call.receiver);
  scratch_.clear();
  auto outer = f.natives.empty() ? nullptr : &f.natives.back();
  auto id = identity(call.receiver);
  if (outer && call.is("length") && elementWidth(className(call.receiver)) && id &&
      ((outer->applies() && id == identity(outer->argument(1))) ||
       (outer->is("join") && id == identity(outer->receiver)))) {
    call.helperLength = true;
    if (outer->is("join")) scratch_.push_back(outer->thisArg);
    else if (outer->args.size() >= 2) scratch_.push_back(outer->args[1]);
  } else if (!f.natives.empty() && !call.constructing &&
      forward(flow, f.natives.back(), call.argc, call.receiver, call.thisArg, call.args,
              call.expanded)) {
    call.positional = true;
    f.natives.back().forwarded = true;
    scratch_.push_back(call.thisArg);
    scratch_.insert(scratch_.end(), call.args.begin(), call.args.end());
  } else if (f.last) {
    auto& n = nodes_[f.last];
    auto inputs = f.partialCall.empty() ? deps(n) : Edges(f.partialCall);
    scratch_.assign(inputs.begin(), inputs.end());
    auto& op = e.stream->dict[e.frame->entry->code[n.pc]];
    if (f.natives.empty() && f.called.empty() && op.name == "SpreadCall" &&
        flow.spreadArgs(f, call.argc, call.thisArg, call.args, call.expanded)) {
      call.positional = true;
    } else if (f.natives.empty() && f.called.empty() && callOp(op.name) &&
        inputs.size() == size_t(call.argc) + op.extra) {
      call.positional = true;
      call.thisArg = inputs[1];
      call.args.assign(inputs.begin() + 2, inputs.begin() + 2 + call.argc);
      // Reflect.apply uses the original Function.prototype.apply intrinsic.
      if ((e.frame->entry->flags & 1) && call.is("std_Function_apply") && available(inputs[0])) {
        auto& callee = nodes_[inputs[0]];
        call.intrinsicApply = !callee.native && callee.frame == n.frame &&
            e.stream->dict[e.frame->entry->code[callee.pc]].name == "GetIntrinsic" &&
            named(e.frame->entry->atom(callee.pc), "std_Function_apply");
      }
      // Some self-hosted intrinsics exceed kPreview. Check the GetIntrinsic
      // at the call site, full length and both previews together.
      if (op.name == "CallIgnoresRv" && available(inputs[0]) &&
          tagged(call.receiver, Tag::Undefined) && (call.argc == 2 || call.argc == 3)) {
        auto& callee = nodes_[inputs[0]];
        if (!callee.native && callee.frame == n.frame &&
            e.stream->dict[e.frame->entry->code[callee.pc]].name == "GetIntrinsic") {
          auto atom = e.frame->entry->atom(callee.pc);
          if (std::equal(atom.begin(), atom.end(), call.name.begin(), call.name.end())) {
            auto intrinsic = [&](string_view name) {
              if (call.argc != 2 || !tagged(atom, Tag::String) ||
                  load<uint32_t>(atom.data()+1) != name.size() || atom[5] != kPreview) return false;
              for (size_t i = 0; i < kPreview; ++i)
                if (load<uint16_t>(atom.data()+6+2*i) != uint8_t(name[i])) return false;
              return true;
            };
            call.copyProperties = intrinsic("CopyDataPropertiesUnfiltered") ||
                                  (call.argc == 3 && call.is("CopyDataProperties"));
            call.initPacked = (e.frame->entry->flags & 1) && intrinsic("TypedArrayInitFromPackedArray");
          }
        }
      }
    }
  }
  auto invocation = e.stream->natives.back().id;
  auto cut = e.stream->cutArguments.find(invocation);
  if ((cut != e.stream->cutArguments.end() || e.stream->typedArguments.contains(invocation)) &&
      call.argc <= (1u << 20)) {
    // The wrapper itself or its argument array may precede the window.
    // Never move later arguments into earlier missing positions.
    if (!call.positional) {
      call.positional = true;
      call.args.resize(call.argc);
      if (outer && outer->invoked) outer->forwarded = true;
    }
    restoreTyped(*e.stream, invocation, call.argc, call.thisArg, call.args, call.expanded);
    if (cut != e.stream->cutArguments.end()) {
      for (auto [slot, event] : cut->second) {
        if (slot == receiverSlot) {
          if (!available(call.thisArg)) call.thisArg = sourceRef(event);
        } else if (slot < call.args.size() && !available(call.args[slot]))
          call.args[slot] = sourceRef(event);
      }
    }
  }
  if (!(trace_.header.options & ObjectIds) && call.positional) literalArgs(e, f, call);
  call.node = add(e, scratch_, Unknown::Native, true);
  f.natives.push_back(std::move(call));
}

inline void Graph::nativeEnd(const Event& e, Flow& flow, Activation& f) {
  require(!f.natives.empty(), "missing graph native");
  auto& call = f.natives.back();
  auto ref = call.node;
  if (ref) {
    auto& node = nodes_[ref];
    bool modeled = false;
    if (e.record.flags && call.forwarded &&
        call.calls.size() == 1 + (call.reads ? call.reads->getters : 0)) {
      // The target result already reaches exactly the consumed getter slots.
      if (call.reads) call.calls = {call.calls.back()};
      summarized(call, call.applies() ? "Function.apply" : "Function.call", {});
      modeled = true;
    } else if (e.record.flags) modeled = summarize(e, flow, call);
    if (modeled) {
      if (f.natives.size() == 1 && f.last && call.positional) {
        nodes_[f.last].count = 0;
        nodes_[f.last].unknown = Unknown::None;
      } else if (f.natives.size() == 1 && f.last && nodes_[f.last].unknown == Unknown::Heap &&
                 (call.is("buffer") || call.is("byteLength") || call.is("byteOffset") ||
                  call.is("length"))) {
        nodes_[f.last].unknown = Unknown::None;
      }
    } else {
      auto type = className(call.receiver);
      if (flow.memory.find(identity(call.receiver)) &&
          ((elementWidth(type) && (call.is("reverse") || call.is("sort") || call.is("fill") ||
                                   call.is("set") || call.is("copyWithin"))) ||
           (type == "DataView" && dataWidth(call, true)))) {
        possibleWrite(flow, call, identity(call.receiver));
      }
      extend(ref, call.inputs.writes);
      if (!e.record.flags) node.unknown = Unknown::NativeException;
    }
    extend(ref, call.calls);
    save(node, e.record.flags ? e.inputs : Bytes{}, call.name);
  }
  bool include = !call.helperLength;
  f.natives.pop_back();
  if (ref && include && (f.last || !f.natives.empty())) f.observeReturn(ref);
}

}  // namespace ruyijs::bytecode::offline
