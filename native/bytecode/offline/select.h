#pragma once

#include "index.h"
#include "flow.h"

namespace ruyijs::bytecode::offline {

inline std::vector<Call> Index::find(Trace& t, const Query& q, bool select) {
  require(!q.range(), "choose a call or a range");
  require(!q.task || t.tasks.contains(q.task), "unknown task");
  require(q.minOps <= q.maxOps, "invalid instruction limits");
  auto limit = select ? (q.occurrence ? q.occurrence : 2) : q.limit;
  require(limit <= 1000000, "window result limit exceeds 1000000");
  auto better = [select](const Call& a, const Call& b) {
    if (!select && a.ops != b.ops) return a.ops > b.ops;
    return a.first < b.first;
  };
  std::vector<Call> result;
  std::set<Key> functions;
  if (!q.function.empty()) {
    Json name;
    name.str(q.function);
    for (auto& [sid, s] : t.streams)
      for (auto& [id, script] : s.scripts)
        if (Json().js(script.name).data == name.data) functions.emplace(sid, id);
  }
  calls([&](const Call& c) {
    if (!limit || c.ops < q.minOps || c.ops > q.maxOps ||
        (q.stream && c.stream != q.stream) || (q.frame && c.frame != q.frame) ||
        (q.script && c.script != q.script) ||
        (!q.function.empty() && !functions.contains({c.stream, c.script}))) return;
    if (q.tasks || q.task) {
      // Task windows start at their entry frames. An explicit call
      // selector can also look for a nested function within that task.
      bool nested = q.frame || q.script || !q.function.empty();
      if (!c.task || ((q.tasks || !nested) && c.parent != c.task)) return;
      auto it = t.tasks.find(c.task);
      if (it == t.tasks.end()) return;
      if (q.task && q.task != c.task &&
          !(it->second.resume && it->second.parent == q.task)) return;
    }
    if (result.size() == limit) {
      if (!better(c, result.front())) return;
      std::pop_heap(result.begin(), result.end(), better);
      result.pop_back();
    }
    result.push_back(c);
    std::push_heap(result.begin(), result.end(), better);
  });
  std::sort_heap(result.begin(), result.end(), better);
  for (auto& c : result)
    require(c.first && c.first < c.last && c.last <= h_.events &&
            t.streams.contains(c.stream) && t.streams.at(c.stream).scripts.contains(c.script),
            "invalid indexed call");
  return result;
}

inline Window Index::resolve(Trace& t, const Query& q) {
  if (q.call()) {
    auto list = find(t, q, true);
    require(!list.empty() && q.occurrence <= list.size(), "call or task window not found");
    require(q.occurrence || list.size() == 1,
            "multiple matching calls: specify --stream, --frame or --occurrence");
    auto& c = list[q.occurrence ? q.occurrence - 1 : 0];
    return {c.stream, c.first, c.last, 0, 0};
  }
  require(q.stream || t.streams.size() == 1, "choose --stream for a multi-stream range");
  auto sid = q.stream ? q.stream : t.streams.begin()->first;
  require(t.streams.contains(sid), "unknown stream");
  if (q.startOp || q.count) {
    require(!q.first && !q.last && q.startOp && q.count && q.startOp <= h_.events &&
            q.count <= h_.events - q.startOp + 1,
            "use --start-op and --count for a valid instruction window");
    return {sid, 0, 0, q.startOp, q.count};
  }
  auto first = q.first ? q.first : 1;
  auto last = q.last ? q.last : h_.events;
  require(first <= last && last <= h_.events, "event range outside recording");
  return {sid, first, last, 0, 0};
}

// Direct queries and standalone windows expose the same dictionary, including
// suspended callers at the start and ancestors from other worker streams.
struct WindowReferences {
  std::unordered_set<uint32_t> scripts, ancestors;

  void frame(const Frame& f) {
    scripts.insert(f.script);
    ancestors.insert(f.parent);
  }

  void include(const Event& e) {
    auto& r = e.record;
    switch (r.kind) {
      case Kind::Source:
      case Kind::Task: ancestors.insert(r.body().get<uint32_t>()); break;
      case Kind::Script: scripts.insert(r.body().get<uint32_t>()); break;
      case Kind::Enter: frame(*e.frame); break;
      default: break;
    }
  }

  void restrictTables(Trace& t, Stream& s) {
    for (auto id : scripts) ancestors.insert(s.script(id).source);
    std::vector<uint32_t> pending(ancestors.begin(), ancestors.end());
    while (!pending.empty()) {
      auto id = pending.back();
      pending.pop_back();
      if (!id) continue;
      auto parent = t.tasks.contains(id) ? t.tasks.at(id).parent : t.sources.at(id).parent;
      if (parent && ancestors.insert(parent).second) pending.push_back(parent);
    }
    auto unused = [&](uint32_t id) { return !ancestors.contains(id); };
    std::erase_if(t.taskOrder, unused);
    std::erase_if(t.sourceOrder, unused);
    std::erase_if(t.sources, [&](auto& pair) { return unused(pair.first); });
    std::erase_if(t.tasks, [&](auto& pair) { return unused(pair.first); });
    std::erase_if(t.scriptOrder, [&](auto key) {
      return key.first != s.id || !scripts.contains(key.second);
    });
    for (auto& [sid, stream] : t.streams) {
      if (sid != s.id) stream.scripts.clear();
      else std::erase_if(stream.scripts, [&](auto& pair) { return !scripts.contains(pair.first); });
    }
  }
};

// A long-running callee may already be active at the warm-up checkpoint.
// Use monotone stream ids to revisit just the stride containing its entry
// and one preceding stride, without replaying the intervening function body.
inline void Index::recoverArguments(File& file, Trace& t, Stream& s, uint32_t priorId) {
  std::set<uint32_t> parents;
  for (auto& n : s.natives) parents.insert(n.frame);
  for (auto& f : s.frames)
    if (f.pc != noPc && s.dict[f.entry->code[f.pc]].name == "SpreadCall") parents.insert(f.id);
  std::map<uint32_t, Frame*> targets;
  for (auto& f : s.frames)
    if (f.id <= priorId && f.caller && (parents.contains(f.caller) || h_.version == 1))
      targets.emplace(f.id, &f);
  if (targets.empty()) return;
  std::vector<const BlockRow*> checkpoints;
  for (auto& r : rows_)
    if (r.block.stream == s.id && r.state != UINT64_MAX) checkpoints.push_back(&r);
  auto lastId = [&](const BlockRow* row) {
    Cursor c(Bytes(states_).subspan(row->state));
    return c.get<uint32_t>();
  };
  auto frames = std::move(s.frames);
  auto natives = std::move(s.natives);
  auto args = s.args;
  auto ops = s.ops;
  auto last = s.lastId;
  std::array<uint8_t, kBlockBytes> buffer;
  while (!targets.empty()) {
    auto stop = std::lower_bound(checkpoints.begin(), checkpoints.end(), targets.begin()->first,
        [&](auto r, uint32_t id) { return lastId(r) < id; });
    require(stop != checkpoints.end() && stop != checkpoints.begin(), "missing entry checkpoint");
    auto begin = *(stop - std::min<ptrdiff_t>(stop - checkpoints.begin(), 2));
    s.frames.clear();
    s.natives.clear();
    Cursor checkpoint(Bytes(states_).subspan(begin->state));
    restore(s, checkpoint);
    Graph context(t, UINT32_MAX - 1);
    context.start(t, s);
    auto limit = lastId(*stop);
    for (auto r = begin; r != *stop && !targets.empty() && targets.begin()->first <= limit; ++r) {
      if (r->block.stream != s.id) continue;
      file.seek(r->offset);
      auto b = file.get<Block>();
      require(!std::memcmp(&b, &r->block, sizeof(b)), "index block mismatch");
      file.read(buffer.data(), b.bytes);
      s.ops = r->ops;
      auto index = r->events;
      Cursor block({buffer.data(), b.bytes});
      while (block.left()) {
        auto rec = Record::next(block);
        if (!rec.event()) continue;
        Event e{rec, ++index, &s};
        t.decode(e);
        context.record(e);
        if (rec.kind == Kind::Enter && e.frame->id == targets.begin()->first) {
          auto& prior = *targets.begin()->second;
          require(prior.script == e.frame->script && prior.caller == e.frame->caller,
                  "inconsistent entry checkpoint");
          prior.argc = e.frame->argc;
          prior.direct = e.frame->direct;
          context.noteCut(s, index, true);
          targets.erase(targets.begin());
          if (targets.empty() || targets.begin()->first > limit) break;
        }
        if (rec.kind == Kind::Leave) s.frames.pop_back();
      }
    }
    require(targets.empty() || targets.begin()->first > limit, "missing frame entry");
  }
  s.frames = std::move(frames);
  s.natives = std::move(natives);
  s.args = args;
  s.ops = ops;
  s.lastId = last;
}

// Each restart stack is scoped to a single stream. File event ids are
// global, so reset the counter from the directory even after skipping
// interleaved blocks. The visitor receives no warm-up events.
template <class Visitor>
Pass Index::read(File& file, Trace& t, Window w, Visitor& out) {
  auto& s = t.streams.at(w.stream);
  const BlockRow* begin = nullptr;
  const BlockRow* previous = nullptr;
  for (auto& r : rows_) {
    if (r.block.stream != w.stream || r.state == UINT64_MAX) continue;
    if (w.startOp ? r.ops >= w.startOp : r.events >= w.first) break;
    previous = begin;
    begin = &r;
  }
  if (!begin && !w.startOp)
    for (auto& r : rows_)
      if (r.block.stream == w.stream) { begin = &r; break; }
  require(begin && begin->state < states_.size(), "no matching blocks");
  if constexpr (Visitor::checkArguments) {
    // Include one preceding checkpoint so a cut near a block boundary
    // still sees the call operands. Each stride is at most 1 MiB per stream.
    if (previous && (t.header.options & Natives)) begin = previous;
  }
  Cursor state(Bytes(states_).subspan(begin->state));
  restore(s, state);
  auto priorId = s.lastId;
  t.window = s.id;
  t.status = "reading";
  WindowReferences refs;
  std::unique_ptr<Graph> context;
  uint64_t first = 0;
  if constexpr (Visitor::checkArguments) {
    if ((t.header.options & Natives) && (t.header.options & Force)) {
      context = std::make_unique<Graph>(t, UINT32_MAX - 1);
      context->start(t, s);
    }
  }
  std::array<uint8_t, kBlockBytes> buffer;
  bool started = false, done = false;
  for (auto r = begin; !done && r != rows_.data() + rows_.size(); ++r) {
    if (!w.startOp && r->events >= w.last) break;
    if (r->block.stream != w.stream) continue;
    file.seek(r->offset);
    auto b = file.get<Block>();
    require(!std::memcmp(&b, &r->block, sizeof(b)), "index block mismatch");
    file.read(buffer.data(), b.bytes);
    s.ops = r->ops;
    s.sequence = b.sequence + 1;
    auto index = r->events;
    Cursor block({buffer.data(), b.bytes});
    bool counted = false;
    while (block.left()) {
      auto rec = Record::next(block);
      if (!rec.event()) continue;
      ++index;
      if (w.startOp ? (rec.kind == Kind::Op && s.ops >= w.startOp - 1 + w.count)
                    : index > w.last) {
        done = true;
        break;
      }
      if (!started && (w.startOp ? rec.kind == Kind::Op && s.ops == w.startOp - 1
                                 : index >= w.first)) {
        started = true;
        first = index;
        if (s.frames.empty()) context.reset();
        if (context && priorId) recoverArguments(file, t, s, priorId);
        Data{}.swap(states_);
        if (context) context->noteCut(s, first, false);
        for (auto& f : s.frames) refs.frame(f);
        out.start(t, s);
      }
      Event e;
      e.record = rec;
      e.stream = &s;
      e.index = index;
      t.decode(e);
      if (context) {
        // Evaluation of the actuals can itself enter JS (getters, spread
        // iterators and self-hosted wrappers). Retain positional evidence
        // through those calls while bounding the extra graph construction.
        context->record(e);
        if (started && rec.kind == Kind::Enter) context->noteCut(s, first, true);
        if (started && rec.kind == Kind::Native) context->noteNativeCut(s, first);
        if (started && ((rec.kind == Kind::Leave && s.frames.size() == 1) ||
                        index - first >= 4096)) context.reset();
      }
      if (started) {
        if (!counted) { ++t.blocks; counted = true; }
        refs.include(e);
        t.consume(e);
        out.record(e);
      } else rememberSlot(e);
      if (rec.kind == Kind::Leave) s.frames.pop_back();
    }
    if (out.pause()) co_await std::suspend_always{};
  }
  require(file.id() == opened_, "recording changed during query");
  require(t.events, "no events in window");
  require(!w.startOp || t.counts[unsigned(Kind::Op)] == w.count,
          "instruction range outside recording");
  t.checkTables();
  refs.restrictTables(t, s);
  t.status = "complete";
  out.end(t);
}

}  // namespace ruyijs::bytecode::offline
