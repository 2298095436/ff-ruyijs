// Python uses this small, versioned C ABI through ctypes. No JS runtime,
// Python headers or third-party parser are required to build it.
#include "report.h"
#include "walk.h"

namespace ruyijs::bytecode::offline {

struct Batches {
  static constexpr size_t bytes = 128 * 1024;
  virtual void next(Json& j) = 0;
  virtual ~Batches() = default;
};

struct Events : All {
  static constexpr bool prefetch = false;
  Trace& trace;
  Json json;
  uint64_t limit = UINT64_MAX;
  uint32_t stream = 0;
  std::unordered_set<string> names, types;

  explicit Events(Trace& t) : trace(t) {}
  void record(const Event& e) {
    if (!limit || !e.record.event() || (stream && e.stream->id != stream)) return;
    if (!types.empty() && !types.contains(kinds[unsigned(e.record.kind)])) return;
    if (!names.empty() && (e.record.kind != Kind::Op || !names.contains(e.opcode->name))) return;
    eventJson(json, trace, e);
    --limit;
  }
  bool pause() const { return json.data.size() >= Batches::bytes; }
};

template <typename T>
T integer(string_view str) {
  T v{};
  auto end = str.data() + str.size();
  auto r = std::from_chars(str.data(), end, v);
  require(r.ec == std::errc() && r.ptr == end, "invalid unsigned integer");
  return v;
}

struct Request {
  Query q;
  string path, index, output;
  bool partial = false, bodies = false;
  uint64_t minHits = 3, maxNodes = 1000000;
  Events events;

  Request(Trace& trace, const char* file, const char* const* args)
      : path(file), events(trace) {
    require(trace.status == "unread", "open a new Trace for each pass");
    for (; *args; args += 2) {
      require(args[1], "missing option value");
      string_view key = args[0], v = args[1];
      if (key == "index") index = v;
      else if (key == "output") output = v;
      else if (key == "partial") partial = true;
      else if (key == "bodies") bodies = true;
      else if (key == "stream") q.stream = integer<uint32_t>(v);
      else if (key == "frame") q.frame = integer<uint32_t>(v);
      else if (key == "script") q.script = integer<uint32_t>(v);
      else if (key == "function") {
        require(!v.empty(), "expected a non-empty function name");
        q.function = v;
      } else if (key == "task") q.task = integer<uint32_t>(v);
      else if (key == "tasks") q.tasks = true;
      else if (key == "first") q.first = integer<uint64_t>(v);
      else if (key == "last") q.last = integer<uint64_t>(v);
      else if (key == "start_op") q.startOp = integer<uint64_t>(v);
      else if (key == "count") q.count = integer<uint64_t>(v);
      else if (key == "min_ops") q.minOps = integer<uint64_t>(v);
      else if (key == "max_ops") q.maxOps = integer<uint64_t>(v);
      else if (key == "occurrence") q.occurrence = integer<uint64_t>(v);
      else if (key == "limit") events.limit = q.limit = integer<uint64_t>(v);
      else if (key == "min_hits") minHits = integer<uint64_t>(v);
      else if (key == "max_nodes") maxNodes = integer<uint64_t>(v);
      else if (key == "op") events.names.emplace(v);
      else if (key == "kind") events.types.emplace(v);
      else throw Error("unknown analysis option");
    }
    trace.bodies = bodies;
    events.stream = q.stream;
    require(!q.occurrence || q.call(), "choose a call with --occurrence");
  }
};

struct Input {
  Trace& trace;
  File file;
  bool window, partial;
  std::unique_ptr<Index> index;
  Window range;

  Input(Trace& t, const Request& r, string_view command)
      : trace(t), file(r.path), window(isWindow(file)), partial(r.partial) {
    bool select = r.q.call() || r.q.range();
    require(!window || (r.index.empty() && !select), "window already extracted");
    require(!partial || (r.index.empty() && !select && !window),
            "partial mode requires an original recording");
    if (!r.index.empty()) index = std::make_unique<Index>(file, trace, r.index);
    if (command == "windows" || command == "extract" || command == "index") return;
    require(!select || index, "window selection requires an index");
    require(index || !r.q.stream || command == "events",
            "stream selection for this command requires an index");
    if (index && (select || r.q.stream)) {
      range = index->resolve(trace, r.q);
      index->discardCachedData();
    } else if (index && (command == "events" || command == "graph")) {
      // An unbounded pass needs the original order. Reject oversized graphs
      // from cached counts before allocating nodes.
      if (command == "graph") {
        index->metrics(trace);
        auto ops = trace.counts[unsigned(Kind::Op)], native = trace.counts[unsigned(Kind::Native)];
        require(ops <= r.maxNodes && native <= r.maxNodes - ops,
                "IR exceeds max_nodes, choose a window or raise max_nodes");
      }
      index.reset();
      trace = Trace{};
      trace.bodies = r.bodies;
    }
  }

  template <class Visitor>
  Pass visit(Visitor& visitor) {
    if (window) return readWindow(file, trace, visitor);
    if (range.stream) return index->read(file, trace, range, visitor);
    return scan(file, trace, visitor, partial);
  }
};

// Destruction order matters. The suspended pass borrows the file, index and
// visitor, all of which must remain alive until the pass has been destroyed.
struct EventRows : Batches {
  Input input;
  Events events;
  Pass pass;

  EventRows(Trace& t, Request& r)
      : input(t, r, "events"), events(std::move(r.events)), pass(input.visit(events)) {
    t.status = "reading";
  }
  void next(Json& j) override {
    pass.advance();
    j.data.swap(events.json.data);
  }
};

// A separate cursor per iterator lets Python look up individual nodes or
// run a second traversal without holding a lock across a yielded row.
struct Rows : Batches {
  const Graph& graph;
  Walk walk;
  bool all, ids;
  Ref pos = 1;

  Rows(const Graph& g, string_view cmd, uint64_t sink, std::span<const uint64_t> inputs, bool fold)
      : graph(g), all(cmd == "nodes" || cmd == "keys"), ids(cmd == "keys" || cmd == "backwards") {
    require(all || cmd == "slice" || cmd == "backwards", "unknown graph query");
    if (!all) walk = g.walk(sink, inputs, fold);
  }

  void next(Json& j) override {
    for (; pos <= graph.size() && j.data.size() < bytes; ++pos) {
      if (!all && !(walk.flags[pos] & Walk::Seen)) continue;
      if (ids) j.num(graph.node(pos).index);
      else j.raw(graph.ir(pos, all ? nullptr : &walk));
      j.raw("\n");
    }
  }
};

struct Session {
  Trace trace;
  std::unique_ptr<Graph> graph;
  string result, error;

  template <class Action>
  int guard(Action action) noexcept {
    try {
      result.clear();
      error.clear();
      action();
      return 0;
    } catch (const Incomplete& exc) {
      error = exc.what();
      return 2;
    } catch (const std::system_error& exc) {
      error = exc.what();
      return 3;
    } catch (const std::exception& exc) {
      error = exc.what();
      return 1;
    } catch (...) {
      error = "native analysis failed";
      return 1;
    }
  }

  void run(string_view command, Request& r) {
    Input input(trace, r, command);
    auto& index = input.index;
    if (command == "index") {
      require(!input.window, "index requires an original recording");
      IndexWriter writer(input.file, r.output);
      input.visit(writer).finish();
      result = summary(trace);
      return;
    }
    if (command == "windows") {
      require(bool(index), "windows requires an index");
      result = windows(trace, index->find(trace, r.q, false));
      return;
    }
    if (command == "extract") {
      require(index && (r.q.call() || r.q.range()), "choose a call, task or range from an index");
      auto w = index->resolve(trace, r.q);
      Extract extract(r.output, index->defs);
      index->read(input.file, trace, w, extract).finish();
      auto& h = extract.header();
      Json j;
      j.raw("{\"stream\":").num(h.stream).raw(",\"first\":").num(h.first)
          .raw(",\"last\":").num(h.last).raw(",\"events\":").num(h.events)
          .raw(",\"ops\":").num(trace.counts[unsigned(Kind::Op)]).raw("}");
      result = std::move(j.data);
      return;
    }
    if (command == "hotspots") {
      Hotspots hot;
      if (index && !input.range.stream) index->metrics(trace, &hot);
      else input.visit(hot).finish();
      result = hot.result(r.minHits, r.events.limit);
    } else if (command == "summary") {
      All all;
      if (index && !input.range.stream) index->metrics(trace);
      else input.visit(all).finish();
      result = summary(trace);
    } else if (command == "graph") {
      graph = std::make_unique<Graph>(trace, r.maxNodes);
      input.visit(*graph).finish();
      result = std::to_string(graph->size());
    } else throw Error("unknown command");
  }

  void query(string_view cmd, uint64_t id, std::span<const uint64_t> inputs) {
    if (cmd == "summary") { result = summary(trace); return; }
    if (cmd == "tables") { result = tables(trace); return; }
    if (cmd == "lineage") { result = lineage(trace, id); return; }
    require(bool(graph), "no graph");
    auto& g = *graph;
    if (cmd == "node") {
      if (auto ref = g.find(id)) result = g.ir(ref);
      else result = "null";
      return;
    }
    if (cmd == "returns") {
      Json j;
      j.raw("[");
      bool comma = false;
      for (auto ref : g.returns()) {
        j.comma(comma).num(g.node(ref).index);
        comma = true;
      }
      j.raw("]");
      result = std::move(j.data);
      return;
    }
    if (cmd == "taint") {
      result = g.taint(g.walk(id, inputs, false));
      return;
    }
    throw Error("unknown query");
  }
};

}  // namespace ruyijs::bytecode::offline

using namespace ruyijs::bytecode::offline;

// Returned buffers are borrowed until the next operation on this session.
// Calls on separate handles are independent. No exception crosses the ABI.
#define RBC_API extern "C" __attribute__((visibility("default")))

RBC_API uint32_t rbc_abi() { return 3; }

RBC_API Session* rbc_new() noexcept {
  try { return new Session; }
  catch (...) { return nullptr; }
}

RBC_API void rbc_free(Session* session) { delete session; }

RBC_API int rbc_run(Session* s, const char* cmd, const char* path, const char* const* args) {
  return s->guard([&] {
    Request r(s->trace, path, args);
    s->run(cmd, r);
  });
}

RBC_API int rbc_events(Session* s, const char* path, const char* const* args, Batches** rows) {
  return s->guard([&] {
    Request r(s->trace, path, args);
    *rows = new EventRows(s->trace, r);
  });
}

RBC_API int rbc_query(Session* s, const char* cmd, uint64_t id, const uint64_t* inputs, size_t n) {
  return s->guard([&] { s->query(cmd, id, {inputs, n}); });
}

RBC_API int rbc_rows(Session* s, const char* cmd, uint64_t id, const uint64_t* inputs,
                     size_t n, int fold, Batches** rows) {
  return s->guard([&] {
    require(bool(s->graph), "no graph");
    *rows = new Rows(*s->graph, cmd, id, {inputs, n}, fold);
  });
}

RBC_API int rbc_next(Session* s, Batches* rows) {
  return s->guard([&] {
    Json j;
    rows->next(j);
    s->result = std::move(j.data);
  });
}

RBC_API void rbc_close(Batches* rows) { delete rows; }

RBC_API const char* rbc_result(Session* s) {
  return s->error.empty() ? s->result.c_str() : s->error.c_str();
}

RBC_API int rbc_body(Session* s, uint32_t stream, uint32_t id, const uint8_t** p, size_t* n) {
  return s->guard([&] {
    auto& t = s->trace;
    auto& data = stream ? t.streams.at(stream).script(id).code : t.sources.at(id).data;
    *p = data.data();
    *n = data.size();
  });
}
