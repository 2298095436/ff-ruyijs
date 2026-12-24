#pragma once

#include "values.h"

#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace ruyijs::bytecode::offline {

inline constexpr const char* kinds[] = {
    "", "", "source", "", "script", "", "enter", "leave", "op", "result",
    "native", "native_end", "arguments", "stats", "task", ""};
inline constexpr const char* stops[] = {
    "complete", "budget", "queue", "producer", "allocation", "invalid", "io", "limit"};
inline constexpr const char* options[] = {
    "chain", "native", "vault", "seeded", "interpret", "stats", "object_ids"};
inline constexpr const char* stats[] = {
    "baseline_interpreter", "baseline_compiler", "ion", "osr", "selected_jit"};
inline constexpr const char* origins[] = {
    "", "root", "child", "eval", "Function", "eval.literal", "blob", "worker",
    "import", "chain", "module", "timer"};
inline constexpr const char* encodings[] = {
    "missing", "utf-8", "utf-16-le", "bytes", "latin-1"};

using Data = std::vector<uint8_t>;
using Key = std::pair<uint32_t, uint32_t>;

inline Data copyBytes(Bytes v) { return {v.begin(), v.end()}; }
inline bool oneOf(string_view name, std::initializer_list<string_view> names) {
  return std::find(names.begin(), names.end(), name) != names.end();
}
inline bool callOp(string_view op) {
  return oneOf(op, {"Call", "CallContent", "CallIgnoresRv", "CallIter", "CallContentIter",
                    "New", "NewContent", "SuperCall"});
}

struct Opcode {
  string name;
  uint64_t hits = 0, first = 0;
  uint32_t format = 0;
  uint8_t length = 0;
  int8_t uses = 0, defs = 0;
  bool branch = false, lexical = false;
  uint8_t extra = 0;
};

struct Source {
  uint32_t id, parent, engine, size, stream, pid;
  uint8_t origin, encoding, flags;
  string url;
  uint32_t received = 0;
  Data data;
};

struct Task {
  uint32_t id, parent, stream, pid;
  bool resume;
  string name;
};

struct Script {
  uint32_t id, source, start, end, size, main, line;
  uint16_t formals = 0;
  uint8_t flags;
  Data name, code;
  std::unordered_map<uint32_t, Data> names;
  std::unordered_map<uint32_t, uint32_t> branches;

  Bytes atom(uint32_t pc) const {
    if (auto it = names.find(pc); it != names.end()) return it->second;
    return {};
  }
};

struct Site {
  uint32_t stream, frame, script, source, caller, parent, pc, callPc;
};
inline constexpr uint32_t noPc = UINT32_MAX;

// Only these fields are needed to restart validation at an indexed block.
// Graph state deliberately starts empty at the requested window boundary.
struct FrameState {
  uint32_t id, caller, script, parent;
  uint32_t pc = noPc;
  int32_t pending = -1;
};
struct NativeState { uint32_t id, frame; };
struct Args { uint32_t id, offset, total; };

struct Frame : FrameState {
  Script* entry;
  uint64_t enter = 0, before = 0;
  uint32_t task = 0, prior = 0;
  uint32_t argc = 0;
  bool direct = false;
  std::vector<uint32_t> assigned;
  explicit Frame(FrameState state, Script* script) : FrameState(state), entry(script) {}
};

inline constexpr uint32_t argumentSlot = 1u << 31, returnSlot = UINT32_MAX;
inline constexpr uint32_t receiverSlot = UINT32_MAX - 1;

struct Stream {
  uint32_t id = 0, pid = 0, sequence = 0, lastId = 0;
  uint64_t ops = 0;
  std::array<Opcode, 256> dict;
  std::unordered_map<uint32_t, Script> scripts;
  std::vector<Frame> frames;
  std::vector<NativeState> natives;
  // Zero means a proven producer preceding the window. A nonzero event
  // belongs to the window, even if the argument container does not.
  struct ArgumentSource { uint32_t slot; uint64_t event; };
  std::map<uint32_t, std::vector<ArgumentSource>> cutArguments;
  // Typed apply may span several writers per argument. Offsets in the
  // writer list are relative to the first byte of this group of slots.
  struct TypedArguments {
    uint32_t slot, count, width;
    uint64_t object, store, buffer, offset;
    struct Source { uint32_t first, last; uint64_t event; };
    std::vector<Source> sources;
  };
  std::map<uint32_t, std::vector<TypedArguments>> typedArguments;
  Args args{};
  bool closed = false;
  std::array<uint64_t, 5> counters{};

  Script& script(uint32_t id) {
    auto it = scripts.find(id);
    require(it != scripts.end(), "unknown script");
    return it->second;
  }
  Frame& top() {
    require(!frames.empty(), "missing frame");
    return frames.back();
  }
};

struct Event {
  Record record;
  uint64_t index;
  Stream* stream;
  // Valid for Op/Result/Native/NativeEnd and for Enter/Leave. Other
  // records do not carry a dynamic frame.
  Frame* frame;
  Opcode* opcode;
  Bytes inputs;
  uint64_t environment;
  uint32_t slot, depth, uses;
  uint8_t op;
  bool scoped() const {
    return record.kind >= Kind::Enter && record.kind <= Kind::NativeEnd;
  }
};

// Keep this state only while building or seeking an index. The selected
// graph starts empty and never imports producers preceding the window.
inline void rememberSlot(const Event& e) {
  if (e.record.kind != Kind::Op) return;
  auto& f = *e.frame;
  auto& op = e.opcode->name;
  uint32_t slot = returnSlot;
  auto* imm = f.entry->code.data() + f.pc + 1;
  if (op == "SetLocal" || op == "InitLexical") {
    if (e.opcode->length != 4) return;
    slot = load<uint16_t>(imm) | uint32_t(imm[2]) << 16;
  } else if (op == "SetArg") {
    if (e.opcode->length != 3) return;
    slot = load<uint16_t>(imm) | argumentSlot;
  } else if (op != "SetRval") return;
  if (std::find(f.assigned.begin(), f.assigned.end(), slot) == f.assigned.end())
    f.assigned.push_back(slot);
}

struct Trace {
  FileHeader header{};
  uint64_t events = 0, blocks = 0, position = 0;
  std::array<uint64_t, 16> counts{};
  std::map<uint32_t, Stream> streams;
  std::unordered_map<uint32_t, Source> sources;
  std::unordered_map<uint32_t, Task> tasks;
  std::vector<uint32_t> sourceOrder, taskOrder;
  std::vector<Key> scriptOrder;
  std::unordered_set<uint32_t> parents;
  std::map<uint32_t, Site> sites;
  std::map<Key, Site> callers;
  string status = "unread";
  uint32_t window = 0;
  bool bodies = false, indexed = false;

  Stream& stream(uint32_t sid, uint32_t pid) {
    require(sid && pid, "invalid stream");
    auto [it, fresh] = streams.try_emplace(sid);
    auto& s = it->second;
    if (fresh) {
      s.id = sid;
      s.pid = pid;
    } else if (pid != s.pid) {
      throw Incomplete("stream " + std::to_string(sid) + " discontinuity");
    }
    return s;
  }

  void site(uint32_t id, uint32_t parent, const Stream& s) {
    auto& stack = s.frames;
    if (!parent || stack.empty() || stack.back().entry->source != parent) return;
    for (size_t i = stack.size(); i--;) {
      auto& f = stack[i];
      Site row{s.id, f.id, f.script, f.entry->source, f.caller, f.parent, f.pc,
               f.caller && i ? stack[i - 1].pc : noPc};
      if (i == stack.size() - 1) sites.emplace(id, row);
      if (!callers.emplace(Key{s.id, f.id}, row).second || !f.caller) break;
    }
  }

  bool known(uint32_t id) const { return !id || sources.contains(id) || tasks.contains(id); }

  void checkTables() const {
    for (auto id : parents) require(known(id), "missing frame parent");
    for (auto& [id, task] : tasks) require(known(task.parent), "missing task parent");
    for (auto& [id, source] : sources) {
      require(known(source.parent), "missing source parent");
      if (!indexed && source.received != source.size)
        throw Incomplete("incomplete source " + std::to_string(id));
    }
    for (auto& [sid, s] : streams)
      for (auto& [id, script] : s.scripts)
        if (script.code.size() != script.size)
          throw Incomplete("incomplete script " + std::to_string(id));
  }

  void finish() const {
    for (auto& [sid, s] : streams)
      if (s.args.total || !s.frames.empty() || !s.natives.empty())
        throw Incomplete("unclosed frame, argument list or native call");
    checkTables();
  }

  void metadata(Stream& s, const Record& rec);
  void decode(Event& e);
  void consume(Event& e);
};

inline bool definition(Kind k) {
  return k == Kind::Opcode || k == Kind::Source || k == Kind::Task ||
         k == Kind::Script || k == Kind::Code || k == Kind::Atom;
}

}  // namespace ruyijs::bytecode::offline
