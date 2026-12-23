#pragma once

#include "bytecode/format.h"

#include <cstring>
#include <type_traits>
#include <string_view>

namespace ruyijs::bytecode {

void Start(bool child) noexcept;
void Finish() noexcept;
int Descriptor() noexcept;
bool Active() noexcept;
uint32_t Options() noexcept;
uint64_t Seed() noexcept;
bool Matches(std::string_view url) noexcept;
uint32_t NewId() noexcept;
void StopRecording(Stop reason) noexcept;
inline bool Want(Option option) noexcept { return Options() & option; }

// A stream belongs to exactly one owning JS session. Only complete records
// cross the publication boundary. No locks or heap allocation per opcode.
class Stream final {
 public:
  Stream() noexcept;
  ~Stream() { flush(); }
  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;
  void flush() noexcept;
  void begin(Kind kind, uint32_t capacity, uint8_t flags = 0) noexcept {
    if (capacity > kBlockBytes - 4) {
      StopRecording(Stop::Invalid);
      capacity = 0;
    }
    if (used_ + capacity + 4 > kBlockBytes) flush();
    mark_ = used_;
    used_ += 2;
    put(kind);
    put(flags);
  }
  template<class T>
  void put(T item) noexcept {
    static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
    raw(&item, sizeof(item));
  }
  void raw(const void* data, size_t length) noexcept {
    if (length > kBlockBytes - used_) {
      StopRecording(Stop::Invalid);
      return;
    }
    if (length) std::memcpy(bytes_ + used_, data, length);
    used_ += uint32_t(length);
  }
  void end() noexcept {
    const auto size = uint16_t(used_ - mark_);
    std::memcpy(bytes_ + mark_, &size, sizeof(size));
  }
  void chunks(Kind kind, uint32_t id, const void* data, size_t length) noexcept;

 private:
  Block block_;
  uint32_t mark_ = 0, used_ = 0;
  char bytes_[kBlockBytes];
};

}  // namespace ruyijs::bytecode
