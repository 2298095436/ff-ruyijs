#pragma once

#include "window.h"

namespace ruyijs::bytecode::offline {

inline void counters(Json& j, const Stream& s) {
  for (size_t i = 0; i < std::size(stats); ++i)
    j.comma(i).str(stats[i]).raw(":").num(s.counters[i]);
}

inline string summary(const Trace& t) {
  Json j;
  j.raw("{\"status\":").str(t.status).raw(",\"options\":{");
  if (t.header.maxBytes)
    for (size_t i = 0; i < std::size(options); ++i)
      j.comma(i).str(options[i]).raw(":").num(bool(t.header.options & (1 << i)));
  j.raw("},\"seed\":");
  if (t.header.options & Seeded) j.num(t.header.seed);
  else j.raw("null");
  j.raw(",\"blocks\":").num(t.blocks).raw(",\"streams\":").num(t.window ? 1 : t.streams.size())
      .raw(",\"events\":").num(t.events).raw(",\"window\":").num(bool(t.window))
      .raw(",\"counts\":{");
  bool comma = false;
  for (size_t i = 0; i < std::size(kinds); ++i)
    if (t.counts[i]) {
      j.comma(comma).str(kinds[i]).raw(":").num(t.counts[i]);
      comma = true;
    }
  struct Count { string name; uint64_t hits, first; };
  std::unordered_map<string, size_t> byName;
  std::vector<Count> counts;
  for (auto& [sid, s] : t.streams) {
    for (auto& op : s.dict) {
      if (!op.hits) continue;
      auto [it, fresh] = byName.try_emplace(op.name, counts.size());
      if (fresh) counts.push_back({op.name, 0, op.first});
      auto& c = counts[it->second];
      c.hits += op.hits;
      c.first = std::min(c.first, op.first);
    }
  }
  std::sort(counts.begin(), counts.end(), [](auto& a, auto& b) {
    return a.hits != b.hits ? a.hits > b.hits : a.first < b.first;
  });
  j.raw("},\"top_ops\":[");
  for (size_t i = 0; i < std::min<size_t>(20, counts.size()); ++i)
    j.comma(i).raw("[").str(counts[i].name).raw(",").num(counts[i].hits).raw("]");
  j.raw("],\"stats\":{");
  comma = false;
  for (auto& [sid, s] : t.streams) {
    if (!s.closed) continue;
    j.comma(comma).raw("\"").num(sid).raw("\":{");
    counters(j, s);
    j.raw("}");
    comma = true;
  }
  j.raw("}}");
  return std::move(j.data);
}

inline void taskInfo(Json& j, const Task& task) {
  j.raw("\"id\":").num(task.id).raw(",\"parent\":").num(task.parent)
      .raw(",\"name\":").str(task.name).raw(",\"phase\":").str(task.resume ? "resume" : "schedule");
}

inline void eventJson(Json& j, const Trace& t, const Event& e) {
  auto& s = *e.stream;
  auto rec = e.record;
  auto cur = rec.body();
  auto u32 = [&] { return cur.get<uint32_t>(); };
  j.raw("{\"index\":").num(e.index).raw(",\"stream\":").num(s.id)
      .raw(",\"pid\":").num(s.pid).raw(",\"kind\":").str(kinds[unsigned(rec.kind)]);
  if (e.frame) j.raw(",\"frame\":").num(e.frame->id);
  switch (rec.kind) {
    case Kind::Source: {
      auto& source = t.sources.at(u32());
      j.raw(",\"source\":").num(source.id).raw(",\"origin\":").str(origins[source.origin])
          .raw(",\"parent\":").num(source.parent).raw(",\"failed\":").num(bool(source.flags & 2));
      break;
    }
    case Kind::Script: {
      auto& script = s.script(u32());
      j.raw(",\"source\":").num(script.source).raw(",\"script\":").num(script.id)
          .raw(",\"name\":").js(script.name).raw(",\"line\":").num(script.line);
      break;
    }
    case Kind::Enter: {
      cur.take(16);
      auto& f = *e.frame;
      j.raw(",\"caller\":").num(f.caller).raw(",\"script\":").num(f.script)
          .raw(",\"parent\":").num(f.parent).raw(",\"source\":").num(f.entry->source)
          .raw(",\"argc\":").num(u32()).raw(",\"this\":").js(cur.take(cur.left()))
          .raw(",\"resume\":").num(bool(rec.flags & 2)).raw(",\"direct\":").num(bool(rec.flags & 4));
      break;
    }
    case Kind::NativeEnd:
      j.raw(",\"id\":").num(u32());
      [[fallthrough]];
    case Kind::Leave:
      j.raw(",\"ok\":").num(bool(rec.flags)).raw(",\"value\":").js(rec.flags ? e.inputs : Bytes{});
      break;
    case Kind::Op: {
      auto& f = *e.frame;
      auto imm = Bytes(f.entry->code).subspan(f.pc + 1, e.opcode->length - 1);
      j.raw(",\"script\":").num(f.script).raw(",\"pc\":").num(f.pc)
          .raw(",\"op\":").str(e.opcode->name).raw(",\"opcode\":").num(e.op)
          .raw(",\"depth\":").num(e.depth).raw(",\"uses\":").num(e.uses)
          .raw(",\"defs\":").num(e.opcode->defs).raw(",\"imm\":").str(hex(imm))
          .raw(",\"short\":").num(bool(rec.flags & 1)).raw(",\"atom\":").js(f.entry->atom(f.pc))
          .raw(",\"binding\":");
      if (e.environment) j.raw("[").num(e.environment).raw(",").num(e.slot).raw("]");
      else j.raw("null");
      j.raw(",\"inputs\":").list(e.inputs);
      break;
    }
    case Kind::Result:
      j.raw(",\"error\":").num(bool(rec.flags)).raw(",\"values\":").list(e.inputs);
      break;
    case Kind::Native: {
      auto id = u32();
      u32();
      j.raw(",\"id\":").num(id).raw(",\"argc\":").num(u32()).raw(",\"name\":").js(value(cur))
          .raw(rec.flags ? ",\"new_target\":" : ",\"this\":").js(value(cur));
      break;
    }
    case Kind::Arguments:
      j.raw(",\"id\":").num(u32()).raw(",\"offset\":").num(u32()).raw(",\"values\":").list(e.inputs);
      break;
    case Kind::Stats:
      j.raw(",");
      counters(j, s);
      break;
    case Kind::Task:
      j.raw(",");
      taskInfo(j, t.tasks.at(u32()));
      break;
    default: throw Error("expected event");
  }
  j.raw("}\n");
}

inline string windows(Trace& t, const std::vector<Call>& list) {
  Json j;
  j.raw("[");
  bool comma = false;
  for (auto& c : list) {
    auto& entry = t.streams.at(c.stream).script(c.script);
    j.comma(comma).raw("{\"stream\":").num(c.stream).raw(",\"frame\":").num(c.frame)
        .raw(",\"caller\":").num(c.caller).raw(",\"script\":").num(c.script)
        .raw(",\"name\":").js(entry.name).raw(",\"source\":").num(entry.source)
        .raw(",\"line\":").num(entry.line).raw(",\"parent\":").num(c.parent)
        .raw(",\"first\":").num(c.first).raw(",\"last\":").num(c.last)
        .raw(",\"ops\":").num(c.ops).raw(",\"start_op\":");
    if (c.ops) j.num(c.before + 1);
    else j.raw("null");
    j.raw(",\"task\":");
    if (c.task) {
      auto& task = t.tasks.at(c.task);
      j.num(c.task).raw(",\"task_name\":").str(task.name).raw(",\"task_parent\":")
          .num(task.parent).raw(",\"task_phase\":").str(task.resume ? "resume" : "schedule");
    } else j.raw("null");
    j.raw("}");
    comma = true;
  }
  j.raw("]");
  return std::move(j.data);
}

inline void sourceInfo(Json& j, const Source& s, uint32_t parent) {
  j.raw("\"id\":").num(s.id).raw(",\"parent\":").num(parent)
      .raw(",\"engine_id\":").num(s.engine).raw(",\"size\":").num(s.size)
      .raw(",\"origin\":").str(origins[s.origin]).raw(",\"encoding\":").str(encodings[s.encoding])
      .raw(",\"url\":").str(s.url).raw(",\"stream\":").num(s.stream).raw(",\"pid\":").num(s.pid)
      .raw(",\"shortened\":").num(bool(s.flags & 1)).raw(",\"failed\":").num(bool(s.flags & 2));
}

inline void siteInfo(Json& j, const Site& s, uint32_t pc) {
  j.raw("{\"stream\":").num(s.stream).raw(",\"frame\":").num(s.frame).raw(",\"pc\":");
  if (pc == noPc) j.raw("null");
  else j.num(pc);
  j.raw("}");
}

inline string lineage(const Trace& t, uint64_t ident) {
  require(!t.indexed, "use the original recording without an index for full lineage");
  require(ident && ident <= UINT32_MAX, "invalid source or task id");
  const Site* active = nullptr;
  std::set<std::pair<uint32_t, Key>> seen;
  Json j;
  j.raw("[");
  for (uint32_t id = uint32_t(ident); id;) {
    Key frame = active ? Key{active->stream, active->frame} : Key{};
    j.comma(!seen.empty()).raw("{");
    require(seen.emplace(id, frame).second, "cyclic lineage");
    require(t.known(id), "unknown source or task id");
    bool task = t.tasks.contains(id);
    uint32_t parent = task ? t.tasks.at(id).parent : t.sources.at(id).parent;
    if (!task && active && active->source == id &&
        t.sources.at(id).origin == uint8_t(Origin::Chain)) {
      // A shared source can be reached from multiple roots. Follow its
      // actual callers, skipping recursion within the source.
      const auto& source = t.sources.at(id);
      uint32_t pc = noPc;
      while (active && active->source == id) {
        parent = active->parent;
        pc = active->callPc;
        auto it = t.callers.find({active->stream, active->caller});
        active = it == t.callers.end() ? nullptr : &it->second;
      }
      if (parent == id) parent = source.parent;
      sourceInfo(j, source, parent);
      j.raw(",\"registered_parent\":").num(source.parent);
      if (active) siteInfo(j.raw(",\"site\":"), *active, pc);
    } else {
      if (task) {
        auto& row = t.tasks.at(id);
        taskInfo(j, row);
        j.raw(",\"stream\":").num(row.stream).raw(",\"pid\":").num(row.pid);
      } else sourceInfo(j, t.sources.at(id), parent);
      auto site = t.sites.find(id);
      active = site == t.sites.end() ? nullptr : &site->second;
      if (active) siteInfo(j.raw(",\"site\":"), *active, active->pc);
    }
    j.raw("}");
    id = parent;
  }
  j.raw("]");
  return std::move(j.data);
}

inline string tables(Trace& t) {
  Json j;
  j.raw("{\"sources\":[");
  bool comma = false;
  for (auto id : t.sourceOrder) {
    auto& s = t.sources.at(id);
    sourceInfo(j.comma(comma).raw("{"), s, s.parent);
    j.raw("}");
    comma = true;
  }
  j.raw("],\"scripts\":[");
  comma = false;
  for (auto [sid, id] : t.scriptOrder) {
    auto& s = t.streams.at(sid).script(id);
    j.comma(comma).raw("{\"stream\":").num(sid).raw(",\"id\":").num(id)
        .raw(",\"source\":").num(s.source).raw(",\"start\":").num(s.start)
        .raw(",\"end\":").num(s.end).raw(",\"size\":").num(s.size)
        .raw(",\"main\":").num(s.main).raw(",\"line\":").num(s.line)
        .raw(",\"name\":").js(s.name).raw(",\"self_hosted\":").num(bool(s.flags & 1))
        .raw(",\"mapped_args\":").num(bool(s.flags & 2)).raw(",\"formals\":");
    if (s.flags & 4) j.num(s.formals);
    else j.raw("null");
    j.raw(",\"names\":{");
    bool next = false;
    for (auto& [pc, name] : s.names) {
      j.comma(next).raw("\"").num(pc).raw("\":").js(name);
      next = true;
    }
    j.raw("}}");
    comma = true;
  }
  j.raw("],\"tasks\":[");
  comma = false;
  for (auto id : t.taskOrder) {
    auto& task = t.tasks.at(id);
    j.comma(comma).raw("{");
    taskInfo(j, task);
    j.raw(",\"stream\":").num(task.stream).raw(",\"pid\":").num(task.pid).raw("}");
    comma = true;
  }
  j.raw("],\"sites\":{");
  comma = false;
  for (auto& [id, s] : t.sites) {
    siteInfo(j.comma(comma).raw("\"").num(id).raw("\":"), s, s.pc);
    comma = true;
  }
  j.raw("},\"callers\":[");
  comma = false;
  for (auto& [key, s] : t.callers) {
    j.comma(comma).raw("{\"stream\":").num(s.stream).raw(",\"frame\":").num(s.frame)
        .raw(",\"script\":").num(s.script).raw(",\"source\":").num(s.source)
        .raw(",\"caller\":").num(s.caller).raw(",\"parent\":").num(s.parent)
        .raw(",\"call_pc\":");
    if (s.callPc == noPc) j.raw("null");
    else j.num(s.callPc);
    j.raw("}");
    comma = true;
  }
  j.raw("],\"streams\":[");
  comma = false;
  for (auto& [id, s] : t.streams) {
    if (t.window && id != t.window) continue;
    j.comma(comma).raw("{\"id\":").num(id).raw(",\"pid\":").num(s.pid)
        .raw(",\"sequence\":").num(s.sequence).raw(",\"opcodes\":{");
    bool next = false;
    for (size_t i = 0; i < s.dict.size(); ++i) {
      auto& op = s.dict[i];
      if (!op.length || (t.window && !op.hits)) continue;
      j.comma(next).raw("\"").num(i).raw("\":[").str(op.name).raw(",").num(op.length)
          .raw(",").num(op.uses).raw(",").num(op.defs).raw(",").num(op.format).raw("]");
      next = true;
    }
    j.raw("}}");
    comma = true;
  }
  j.raw("]}");
  return std::move(j.data);
}

}  // namespace ruyijs::bytecode::offline
