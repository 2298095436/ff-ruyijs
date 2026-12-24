#pragma once

#include "trace.h"

namespace ruyijs::bytecode::offline {

inline void checkFlags(const Record& rec) {
  static constexpr uint8_t flags[] = {0, 0, 3, 0, 7, 0, 7, 1, 7, 1, 1, 1, 0, 0, 1, 0};
  auto kind = unsigned(rec.kind);
  require(kind && kind < std::size(flags), "unknown record type");
  require(rec.flags <= flags[kind], "unexpected record flags");
}

inline void Trace::metadata(Stream& s, const Record& rec) {
  auto cur = rec.body();
  auto flags = rec.flags;
  auto u32 = [&] { return cur.get<uint32_t>(); };
  switch (rec.kind) {
    case Kind::Opcode: {
      auto& op = s.dict[cur.get<uint8_t>()];
      require(!op.length, "duplicate opcode");
      op.length = cur.get<uint8_t>();
      op.uses = cur.get<int8_t>();
      op.defs = cur.get<int8_t>();
      op.format = u32();
      op.name = cur.text(cur.left(), true);
      require(op.length && !op.name.empty() && op.uses >= -1 && op.defs >= 0,
              "bad opcode dictionary");
      op.branch = oneOf(op.name, {"TableSwitch", "Case", "JumpIfTrue", "JumpIfFalse",
                                  "And", "Or", "Coalesce"});
      op.lexical = oneOf(op.name, {"GetAliasedVar", "SetAliasedVar", "InitAliasedLexical"});
      op.extra = op.name == "PopN" ? 0 : oneOf(op.name, {"New", "NewContent", "SuperCall"}) ? 3 : 2;
      break;
    }
    case Kind::Source: {
      auto id = u32(), parent = u32(), engine = u32(), n = u32();
      auto origin = cur.get<uint8_t>(), encoding = cur.get<uint8_t>();
      auto len = cur.get<uint16_t>();
      require(!known(id) && parent < id && origin && origin < std::size(origins) &&
              encoding < std::size(encodings) && len <= 8192, "invalid source");
      require(!n || (encoding && (header.options & Vault)), "unexpected source body");
      require(encoding != unsigned(Encoding::Utf16) || !(n & 1), "odd UTF-16 source size");
      sources.emplace(id, Source{id, parent, engine, n, s.id, s.pid, origin, encoding,
                                 flags, cur.text(len), 0, {}});
      sourceOrder.push_back(id);
      site(id, parent, s);
      break;
    }
    case Kind::SourceData: {
      auto it = sources.find(u32());
      require(it != sources.end() && it->second.stream == s.id, "source stream mismatch");
      auto& entry = it->second;
      auto off = u32();
      require(cur.left() && off == entry.received && cur.left() <= entry.size - off,
              "invalid chunk offset or length");
      auto b = cur.take(cur.left());
      entry.received += b.size();
      if (bodies) entry.data.insert(entry.data.end(), b.begin(), b.end());
      break;
    }
    case Kind::Script: {
      require(!(flags & 2) || (flags & 4), "arguments on non-function");
      auto id = u32(), source = u32();
      auto it = sources.find(source);
      require(id && it != sources.end() && it->second.stream == s.id &&
              !(it->second.flags & 2) && !s.scripts.contains(id), "invalid script");
      auto& script = s.scripts[id];
      script.id = id;
      script.source = source;
      script.start = u32();
      script.end = u32();
      script.size = u32();
      script.main = u32();
      script.line = u32();
      script.flags = flags;
      script.name = copyBytes(value(cur));
      if (flags & 4) script.formals = cur.get<uint16_t>();
      require(script.main < script.size && script.start <= script.end, "invalid script");
      scriptOrder.emplace_back(s.id, id);
      break;
    }
    case Kind::Code: {
      auto& script = s.script(u32());
      auto off = u32();
      require(cur.left() && script.code.size() == off && cur.left() <= script.size - off,
              "invalid chunk offset or length");
      auto b = cur.take(cur.left());
      script.code.insert(script.code.end(), b.begin(), b.end());
      break;
    }
    case Kind::Task: {
      auto id = u32(), parent = u32();
      require(!known(id) && parent && parent < id, "invalid task");
      tasks.emplace(id, Task{id, parent, s.id, s.pid, bool(flags), cur.text(cur.left(), true)});
      taskOrder.push_back(id);
      if (!flags) site(id, parent, s);
      break;
    }
    case Kind::Atom: {
      auto& script = s.script(u32());
      auto pc = u32();
      require(pc < script.size && script.names.emplace(pc, copyBytes(value(cur))).second,
              "invalid atom pc");
      break;
    }
    default: throw Error("expected dictionary record");
  }
  cur.finish();
}

inline void Trace::decode(Event& e) {
  const auto& rec = e.record;
  auto& s = *e.stream;
  auto flags = rec.flags;
  checkFlags(rec);
  require(!s.closed, "record after stream statistics");
  require(!s.args.total || rec.kind == Kind::Arguments, "missing argument chunk");
  auto cur = rec.body();
  auto u32 = [&] { return cur.get<uint32_t>(); };
  e.frame = nullptr;
  switch (rec.kind) {
    case Kind::Op: {
      auto& f = s.top();
      e.frame = &f;
      require(f.pending <= 0, "missing opcode result");
      auto pc = u32();
      e.depth = u32();
      e.op = cur.get<uint8_t>();
      auto count = cur.get<uint8_t>();
      auto& op = s.dict[e.op];
      e.opcode = &op;
      const auto& code = f.entry->code;
      require(op.length && size_t(pc) + op.length <= code.size() && code[pc] == e.op,
              "opcode does not match script");
      e.uses = flags & 2 ? u32() : count;
      e.environment = 0;
      if (flags & 4) {
        e.environment = cur.get<uint64_t>();
        e.slot = u32();
        require(e.environment && (header.options & ObjectIds) && op.lexical,
                "invalid lexical binding");
      }
      uint32_t uses = op.uses;
      if (op.uses < 0) {
        require(op.length == 3, "invalid variable-length stack effect");
        uses = load<uint16_t>(code.data() + pc + 1) + op.extra;
      }
      require(e.uses == std::min(uses, e.depth) && count == std::min(e.uses, 128u) &&
              bool(flags & 1) == (uses > e.depth) && bool(flags & 2) == (e.uses > count),
              "invalid stack input count");
      if (e.uses > count) s.args = {0, 0, e.uses - count};
      e.inputs = values(cur, count);
      f.pending = op.defs;
      f.pc = pc;
      ++s.ops;
      break;
    }
    case Kind::Result: {
      auto& f = s.top();
      e.frame = &f;
      auto n = cur.get<uint8_t>();
      require(n <= f.pending && (!flags || !n), "orphan opcode result");
      f.pending = -1;
      e.inputs = values(cur, n);
      break;
    }
    case Kind::Enter: {
      uint32_t id = u32(), caller = u32(), script = u32(), parent = u32(), argc = u32();
      auto& entry = s.script(script);
      require(entry.code.size() == entry.size && id > s.lastId, "invalid frame");
      require(!caller || (!s.frames.empty() && s.frames.back().id == caller), "invalid caller");
      require(!(flags & 4) || (caller && (flags & 1) && !(flags & 2)), "invalid direct call");
      require(!argc || (flags & 1), "non-function arguments");
      if (!known(parent)) parents.insert(parent);
      s.lastId = id;
      uint32_t task = caller ? s.frames.back().task : 0;
      if (tasks.contains(parent)) task = parent;
      auto& f = s.frames.emplace_back(FrameState{id, caller, script, parent}, &entry);
      e.frame = &f;
      f.task = task;
      f.enter = e.index;
      f.argc = argc;
      if (flags & 4) {
        auto& parentFrame = s.frames[s.frames.size() - 2];
        if (parentFrame.pc != noPc)
          f.direct = callOp(s.dict[parentFrame.entry->code[parentFrame.pc]].name);
      }
      f.before = s.ops;
      if (argc) s.args = {id, 0, argc};
      if (flags & 1) value(cur);
      break;
    }
    case Kind::Leave: {
      auto& f = s.top();
      e.frame = &f;
      require(u32() == f.id, "mismatched leave");
      require(s.natives.empty() || s.natives.back().frame != f.id, "leave inside native call");
      if (flags) e.inputs = value(cur);
      break;
    }
    case Kind::Native: {
      auto id = u32(), frame = u32(), argc = u32();
      require((header.options & Natives) && id > s.lastId && s.top().id == frame,
              "invalid native entry");
      e.frame = &s.top();
      s.lastId = id;
      s.natives.push_back({id, frame});
      if (argc) s.args = {id, 0, argc};
      e.inputs = values(cur, 2);
      break;
    }
    case Kind::NativeEnd: {
      auto id = u32();
      require(!s.natives.empty() && s.natives.back().id == id &&
              s.top().id == s.natives.back().frame, "unmatched native return");
      e.frame = &s.top();
      s.natives.pop_back();
      if (flags) e.inputs = value(cur);
      break;
    }
    case Kind::Arguments: {
      auto id = u32(), off = u32();
      auto n = cur.get<uint16_t>();
      auto& a = s.args;
      require(a.total && a.id == id && a.offset == off && n && n <= 128,
              "unexpected argument chunk");
      require(n <= a.total - off, "excess arguments");
      a.offset += n;
      if (a.offset == a.total) a = {};
      e.inputs = values(cur, n);
      break;
    }
    case Kind::Stats:
      require((header.options & Stats) && s.frames.empty() && s.natives.empty(),
              "invalid statistics");
      for (auto& v : s.counters) v = cur.get<uint64_t>();
      s.closed = true;
      break;
    default:
      if (!indexed) metadata(s, rec);
      else if (rec.event()) {
        // Definitions were loaded before seeking. Check references again for
        // standalone windows and never count them twice.
        auto id = u32();
        if (rec.kind == Kind::Task)
          require(tasks.contains(id) && tasks.at(id).stream == s.id, "unknown task");
        else if (rec.kind == Kind::Source)
          require(sources.contains(id) && sources.at(id).stream == s.id, "unknown source");
        else s.script(id);
      }
      return;
  }
  cur.finish();
}

inline void Trace::consume(Event& e) {
  ++events;
  ++counts[unsigned(e.record.kind)];
  if (e.record.kind == Kind::Op && !e.opcode->hits++) e.opcode->first = e.index;
}

}  // namespace ruyijs::bytecode::offline
