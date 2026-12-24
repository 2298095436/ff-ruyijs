#pragma once

#include "decode.h"

#include <coroutine>
#include <exception>
#include <utility>

namespace ruyijs::bytecode::offline {

// Python may stop consuming events at any time. Suspend only between complete
// blocks, with no callback, producer thread or Python object on the native stack.
// Other visitors run through to completion without suspending between blocks.
class [[nodiscard]] Pass {
 public:
  struct promise_type {
    std::exception_ptr error;
    Pass get_return_object() {
      return Pass(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { error = std::current_exception(); }
  };

 private:
  std::coroutine_handle<promise_type> handle_;
  explicit Pass(std::coroutine_handle<promise_type> handle) : handle_(handle) {}

 public:
  Pass(Pass&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
  ~Pass() { if (handle_) handle_.destroy(); }

  void advance() {
    if (!handle_.done()) handle_.resume();
    if (handle_.promise().error) std::rethrow_exception(handle_.promise().error);
  }
  void finish() {
    advance();
    require(handle_.done(), "unexpected analysis suspension");
  }
};

struct All {
  static constexpr bool prefetch = true;
  static constexpr bool checkArguments = false;
  void start(Trace&, Stream&) {}
  void block(Trace&, Stream&, uint64_t, Bytes) {}
  void record(const Event&) {}
  void end(Trace&) {}
  bool pause() const { return false; }
};

// Blocks never split a record. Keep only the active block resident, including
// when scanning a much larger file than available RAM.
template <class Visitor>
Pass scan(File& file, Trace& t, Visitor& out, bool allowPartial = false) {
  FileId before = file.id();
  std::array<uint8_t, kBlockBytes> buffer;
  file.seek(0);
  t.status = "reading";
  try {
    t.header = file.get<FileHeader>("missing header");
    validate(t.header);
    // A pull cursor can be suspended indefinitely or inherited across fork.
    // Only use the helper for uninterrupted full scans.
    ReadAhead ahead(file, Visitor::prefetch ? before.bytes : 0);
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
      out.block(t, s, offset, {buffer.data(), b.bytes});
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
      if (out.pause()) co_await std::suspend_always{};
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
