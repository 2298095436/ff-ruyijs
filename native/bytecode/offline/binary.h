#pragma once

#include "graph.h"

namespace ruyijs::bytecode::offline {

inline uint64_t optionalIndex(Bytes v, uint64_t fallback) {
  return v.empty() || tagged(v, Tag::Undefined) ? fallback : natural(v);
}

// Match TextEncoder's USVString conversion and never split a code point
// at encodeInto's capacity. A preview is insufficient to infer the tail.
inline uint64_t utf8Bytes(Bytes text, uint64_t capacity = maxBytes) {
  if (!completeString(text)) return unknownLength;
  uint64_t used = 0;
  auto unit = [&](size_t i) { return load<uint16_t>(text.data() + 6 + 2 * i); };
  for (size_t i = 0; i < text[5]; ++i) {
    auto c = unit(i);
    unsigned bytes = c < 0x80 ? 1 : c < 0x800 ? 2 : 3;
    if (c >= 0xd800 && c <= 0xdbff && i + 1 < text[5] &&
        unit(i + 1) >= 0xdc00 && unit(i + 1) <= 0xdfff) {
      ++i;
      bytes = 4;
    }
    if (used + bytes > capacity) break;
    used += bytes;
  }
  return used;
}

inline uint64_t relativeIndex(Bytes v, uint64_t length, uint64_t fallback) {
  if (v.empty() || tagged(v, Tag::Undefined)) return fallback;
  double n;
  if (!number(v, n) || std::abs(n) > double(maxBytes)) return unknownLength;
  if (n >= 0) return std::min(length, uint64_t(n));
  if (length == unknownLength) return unknownLength;
  return length - std::min(length, uint64_t(-n));
}

inline unsigned dataWidth(const Boundary& call, bool write) {
  for (auto name : {"Int8", "Uint8", "Int16", "Uint16", "Float16", "Int32", "Uint32",
                    "Float32", "Float64", "BigInt64", "BigUint64"}) {
    if (call.is(string(write ? "set" : "get") + name)) return elementWidth(string(name) + "Array");
  }
  return 0;
}

// Record an asynchronous source only for an observed producer -> promise
// -> then registration -> matching resume -> sole ArrayBuffer actual.
inline void Graph::schedule(const Event& e, Flow& flow) {
  auto id = e.record.body().get<uint32_t>();
  auto& task = trace_.tasks.at(id);
  if (task.name != "promise" || task.resume || flow.frames.empty()) return;
  auto& f = flow.frames.back();
  if (f.natives.empty()) return;
  auto& call = f.natives.back();
  if (!call.is("then") || className(call.receiver) != "Promise") return;
  auto it = flow.promises.find(identity(call.receiver));
  if (it != flow.promises.end()) flow.scheduled.emplace(id, it->second);
}

inline bool Graph::binary(const Event& e, Flow& flow, Boundary& call, uint64_t iterableList) {
  auto& memory = flow.memory;
  auto id = identity(e.inputs), receiver = identity(call.receiver);
  auto type = className(e.inputs), owner = className(call.receiver);
  auto first = call.argument(0);
  auto src = identity(first);
  auto srcType = className(first);
  auto width = elementWidth(type);
  auto ref = call.node;
  auto view = memory.find(receiver);
  auto source = memory.find(src);
  Unknown elementGap = Unknown::None;
  Refs refs;
  bool useReceiver = !call.constructing && (view || owner == "DataView");
  if (call.positional) {
    if (useReceiver) refs.push_back(call.thisArg);
    refs.insert(refs.end(), call.args.begin(), call.args.end());
  }
  // Drop ignored trailing arguments before taking a transfer snapshot.
  // Only the consumed positions can carry a window diagnostic.
  auto consume = [&](size_t count) {
    if (call.positional && count < call.args.size()) refs.resize(size_t(useReceiver) + count);
  };
  auto finish = [&](string_view name, bool known = true) {
    if (!call.positional) {
      auto d = deps(nodes_[ref]);
      refs.insert(refs.end(), d.begin(), d.end());
    }
    summarized(call, name, refs, known ? Unknown::None : Unknown::NativeGap);
    if (elementGap != Unknown::None) {
      auto& reason = nodes_[ref].unknown;
      transferBase_[ref] = reason;
      reason = withGap(reason, elementGap);
    }
    return true;
  };
  auto read = [&](const View& from, uint64_t offset, uint64_t size) {
    if (size == unknownLength) size = maxBytes - from.offset;
    if (!from.covers(offset, size)) return false;
    observedStores_[ref].push_back(from.store);
    return readBytes(flow, ref, from, offset, size, refs);
  };
  auto copyFrom = [&](const View& from, uint64_t start, uint64_t size, unsigned targetWidth) {
    // An omitted end on a view of unknown length still gives an exact
    // mapping for every observed in-bounds read. Keep the sparse suffix,
    // never expose its upper bound as an observed length.
    if (!from.covers(start, 0)) return false;
    bool bounded = size != unknownLength;
    if (!bounded) size = maxBytes - from.offset - start;
    if (!from.covers(start, size)) return false;
    auto& copy = transfers_[ref];
    copy.context = std::count_if(refs.begin(), refs.end(), available);
    copy.source = from.store;
    copy.offset = from.offset + start;
    // Equal-width byte copies preserve byte positions. For conversions,
    // every output byte may depend on the whole source element.
    bool same = from.width == targetWidth && (type == srcType || call.is("slice") ||
                call.is("copyWithin") || (call.is("set") && owner == srcType));
    copy.fromWidth = same ? 1 : from.width;
    copy.toWidth = same ? 1 : targetWidth;
    return memory.stores[from.store].ranges(copy.offset, size,
        [&](uint64_t first, uint64_t last, Ref writer) {
          copy.ranges.push_back({first, last, writer});
          refs.push_back(writer);
        }) && bounded;
  };
  auto copyArray = [&](const Fields& fields, unsigned targetWidth, uint64_t length,
                       Ref lengthSource) {
    if (length == unknownLength) return false;
    if (lengthSource) refs.push_back(lengthSource);
    auto& copy = transfers_[ref];
    copy.context = std::count_if(refs.begin(), refs.end(), available);
    copy.toWidth = targetWidth;
    bool known = fields.own;
    for (auto [i, gap] : fields.missing()) {
      if (i >= length) continue;
      elementGap = withGap(elementGap, gap);
      copy.ranges.push_back({i, uint64_t(i) + 1, gap == Unknown::WindowInput ? outside : 0});
    }
    fields.each([&](auto& key, Ref writer, uint64_t) {
      auto i = indexKey(key);
      if (i >= length) return;
      copy.ranges.push_back({i, i+1, writer});
      if (auto arg = fields.argument(key)) arraySources_[ref].emplace(i, *arg);
    });
    std::sort(copy.ranges.begin(), copy.ranges.end(),
              [](auto& a, auto& b) { return a.first < b.first; });
    auto it = arraySources_.find(ref);
    for (auto& range : copy.ranges) {
      if (!available(range.writer)) continue;
      if (it != arraySources_.end() && it->second.contains(range.first)) {
        auto& arg = it->second.at(range.first);
        bool cut = false;
        if (!arg.bytes->read(arg.offset, 1, [&](uint64_t, uint64_t, Ref r) {
              refs.push_back(r);
            }, &cut))
          elementGap = withGap(elementGap, cut ? Unknown::WindowInput : Unknown::NativeGap);
      } else refs.push_back(range.writer);
    }
    return known && copy.ranges.size() == length;
  };
  auto copyElements = [&](unsigned targetWidth, uint64_t& length) {
    auto it = flow.properties.find(iterableList ? iterableList : src);
    if (it == flow.properties.end()) return false;
    auto& fields = it->second;
    if (iterableList || srcType == "Array") {
      length = fields.length;
      return copyArray(fields, targetWidth, length, fields.lengthSource);
    }
    if (!oneOf(srcType, {"Object", "Arguments"}) || !fields.own || fields.hasAccessors ||
        fields.arrayLikeLength > UINT32_MAX) return false;
    length = fields.arrayLikeLength;
    return copyArray(fields, targetWidth, length, fields.get(string("l\0e\0n\0g\0t\0h\0", 12)));
  };
  auto write = [&](const View& to, uint64_t begin, uint64_t size) {
    memory.stores[to.store].write(to.offset + begin, size, ref);
    access(ref, "native_write", receiver, to, begin, size);
  };
  if (call.initPacked && source && source->indexed && tagged(e.inputs, Tag::Undefined)) {
    auto array = call.argument(1);
    auto it = flow.properties.find(identity(array));
    if (className(array) != "Array" || it == flow.properties.end() ||
        source->bytes == unknownLength || source->length() != it->second.length) return false;
    auto& fields = it->second;
    bool known = copyArray(fields, source->width, fields.length, fields.lengthSource);
    memory.stores[source->store].write(source->offset, source->bytes, ref);
    access(ref, "native_write", src, *source, 0, source->bytes);
    return finish("TypedArray.from", known);
  }
  if (id && owner == "SubtleCrypto" && type == "Promise" &&
      (call.is("encrypt") || call.is("decrypt") || call.is("digest") || call.is("sign") ||
       call.is("deriveBits"))) {
    flow.promises[id] = ref;
    summaries_[ref] = "SubtleCrypto.promise";
    Cursor cur(call.actuals);
    while (cur.left()) {
      auto* data = memory.find(identity(value(cur)));
      if (data) read(*data, 0, data->bytes);
    }
    if (call.positional) {
      refs.insert(refs.end(), call.inputs.writes.begin(), call.inputs.writes.end());
      summarized(call, "SubtleCrypto.promise", refs, Unknown::NativeGap);
    }
    return true;
  }
  if (id && type == "Uint8Array" && owner == "TextEncoder" && call.is("encode")) {
    bool empty = !call.argc || tagged(first, Tag::Undefined);
    auto& v = memory.create(id, empty ? 0 : utf8Bytes(first), 1, ref);
    access(ref, "native_write", id, v, 0, v.bytes);
    consume(1);
    return finish("TextEncoder.encode", empty || tagged(first, Tag::String));
  }
  if (owner == "TextEncoder" && call.is("encodeInto")) {
    auto dest = identity(call.argument(1));
    auto v = memory.find(dest);
    if (!v) return false;
    consume(2);
    if (v->bytes != unknownLength && completeString(first)) {
      auto written = utf8Bytes(first, v->bytes);
      memory.stores[v->store].write(v->offset, written, ref);
      access(ref, "native_write", dest, *v, 0, written);
      auto& fields = flow.properties[id];
      fields.own = true;
      fields.put(string("r\0e\0a\0d\0", 8), ref);
      fields.put(string("w\0r\0i\0t\0t\0e\0n\0", 14), ref);
      return finish("TextEncoder.encodeInto");
    }
    // With unknown capacity or input length the v1 dictionary identity
    // alone cannot tell which old producers remain in the untouched tail.
    auto count = v->bytes == unknownLength ? maxBytes - v->offset : v->bytes;
    read(*v, 0, count);
    memory.stores[v->store].write(v->offset, count, ref);
    access(ref, "possible_write", dest, *v, 0, v->bytes);
    return finish("TextEncoder.encodeInto", false);
  }
  if (id && type == "ArrayBuffer" && call.constructing && call.is("ArrayBuffer")) {
    consume(2);
    auto& v = memory.buffer(id);
    v.bytes = optionalIndex(first, 0);
    if (v.bytes != unknownLength) memory.stores[id].write(0, v.bytes, ref);
    access(ref, "allocate", id, v, 0, v.bytes);
    return finish("ArrayBuffer", v.bytes != unknownLength);
  }
  if (id && call.constructing && (width || type == "DataView") && call.is(type)) {
    if (src && srcType == "ArrayBuffer") {
      consume(3);
      auto buffer = memory.buffer(src);
      auto offset = optionalIndex(call.argument(1), 0);
      auto length = optionalIndex(call.argument(2), unknownLength);
      if (!width) width = 1;
      if (!buffer.covers(offset, 0) || offset % width) return false;
      uint64_t bytes = unknownLength;
      if (length != unknownLength) {
        if (length > maxBytes / width || !buffer.covers(offset, length * width)) return false;
        bytes = length * width;
      } else if (buffer.bytes != unknownLength) bytes = buffer.bytes - offset;
      auto& v = memory.views[id] = {buffer.store, buffer.offset + offset, bytes, width,
                                    type != "DataView"};
      access(ref, "view", id, v, 0, bytes);
      return finish(type == "DataView" ? "DataView.view" : "TypedArray.view");
    }
    if (!width) return false;
    consume(1);
    bool known = true;
    uint64_t length = optionalIndex(first, 0);
    if (!iterableList && source && elementWidth(srcType)) {
      length = source->length();
      known = copyFrom(*source, 0, source->bytes, width);
    } else if (iterableList || (src && oneOf(srcType, {"Array", "Object", "Arguments"}))) {
      known = copyElements(width, length);
    } else if (!srcType.empty()) known = false;
    auto bytes = length <= maxBytes / width ? length * width : unknownLength;
    auto& v = memory.create(id, bytes, width, ref);
    if (transfers_.contains(ref)) allocations_[{e.stream->id, id}] = ref;
    access(ref, "native_write", id, v, 0, bytes);
    return finish(srcType.empty() ? "TypedArray.allocate" : "TypedArray.copy",
                  known && bytes != unknownLength);
  }
  if (view && id && call.is("buffer") && type == "ArrayBuffer") {
    auto backing = view->store;
    auto& storage = memory.stores[backing];
    if (storage.buffer && storage.buffer != id) return false;
    storage.buffer = id;
    auto* original = memory.find(backing);
    memory.views.try_emplace(id, View{backing, 0, original ? original->bytes : unknownLength});
    access(ref, "buffer", receiver, *view, 0, view->bytes);
    return finish("ArrayBuffer.backing");
  }
  if (view && (call.is("length") || call.is("byteLength") || call.is("byteOffset"))) {
    observedStores_[ref].push_back(view->store);
    auto n = natural(e.inputs);
    auto scale = call.is("length") ? view->width : 1;
    if (n <= maxBytes / scale && !call.is("byteOffset")) view->bytes = n * scale;
    return finish("ArrayBuffer.metadata");
  }
  if (view && owner == "ArrayBuffer" && type == owner && id && id != receiver &&
      (call.is("transfer") || call.is("transferToFixedLength"))) {
    auto bytes = optionalIndex(first, view->bytes);
    if (view->bytes == unknownLength || bytes == unknownLength) return false;
    consume(1);
    // Only the preserved prefix comes from the old store. Growth produces
    // zeroes and detaches every existing view of the original buffer.
    bool known = copyFrom(*view, 0, std::min(view->bytes, bytes), 1);
    for (auto& [object, alias] : memory.views)
      if (alias.store == view->store) alias.bytes = 0;
    auto& copy = memory.create(id, bytes, 1, ref, false);
    allocations_[{e.stream->id, id}] = ref;
    memory.stores[id].buffer = id;
    access(ref, "native_write", id, copy, 0, bytes);
    return finish(call.is("transfer") ? "ArrayBuffer.transfer" : "ArrayBuffer.transferToFixedLength",
                  known);
  }
  if (view && id && (call.is("subarray") || call.is("slice")) &&
      owner == type && (width || type == "ArrayBuffer")) {
    consume(2);
    auto length = view->length();
    auto begin = relativeIndex(first, length, 0);
    auto limit = call.argument(1);
    auto end = relativeIndex(limit, length, length);
    if (begin > maxBytes / view->width || (end > maxBytes / view->width &&
        !limit.empty() && !tagged(limit, Tag::Undefined))) return false;
    auto offset = begin * view->width;
    auto bytes = end == unknownLength ? unknownLength : (std::max(begin, end) - begin) * view->width;
    if (!view->covers(offset, bytes == unknownLength ? 0 : bytes)) return false;
    if (call.is("subarray")) {
      auto& sub = memory.views[id] = View{view->store, view->offset + offset, bytes, view->width, true};
      access(ref, "view", id, sub, 0, bytes);
      return finish("TypedArray.subarray");
    }
    bool known = copyFrom(*view, offset, bytes, view->width);
    auto& copy = memory.create(id, bytes, view->width, ref, type != "ArrayBuffer");
    allocations_[{e.stream->id, id}] = ref;
    if (type == "ArrayBuffer") memory.stores[id].buffer = id;
    access(ref, "native_write", id, copy, 0, bytes);
    return finish(type == "ArrayBuffer" ? "ArrayBuffer.slice" : "TypedArray.slice", known);
  }
  if (view && owner == "DataView") {
    unsigned n = dataWidth(call, true);
    bool store = n;
    if (!store) n = dataWidth(call, false);
    auto start = optionalIndex(first, 0);
    if (!n || !view->covers(start, n)) return false;
    consume(1 + unsigned(store) + unsigned(n > 1));
    if (store) {
      write(*view, start, n);
      return finish("DataView.set");
    }
    access(ref, "read", receiver, *view, start, n);
    return finish("DataView.get", readBytes(flow, ref, *view, start, n, refs));
  }
  if (view && elementWidth(owner) && call.is("join") && call.positional) {
    refs.resize(1);
    if (view->length() > 1 && call.argc) refs.push_back(call.args[0]);
    if (view->bytes == unknownLength) return false;
    access(ref, "read_range", receiver, *view, 0, view->bytes);
    return finish("TypedArray.join", readBytes(flow, ref, *view, 0, view->bytes, refs));
  }
  if (view && id && type == owner && elementWidth(owner) && view->bytes != unknownLength &&
      call.positional && ((id == receiver && call.is("reverse")) ||
                          (id != receiver && call.is("toReversed")))) {
    refs.resize(1);
    bool known = copyFrom(*view, 0, view->bytes, view->width);
    transfers_.at(ref).reverseWidth = view->width;
    if (id != receiver) {
      auto& copy = memory.create(id, view->bytes, view->width, ref);
      allocations_[{e.stream->id, id}] = ref;
      access(ref, "native_write", id, copy, 0, copy.bytes);
      return finish("TypedArray.toReversed", known);
    }
    write(*view, 0, view->bytes);
    return finish("TypedArray.reverse", known);
  }
  if (view && elementWidth(owner) && call.is("set")) {
    consume(2);
    auto at = optionalIndex(call.argument(1), 0);
    uint64_t length = unknownLength;
    bool known = false;
    if (source && elementWidth(srcType)) {
      length = source->length();
      known = copyFrom(*source, 0, source->bytes, view->width);
    } else if (src) known = copyElements(view->width, length);
    if (at > maxBytes / view->width || length > maxBytes / view->width ||
        !view->covers(at * view->width, length * view->width)) {
      transfers_.erase(ref);
      arraySources_.erase(ref);
      return false;
    }
    write(*view, at * view->width, length * view->width);
    return finish("TypedArray.set", known);
  }
  if (view && elementWidth(owner) && call.is("copyWithin") && view->bytes != unknownLength) {
    consume(3);
    auto n = view->length();
    auto dest = relativeIndex(first, n, 0);
    auto start = relativeIndex(call.argument(1), n, 0);
    auto end = relativeIndex(call.argument(2), n, n);
    if (dest > n || start > n || end > n) return false;
    auto bytes = std::min(n - dest, std::max(start, end) - start) * view->width;
    bool known = copyFrom(*view, start * view->width, bytes, view->width);
    write(*view, dest * view->width, bytes);
    return finish("TypedArray.copyWithin", known);
  }
  if (view && id == receiver && elementWidth(owner) && call.is("fill")) {
    consume(3);
    auto n = view->length();
    auto start = relativeIndex(call.argument(1), n, 0);
    auto end = relativeIndex(call.argument(2), n, n);
    if (start == unknownLength || end == unknownLength) return false;
    write(*view, start * view->width, (std::max(start, end) - start) * view->width);
    return finish("TypedArray.fill");
  }
  if (source && id == src && owner == "Crypto" && call.is("getRandomValues") &&
      source->bytes != unknownLength) {
    consume(1);
    memory.stores[source->store].write(source->offset, source->bytes, ref);
    access(ref, "native_write", src, *source, 0, source->bytes);
    return finish("Crypto.getRandomValues", false);
  }
  return false;
}

inline void Graph::possibleWrite(Flow& flow, Boundary& call, uint64_t id) {
  auto& v = flow.memory.views.at(id);
  auto& store = flow.memory.stores[v.store];
  auto size = v.bytes == unknownLength ? maxBytes - v.offset : v.bytes;
  observedStores_[call.node].push_back(v.store);
  readBytes(flow, call.node, v, 0, size, call.inputs.writes);
  store.write(v.offset, size, call.node);
  access(call.node, "possible_write", id, v, 0, v.bytes);
}

}  // namespace ruyijs::bytecode::offline
