#pragma once

#include "fold.h"
#include "memory.h"
#include "scan.h"

#include <deque>

namespace ruyijs::bytecode::offline {

// A local reference is never exposed as an event id. References remain
// compact even in a window near the end of a multi-billion-event trace.
using Ref = uint32_t;
using Refs = std::vector<Ref>;
using Edges = std::span<const Ref>;
// Reserved only in the interpreter's positional stack/argument maps.
inline constexpr Ref outside = UINT32_MAX;
inline bool available(Ref ref) { return ref && ref != outside; }

enum class Unknown : uint8_t {
  None, Stack, Frame, Container, Spread, Argument, Name,
  Environment, Observed, Heap, Other, Native, NativeException, Exception,
  WindowInput, WindowResult, NativeGap
};
inline Unknown withGap(Unknown current, Unknown gap) {
  return current == Unknown::None || gap == Unknown::WindowInput ? gap : current;
}
inline constexpr const char* reasons[] = {
    "", "stack input unavailable", "unmodeled_frame_input", "argument container",
    "spread arguments", "dynamic argument",
    "dynamic name resolution", "environment input", "observed property write",
    "heap read", "heap or environment read", "native boundary", "native exception",
    "exception", "window input", "window result unavailable", "native_gap"};

struct Node {
  uint64_t index;
  uint32_t stream, frame, script, pc;
  uint32_t first = 0, count = 0, output = 0;
  uint16_t size = 0;
  Unknown unknown = Unknown::None;
  bool native : 1 = false;
  bool constant : 1 = false;
};
static_assert(sizeof(Node) == 40);

inline string stringKey(Bytes v) {
  return {reinterpret_cast<const char*>(v.data() + 6), size_t(2 * v[5])};
}
inline string numericKey(int64_t n) {
  string key;
  for (char c : std::to_string(n)) {
    key += c;
    key += '\0';
  }
  return key;
}

inline uint64_t indexKey(const string& key) {
  if (key.empty() || key.size() > 20 || (key.size() > 2 && key.front() == '0'))
    return unknownLength;
  uint64_t n = 0;
  for (size_t i = 0; i < key.size(); i += 2) {
    if (key[i + 1] || key[i] < '0' || key[i] > '9') return unknownLength;
    n = n * 10 + (key[i] - '0');
  }
  return n < UINT32_MAX ? n : unknownLength;
}

inline uint64_t natural(Bytes v) {
  double n;
  return number(v, n) && n >= 0 && n <= 9007199254740991.0 && std::trunc(n) == n
             ? uint64_t(n) : unknownLength;
}

inline bool lengthKey(const string& key) {
  return key == string_view("l\0e\0n\0g\0t\0h\0", 12);
}

inline uint64_t arrayLength(Bytes value) {
  if (completeString(value)) return indexKey(stringKey(value));
  return natural(value);
}

struct Field {
  uint64_t object = 0;
  string key;
  uint32_t truncatedLength = 0;
};

inline Field keyOf(uint64_t object, Bytes atom) {
  if (completeString(atom)) return {object, stringKey(atom)};
  double n;
  if (number(atom, n) && std::trunc(n) == n && std::abs(n) < 9007199254740992.0)
    return {object, numericKey(int64_t(n))};
  return {};
}

inline Field observedKey(uint64_t object, Bytes atom) {
  if (tagged(atom, Tag::String) && !completeString(atom))
    return {object, stringKey(atom), load<uint32_t>(atom.data() + 1)};
  return keyOf(object, atom);
}

inline Field property(const Event& e, uint32_t immediate, Bytes atom) {
  if (e.inputs.empty()) return {};
  Cursor cur(e.inputs);
  auto object = identity(value(cur));
  if (!object) return {};
  auto& op = e.opcode->name;
  if (op == "InitElemArray") return {object, numericKey(immediate)};
  if (op.find("Elem") != string::npos) {
    if (!cur.left()) return {};
    atom = value(cur);
  }
  return observedKey(object, atom);
}

// Keep insertion order for native arguments. A property delete removes a
// writer, so a later assignment starts a new position in the observation.
class Fields {
  std::unordered_map<string, size_t> positions_;
  Refs writers_;
  std::vector<uint64_t> children_;
  struct Attributes {
    bool enumerable = true, writable = true;
    bool mapped = false;
    Ref keySource = 0;
  };
  std::vector<Attributes> attributes_;
  std::unordered_map<size_t, ArgumentRange> arguments_;
  // Object.entries allocates pairs internally. Their object ids become
  // visible only when a pair is first read out of the returned array.
 public:
  struct Entry {
    Ref key, value;
    uint64_t child;
    ArgumentRange range;
  };
 private:
  std::unordered_map<size_t, Entry> entries_;
  // Keep unavailable materialized arguments out of the writer table:
  // neither a missing callback nor a cut slot is a usable graph ref.
  // A reversal can move a single cut argument to a very high sparse index.
  std::map<uint32_t, Unknown> missing_;
  // apply reads length before numeric properties. Zero denotes length,
  // numeric slot i is stored as i+1. No storage for ordinary data objects.
  std::vector<uint32_t> getters_;
  static uint32_t getterKey(const string& key) {
    auto i = indexKey(key);
    return i != unknownLength ? uint32_t(i + 1) : 0;
  }
  void forgetGetter(const string& key) {
    if (getters_.empty()) return;
    auto k = getterKey(key);
    if (k || lengthKey(key)) std::erase(getters_, k);
  }
 public:
  // A preview can rule out a key, but cannot identify the last writer.
  // Keep colliding writes separate from exact fields and from one another.
  struct Partial {
    string prefix;
    uint32_t length;
    Ref writer;
    uint64_t child;
    bool enumerable = true;
    bool matches(const string& key, size_t units) const {
      return length == units && (key.starts_with(prefix) || prefix.starts_with(key));
    }
  };
  std::vector<Partial> partial;
  bool own = false;
  bool hasAccessors = false;
  bool argumentsLength = false;
  uint64_t length = unknownLength;
  uint64_t arrayLikeLength = unknownLength;
  // The value returned by pop and the values passed to push do not
  // determine length. Carry the size operands separately from the items.
  Ref lengthSource = 0;
  void grow(uint64_t index, Ref keySource) {
    if (length == unknownLength || index == unknownLength || index < length) return;
    length = index + 1;
    lengthSource = keySource;
  }
  void missing(uint32_t i, Unknown reason) {
    missing_[i] = reason;
    if (length != unknownLength) length = std::max(length, uint64_t(i) + 1);
  }
  const auto& missing() const { return missing_; }
  Unknown missing(const string& key) const {
    if (missing_.empty()) return Unknown::None;
    auto it = missing_.find(indexKey(key));
    return it == missing_.end() ? Unknown::None : it->second;
  }
  void clearMissing(const string& key) {
    if (!missing_.empty()) missing_.erase(indexKey(key));
  }
  void put(const string& key, Ref ref, uint64_t child = 0, Ref keySource = 0) {
    forgetGetter(key);
    clearMissing(key);
    auto [it, added] = positions_.try_emplace(key, writers_.size());
    if (added) {
      writers_.push_back(ref);
      children_.push_back(child);
      attributes_.emplace_back().keySource = keySource;
    } else {
      writers_[it->second] = ref;
      children_[it->second] = child;
      arguments_.erase(it->second);
      entries_.erase(it->second);
    }
    if (length != unknownLength) {
      auto i = indexKey(key);
      if (i != unknownLength) length = std::max(length, i + 1);
    }
  }
  bool enumerable(const string& key) const {
    auto it = positions_.find(key);
    return it != positions_.end() && attributes_[it->second].enumerable;
  }
  void enumerable(const string& key, bool visible) {
    attributes_[positions_.at(key)].enumerable = visible;
  }
  bool writable(const string& key) const {
    if (!getters_.empty()) {
      auto k = getterKey(key);
      if ((k || lengthKey(key)) && std::binary_search(getters_.begin(), getters_.end(), k))
        return false;
    }
    auto it = positions_.find(key);
    return it == positions_.end() || attributes_[it->second].writable;
  }
  void writable(const string& key, bool value) {
    attributes_[positions_.at(key)].writable = value;
  }
  bool mapped(const string& key) const {
    auto it = positions_.find(key);
    return it != positions_.end() && attributes_[it->second].mapped;
  }
  void mapped(const string& key, bool active) {
    attributes_[positions_.at(key)].mapped = active;
  }
  void argument(const string& key, const ArgumentRange& range) {
    arguments_[positions_.at(key)] = range;
  }
  const ArgumentRange* argument(const string& key) const {
    if (arguments_.empty()) return nullptr;
    auto it = positions_.find(key);
    if (it == positions_.end()) return nullptr;
    auto arg = arguments_.find(it->second);
    return arg == arguments_.end() ? nullptr : &arg->second;
  }
  void entry(const string& key, const Entry& pair) {
    entries_.emplace(positions_.at(key), pair);
  }
  const Entry* entry(const string& key) const {
    if (entries_.empty()) return nullptr;
    auto it = positions_.find(key);
    if (it == positions_.end()) return nullptr;
    auto pair = entries_.find(it->second);
    return pair == entries_.end() ? nullptr : &pair->second;
  }
  void erase(const string& key) {
    forgetGetter(key);
    clearMissing(key);
    if (lengthKey(key)) {
      arrayLikeLength = unknownLength;
      argumentsLength = false;
    }
    auto it = positions_.find(key);
    if (it == positions_.end()) return;
    writers_[it->second] = 0;
    arguments_.erase(it->second);
    entries_.erase(it->second);
    positions_.erase(it);
  }
  void getter(const string& key) {
    hasAccessors = true;
    erase(key);
    auto k = getterKey(key);
    if (!k && !lengthKey(key)) return;
    getters_.insert(std::lower_bound(getters_.begin(), getters_.end(), k), k);
    if (length != unknownLength) length = std::max(length, uint64_t(k));
  }
  uint64_t nextGetter(uint32_t first) const {
    auto it = std::lower_bound(getters_.begin(), getters_.end(), first);
    return it == getters_.end() ? unknownLength : *it;
  }
  Ref get(const string& key) const {
    auto it = positions_.find(key);
    return it == positions_.end() ? 0 : writers_[it->second];
  }
  const Refs& writers() const { return writers_; }
  Ref keySource(const string& key) const {
    return attributes_[positions_.at(key)].keySource;
  }
  uint64_t child(const string& key) const {
    auto it = positions_.find(key);
    return it == positions_.end() ? 0 : children_[it->second];
  }
  template <class Visit>
  void each(Visit visit) const {
    for (auto& [key, i] : positions_) visit(key, writers_[i], children_[i]);
  }
  // Own enumerable string keys start with integer indices in numeric
  // order. For all other keys the original insertion position survives
  // an overwrite but changes after a deletion and reinsertion.
  template <class Visit>
  void ordered(Visit visit) const {
    struct Entry { uint64_t index; size_t position; const string* key; };
    std::vector<Entry> entries;
    entries.reserve(positions_.size());
    for (auto& [key, i] : positions_) entries.push_back({indexKey(key), i, &key});
    std::sort(entries.begin(), entries.end(), [](auto& a, auto& b) {
      return a.index != b.index ? a.index < b.index : a.position < b.position;
    });
    for (auto& e : entries) visit(*e.key, writers_[e.position], children_[e.position]);
  }
  void truncate(uint64_t n) {
    if (!getters_.empty() && n < UINT32_MAX)
      getters_.erase(std::upper_bound(getters_.begin(), getters_.end(), n), getters_.end());
    if (!missing_.empty() && n < UINT32_MAX)
      missing_.erase(missing_.lower_bound(n), missing_.end());
    if (n < length) {
      std::erase_if(positions_, [&](auto& item) {
        auto i = indexKey(item.first);
        if (i == unknownLength || i < n) return false;
        writers_[item.second] = 0;
        arguments_.erase(item.second);
        entries_.erase(item.second);
        return true;
      });
    }
    length = n;
  }
  void copyRange(Fields& result, uint64_t first, uint64_t last, uint64_t dest) const {
    for (auto [i, reason] : missing_)
      if (i >= first && i < last) result.missing(dest + i - first, reason);
    each([&](const string& key, Ref writer, uint64_t child) {
      auto i = indexKey(key);
      if (i < first || i >= last) return;
      auto name = numericKey(dest + i - first);
      result.put(name, writer, child);
      if (auto range = argument(key)) result.argument(name, *range);
      if (auto pair = entry(key)) result.entry(name, *pair);
    });
  }
  void shift(int64_t offset, bool reverse = false) {
    Fields after;
    after.partial = std::move(partial);
    after.lengthSource = lengthSource;
    after.own = own;
    after.hasAccessors = hasAccessors;
    if (length != unknownLength) after.length = length + offset;
    for (auto [i, reason] : missing_) {
      if (int64_t(i) + offset < 0) continue;
      after.missing(reverse ? length - 1 - i : i + offset, reason);
    }
    ordered([&](auto& key, Ref ref, uint64_t child) {
      auto i = indexKey(key);
      if (i != unknownLength && int64_t(i) + offset < 0) return;
      auto dest = i == unknownLength ? key : numericKey(reverse ? length - 1 - i : i + offset);
      after.put(dest, ref, child, keySource(key));
      if (!enumerable(key)) after.enumerable(dest, false);
      if (!writable(key)) after.writable(dest, false);
      if (auto a = argument(key)) after.argument(dest, *a);
      if (auto pair = entry(key)) after.entry(dest, *pair);
    });
    *this = std::move(after);
  }
};

struct Observations {
  Refs writes;
  std::unordered_set<Ref> seen;
  bool cut = false;
  Unknown reason(bool known) const {
    if (cut) return Unknown::WindowInput;
    return known ? Unknown::None : Unknown::NativeGap;
  }
  void include(const Fields& fields) {
    for (auto ref : fields.writers())
      if (ref && seen.insert(ref).second) writes.push_back(ref);
    for (auto& p : fields.partial)
      if (seen.insert(p.writer).second) writes.push_back(p.writer);
  }
};

struct PropertyList {
  std::set<string> names;
  bool complete = true;
};

struct ApplyReads {
  uint32_t next = 0;
  size_t getters = 0;
  uint64_t count = unknownLength;
  Refs slots;
  ExpandedArguments expanded;
};

struct Boundary {
  Ref node = 0;
  Data name, receiver, actuals;
  uint32_t argc = 0;
  Ref thisArg = 0;
  Refs calls, args, literal;
  ExpandedArguments expanded;
  std::unique_ptr<ApplyReads> reads;
  Observations inputs;
  bool constructing = false, forwarded = false, invoked = false, positional = false;
  bool helperLength = false, copyProperties = false, initPacked = false;
  bool intrinsicApply = false;

  bool is(string_view label) const { return named(name, label); }
  bool applies() const { return intrinsicApply || is("apply"); }
  Bytes argument(size_t i) const {
    Cursor cur(actuals);
    while (cur.left()) {
      auto v = value(cur);
      if (!i--) return v;
    }
    return {};
  }
};

struct Mutation {
  enum { None, Global, Binding, Write, Delete, Getter, Hole, LengthRead, ViewRead, EntryRead } kind = None;
  Field field;
  uint32_t slot = 0;
  uint64_t child = 0, length = unknownLength;
  bool indexedView = false;
  Ref keySource = 0;
  Unknown inputGap = Unknown::None;
};

struct Activation {
  Ref last = 0, result = 0, receiver = 0;
  bool direct = false, checkpoint = false, forwarded = false, spread = false;
  bool applyGetter = false;
  bool argumentsModified = false;
  uint64_t spreadArray = 0;
  Ref spreadReceiver = 0;
  Unknown gap = Unknown::Frame;
  uint32_t argc = 0;
  Ref asyncWriter = 0;
  Refs args, stack, called, partialCall;
  std::vector<uint64_t> actualObjects;
  ExpandedArguments expanded;
  std::unordered_map<uint64_t, Ref> slots;
  Fields* mapped = nullptr;
  std::vector<Boundary> natives;
  Mutation mutation;

  void observeReturn(Ref index) {
    if (natives.empty()) called.push_back(index);
    else natives.back().calls.push_back(index);
  }
};

struct Flow {
  std::deque<Activation> frames;
  Memory memory;
  std::unordered_map<uint64_t, Ref> promises;
  std::unordered_map<uint32_t, Ref> scheduled;
  std::unordered_map<string, Ref> globals;
  std::map<std::pair<uint64_t, uint32_t>, Ref> bindings;
  std::unordered_map<uint64_t, Fields> properties;
  void materialize(Fields& fields, const string& key, Bytes result) {
    auto pair = fields.entry(key);
    auto id = identity(result);
    if (!pair || !id || className(result) != "Array") return;
    auto [it, fresh] = properties.try_emplace(id);
    if (fresh) {
      auto& items = it->second;
      items.own = true;
      items.length = 2;
      if (available(pair->key)) items.put(numericKey(0), pair->key);
      else items.missing(0, pair->key == outside ? Unknown::WindowInput : Unknown::NativeGap);
      items.put(numericKey(1), pair->value, pair->child);
      if (pair->range) items.argument(numericKey(1), pair->range);
    }
    fields.put(key, fields.get(key), id);
  }
  // Deleting a mapped index or making it read-only ends the alias. The
  // formal keeps its last value even if the property is created again.
  void detachArgument(Fields& fields, const string& key) {
    if (!fields.mapped(key)) return;
    fields.mapped(key, false);
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
      if (it->mapped != &fields) continue;
      // Untouched typed arguments already have a byte snapshot in expanded.
      if (!fields.argument(key)) it->slots[argumentSlot | indexKey(key)] = fields.get(key);
      break;
    }
  }
  bool spreadArgs(const Activation& caller, uint32_t argc, Ref& receiver,
                  Refs& args, ExpandedArguments& expanded) const {
    auto it = properties.find(caller.spreadArray);
    if (it == properties.end() || !it->second.own || it->second.length != argc ||
        argc > (1u << 20)) return false;
    for (uint32_t i = 0; i < argc; ++i) {
      auto key = numericKey(i);
      auto writer = it->second.get(key);
      if (!writer && it->second.missing(key) == Unknown::WindowInput) writer = outside;
      if (!writer) {
        args.clear();
        expanded = {};
        return false;
      }
      args.push_back(writer);
      if (auto range = it->second.argument(key)) expanded.set(i, *range);
    }
    receiver = caller.spreadReceiver;
    return true;
  }
  template<class ReadView, class ReadArgument>
  bool collect(Observations& inputs, uint64_t id, bool arrayOnly,
               const PropertyList* filter, ReadView readView, ReadArgument readArgument) const {
    bool known = true;
    std::vector<uint64_t> pending{id};
    std::unordered_set<uint64_t> seen;
    while (!pending.empty()) {
      auto object = pending.back();
      pending.pop_back();
      if (!seen.insert(object).second) continue;
      auto view = memory.views.find(object);
      bool typed = view != memory.views.end() && view->second.indexed;
      if (typed && !readView(object, view->second)) known = false;
      auto it = properties.find(object);
      if (it == properties.end()) {
        if (!typed) known = false;
        continue;
      }
      auto& fields = it->second;
      auto length = arrayOnly && object == id && fields.length == unknownLength
                        ? fields.arrayLikeLength : fields.length;
      if (!fields.own && !typed) known = false;
      if (arrayOnly && object == id && length == unknownLength) known = false;
      // Arrays serialize up to length, including trailing holes. The
      // caller already handles the outer join's (possibly borrowed) length.
      if (fields.length != unknownLength && (!arrayOnly || object != id)) {
        auto source = fields.lengthSource;
        if (source == outside) inputs.cut = true;
        else if (source && inputs.seen.insert(source).second) inputs.writes.push_back(source);
      }
      for (auto [i, reason] : fields.missing()) {
        if (i >= length) continue;
        if (length == unknownLength && filter && filter->complete &&
            !filter->names.contains(numericKey(i))) continue;
        if (reason == Unknown::WindowInput) inputs.cut = true;
        known = false;
      }
      if (fields.length == unknownLength && !arrayOnly) {
        for (auto& p : fields.partial) {
          if (!filter && !p.enumerable) continue;
          if (filter && filter->complete && std::none_of(filter->names.begin(), filter->names.end(),
              [&](const string& key) { return p.matches(key, key.size() / 2); })) continue;
          if (inputs.seen.insert(p.writer).second) inputs.writes.push_back(p.writer);
          if (p.child) pending.push_back(p.child);
          known = false;
        }
      }
      size_t count = 0;
      fields.each([&](auto& key, Ref ref, uint64_t child) {
        if (length != unknownLength || arrayOnly) {
          auto index = indexKey(key);
          if (index >= length) return;
          ++count;
        } else if (filter) {
          // A JSON property list includes specified non-enumerable fields.
          if (filter->complete && !filter->names.contains(key)) return;
        } else if (!fields.enumerable(key)) return;
        if (auto pair = fields.entry(key)) {
          if (pair->key == outside) inputs.cut = true;
          else if (pair->key && inputs.seen.insert(pair->key).second) inputs.writes.push_back(pair->key);
          ref = pair->value;
          child = pair->child;
          if (pair->range) {
            if (!readArgument(pair->range)) known = false;
            return;
          }
        }
        if (auto a = fields.argument(key)) {
          if (!readArgument(*a)) known = false;
        } else if (ref && inputs.seen.insert(ref).second) inputs.writes.push_back(ref);
        if (child) pending.push_back(child);
      });
      if (length != unknownLength && count != length) known = false;
    }
    std::sort(inputs.writes.begin(), inputs.writes.end());
    return known;
  }
  void observe(Observations& inputs, Bytes v) const {
    if (auto id = identity(v)) {
      auto it = properties.find(id);
      if (it != properties.end()) inputs.include(it->second);
    }
  }
};

struct CharRun {
  enum Pattern { Typed, Array, Codes } pattern = Typed;
  Ref first = 0;
  uint32_t count = 0;
  uint64_t start = 0;
  Access range{};
  Refs refs, reads;
};

struct Walk {
  enum Flag : uint8_t { Seen = 1, Input = 2, Constant = 4 };
  std::vector<uint8_t> flags;
  Ref root = 0;
  bool fold = false;
  std::unordered_map<Ref, CharRun> runs;
  std::unordered_map<Ref, Refs> selected;
  std::unordered_map<Ref, Unknown> gaps;
  Unknown reason(Ref ref, Unknown fallback) const {
    auto it = gaps.find(ref);
    return it == gaps.end() ? fallback : it->second;
  }
};

class Graph : public All {
  Trace& trace_;
  uint64_t maxNodes_;
  std::unordered_map<uint32_t, Flow> flows_;
  std::deque<Node> nodes_{{}};
  Refs edges_, scratch_, returns_;
  Data outputs_;
  std::unordered_map<Ref, string_view> summaries_;
  std::unordered_map<Ref, Access> accesses_;
  std::unordered_map<Ref, Transfer> transfers_;
  // Diagnostics unrelated to missing source elements, retained even if a
  // query selects only the fully observed part of a bulk operation.
  std::unordered_map<Ref, Unknown> transferBase_;
  // Array slots materialized by apply may each refer to different snapshots.
  std::unordered_map<Ref, std::map<uint64_t, ArgumentRange>> arraySources_;
  std::map<std::pair<uint32_t, uint64_t>, Ref> allocations_;
  std::unordered_map<Ref, std::vector<ByteSource>> reads_;
  std::unordered_map<Ref, std::vector<uint64_t>> observedStores_;
  std::map<std::pair<uint32_t, uint64_t>, uint64_t> buffers_;

  void access(Ref ref, string_view kind, uint64_t object, const View& view,
              uint64_t start, uint64_t count) {
    accesses_[ref] = {kind, object, view.store, view.offset + start, count};
  }

  Ref add(const Event& e, Edges inputs, Unknown unknown, bool native = false) {
    if (nodes_.size() > maxNodes_)
      throw Error("IR exceeds " + std::to_string(maxNodes_) +
                  " nodes, choose a window or raise max_nodes");
    auto& f = *e.frame;
    auto ref = Ref(nodes_.size());
    auto& n = nodes_.emplace_back(Node{e.index, e.stream->id, f.id, f.script, f.pc});
    n.unknown = unknown;
    n.native = native;
    require(inputs.size() <= UINT32_MAX - edges_.size(), "too many graph edges");
    n.first = uint32_t(edges_.size());
    for (Ref input : inputs) if (available(input)) edges_.push_back(input);
    n.count = uint32_t(edges_.size() - n.first);
    return ref;
  }

  void extend(Ref ref, Edges more) {
    if (!ref || more.empty()) return;
    auto& n = nodes_[ref];
    require(n.count + more.size() <= UINT32_MAX - edges_.size(), "too many graph edges");
    uint32_t at = uint32_t(edges_.size());
    for (uint32_t i = 0; i < n.count; ++i) edges_.push_back(edges_[n.first + i]);
    n.first = at;
    edges_.insert(edges_.end(), more.begin(), more.end());
    n.count += more.size();
  }

  void finishCalls(Activation& f) {
    extend(f.last, f.called);
    f.called.clear();
  }

  void save(Node& n, Bytes bytes, Bytes name = {}) {
    require(name.size() + bytes.size() <= UINT16_MAX &&
            name.size() + bytes.size() <= UINT32_MAX - outputs_.size(), "graph value limit");
    n.output = uint32_t(outputs_.size());
    n.size = uint16_t(name.size() + bytes.size());
    if (!name.empty()) outputs_.insert(outputs_.end(), name.begin(), name.end());
    if (!bytes.empty()) outputs_.insert(outputs_.end(), bytes.begin(), bytes.end());
  }

  void result(Ref ref, Bytes v, string_view op) {
    auto& n = nodes_[ref];
    save(n, v);
    n.constant = false;
    if (v.empty() || n.unknown != Unknown::None || !primitive(v)) return;
    Cursor cur(v);
    if (value(cur).size() != v.size()) return;
    if (oneOf(op, {"Zero", "One", "Int8", "Uint16", "Uint24", "Int32", "Double",
                   "True", "False", "Null", "String"})) {
      n.constant = true;
    } else if (n.count && n.count <= 2) {
      auto inputs = deps(n);
      auto& first = nodes_[inputs[0]];
      if (!first.constant) return;
      Bytes second;
      if (n.count == 2) {
        auto& other = nodes_[inputs[1]];
        if (!other.constant) return;
        second = valuesOf(other);
      }
      n.constant = fold(op, valuesOf(first), second, v);
    }
  }

  void op(const Event&, Flow&, Activation&);
  void native(const Event&, Flow&, Activation&);
  void literalArgs(const Event&, const Activation&, Boundary&) const;
  void nativeEnd(const Event&, Flow&, Activation&);
  bool summarize(const Event&, Flow&, Boundary&);
  bool array(const Event&, Flow&, Boundary&);
  bool collect(Flow& flow, Ref node, Observations& inputs, uint64_t object, bool join,
               const PropertyList* filter = nullptr) {
    return flow.collect(inputs, object, join, filter, [&](uint64_t, const View& v) {
      observedStores_[node].push_back(v.store);
      Refs refs;
      bool known = true;
      if (filter && filter->complete) {
        for (auto& key : filter->names) {
          auto i = indexKey(key);
          if (i < v.length() && v.covers(i * v.width, v.width) &&
              !readBytes(flow, node, v, i * v.width, v.width, refs)) known = false;
        }
      } else {
        if (v.bytes == unknownLength) return false;
        known = readBytes(flow, node, v, 0, v.bytes, refs);
      }
      for (auto ref : refs)
        if (inputs.seen.insert(ref).second) inputs.writes.push_back(ref);
      return known;
    }, [&](const ArgumentRange& arg) {
      Refs refs;
      auto gap = argumentBytes(node, *arg.bytes, arg.offset, 1, refs, false);
      if (gap == Unknown::WindowInput) inputs.cut = true;
      for (auto ref : refs)
        if (inputs.seen.insert(ref).second) inputs.writes.push_back(ref);
      return gap == Unknown::None;
    });
  }
  void propertyList(const Flow&, uint64_t, PropertyList&, Observations&) const;
  bool binary(const Event&, Flow&, Boundary&, uint64_t iterableList = 0);
  void possibleWrite(Flow&, Boundary&, uint64_t);
  std::pair<Ref, Ref> concatOperands(const Walk&, Ref) const;
  bool charRun(Walk&, Ref) const;
  bool selectBytes(Walk&, const Refs&) const;
  Unknown argumentBytes(Ref node, const ArgumentBytes& data, size_t first,
                        size_t count, Refs& inputs, bool singleAccess = true) {
    auto& v = data.view;
    if (singleAccess)
      access(node, count == 1 ? "read" : "read_range", data.object, v,
             first * v.width, count * v.width);
    else {
      auto& stores = observedStores_[node];
      if (stores.empty() || stores.back() != v.store) stores.push_back(v.store);
    }
    bool cut = false;
    bool complete = data.read(first, count, [&](uint64_t begin, uint64_t end, Ref writer) {
      if (inputs.empty() || inputs.back() != writer) inputs.push_back(writer);
      if (transfers_.contains(writer)) reads_[node].push_back({begin, end, writer});
    }, &cut);
    return cut ? Unknown::WindowInput : complete ? Unknown::None : Unknown::NativeGap;
  }
  bool readBytes(Flow& flow, Ref node, const View& v, uint64_t start, uint64_t count,
                 Refs& inputs) {
    return flow.memory.stores[v.store].ranges(v.offset + start, count,
        [&](uint64_t first, uint64_t last, Ref writer) {
          inputs.push_back(writer);
          if (transfers_.contains(writer)) reads_[node].push_back({first, last, writer});
        });
  }
  void schedule(const Event&, Flow&);
  void summarized(Boundary&, string_view, Edges, Unknown = Unknown::None);
  void enter(const Event&, Flow&);
  void leave(const Event&, Flow&);
  void commit(const Event&, Flow&, Activation&);
  Ref sourceRef(uint64_t event) const {
    if (!event) return outside;
    auto ref = find(event);
    require(ref, "missing forwarded event");
    return ref;
  }
  void noteArguments(Stream& s, uint32_t id, uint64_t start, bool retain,
                     Ref receiver, Edges args, const ExpandedArguments& expanded) const {
    auto note = [&](uint32_t slot, Ref ref) {
      if (!available(ref)) return;
      auto event = nodes_[ref].index;
      if (event < start || retain)
        s.cutArguments[id].push_back({slot, event < start ? 0 : event});
    };
    auto typed = [&](uint32_t slot, ArgumentRange range, uint32_t count) {
      auto& data = *range.bytes;
      auto& v = data.view;
      auto offset = v.offset + range.offset * v.width;
      auto& stores = flows_.at(s.id).memory.stores;
      auto store = stores.find(v.store);
      Stream::TypedArguments group{slot, count, v.width, data.object, v.store,
          store == stores.end() ? 0 : store->second.buffer, offset, {}};
      data.read(range.offset, count, [&](uint64_t first, uint64_t last, Ref writer) {
        auto event = nodes_[writer].index;
        group.sources.push_back({uint32_t(first - offset), uint32_t(last - offset),
                                 event < start ? 0 : event});
      });
      if (!group.sources.empty()) s.typedArguments[id].push_back(std::move(group));
    };
    if (expanded.receiver) typed(receiverSlot, expanded.receiver, 1);
    else note(receiverSlot, receiver);
    for (size_t i = 0; i < args.size();) {
      auto range = expanded.at(i);
      if (!range) {
        note(i, args[i]);
        ++i;
        continue;
      }
      size_t end = expanded.direct ? args.size() : i + 1;
      while (end < args.size()) {
        auto next = expanded.at(end);
        if (next.bytes != range.bytes || next.offset != range.offset + end - i) break;
        ++end;
      }
      typed(i, range, end - i);
      i = end;
    }
  }
  void restoreTyped(const Stream& s, uint32_t id, uint32_t argc, Ref& receiver,
                    Refs& args, ExpandedArguments& expanded) {
    auto it = s.typedArguments.find(id);
    if (it == s.typedArguments.end()) return;
    require(argc <= (1u << 20), "excessive typed argument count");
    args.resize(argc);
    for (auto& group : it->second) {
      auto slot = group.slot;
      bool self = slot == receiverSlot;
      require(self ? group.count == 1 : slot < argc && group.count <= argc - slot,
              "typed argument outside call");
      auto size = uint64_t(group.width) * group.count;
      View view{group.store, group.offset, size, group.width, true};
      auto data = std::make_shared<ArgumentBytes>(ArgumentBytes{group.object, view, {}});
      if (group.buffer) buffers_[{s.id, group.store}] = group.buffer;
      // Keep a live representative for materialized arguments. The byte
      // snapshot, not that single reference, determines the actual edges.
      for (auto [first, last, event] : group.sources) {
        auto ref = event ? sourceRef(event) : 0;
        data->ranges.push_back({group.offset + first, group.offset + last, ref});
        for (auto k = first / group.width; k <= (last - 1) / group.width; ++k) {
          auto& current = self ? receiver : args[slot + k];
          if (ref || !available(current)) current = ref ? ref : outside;
        }
      }
      if (self) expanded.receiver = {data, 0};
      else if (!slot && group.count == argc) expanded.direct = data;
      else for (uint32_t k = 0; k < group.count; ++k) expanded.set(slot + k, {data, k});
    }
  }
  void applyCut(Activation& f, const Stream& s, uint32_t frame) {
    restoreTyped(s, frame, f.argc, f.receiver, f.args, f.expanded);
    auto it = s.cutArguments.find(frame);
    if (it == s.cutArguments.end()) return;
    for (auto [slot, event] : it->second) {
      if (slot == receiverSlot) {
        if (!available(f.receiver)) f.receiver = sourceRef(event);
      } else if (slot < f.argc && (slot >= f.args.size() || !f.args[slot])) {
        if (!event) f.slots[argumentSlot | slot] = outside;
        else if (f.argc <= (1u << 20)) {
          f.args.resize(f.argc);
          f.args[slot] = sourceRef(event);
        }
      }
    }
  }

 public:
  static constexpr bool checkArguments = true;
  Graph(Trace& t, uint64_t maxNodes) : trace_(t), maxNodes_(maxNodes) {
    require(maxNodes && maxNodes < UINT32_MAX, "max_nodes must be in [1, 4294967294]");
  }

  size_t size() const { return nodes_.size() - 1; }
  const Node& node(Ref r) const { return nodes_.at(r); }
  const Refs& returns() const { return returns_; }

  void noteCut(Stream& s, uint64_t start, bool entering) const {
    auto& frames = flows_.at(s.id).frames;
    for (size_t i = entering ? frames.size()-1 : 0; i < frames.size(); ++i) {
      auto& f = frames[i];
      if (!f.forwarded && !f.spread && f.gap != Unknown::NativeGap) continue;
      noteArguments(s, s.frames[i].id, start, entering, f.receiver, f.args, f.expanded);
    }
  }
  // JS frames and native invocations share the stream's monotone id space.
  // Keep only positional evidence, never the values from before the window.
  void noteNativeCut(Stream& s, uint64_t start) const {
    auto& f = flows_.at(s.id).frames.back();
    auto& call = f.natives.back();
    if (!call.positional || call.argc > (1u << 20)) return;
    noteArguments(s, s.natives.back().id, start, f.natives.size() > 1 || f.spreadArray,
                  call.thisArg, call.args, call.expanded);
  }
  Edges deps(const Node& n) const { return Edges(edges_).subspan(n.first, n.count); }
  Bytes valuesOf(const Node& n, Bytes* name = nullptr) const {
    auto b = Bytes(outputs_).subspan(n.output, n.size);
    if (!n.native || b.empty()) return b;
    Cursor cur(b);
    auto label = value(cur);
    if (name) *name = label;
    return cur.take(cur.left());
  }

  void start(Trace&, Stream& s) {
    auto& frames = flows_[s.id].frames;
    frames.resize(s.frames.size());
    for (auto& f : frames) f.checkpoint = true;
    size_t i = 0;
    for (auto n : s.natives) {
      while (i < s.frames.size() && s.frames[i].id != n.frame) ++i;
      require(i < s.frames.size(), "missing frame in checkpoint");
      frames[i].natives.emplace_back();
    }
    for (size_t j = 0; j < frames.size(); ++j) {
      auto& prior = s.frames[j];
      auto& f = frames[j];
      f.argc = prior.argc;
      for (auto slot : prior.assigned) {
        if (slot == returnSlot) f.result = outside;
        else f.slots[slot] = outside;
      }
      if (!prior.caller || !j) continue;
      if (!frames[j-1].natives.empty()) f.gap = Unknown::NativeGap;
      else if (prior.direct) f.gap = Unknown::WindowInput;
      applyCut(f, s, prior.id);
    }
  }

  void record(const Event&);
  void end(Trace&);
  Ref find(uint64_t id) const;
  Walk walk(uint64_t sink, std::span<const uint64_t> inputs, bool fold) const;
  string taint(const Walk&) const;
  string ir(Ref ref, const Walk* walk = nullptr) const;
};

}  // namespace ruyijs::bytecode::offline
