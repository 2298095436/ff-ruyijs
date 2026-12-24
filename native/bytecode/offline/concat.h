#pragma once

#include "flow.h"

namespace ruyijs::bytecode::offline {

// Collapse only the displayed walk. The original graph remains available to
// taint, random access and queries with an explicit stop inside the loop.
inline bool Graph::charRun(Walk& walk, Ref root) const {
  auto& end = nodes_[root];
  if (end.native || end.count != 2 || end.unknown != Unknown::None ||
      !tagged(valuesOf(end), Tag::String)) return false;
  auto& s = trace_.streams.at(end.stream);
  auto op = [&](Ref ref) -> string_view {
    auto& n = nodes_[ref];
    if (n.native || n.frame != end.frame || n.unknown != Unknown::None ||
        (walk.flags[ref] & Walk::Input)) return {};
    return s.dict[s.script(n.script).code[n.pc]].name;
  };
  if (op(root) != "Add") return false;
  auto strip = [&](Ref ref) {
    while (nodes_[ref].count == 1 && oneOf(op(ref), {"GetLocal", "SetLocal", "InitLexical",
             "CheckLexical", "GetArg", "GetFrameArg", "SetArg", "GetAliasedVar", "SetAliasedVar"})) {
      auto next = deps(nodes_[ref])[0];
      if (next >= ref) break;
      ref = next;
    }
    return ref;
  };
  auto length = [&](Ref ref) {
    auto output = valuesOf(nodes_[ref]);
    return tagged(output, Tag::String) ? load<uint32_t>(output.data()+1) : UINT32_MAX;
  };
  // Follow only wrappers that forwarded a single target return. An
  // explicit stop on a wrapper or argument initializer must stay visible.
  auto character = [&](Ref call) -> Ref {
    if (op(call) != "Call" || nodes_[call].count != 1) return 0;
    auto r = deps(nodes_[call])[0];
    while (r > call && nodes_[r].frame == end.frame && nodes_[r].count == 1 &&
           nodes_[r].unknown == Unknown::None && !(walk.flags[r] & Walk::Input)) {
      auto it = summaries_.find(r);
      if (it == summaries_.end()) break;
      if (it->second == "String.fromCharCode") return r;
      if (!oneOf(it->second, {"Function.call", "Function.apply"})) break;
      auto next = deps(nodes_[r])[0];
      if (next <= r) break;
      r = next;
    }
    return 0;
  };
  Ref at = root, base = 0, prefix = 0;
  CharRun run;
  std::unordered_set<Ref> seen;
  while (at && nodes_[at].pc == end.pc && op(at) == "Add" && nodes_[at].count == 2) {
    auto pair = deps(nodes_[at]);
    auto left = pair[0], right = strip(pair[1]);
    if (left >= at || length(left) == UINT32_MAX || length(at) != length(left) + 1) break;
    auto native = character(right);
    if (!native) break;
    auto elem = strip(deps(nodes_[native])[0]);
    // apply(null, [code]) records the array initializer as the slot's
    // writer. Ignore the allocation only for a fresh single-element literal.
    if (op(elem) == "InitElemArray" && nodes_[elem].count == 2) {
      auto init = deps(nodes_[elem]);
      if (op(init[0]) != "NewArray" || nodes_[init[0]].count) break;
      elem = strip(init[1]);
    }
    auto ch = valuesOf(nodes_[native]);
    double code;
    if (!completeString(ch) || ch[5] != 1 ||
        !number(valuesOf(nodes_[elem]), code) ||
        load<uint16_t>(ch.data()+6) != uint16_t(toUint32(code))) break;
    if (walk.flags[elem] & Walk::Constant) {
      auto n = natural(valuesOf(nodes_[elem]));
      if (n > UINT16_MAX || (run.count && (run.pattern != CharRun::Codes || n + 1 != run.start)))
        break;
      run.pattern = CharRun::Codes;
      run.start = n;
    } else {
      if (op(elem) != "GetElem") break;
      auto data = deps(nodes_[elem]);
      if (data.size() < 3 || !(walk.flags[data[1]] & Walk::Constant)) break;
      auto array = strip(data[0]);
      auto object = valuesOf(nodes_[array]);
      if (!identity(object) || (run.count && array != base)) break;
      base = array;
      auto access = accesses_.find(elem);
      if (access == accesses_.end()) {
        auto i = natural(valuesOf(nodes_[data[1]]));
        if (className(object) != "Array" || i >= UINT32_MAX ||
            (run.count && (run.pattern != CharRun::Array || i + 1 != run.start))) break;
        run.pattern = CharRun::Array;
        run.start = i;
      } else {
        auto& read = access->second;
        if (read.kind != "read" || identity(object) != read.object) break;
        if (!run.count) {
          run.range = read;
          run.range.kind = "read_range";
        } else {
          if (run.pattern != CharRun::Typed || read.store != run.range.store ||
              read.object != run.range.object || read.offset + read.bytes != run.range.offset) break;
          run.range.offset = read.offset;
          run.range.bytes += read.bytes;
        }
        run.reads.push_back(elem);
      }
      for (auto writer : data.subspan(2))
        if (seen.insert(writer).second) run.refs.push_back(writer);
    }
    ++run.count;
    run.first = at;
    prefix = left;
    at = strip(left);
  }
  if (run.count < 3) return false;
  if (base) run.refs.push_back(base);
  run.refs.push_back(prefix);
  std::reverse(run.refs.begin(), run.refs.end());
  walk.runs.emplace(root, std::move(run));
  return true;
}

}  // namespace ruyijs::bytecode::offline
