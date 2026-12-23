#ifdef RUYIJS_KEYPATH
#include "runtime/keypath_config.h"

#include <charconv>
#include <cstdlib>
#include <unistd.h>

namespace ruyijs::keypath {
namespace {
std::string_view Env(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

bool Number(const char* name, uint32_t& value, uint32_t low, uint32_t high) {
  auto text = Env(name);
  if (text.empty()) return true;
  auto end = text.data() + text.size();
  auto result = std::from_chars(text.data(), end, value);
  return result.ec == std::errc{} && result.ptr == end && value >= low && value <= high;
}

}  // namespace

bool ParsePatterns(std::string_view text, Patterns& patterns) {
  if (text.empty() || text.size() > 8192) return false;
  for (;;) {
    auto end = text.find_first_of(",\n");
    auto part = text.substr(0, end);
    if (part.empty() || part.size() > 1024 || patterns.size() >= 32) return false;
    patterns.emplace_back(part);
    if (end == text.npos) return true;
    text.remove_prefix(end + 1);
  }
}

namespace {
// Only '*' is special. '?' is the URL query delimiter. No recursive globbing
// or script-controlled regular expressions on the execution thread.
bool Glob(std::string_view pattern, std::string_view text) noexcept {
  size_t p = 0, i = 0, star = pattern.npos, next = 0;
  while (i < text.size()) {
    if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      next = i;
    } else if (p < pattern.size() && pattern[p] == text[i]) {
      ++p;
      ++i;
    } else if (star != pattern.npos) {
      p = star + 1;
      i = ++next;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}
}  // namespace

bool Match(const Patterns& patterns, std::string_view url) noexcept {
  if (url.empty() || url.size() > 8192) return false;
  for (const auto& pattern : patterns)
    if (Glob(pattern, url)) return true;
  return false;
}

bool Config::Read() {
  if (Env("RUYIJS_KEYPATH_TRACE") != "1") return false;
  auto path = Env("RUYIJS_KEYPATH_FILE");
  if (path.empty() || path.size() > 4095 || !ParsePatterns(Env("RUYIJS_KEYPATH_SCRIPTS"), scripts))
    return false;
  auto filter = Env("RUYIJS_KEYPATH_REQUESTS");
  if (!filter.empty() && !ParsePatterns(filter, requests)) return false;
  auto properties = Env("RUYIJS_KEYPATH_READS");
  if (!properties.empty() && !ParsePatterns(properties, reads)) return false;
  file = path;
  std::string pid = std::to_string(getpid());
  for (auto pos = file.find("{pid}"); pos != file.npos; pos = file.find("{pid}", pos + pid.size()))
    file.replace(pos, 5, pid);
  auto ion = Env("RUYIJS_KEYPATH_NO_ION");
  if (!ion.empty() && ion != "0" && ion != "1") return false;
  noIon = ion == "1";
  auto capture = Env("RUYIJS_KEYPATH_PAYLOADS");
  if (!capture.empty() && capture != "0" && capture != "1") return false;
  payloads = capture == "1";
  if (payloads) maxBytes = 256 * 1024 * 1024;
  return Number("RUYIJS_KEYPATH_MAX_EVENTS", maxEvents, 1, 10000000) &&
         Number("RUYIJS_KEYPATH_MAX_BYTES", maxBytes, 64, 1024 * 1024 * 1024) &&
         Number("RUYIJS_KEYPATH_START_MS", startMs, 0, UINT32_MAX) &&
         Number("RUYIJS_KEYPATH_DURATION_MS", durationMs, 0, UINT32_MAX) &&
         Number("RUYIJS_KEYPATH_SAMPLE_EVERY", sampleEvery, 1, 10000000) &&
         Number("RUYIJS_KEYPATH_BOUNDARY_EVERY", boundaryEvery, 1, 10000000);
}
}  // namespace ruyijs::keypath
#endif
