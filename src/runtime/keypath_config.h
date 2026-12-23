#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ruyijs::keypath {
using Patterns = std::vector<std::string>;
bool ParsePatterns(std::string_view text, Patterns& patterns);

struct Config {
  std::string file;
  Patterns scripts;
  Patterns requests;
  Patterns reads;
  uint32_t maxEvents = 50000;
  uint32_t maxBytes = 8 * 1024 * 1024;
  uint32_t startMs = 0;
  uint32_t durationMs = 0;
  uint32_t sampleEvery = 1;
  uint32_t boundaryEvery = 1;
  bool noIon = false;
  bool payloads = false;
  bool Read();
  bool InWindow(uint64_t ms) const noexcept {
    return ms >= startMs && (!durationMs || ms - startMs < durationMs);
  }
};

bool Match(const Patterns& patterns, std::string_view url) noexcept;
}  // namespace ruyijs::keypath
