#pragma once
#include "runtime/keypath.h"
#include "runtime/keypath_config.h"
#include <memory>

namespace ruyijs::keypath {
// fd 3 exists in a traced worker only, between dup2 and closefrom in spawn.
inline constexpr int kChildFd = 3;
// Acquired on the owning session before a detached HTTP task is launched.
std::shared_ptr<void> KeepAlive() noexcept;
const Config* Settings() noexcept;
bool Sample() noexcept;
// Borrowed only for the duration of Emit. Empty text is a real payload.
struct Payload {
  size_t length;
  const char16_t* twoByte;
  const uint8_t* latin1 = nullptr;
  char16_t operator[](size_t i) const noexcept {
    return latin1 ? latin1[i] : twoByte[i];
  }
};
Link Emit(Link parent, const char* kind, std::string_view name,
          std::string_view url = {}, bool request = false, Link trigger = {},
          const Payload* payload = nullptr) noexcept;
}  // namespace ruyijs::keypath
