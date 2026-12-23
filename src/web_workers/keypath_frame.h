#pragma once
// Only the instrumented shell exchanges these private frames. The structured
// clone payload and the worker service request are restored before decoding.
#include "runtime/keypath.h"
#include "runtime/pipe.h"
#include <string>
#include <string_view>

namespace ruyijs::web_workers {
inline constexpr char kTracedService = '\x0b', kTracedMessage = '\x0c', kTracedToken = '\x0d';
inline constexpr size_t kLinkBytes = sizeof(keypath::Link);

inline bool LinkFits(size_t size, size_t queued) noexcept {
  return size <= Pipe::kMaxFrame - kLinkBytes &&
         queued <= Pipe::kMaxQueuedBytes - sizeof(uint32_t) - size - kLinkBytes;
}

inline size_t MessageBytes(const std::string& frame) noexcept {
  if (frame.size() > kLinkBytes &&
      (frame.front() == kTracedMessage || frame.front() == kTracedToken))
    return frame.size() - kLinkBytes;
  return frame.size();
}

inline bool AppendLink(std::string& frame, keypath::Link link) noexcept {
  if (!link || frame.size() > Pipe::kMaxFrame - kLinkBytes) return false;
  try {
    frame.reserve(frame.size() + kLinkBytes);
    for (auto word : {link.trace, link.span
#ifdef RUYIJS_BYTECODE
                      , link.source
#endif
                     })
      for (unsigned i = 0; i < 4; ++i) frame.push_back(char(word >> (8 * i)));
    return true;
  } catch (...) {
    return false;
  }
}

inline keypath::Link ReadLink(std::string_view frame) noexcept {
  auto word = [bytes = frame.substr(frame.size() - kLinkBytes)](size_t offset) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
      value |= uint32_t(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    return value;
  };
  return {word(0), word(4)
#ifdef RUYIJS_BYTECODE
          , word(8)
#endif
         };
}

inline void TraceMessage(std::string& frame, size_t queued) noexcept {
  if (frame.empty() || !LinkFits(frame.size(), queued)) return;
  if (AppendLink(frame, keypath::Schedule("worker.message")))
    frame.front() = frame.front() == '\x02' ? kTracedToken : kTracedMessage;
}

inline keypath::Link TakeMessage(std::string& frame) noexcept {
  if (frame.size() <= kLinkBytes ||
      (frame.front() != kTracedMessage && frame.front() != kTracedToken)) return {};
  auto link = ReadLink(frame);
  frame.resize(frame.size() - kLinkBytes);
  frame.front() = frame.front() == kTracedToken ? '\x02' : '\x01';
  return link;
}
}  // namespace ruyijs::web_workers
