#pragma once

#include "concat.h"

namespace ruyijs::bytecode::offline {

inline Ref Graph::find(uint64_t id) const {
  auto it = std::lower_bound(nodes_.begin() + 1, nodes_.end(), id,
                             [](const Node& n, uint64_t key) { return n.index < key; });
  return it != nodes_.end() && it->index == id ? Ref(it - nodes_.begin()) : 0;
}

// A copy is one native event even when it spans many different writers.
// Project only the requested output bytes back through the copy's snapshot.
// Aggregate requests before pruning so disjoint reads can share a producer.
inline bool Graph::selectBytes(Walk& walk, const Refs& loads) const {
  std::vector<ByteSource> pending;
  auto select = [&](Ref writer) -> Refs& {
    auto [it, added] = walk.selected.try_emplace(writer);
    if (added) {
      auto d = deps(nodes_[writer]);
      size_t n = std::min(d.size(), transfers_.at(writer).context);
      it->second.assign(d.begin(), d.begin()+n);
      if (auto base = transferBase_.find(writer); base != transferBase_.end())
        walk.gaps.emplace(writer, base->second);
    }
    return it->second;
  };
  auto allocation = [&](uint32_t stream, uint64_t store) {
    // After an overwrite even the upstream allocations are needed only
    // for their identity. Add contents back solely for requested ranges.
    while (store) {
      auto it = allocations_.find({stream, store});
      if (it == allocations_.end() || it->second == walk.root ||
          walk.selected.contains(it->second) || (walk.flags[it->second] & Walk::Input)) break;
      select(it->second);
      store = transfers_.at(it->second).source;
    }
  };
  for (auto r : loads) {
    if (auto it = observedStores_.find(r); it != observedStores_.end()) {
      for (auto store : it->second) allocation(nodes_[r].stream, store);
    } else allocation(nodes_[r].stream, accesses_.at(r).store);
    auto it = reads_.find(r);
    if (it != reads_.end()) pending.insert(pending.end(), it->second.begin(), it->second.end());
  }
  std::set<std::tuple<Ref, uint64_t, uint64_t>> seen;
  while (!pending.empty()) {
    auto [begin, end, writer] = pending.back();
    pending.pop_back();
    if ((walk.flags[writer] & Walk::Input) || writer == walk.root ||
        !seen.emplace(writer, begin, end).second) continue;
    auto& t = transfers_.at(writer);
    auto& dst = accesses_.at(writer);
    auto offset = dst.offset;
    if (begin < offset || end <= begin) continue;
    if (t.source) allocation(nodes_[writer].stream, t.source);
    auto& refs = select(writer);
    auto args = arraySources_.find(writer);
    t.project(begin - offset, end - offset, dst.bytes, [&](uint64_t first, uint64_t last) {
      auto it = std::lower_bound(t.ranges.begin(), t.ranges.end(), first,
          [](const ByteSource& range, uint64_t pos) { return range.last <= pos; });
      for (; it != t.ranges.end() && it->first < last; ++it) {
        if (!available(it->writer)) {
          auto& gap = walk.gaps.at(writer);
          gap = withGap(gap, it->writer == outside ? Unknown::WindowInput : Unknown::NativeGap);
          continue;
        }
        if (args != arraySources_.end() && args->second.contains(it->first)) {
          auto& arg = args->second.at(it->first);
          allocation(nodes_[writer].stream, arg.bytes->view.store);
          bool cut = false;
          if (!arg.bytes->read(arg.offset, 1, [&](uint64_t a, uint64_t b, Ref r) {
            refs.push_back(r);
            if (transfers_.contains(r)) pending.push_back({a, b, r});
          }, &cut)) {
            auto& gap = walk.gaps.at(writer);
            gap = withGap(gap, cut ? Unknown::WindowInput : Unknown::NativeGap);
          }
          continue;
        }
        auto r = it->writer;
        refs.push_back(r);
        if (t.source && transfers_.contains(r))
          pending.push_back({std::max(first, it->first), std::min(last, it->last), r});
      }
    });
  }
  for (auto& [ref, selected] : walk.selected) {
    std::unordered_set<Ref> keep(selected.begin(), selected.end());
    selected.clear();
    for (auto r : deps(nodes_[ref]))
      if (keep.erase(r)) selected.push_back(r);
  }
  return !walk.selected.empty();
}

inline Walk Graph::walk(uint64_t sink, std::span<const uint64_t> inputs, bool fold) const {
  Ref root = sink ? find(sink) : returns_.empty() ? 0 : returns_.back();
  if (!sink && !root && trace_.window) root = Ref(size());
  require(root, "choose the index of an op or native event in the selected window");
  Walk walk{{}, root, fold, {}, {}, {}};
  auto& flags = walk.flags;
  flags.resize(nodes_.size());
  for (auto id : inputs) {
    auto ref = find(id);
    if (!ref) throw Error("unknown source index " + std::to_string(id));
    flags[ref] = Walk::Input;
  }
  // A user-designated input blocks propagation even when its value was
  // constant. Only earlier, already-proven constants are eligible.
  for (Ref i = 1; i < nodes_.size(); ++i) {
    auto& n = nodes_[i];
    if (!n.constant || flags[i]) continue;
    auto d = deps(n);
    if (std::all_of(d.begin(), d.end(), [&](Ref ref) { return flags[ref] & Walk::Constant; }))
      flags[i] = Walk::Constant;
  }
  Refs loads, visited;
  auto visit = [&](bool project) {
    Refs stack{root};
    while (!stack.empty()) {
      auto ref = stack.back();
      stack.pop_back();
      if (flags[ref] & Walk::Seen) continue;
      flags[ref] |= Walk::Seen;
      if (!transfers_.empty()) visited.push_back(ref);
      if ((flags[ref] & Walk::Input) || (fold && (flags[ref] & Walk::Constant))) continue;
      auto d = deps(nodes_[ref]);
      if (fold && (project ? walk.runs.contains(ref) : charRun(walk, ref))) {
        auto& run = walk.runs.at(ref);
        d = run.refs;
        loads.insert(loads.end(), run.reads.begin(), run.reads.end());
      } else if (!transfers_.empty()) {
        if (project) {
          if (auto it = walk.selected.find(ref); it != walk.selected.end()) d = it->second;
        }
        auto it = accesses_.find(ref);
        if ((it != accesses_.end() && oneOf(it->second.kind, {"read", "read_range"})) ||
            observedStores_.contains(ref))
          loads.push_back(ref);
      }
      stack.insert(stack.end(), d.begin(), d.end());
    }
  };
  visit(false);
  // An array element feeding a bulk copy can itself be a read from a
  // different copy. Discard its demand if its output was just excluded.
  while (!loads.empty() && selectBytes(walk, loads)) {
    auto previous = loads.size();
    for (auto ref : visited) flags[ref] &= ~Walk::Seen;
    visited.clear();
    loads.clear();
    visit(true);
    if (loads.size() >= previous) break;
    if (!loads.empty()) {
      walk.selected.clear();
      walk.gaps.clear();
    }
  }
  return walk;
}

inline string Graph::taint(const Walk& walk) const {
  Json j;
  j.raw("{\"sink\":").num(nodes_[walk.root].index);
  auto list = [&](string_view key, auto include) {
    j.raw(key);
    bool comma = false;
    for (Ref i = 1; i < nodes_.size(); ++i)
      if ((walk.flags[i] & Walk::Seen) && include(i)) {
        j.comma(comma).num(nodes_[i].index);
        comma = true;
      }
    j.raw("]");
  };
  list(",\"reached\":[", [&](Ref i) { return walk.flags[i] & Walk::Input; });
  list(",\"unknown\":[", [&](Ref i) { return walk.reason(i, nodes_[i].unknown) != Unknown::None; });
  list(",\"dependencies\":[", [](Ref) { return true; });
  j.raw("}");
  return std::move(j.data);
}

inline string Graph::ir(Ref ref, const Walk* walk) const {
  auto& n = nodes_.at(ref);
  auto& s = trace_.streams.at(n.stream);
  auto& script = s.script(n.script);
  auto* op = n.native ? nullptr : &s.dict[script.code.at(n.pc)];
  bool input = walk && (walk->flags[ref] & Walk::Input);
  bool constant = walk ? walk->flags[ref] & Walk::Constant : n.constant;
  bool collapse = constant && walk && walk->fold;
  const CharRun* run = nullptr;
  if (walk && !walk->runs.empty()) {
    auto it = walk->runs.find(ref);
    if (it != walk->runs.end()) run = &it->second;
  }
  string_view name = input ? "Input" : collapse ? "Const" : n.native ? "Native" : string_view(op->name);
  if (run) name = "CharCodeConcat";
  Json j;
  j.raw("{\"id\":").num(n.index).raw(",\"stream\":").num(n.stream)
      .raw(",\"frame\":").num(n.frame).raw(",\"script\":").num(n.script)
      .raw(",\"pc\":").num(n.pc == noPc ? -1 : int64_t(n.pc))
      .raw(",\"op\":").str(name).raw(",\"inputs\":[");
  if (!input && !collapse) {
    bool comma = false;
    auto edges = run ? Edges(run->refs) : deps(n);
    if (walk) {
      auto it = walk->selected.find(ref);
      if (it != walk->selected.end()) edges = it->second;
    }
    for (auto dep : edges) {
      j.comma(comma).num(nodes_[dep].index);
      comma = true;
    }
  }
  Bytes label;
  auto output = valuesOf(n, &label);
  j.raw("],\"outputs\":").list(output);
  if (!n.native) label = script.atom(n.pc);
  if (!label.empty() && !tagged(label, Tag::Null)) j.raw(",\"operand\":").js(label);
  else if (op && op->length > 1)
    j.raw(",\"operand\":").immediate(Bytes(script.code).subspan(n.pc + 1, op->length - 1));
  if (constant) j.raw(",\"constant\":").js(output);
  if (auto it = summaries_.find(ref); it != summaries_.end())
    j.raw(",\"summary\":").str(it->second);
  if (run) {
    j.raw(",\"count\":").num(run->count).raw(",\"first\":").num(nodes_[run->first].index)
        .raw(",\"summary\":\"String.fromCharCode\"");
    if (run->pattern == CharRun::Array) j.raw(",\"start_index\":").num(run->start);
    if (run->pattern == CharRun::Codes) j.raw(",\"start_code\":").num(run->start);
  }
  if (auto it = accesses_.find(ref); (run && run->pattern == CharRun::Typed) || it != accesses_.end()) {
    auto& a = run ? run->range : it->second;
    j.raw(",\"memory\":{\"kind\":").str(a.kind).raw(",\"object\":").num(a.object)
        .raw(",\"offset\":").num(a.offset);
    if (a.bytes != unknownLength) j.raw(",\"bytes\":").num(a.bytes);
    if (auto b = buffers_.find({n.stream, a.store}); b != buffers_.end())
      j.raw(",\"buffer\":").num(b->second);
    j.raw("}");
  }
  auto reason = walk ? walk->reason(ref, n.unknown) : n.unknown;
  if (reason != Unknown::None) j.raw(",\"unknown\":").str(reasons[unsigned(reason)]);
  j.raw("}");
  return std::move(j.data);
}

}  // namespace ruyijs::bytecode::offline
