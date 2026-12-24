#pragma once

#include "graph.h"

namespace ruyijs::bytecode::offline {

inline uint64_t optionalIndex(Bytes v, uint64_t fallback) {
  return v.empty() || tagged(v, Tag::Undefined) ? fallback : natural(v);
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

inline bool Graph::binary(const Event& e, Flow& flow, Boundary& call) {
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
  Refs refs;
  if (call.positional) {
    if (!call.constructing && (view || owner == "DataView")) refs.push_back(call.thisArg);
    refs.insert(refs.end(), call.args.begin(), call.args.end());
  }
  auto finish = [&](string_view name, bool known = true) {
    if (!call.positional) {
      auto d = deps(nodes_[ref]);
      refs.insert(refs.end(), d.begin(), d.end());
    }
    summarized(call, name, refs, known ? Unknown::None : Unknown::NativeGap);
    return true;
  };
  auto read = [&](const View& from, uint64_t offset, uint64_t size) {
    if (size == unknownLength || !from.covers(offset, size)) return false;
    return memory.stores[from.store].read(from.offset + offset, size, refs);
  };
  auto write = [&](const View& to, uint64_t begin, uint64_t size) {
    memory.stores[to.store].write(to.offset + begin, size, ref);
    access(ref, "native_write", receiver, to, begin, size);
  };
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
    auto& v = memory.create(id, unknownLength, 1, ref);
    access(ref, "native_write", id, v, 0, v.bytes);
    return finish("TextEncoder.encode", !call.argc || tagged(first, Tag::String));
  }
  if (owner == "TextEncoder" && call.is("encodeInto")) {
    auto dest = identity(call.argument(1));
    auto v = memory.find(dest);
    if (!v) return false;
    // The v1 result records a dictionary identity, not its written count.
    // Retain old producers as possible sources for the untouched tail.
    auto count = v->bytes == unknownLength ? maxBytes - v->offset : v->bytes;
    read(*v, 0, count);
    memory.stores[v->store].write(v->offset, count, ref);
    access(ref, "possible_write", dest, *v, 0, v->bytes);
    return finish("TextEncoder.encodeInto", false);
  }
  if (id && type == "ArrayBuffer" && call.constructing && call.is("ArrayBuffer")) {
    auto& v = memory.buffer(id);
    v.bytes = optionalIndex(first, 0);
    if (v.bytes != unknownLength) memory.stores[id].write(0, v.bytes, ref);
    access(ref, "allocate", id, v, 0, v.bytes);
    return finish("ArrayBuffer", v.bytes != unknownLength);
  }
  if (id && call.constructing && (width || type == "DataView") && call.is(type)) {
    if (src && srcType == "ArrayBuffer") {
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
      auto& v = memory.views[id] = {buffer.store, buffer.offset + offset, bytes, width};
      access(ref, "view", id, v, 0, bytes);
      return finish(type == "DataView" ? "DataView.view" : "TypedArray.view");
    }
    if (!width) return false;
    bool known = true;
    uint64_t length = optionalIndex(first, 0);
    if (source && elementWidth(srcType)) {
      length = source->length();
      known = read(*source, 0, source->bytes);
    } else if (src && srcType == "Array") {
      auto& fields = flow.properties[src];
      length = fields.length;
      Observations values;
      known = flow.collect(values, src, true);
      refs.insert(refs.end(), values.writes.begin(), values.writes.end());
    } else if (!srcType.empty()) known = false;
    auto bytes = length <= maxBytes / width ? length * width : unknownLength;
    auto& v = memory.create(id, bytes, width, ref);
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
    auto n = natural(e.inputs);
    auto scale = call.is("length") ? view->width : 1;
    if (n <= maxBytes / scale && !call.is("byteOffset")) view->bytes = n * scale;
    return finish("ArrayBuffer.metadata");
  }
  if (view && id && (call.is("subarray") || call.is("slice")) &&
      owner == type && (width || type == "ArrayBuffer")) {
    auto length = view->length();
    auto begin = relativeIndex(first, length, 0);
    auto end = relativeIndex(call.argument(1), length, length);
    if (begin == unknownLength || end == unknownLength) return false;
    auto offset = begin * view->width;
    auto bytes = (std::max(begin, end) - begin) * view->width;
    if (!view->covers(offset, bytes)) return false;
    if (call.is("subarray")) {
      auto& sub = memory.views[id] = View{view->store, view->offset + offset, bytes, view->width};
      access(ref, "view", id, sub, 0, bytes);
      return finish("TypedArray.subarray");
    }
    bool known = read(*view, offset, bytes);
    auto& copy = memory.create(id, bytes, view->width, ref);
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
    if (store) {
      write(*view, start, n);
      return finish("DataView.set");
    }
    access(ref, "read", receiver, *view, start, n);
    return finish("DataView.get", read(*view, start, n));
  }
  if (view && elementWidth(owner) && call.is("set")) {
    auto at = optionalIndex(call.argument(1), 0);
    uint64_t length = unknownLength;
    bool known = false;
    if (source && elementWidth(srcType)) {
      length = source->length();
      known = read(*source, 0, source->bytes);
    } else if (src && srcType == "Array") {
      length = flow.properties[src].length;
      Observations values;
      known = flow.collect(values, src, true);
      refs.insert(refs.end(), values.writes.begin(), values.writes.end());
    }
    if (at > maxBytes / view->width || length > maxBytes / view->width ||
        !view->covers(at * view->width, length * view->width)) return false;
    write(*view, at * view->width, length * view->width);
    return finish("TypedArray.set", known);
  }
  if (view && elementWidth(owner) && call.is("copyWithin") && view->bytes != unknownLength) {
    auto n = view->length();
    auto dest = relativeIndex(first, n, 0);
    auto start = relativeIndex(call.argument(1), n, 0);
    auto end = relativeIndex(call.argument(2), n, n);
    if (dest > n || start > n || end > n) return false;
    auto bytes = std::min(n - dest, std::max(start, end) - start) * view->width;
    bool known = read(*view, start * view->width, bytes);
    write(*view, dest * view->width, bytes);
    return finish("TypedArray.copyWithin", known);
  }
  if (view && id == receiver && elementWidth(owner) && call.is("fill")) {
    auto n = view->length();
    auto start = relativeIndex(call.argument(1), n, 0);
    auto end = relativeIndex(call.argument(2), n, n);
    if (start == unknownLength || end == unknownLength) return false;
    write(*view, start * view->width, (std::max(start, end) - start) * view->width);
    return finish("TypedArray.fill");
  }
  if (source && id == src && owner == "Crypto" && call.is("getRandomValues") &&
      source->bytes != unknownLength) {
    memory.stores[source->store].write(source->offset, source->bytes, ref);
    access(ref, "native_write", src, *source, 0, source->bytes);
    return finish("Crypto.getRandomValues", false);
  }
  return false;
}

inline void possibleWrite(Flow& flow, Boundary& call, Access& a) {
  auto id = identity(call.receiver);
  auto& v = flow.memory.views.at(id);
  auto& store = flow.memory.stores[v.store];
  auto size = v.bytes == unknownLength ? maxBytes - v.offset : v.bytes;
  store.read(v.offset, size, call.inputs.writes);
  store.write(v.offset, size, call.node);
  a = {"possible_write", id, v.store, v.offset, v.bytes};
}

}  // namespace ruyijs::bytecode::offline
