#ifndef RUYIJS_WEB_WORKERS_SERVICE_H
#define RUYIJS_WEB_WORKERS_SERVICE_H
#include <memory>
#include <string>
#include <string_view>
#ifdef RUYIJS_KEYPATH
#include "runtime/keypath.h"
#endif

namespace ruyijs::web_workers {
inline constexpr char kServiceRequest = '\x05', kServiceReply = '\x06';
#ifdef RUYIJS_KEYPATH
// Strip the optional private envelope before handing a request to its owner.
inline constexpr char kTracedService = '\x0b';
inline keypath::Link UnwrapService(std::string& frame) {
  if (frame.size() < 9 || frame.front() != kTracedService) return {};
  auto read = [&](size_t offset) {
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i)
      word |= uint32_t(static_cast<unsigned char>(frame[offset + i])) << (8 * i);
    return word;
  };
  keypath::Link link{read(frame.size() - 8), read(frame.size() - 4)};
  frame.resize(frame.size() - 8);
  frame.front() = kServiceRequest;
  return link;
}
#endif
// Runtime binds an existing owner's session. Transport never interprets its data.
struct Service {
  std::shared_ptr<void> owner;
  bool (*request)(void*, std::string_view, std::string*) = nullptr;
};
using ServiceFactory = bool (*)(void*, Service*);
}
#endif
