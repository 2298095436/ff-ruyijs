#pragma once

#include "scan.h"
#include "hotspots.h"

namespace ruyijs::bytecode::offline {

// Sidecar v2. The fixed-width call table is appended in return order. Only
// the sparse restart stacks, block directory and definitions stay in memory.
struct Call {
  uint64_t first, last, before, ops;
  uint32_t stream, frame, script, task, parent, caller;
};
struct BlockRow {
  uint64_t offset, events, ops, state;
  Block block;
};
struct IndexHeader {
  char magic[8] = {'R','U','Y','I','D','X','\r','\n'};
  uint32_t version = 2, stride = 64;
  FileHeader header{};
  FileId input{};
  uint64_t calls = 0, blocks = 0, states = 0, defs = 0, events = 0;
  uint64_t metrics = 0, callSum = 0, tableSum = 0;
};
static_assert(sizeof(Call) == 56 && sizeof(BlockRow) == 48 && sizeof(IndexHeader) == 152);
static_assert(sizeof(FrameState) == 24 && sizeof(NativeState) == 8 && sizeof(Args) == 12);

// Corruption check for local, rebuildable artifacts. Never rely on the
// checksum when interpreting lengths, ids or stack contents.
inline uint64_t checksum(uint64_t sum, Bytes bytes) {
  while (bytes.size() >= 8) {
    sum = (sum ^ load<uint64_t>(bytes.data())) * 0x9e3779b185ebca87ULL;
    bytes = bytes.subspan(8);
  }
  for (auto c : bytes) sum = (sum ^ c) * 0x9e3779b185ebca87ULL;
  return sum;
}

inline void snapshot(Data& out, const Stream& s) {
  append(out, s.lastId);
  append(out, s.args);
  // The high bit distinguishes extended frame state from earlier checkpoints.
  append(out, uint32_t(s.frames.size()) | (s.frames.empty() ? 0 : 0x80000000u));
  append(out, uint32_t(s.natives.size()));
  for (auto& f : s.frames) {
    append(out, static_cast<const FrameState&>(f));
    append(out, f.argc);
    append(out, uint32_t(f.direct));
    append(out, uint32_t(f.assigned.size()));
    for (auto slot : f.assigned) append(out, slot);
  }
  for (auto& n : s.natives) append(out, n);
}

inline void restore(Stream& s, Cursor& cur) {
  s.lastId = cur.get<uint32_t>();
  s.args = cur.get<Args>();
  require(!s.args.total || s.args.offset < s.args.total, "invalid pending arguments");
  auto frames = cur.get<uint32_t>(), natives = cur.get<uint32_t>();
  bool extended = frames & 0x80000000u;
  frames &= 0x7fffffffu;
  require(size_t(frames) * sizeof(FrameState) + size_t(natives) * sizeof(NativeState)
          <= cur.left(), "short checkpoint");
  uint32_t last = 0;
  for (uint32_t i = 0; i < frames; ++i) {
    auto f = cur.get<FrameState>();
    auto& entry = s.script(f.script);
    require((!f.caller || f.caller == last) && last < f.id && f.id <= s.lastId &&
            (f.pc == noPc || f.pc < entry.size) && f.pending >= -1 && f.pending <= 127,
            "invalid frame checkpoint");
    auto& frame = s.frames.emplace_back(f, &entry);
    if (extended) {
      frame.argc = cur.get<uint32_t>();
      auto direct = cur.get<uint32_t>(), count = cur.get<uint32_t>();
      require(direct <= 1 && (!direct || f.caller) && count <= cur.left()/4,
              "invalid frame inputs");
      frame.direct = direct;
      frame.assigned.reserve(count);
      for (uint32_t j = 0; j < count; ++j) frame.assigned.push_back(cur.get<uint32_t>());
    }
    last = f.id;
  }
  size_t i = 0;
  for (uint32_t j = 0; j < natives; ++j) {
    auto n = cur.get<NativeState>();
    while (i < s.frames.size() && s.frames[i].id < n.frame) ++i;
    require(i < s.frames.size() && s.frames[i].id == n.frame && n.id > n.frame &&
            n.id <= s.lastId && (s.natives.empty() || n.id > s.natives.back().id),
            "invalid native checkpoint");
    s.natives.push_back(n);
  }
}

inline void addDefinition(Data& defs, uint32_t sid, uint32_t pid, Bytes record) {
  append(defs, sid);
  append(defs, pid);
  defs.insert(defs.end(), record.begin(), record.end());
}

template <class Visit>
void definitions(Bytes bytes, Visit visit) {
  if (bytes.empty()) return;
  Cursor cur(bytes);
  while (cur.left()) {
    auto sid = cur.get<uint32_t>(), pid = cur.get<uint32_t>();
    auto r = Record::next(cur);
    checkFlags(r);
    require(definition(r.kind) && r.bytes.size() <= kBlockBytes, "invalid definition");
    visit(sid, pid, r);
  }
}

inline void loadDefinitions(Trace& t, Bytes defs) {
  t.indexed = true;
  definitions(defs, [&](uint32_t sid, uint32_t pid, Record r) {
    t.metadata(t.stream(sid, pid), r);
  });
  t.checkTables();
}

inline Bytes rowsOf(const std::vector<BlockRow>& rows) {
  return {reinterpret_cast<const uint8_t*>(rows.data()), rows.size() * sizeof(BlockRow)};
}

inline uint64_t tableSum(const IndexHeader& h, Bytes rows, Bytes states, Bytes defs) {
  return checksum(checksum(checksum(checksum(0, bytesOf(h).first(offsetof(IndexHeader, tableSum))),
                                    rows), states), defs);
}

class IndexWriter : public All {
  Output output_;
  std::vector<BlockRow> rows_;
  Data states_, defs_;
  IndexHeader h_{};
  Hotspots hot_;
  uint64_t contents_ = 0;
 public:
  IndexWriter(File& file, const string& path) : output_(path) {
    h_.input = file.id();
    output_.file.put(h_);
  }

  void block(Trace& t, Stream& s, uint64_t offset, Bytes bytes) {
    uint64_t state = UINT64_MAX;
    if (s.sequence % h_.stride == 0) {
      state = states_.size();
      snapshot(states_, s);
    }
    auto size = uint32_t(t.position - offset - sizeof(Block));
    rows_.push_back({offset, t.events, s.ops, state, {size, s.id, s.pid, s.sequence}});
    contents_ = checksum(contents_, bytes);
  }

  void record(const Event& e) {
    if (e.record.kind == Kind::Op) {
      rememberSlot(e);
      hot_.record(e);
    } else if (e.record.kind == Kind::Leave) {
      auto& f = *e.frame;
      auto& s = *e.stream;
      Call c{f.enter, e.index, f.before, s.ops - f.before, s.id, f.id, f.script,
             f.task, f.parent, f.caller};
      output_.file.put(c);
      h_.callSum = checksum(h_.callSum, bytesOf(c));
      ++h_.calls;
    } else if (definition(e.record.kind)) {
      addDefinition(defs_, e.stream->id, e.stream->pid, e.record.bytes);
    }
  }

  void end(Trace& t) {
    require(t.status == "complete", "index requires a complete recording");
    h_.header = t.header;
    h_.events = t.events;
    h_.blocks = rows_.size();
    h_.states = states_.size();
    h_.defs = defs_.size();
    Bytes rows = rowsOf(rows_);
    Data metrics;
    append(metrics, t.counts);
    for (auto& [id, s] : t.streams) {
      append(metrics, id);
      append(metrics, uint32_t(s.closed));
      append(metrics, s.counters);
      for (auto& op : s.dict) {
        if (!op.length) continue;
        append(metrics, op.hits);
        append(metrics, op.first);
      }
    }
    auto branches = hot_.encode();
    metrics.insert(metrics.end(), branches.begin(), branches.end());
    append(metrics, contents_);
    h_.metrics = metrics.size();
    h_.tableSum = checksum(tableSum(h_, rows, states_, defs_), metrics);
    auto& file = output_.file;
    file.write(rows.data(), rows.size());
    file.write(states_.data(), states_.size());
    file.write(defs_.data(), defs_.size());
    file.write(metrics.data(), metrics.size());
    file.seek(0);
    file.put(h_);
    output_.publish();
  }
};

struct Query {
  uint32_t stream = 0, frame = 0, task = 0, script = 0;
  uint64_t first = 0, last = 0, startOp = 0, count = 0;
  uint64_t minOps = 0, maxOps = UINT64_MAX, occurrence = 0, limit = 20;
  bool tasks = false;
  string function;
  bool call() const { return frame || task || script || !function.empty() || tasks; }
  bool range() const { return first || last || startOp || count; }
};

struct Window {
  uint32_t stream = 0;
  uint64_t first = 0, last = 0, startOp = 0, count = 0;
};

inline Data readData(File& f, uint64_t n) {
  auto size = f.id().bytes;
  require(n <= size && f.pos() <= size - n, "invalid section length");
  Data d(n);
  f.read(d.data(), n);
  return d;
}

class Index {
  File file_;
  IndexHeader h_;
  FileId opened_;
  Data states_, metrics_;
  std::vector<BlockRow> rows_;
  void recoverArguments(File&, Trace&, Stream&, uint32_t);

  void verifyCopy(File& input, uint64_t expected) const {
    // v1 has no payload checksum. Its remaining portable identity is the
    // length, mtime, recording header, complete block directory and footer.
    if (h_.version == 1)
      require(opened_.mtime == h_.input.mtime, "stale index: v1 input mtime changed");
    input.seek(sizeof(FileHeader));
    uint64_t contents = 0;
    std::array<uint8_t, kBlockBytes> buffer;
    for (auto& r : rows_) {
      auto b = input.get<Block>();
      require(!std::memcmp(&b, &r.block, sizeof(b)), "stale index: block changed");
      input.read(buffer.data(), b.bytes);
      if (h_.version == 2) contents = checksum(contents, {buffer.data(), b.bytes});
    }
    auto b = input.get<Block>();
    require(!b.bytes && !b.stream && !b.pid && b.sequence == h_.blocks &&
            contents == expected, "stale index: input changed");
    require(input.id() == opened_, "recording changed during index verification");
  }

 public:
  Data defs;

  Index(File& input, Trace& t, const string& path)
      : file_(path), h_(file_.get<IndexHeader>("missing index header")), opened_(input.id()) {
    IndexHeader expected{};
    require(!std::memcmp(h_.magic, expected.magic, 8) && (h_.version == 1 || h_.version == 2) &&
            h_.stride == expected.stride, "unsupported index format");
    require(h_.input.bytes == opened_.bytes, "stale index: input size changed");
    auto header = input.get<FileHeader>("missing header");
    validate(header);
    require(!std::memcmp(&header, &h_.header, sizeof(header)), "stale index: header mismatch");
    t.header = header;
    auto n = file_.id().bytes - sizeof(h_);
    require(h_.calls <= n / sizeof(Call) && h_.blocks <= n / sizeof(BlockRow) &&
            h_.calls <= h_.events / 2 && h_.events <= h_.input.bytes / 4 &&
            h_.blocks <= h_.input.bytes / 20, "invalid index dimensions");
    require(h_.states <= n && h_.defs <= n - h_.states &&
            h_.metrics >= sizeof(t.counts) && h_.metrics <= n - h_.states - h_.defs &&
            n - h_.states - h_.defs - h_.metrics == h_.calls * sizeof(Call) + h_.blocks * sizeof(BlockRow),
            "incorrect index length");
    file_.seek(sizeof(h_) + h_.calls * sizeof(Call));
    rows_.resize(h_.blocks);
    file_.read(rows_.data(), rowsOf(rows_).size());
    states_ = readData(file_, h_.states);
    defs = readData(file_, h_.defs);
    metrics_ = readData(file_, h_.metrics);
    require(h_.tableSum == checksum(tableSum(h_, rowsOf(rows_), states_, defs), metrics_),
            "corrupt index directory");
    uint64_t contents = 0;
    if (h_.version == 2) {
      require(metrics_.size() >= sizeof(t.counts) + 8, "short index metrics");
      contents = load<uint64_t>(metrics_.data() + metrics_.size() - 8);
      metrics_.resize(metrics_.size() - 8);
    }
    loadDefinitions(t, defs);
    uint64_t offset = sizeof(FileHeader), prev = 0;
    for (const auto& r : rows_) {
      auto& b = r.block;
      auto& s = t.stream(b.stream, b.pid);
      require(r.offset == offset && b.bytes && b.bytes <= kBlockBytes && r.events >= prev &&
              r.events <= h_.events && r.ops >= s.ops && s.sequence == b.sequence &&
              (s.sequence % h_.stride == 0 ? r.state < h_.states : r.state == UINT64_MAX),
              "invalid index block");
      ++s.sequence;
      s.ops = r.ops;
      offset += sizeof(Block) + b.bytes;
      prev = r.events;
    }
    require(offset + sizeof(Block) == h_.input.bytes, "invalid indexed file length");
    if (opened_ != h_.input) verifyCopy(input, contents);
  }

  void metrics(Trace& t, Hotspots* hot = nullptr) const {
    Cursor c(metrics_);
    t.counts = c.get<decltype(t.counts)>();
    for (auto& [id, s] : t.streams) {
      require(c.get<uint32_t>() == id, "invalid stream metrics");
      s.closed = c.get<uint32_t>();
      s.counters = c.get<decltype(s.counters)>();
      for (auto& op : s.dict) {
        if (!op.length) continue;
        op.hits = c.get<uint64_t>();
        op.first = c.get<uint64_t>();
      }
    }
    if (hot) hot->decode(t, c.take(c.left()));
    t.events = h_.events;
    t.blocks = h_.blocks;
    t.status = "complete";
  }

  template <typename Visit>
  void calls(Visit visit) {
    file_.seek(sizeof(h_));
    uint64_t sum = 0;
    for (uint64_t i = 0; i < h_.calls; ++i) {
      auto c = file_.get<Call>("incomplete call table");
      sum = checksum(sum, bytesOf(c));
      visit(c);
    }
    require(sum == h_.callSum, "corrupt call table");
  }

  std::vector<Call> find(Trace& t, const Query& q, bool select);
  Window resolve(Trace& t, const Query& q);

  void discardCachedData() {
    // The trace already owns decoded definitions. Only export needs the
    // original dictionary. Neither the graph nor a window needs global totals.
    Data{}.swap(defs);
    Data{}.swap(metrics_);
  }

  template <class Visitor>
  Pass read(File& file, Trace& t, Window w, Visitor& out);
};

}  // namespace ruyijs::bytecode::offline
