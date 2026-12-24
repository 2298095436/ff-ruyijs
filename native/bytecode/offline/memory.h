#pragma once

#include "trace.h"

namespace ruyijs::bytecode::offline {

inline constexpr uint64_t unknownLength = UINT64_MAX;
inline constexpr uint64_t maxBytes = (1ull << 53) - 1;

inline unsigned elementWidth(string_view type) {
  if (oneOf(type, {"Int8Array", "Uint8Array", "Uint8ClampedArray"})) return 1;
  if (oneOf(type, {"Int16Array", "Uint16Array", "Float16Array"})) return 2;
  if (oneOf(type, {"Int32Array", "Uint32Array", "Float32Array"})) return 4;
  if (oneOf(type, {"BigInt64Array", "BigUint64Array", "Float64Array"})) return 8;
  return 0;
}

struct View {
  uint64_t store = 0, offset = 0, bytes = unknownLength;
  unsigned width = 1;
  uint64_t length() const { return bytes == unknownLength ? unknownLength : bytes / width; }
  bool covers(uint64_t start, uint64_t size) const {
    return offset <= maxBytes && start <= maxBytes - offset && size <= maxBytes - offset - start &&
           (bytes == unknownLength || (start <= bytes && size <= bytes - start));
  }
};

// Half-open intervals with a change point only where the last writer
// changes. A large allocation costs one entry, independent of its size.
class Storage {
  std::map<uint64_t, uint32_t> writers_;
 public:
  uint64_t buffer = 0;
  void write(uint64_t start, uint64_t count, uint32_t ref) {
    if (!count) return;
    auto end = start + count;
    auto after = writers_.upper_bound(end);
    auto old = after == writers_.begin() ? 0 : std::prev(after)->second;
    auto first = writers_.lower_bound(start);
    auto before = first == writers_.begin() ? 0 : std::prev(first)->second;
    writers_.erase(first, after);
    if (before != ref) writers_.emplace(start, ref);
    if (old != ref) writers_.emplace(end, old);
  }
  bool read(uint64_t start, uint64_t count, std::vector<uint32_t>& refs) const {
    if (!count) return true;
    auto it = writers_.upper_bound(start);
    uint32_t ref = it == writers_.begin() ? 0 : std::prev(it)->second;
    bool known = true;
    do {
      if (!ref) known = false;
      else if (refs.empty() || refs.back() != ref) refs.push_back(ref);
      if (it == writers_.end() || it->first >= start + count) break;
      ref = (it++)->second;
    } while (true);
    return known;
  }
};

struct Memory {
  std::unordered_map<uint64_t, View> views;
  std::unordered_map<uint64_t, Storage> stores;
  View* find(uint64_t id) {
    auto it = views.find(id);
    return it == views.end() ? nullptr : &it->second;
  }
  View& buffer(uint64_t id) {
    auto [it, fresh] = views.try_emplace(id, View{id});
    if (fresh) stores[id].buffer = id;
    return it->second;
  }
  View& create(uint64_t id, uint64_t bytes, unsigned width, uint32_t writer) {
    auto& v = views[id] = View{id, 0, bytes, width};
    stores[id].write(0, bytes == unknownLength ? maxBytes : bytes, writer);
    return v;
  }
};

struct Access {
  string_view kind;
  uint64_t object, store, offset, bytes;
};

}  // namespace ruyijs::bytecode::offline
