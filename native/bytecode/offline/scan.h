#pragma once

#include "decode.h"

namespace ruyijs::bytecode::offline {

struct All {
  void start(Trace&, Stream&) {}
  void block(Trace&, Stream&, uint64_t) {}
  void record(const Event&) {}
  void end(Trace&) {}
};

// Blocks never split a record. Keep only the active block resident, including
// when scanning a much larger file than available RAM.
template <class Visitor>
void scan(File& file, Trace& t, Visitor& out, bool allowPartial = false) {
  FileId before = file.id();
  std::array<uint8_t, kBlockBytes> buffer;
  file.seek(0);
  t.status = "reading";
  try {
    t.header = file.get<FileHeader>("missing header");
    validate(t.header);
    ReadAhead ahead(file, before.bytes);
    for (;;) {
      auto offset = file.pos();
      ahead.advance(offset);
      auto b = file.get<Block>("missing footer or incomplete block");
      require(file.pos() + b.bytes <= t.header.maxBytes, "file exceeds declared budget");
      if (!b.bytes) {
        require(!b.stream && b.sequence == t.blocks && b.pid < std::size(stops), "invalid footer");
        require(file.pos() == before.bytes, "trailing bytes");
        if (b.pid) throw Incomplete(stops[b.pid]);
        t.finish();
        break;
      }
      require(b.bytes <= buffer.size(), "invalid block");
      auto& s = t.stream(b.stream, b.pid);
      if (b.sequence != s.sequence)
        throw Incomplete("stream " + std::to_string(s.id) + " discontinuity");
      file.read(buffer.data(), b.bytes, "incomplete block");
      t.position = file.pos();
      out.block(t, s, offset);
      ++s.sequence;
      Cursor block({buffer.data(), b.bytes});
      while (block.left()) {
        auto rec = Record::next(block);
        Event e;
        e.record = rec;
        e.index = t.events + 1;
        e.stream = &s;
        t.decode(e);
        if (rec.event()) t.consume(e);
        out.record(e);
        if (rec.kind == Kind::Leave) s.frames.pop_back();
      }
      ++t.blocks;
    }
    t.status = "complete";
  } catch (const Incomplete& err) {
    t.status = err.what();
    if (!allowPartial) throw;
  }
  require(file.id() == before, "recording changed during scan");
  out.end(t);
}

}  // namespace ruyijs::bytecode::offline
