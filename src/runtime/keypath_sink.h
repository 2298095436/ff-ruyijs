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
Link Emit(Link parent, const char* kind, std::string_view name,
          std::string_view url = {}, bool request = false, Link trigger = {}) noexcept;
}  // namespace ruyijs::keypath
