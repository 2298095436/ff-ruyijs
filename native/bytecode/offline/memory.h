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
  bool indexed = false;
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
  template<class Visit>
  bool ranges(uint64_t start, uint64_t count, Visit visit) const {
    if (!count) return true;
    auto it = writers_.upper_bound(start);
    uint32_t ref = it == writers_.begin() ? 0 : std::prev(it)->second;
    bool known = true;
    uint64_t at = start;
    do {
      auto end = it == writers_.end() ? start + count : std::min(it->first, start + count);
      if (!ref) known = false;
      else visit(at, end, ref);
      if (it == writers_.end() || it->first >= start + count) break;
      at = end;
      ref = (it++)->second;
    } while (true);
    return known;
  }
};

struct ByteSource {
  uint64_t first, last;
  uint32_t writer;
};

// Save the source writers at the instant of a bulk operation. Later reads
// can select a subrange without consulting the mutated live backing store.
struct Transfer {
  size_t context = 0;
  uint64_t source = 0, offset = 0;
  unsigned fromWidth = 1, toWidth = 1;
  unsigned reverseWidth = 0;
  std::vector<ByteSource> ranges;

  // A reversed run preserves the order of bytes within each element.
  // At most two partial elements surround one aligned interior interval.
  template<class Visit>
  void project(uint64_t begin, uint64_t end, uint64_t size, Visit visit) const {
    if (!reverseWidth) {
      visit(offset + begin / toWidth * fromWidth,
            offset + ((end - 1) / toWidth + 1) * fromWidth);
      return;
    }
    auto partial = [&](uint64_t at, uint64_t n) {
      auto first = offset + size - (at / reverseWidth + 1) * reverseWidth + at % reverseWidth;
      visit(first, first + n);
    };
    if (auto rem = begin % reverseWidth) {
      auto count = std::min(end - begin, reverseWidth - rem);
      partial(begin, count);
      begin += count;
    }
    if (begin == end) return;
    auto aligned = end - end % reverseWidth;
    if (begin < aligned) visit(offset + size - aligned, offset + size - begin);
    if (aligned < end) partial(aligned, end - aligned);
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
  View& create(uint64_t id, uint64_t bytes, unsigned width, uint32_t writer, bool indexed = true) {
    auto& v = views[id] = View{id, 0, bytes, width, indexed};
    stores[id].write(0, bytes == unknownLength ? maxBytes : bytes, writer);
    return v;
  }
};

struct Access {
  string_view kind;
  uint64_t object, store, offset, bytes;
};

// apply materializes every argument before invoking the target. Keep the
// intervals once, even if several formals share a single bulk writer.
struct ArgumentBytes {
  uint64_t object;
  View view;
  std::vector<ByteSource> ranges;
  static std::shared_ptr<const ArgumentBytes> snapshot(Memory& memory, uint64_t object,
                                                        const View& view, uint64_t count) {
    auto data = std::make_shared<ArgumentBytes>(ArgumentBytes{object, view, {}});
    memory.stores[view.store].ranges(view.offset, count * view.width,
        [&](uint64_t first, uint64_t last, uint32_t writer) {
          data->ranges.push_back({first, last, writer});
        });
    return data;
  }
  template<class Visit>
  bool read(uint64_t index, uint64_t count, Visit visit, bool* cut = nullptr) const {
    auto first = view.offset + index * view.width;
    auto last = first + count * view.width;
    auto it = std::lower_bound(ranges.begin(), ranges.end(), first,
        [](const ByteSource& range, uint64_t pos) { return range.last <= pos; });
    uint64_t covered = 0;
    for (; it != ranges.end() && it->first < last; ++it) {
      // A zero writer in a restored snapshot is a proven pre-window
      // write. Unrecorded bytes have no interval at all.
      if (!it->writer) {
        if (cut) *cut = true;
        continue;
      }
      auto begin = std::max(first, it->first), end = std::min(last, it->last);
      visit(begin, end, it->writer);
      covered += end - begin;
    }
    return covered == last - first;
  }
};

struct ArgumentRange {
  std::shared_ptr<const ArgumentBytes> bytes;
  size_t offset = 0;
  explicit operator bool() const { return bool(bytes); }
};

// A direct typed apply uses one snapshot. A second apply through arguments
// or rest can select a suffix and mix original elements with reassigned slots.
struct ExpandedArguments {
  ArgumentRange receiver;
  std::shared_ptr<const ArgumentBytes> direct;
  std::vector<ArgumentRange> slots;
  ArgumentRange at(size_t i) const {
    if (direct) return {direct, i};
    return i < slots.size() ? slots[i] : ArgumentRange{};
  }
  void set(size_t i, const ArgumentRange& range) {
    if (i >= slots.size()) slots.resize(i + 1);
    slots[i] = range;
  }
};

}  // namespace ruyijs::bytecode::offline
