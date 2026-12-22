// Standalone Linux tests for the non-JS side of the recorder.
#include "runtime/keypath_sink.h"
#include "web_workers/keypath_frame.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

using namespace ruyijs::keypath;
namespace fs = std::filesystem;

std::vector<std::string> Read(const fs::path& path) {
  std::ifstream input(path);
  assert(input);
  std::vector<std::string> rows;
  for (std::string line; std::getline(input, line);) rows.push_back(line);
  return rows;
}

int main(int argc, char** argv) {
  assert(argc == 2);
  const fs::path dir = argv[1];
  auto file = [&](const char* name) {
    auto path = dir / name;
    setenv("RUYIJS_KEYPATH_FILE", path.c_str(), 1);
    return path;
  };
  const auto off = file("disabled");
  setenv("RUYIJS_KEYPATH_SCRIPTS", "https://local.test/a*.js,exact?x=1", 1);
  unsetenv("RUYIJS_KEYPATH_TRACE");
  {
    Process process;
    assert(!Settings() && !Enabled() && WorkerDescriptor() < 0);
    assert(!Emit({}, "script", "ignored"));
  }
  assert(!fs::exists(off));
  using namespace ruyijs::web_workers;
  std::string frame = "Xpayload";
  assert(AppendLink(frame, {0xfffffffeU, 0x01020304U}));
  frame.front() = kTracedMessage;
  auto received = TakeMessage(frame);
  assert(frame == "\x01payload" && received.trace == 0xfffffffeU && received.span == 0x01020304U);
  assert(!TakeMessage(frame));
  std::string full(ruyijs::Pipe::kMaxFrame, 'x');
  assert(!AppendLink(full, {1, 2}) && full.size() == ruyijs::Pipe::kMaxFrame);
  setenv("RUYIJS_KEYPATH_TRACE", "1", 1);
  setenv("RUYIJS_KEYPATH_START_MS", "50", 1);
  setenv("RUYIJS_KEYPATH_DURATION_MS", "5", 1);
  Config config;
  assert(config.Read());
  assert(!config.InWindow(49) && config.InWindow(50) && config.InWindow(54) && !config.InWindow(55));
  assert(Match(config.scripts, "https://local.test/a.js"));
  assert(Match(config.scripts, "https://local.test/app.js"));
  assert(!Match(config.scripts, "https://local.test/app.js.map"));
  assert(!Match(config.scripts, "https://local.test/third.js"));
  assert(Match(config.scripts, "exact?x=1") && !Match(config.scripts, "exact0x=1"));
  unsetenv("RUYIJS_KEYPATH_START_MS");
  unsetenv("RUYIJS_KEYPATH_DURATION_MS");
  for (auto bad : {"-1", "0", "1e5", "34bad", "4294967296"}) {
    setenv("RUYIJS_KEYPATH_MAX_EVENTS", bad, 1);
    Process process;
    assert(!Settings());
  }
  setenv("RUYIJS_KEYPATH_MAX_EVENTS", "5", 1);
  setenv("RUYIJS_KEYPATH_SAMPLE_EVERY", "3", 1);
  auto events = file("events");
  {
    Process process;
    assert(Sample() && !Sample() && !Sample() && Sample());
    for (int i = 0; i < 500; ++i) Emit({}, "script", "event");
  }
  auto rows = Read(events);
  assert(rows.size() == 5 && rows.back().find("\"reason\":\"events\"") != std::string::npos);
  unsetenv("RUYIJS_KEYPATH_MAX_EVENTS");
  unsetenv("RUYIJS_KEYPATH_SAMPLE_EVERY");
  setenv("RUYIJS_KEYPATH_MAX_BYTES", "256", 1);
  auto bytes = file("bytes");
  {
    Process process;
    for (int i = 0; i < 500; ++i) Emit({}, "script", "event");
  }
  assert(fs::file_size(bytes) <= 256 && Read(bytes).back().find("\"reason\":\"bytes\"") != std::string::npos);
  unsetenv("RUYIJS_KEYPATH_MAX_BYTES");
  auto redacted = file("redacted");
  {
    Process process;
    for (const char* url : {"DATA:text/plain,secret", "blob:secret", "JavaScript:secret",
                            "https://user:secret@local.test/a.js?secret#secret"})
      assert(Emit({}, "script", "root", url));
  }
  auto safe = Read(redacted);
  assert(safe.size() == 4);
  for (const auto& line : safe) assert(line.find("secret") == std::string::npos);
  auto concurrent = file("concurrent");
  {
    Process process;
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i) {
      producers.emplace_back([] {
        auto parent = Emit({}, "script", "root", "https://user:private@local.test/a.js?secret");
        for (int j = 0; j < 128; ++j) Emit(parent, "read", "Navigator.test");
      });
    }
    for (auto& producer : producers) producer.join();
  }
  rows = Read(concurrent);
  assert(rows.size() == 4 * 129);
  for (size_t i = 0; i < rows.size(); ++i) {
    assert(rows[i].find("\"span_id\":" + std::to_string(i + 1) + ",") != std::string::npos);
    assert(rows[i].find("private") == std::string::npos && rows[i].find("secret") == std::string::npos);
  }
  // An existing path (even a FIFO with no reader) cannot hold up shutdown.
  auto fifo = file("fifo");
  assert(mkfifo(fifo.c_str(), 0600) == 0);
  auto start = std::chrono::steady_clock::now();
  {
    Process process;
    Emit({}, "script", "root");
  }
  assert(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
  assert(fs::is_fifo(fifo));
  auto existing = file("existing");
  std::ofstream(existing) << "preserve";
  {
    Process process;
    Emit({}, "script", "root");
  }
  assert(Read(existing) == std::vector<std::string>{"preserve"});
}
