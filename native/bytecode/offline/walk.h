#pragma once

#include "concat.h"

namespace ruyijs::bytecode::offline {

inline Ref Graph::find(uint64_t id) const {
  auto it = std::lower_bound(nodes_.begin() + 1, nodes_.end(), id,
                             [](const Node& n, uint64_t key) { return n.index < key; });
  return it != nodes_.end() && it->index == id ? Ref(it - nodes_.begin()) : 0;
}

inline Walk Graph::walk(uint64_t sink, std::span<const uint64_t> inputs, bool fold) const {
  Ref root = sink ? find(sink) : returns_.empty() ? 0 : returns_.back();
  if (!sink && !root && trace_.window) root = Ref(size());
  require(root, "choose the index of an op or native event in the selected window");
  Walk walk{{}, root, fold, {}};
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
  Refs stack{root};
  while (!stack.empty()) {
    auto ref = stack.back();
    stack.pop_back();
    if (flags[ref] & Walk::Seen) continue;
    flags[ref] |= Walk::Seen;
    if ((flags[ref] & Walk::Input) || (fold && (flags[ref] & Walk::Constant))) continue;
    auto d = fold && charRun(walk, ref) ? Edges(walk.runs.at(ref).refs) : deps(nodes_[ref]);
    stack.insert(stack.end(), d.begin(), d.end());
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
  list(",\"unknown\":[", [&](Ref i) { return nodes_[i].unknown != Unknown::None; });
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
    for (auto dep : run ? Edges(run->refs) : deps(n)) {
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
  if (n.unknown != Unknown::None) j.raw(",\"unknown\":").str(reasons[unsigned(n.unknown)]);
  j.raw("}");
  return std::move(j.data);
}

}  // namespace ruyijs::bytecode::offline
