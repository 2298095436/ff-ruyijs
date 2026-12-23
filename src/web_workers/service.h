#ifndef RUYIJS_WEB_WORKERS_SERVICE_H
#define RUYIJS_WEB_WORKERS_SERVICE_H
#include <memory>
#include <string>
#include <string_view>
#ifdef RUYIJS_KEYPATH
#include "web_workers/keypath_frame.h"
#endif

namespace ruyijs::web_workers {
inline constexpr char kServiceRequest = '\x05', kServiceReply = '\x06';
#ifdef RUYIJS_KEYPATH
// Strip the optional private envelope before handing a request to its owner.
inline keypath::Link UnwrapService(std::string& frame) {
  if (frame.size() <= kLinkBytes || frame.front() != kTracedService) return {};
  auto link = ReadLink(frame);
  frame.resize(frame.size() - kLinkBytes);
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
