#pragma once

#include "select.h"

namespace ruyijs::bytecode::offline {

// RUYIWN is a bounded view into an existing recording. Each
// chunk starts with the original event id, followed by contiguous records
// from the selected stream. The dictionary is appended after the body so
// only referenced scripts and source/task ancestors need to be written.
struct WindowHeader {
  char magic[8] = {'R','U','Y','I','W','N','\r','\n'};
  uint32_t version = 1, stream = 0;
  FileHeader header{};
  uint32_t pid = 0, reserved = 0;
  uint64_t first = 0, last = 0, events = 0, blocks = 0;
  uint64_t state = 0, defs = 0, bodySum = 0, sum = 0;
};
struct Chunk {
  uint64_t index;
  uint32_t bytes, count;
};

static_assert(sizeof(WindowHeader) == 120 && sizeof(Chunk) == 16);

inline bool isWindow(File& file) {
  if (file.id().bytes < 8) return false;
  auto magic = file.get<std::array<char, 8>>();
  file.seek(0);
  return !std::memcmp(magic.data(), WindowHeader{}.magic, 8);
}

inline uint64_t windowSum(const WindowHeader& h, Bytes state, Bytes defs) {
  return checksum(checksum(checksum(0, bytesOf(h).first(offsetof(WindowHeader, sum))), state), defs);
}

// v5 prefixes the ordinary v4 positional evidence with groups of typed
// slots. No values or event numbers from before the window are copied.
inline void saveTypedArguments(Data& state, const Stream& stream) {
  append(state, uint32_t(stream.typedArguments.size()));
  for (auto& [id, groups] : stream.typedArguments) {
    append(state, id);
    append(state, uint32_t(groups.size()));
    for (auto& g : groups) {
      append(state, g.slot);
      append(state, g.count);
      append(state, g.width);
      append(state, g.object);
      append(state, g.store);
      append(state, g.buffer);
      append(state, g.offset);
      append(state, uint32_t(g.sources.size()));
      for (auto& src : g.sources) {
        append(state, src.first);
        append(state, src.last);
        append(state, src.event);
      }
    }
  }
}

inline void loadTypedArguments(Cursor& cur, Stream& stream, const WindowHeader& h) {
  auto calls = cur.get<uint32_t>();
  require(calls && calls <= cur.left() / 8, "invalid typed call count");
  for (uint32_t i = 0; i < calls; ++i) {
    auto id = cur.get<uint32_t>(), count = cur.get<uint32_t>();
    require(id && count && count <= cur.left() / 48 && !stream.typedArguments.contains(id),
            "invalid typed call");
    auto& groups = stream.typedArguments[id];
    uint32_t next = 0;
    for (uint32_t j = 0; j < count; ++j) {
      auto& g = groups.emplace_back();
      g.slot = cur.get<uint32_t>();
      g.count = cur.get<uint32_t>();
      g.width = cur.get<uint32_t>();
      g.object = cur.get<uint64_t>();
      g.store = cur.get<uint64_t>();
      g.buffer = cur.get<uint64_t>();
      g.offset = cur.get<uint64_t>();
      auto n = cur.get<uint32_t>();
      if (g.slot == receiverSlot) {
        require(!j && g.count == 1, "invalid typed receiver");
      } else {
        require(g.slot >= next && g.slot < (1u << 20) && g.count &&
                g.count <= (1u << 20) - g.slot, "invalid typed slots");
        next = g.slot + g.count;
      }
      require(g.object && g.store && (g.width == 1 || g.width == 2 || g.width == 4 ||
              g.width == 8) && g.offset <= maxBytes - g.count * g.width &&
              !(g.offset % g.width) && n && n <= cur.left() / 16 &&
              n <= g.count * g.width, "invalid typed argument range");
      uint32_t end = 0;
      for (uint32_t k = 0; k < n; ++k) {
        auto first = cur.get<uint32_t>(), last = cur.get<uint32_t>();
        auto event = cur.get<uint64_t>();
        require(first >= end && first < last && last <= g.count * g.width &&
                (!event || (event >= h.first && event <= h.last)), "invalid typed source");
        g.sources.push_back({first, last, event});
        end = last;
      }
    }
  }
}

class Extract : public All {
  Output output_;
  const Data& dictionary_;
  WindowHeader h_{};
  Data state_, chunk_;
  Chunk head_{};

  void flush() {
    if (!head_.count) return;
    head_.bytes = uint32_t(chunk_.size());
    output_.file.put(head_);
    output_.file.write(chunk_.data(), chunk_.size());
    h_.bodySum = checksum(checksum(h_.bodySum, bytesOf(head_)), chunk_);
    ++h_.blocks;
    head_ = {};
    chunk_.clear();
  }

  Data dictionary(Trace& t) {
    auto& s = t.streams.at(h_.stream);
    Data defs;
    definitions(dictionary_, [&](uint32_t sid, uint32_t pid, Record r) {
      if (r.kind == Kind::Source || r.kind == Kind::Task) {
        if (!t.known(r.body().get<uint32_t>())) return;
      } else {
        if (sid != h_.stream) return;
        if (r.kind == Kind::Opcode) {
          if (!s.dict[r.body().get<uint8_t>()].hits) return;
        } else if (!s.scripts.contains(r.body().get<uint32_t>())) return;
      }
      addDefinition(defs, sid, pid, r.bytes);
    });
    return defs;
  }

 public:
  static constexpr bool checkArguments = true;
  Extract(const string& path, const Data& dictionary) : output_(path), dictionary_(dictionary) {
    output_.file.put(h_);
    chunk_.reserve(kBlockBytes);
  }

  void start(Trace& t, Stream& s) {
    h_.header = t.header;
    if (!s.frames.empty()) h_.version = 2;
    h_.stream = s.id;
    h_.pid = s.pid;
    snapshot(state_, s);
  }

  void record(const Event& e) {
    if (!h_.first) h_.first = e.index;
    auto r = e.record;
    if (chunk_.size() + r.bytes.size() > kBlockBytes || e.index != h_.last + 1) flush();
    if (!head_.count) head_.index = e.index;
    chunk_.insert(chunk_.end(), r.bytes.begin(), r.bytes.end());
    ++head_.count;
    h_.last = e.index;
  }

  void end(Trace& t) {
    flush();
    auto& stream = t.streams.at(h_.stream);
    auto& cuts = stream.cutArguments;
    if (!stream.typedArguments.empty()) {
      h_.version = 5;
      saveTypedArguments(state_, stream);
    } else if (!cuts.empty()) {
      h_.version = 3;
      for (auto& [frame, slots] : cuts)
        if (std::any_of(slots.begin(), slots.end(), [](auto& s) { return s.event != 0; }))
          h_.version = 4;
    }
    for (auto& [frame, slots] : cuts) {
      append(state_, frame);
      append(state_, uint32_t(slots.size()));
      for (auto [slot, event] : slots) {
        append(state_, slot);
        if (h_.version >= 4) append(state_, event);
      }
    }
    auto defs = dictionary(t);
    h_.events = t.events;
    h_.state = state_.size();
    h_.defs = defs.size();
    h_.sum = windowSum(h_, state_, defs);
    auto& f = output_.file;
    f.write(state_.data(), state_.size());
    f.write(defs.data(), defs.size());
    f.seek(0);
    f.put(h_);
    output_.publish();
  }

  const WindowHeader& header() const { return h_; }
};

template <class Visitor>
Pass readWindow(File& file, Trace& t, Visitor& out) {
  auto before = file.id();
  auto h = file.get<WindowHeader>("incomplete window header");
  require(!std::memcmp(h.magic, WindowHeader{}.magic, 8) && h.version >= 1 && h.version <= 5 &&
          !h.reserved && h.first && h.first <= h.last && h.last <= (1ULL << 38) &&
          h.events && h.events <= h.last - h.first + 1 && h.blocks && h.blocks <= h.events,
          "invalid window header");
  validate(h.header);
  t.header = h.header;
  t.status = "reading";
  t.window = h.stream;
  auto size = before.bytes - sizeof(h);
  require(h.state >= 24 && h.state <= size && h.defs <= size - h.state, "invalid window size");
  auto end = before.bytes - h.defs - h.state;
  file.seek(end);
  auto state = readData(file, h.state);
  auto defs = readData(file, h.defs);
  require(windowSum(h, state, defs) == h.sum, "corrupt window metadata");
  loadDefinitions(t, defs);
  auto& s = t.stream(h.stream, h.pid);
  Cursor checkpoint(state);
  restore(s, checkpoint);
  if (h.version >= 5) loadTypedArguments(checkpoint, s, h);
  if (h.version >= 3) {
    while (checkpoint.left()) {
      auto id = checkpoint.get<uint32_t>(), count = checkpoint.get<uint32_t>();
      require(id && count && count <= checkpoint.left() / (h.version >= 4 ? 12 : 4) &&
              !s.cutArguments.contains(id),
              "invalid forwarded arguments");
      auto& slots = s.cutArguments[id];
      slots.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        auto slot = checkpoint.get<uint32_t>();
        require(slot == receiverSlot || slot < argumentSlot, "invalid forwarded slot");
        auto event = h.version >= 4 ? checkpoint.get<uint64_t>() : 0;
        require(!event || (event >= h.first && event <= h.last), "invalid forwarded event");
        slots.push_back({slot, event});
      }
    }
  }
  checkpoint.finish();
  out.start(t, s);
  file.seek(sizeof(h));
  uint64_t prev = 0, sum = 0;
  std::array<uint8_t, kBlockBytes> buffer;
  for (; t.blocks < h.blocks; ++t.blocks) {
    auto block = file.get<Chunk>("incomplete window chunk");
    require(block.index > prev && (prev || block.index == h.first) && block.index <= h.last &&
            block.count && block.count <= h.last - block.index + 1 &&
            block.bytes <= kBlockBytes && file.pos() + block.bytes <= end, "invalid window chunk");
    file.read(buffer.data(), block.bytes);
    ++s.sequence;
    Bytes bytes{buffer.data(), block.bytes};
    sum = checksum(checksum(sum, bytesOf(block)), bytes);
    Cursor cur(bytes);
    for (uint32_t i = 0; i < block.count; ++i) {
      Event e;
      e.index = prev = block.index + i;
      e.stream = &s;
      e.record = Record::next(cur);
      require(e.record.event(), "non-event in window");
      t.decode(e);
      t.consume(e);
      out.record(e);
      if (e.record.kind == Kind::Leave) s.frames.pop_back();
    }
    cur.finish();
    if (out.pause()) co_await std::suspend_always{};
  }
  require(prev == h.last && h.events == t.events && sum == h.bodySum && file.pos() == end,
          "corrupt window body");
  t.checkTables();
  require(file.id() == before, "window changed during scan");
  t.status = "complete";
  out.end(t);
}

}  // namespace ruyijs::bytecode::offline
