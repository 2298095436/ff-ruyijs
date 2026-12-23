// Standalone Linux tests for the non-JS side of the recorder.
#include "runtime/keypath_sink.h"
#include "web_workers/keypath_frame.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/resource.h>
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
  assert(MessageBytes(frame) == 8);
  assert(LinkFits(8, ruyijs::Pipe::kMaxFrame - 16));
  assert(!LinkFits(8, ruyijs::Pipe::kMaxFrame - 15));
  assert(!LinkFits(ruyijs::Pipe::kMaxFrame, 0));
  auto received = TakeMessage(frame);
  assert(frame == "\x01payload" && received.trace == 0xfffffffeU && received.span == 0x01020304U);
  assert(!TakeMessage(frame));
  assert(MessageBytes(frame) == frame.size());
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
  for (const auto* key : {"RUYIJS_KEYPATH_SCRIPTS", "RUYIJS_KEYPATH_REQUESTS", "RUYIJS_KEYPATH_READS"}) {
    const auto original = std::getenv(key);
    const std::string value = original ? original : "";
    for (const auto& bad : {std::string("a,,b"), std::string(1025, 'x'), std::string(8193, 'y')}) {
      setenv(key, bad.c_str(), 1);
      Process process;
      assert(!Settings() && WorkerDescriptor() < 0);
    }
    setenv(key, value.c_str(), 1);
  }
  setenv("RUYIJS_KEYPATH_NO_ION", "invalid", 1);
  {
    Process process;
    assert(!Settings());
  }
  unsetenv("RUYIJS_KEYPATH_NO_ION");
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
    for (int i = 0; i < 4; ++i) assert(Emit({}, "script", "event"));
    assert(!Emit({}, "script", "last") && !Enabled());
    for (int i = 0; i < 500; ++i) assert(!Emit({}, "script", "ignored"));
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
  // Force slot reuse while checking that the producer gets its own link back.
  // Slow disks can trip the queue fuse. Only a contiguous prefix is valid.
  auto wrap = file("wrap");
  {
    Process process;
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i) {
      producers.emplace_back([] {
        for (int j = 0; j < 4000; ++j) {
          auto root = Emit({}, "script", "root");
          if (!root) break;
          assert(root.trace == root.span);
          auto child = Emit(root, "read", "Navigator.test");
          if (!child) break;
          assert(child.trace == root.trace && child.span > root.span);
        }
      });
    }
    for (auto& producer : producers) producer.join();
  }
  rows = Read(wrap);
  assert(!rows.empty() && rows.size() <= 32001);
  if (rows.back() == R"({"kind":"truncated","reason":"queue"})") rows.pop_back();
  else assert(rows.size() == 32000);
  for (size_t i = 0; i < rows.size(); ++i)
    assert(rows[i].find("\"span_id\":" + std::to_string(i + 1) + ",") != std::string::npos);
  // Record the expected string by returned ticket. The caller overwrites
  // its buffer immediately after publication, even across ring wraparound.
  auto payloads = file("payloads");
  setenv("RUYIJS_KEYPATH_PAYLOADS", "1", 1);
  constexpr size_t perThread = 1600;
  std::vector<std::string> expected(4 * perThread);
  {
    Process process;
    assert(Settings() && Settings()->payloads && Settings()->maxBytes == 256 * 1024 * 1024);
    std::vector<std::thread> producers;
    for (unsigned i = 0; i < 4; ++i) {
      producers.emplace_back([&, i] {
        for (size_t j = 0; j < perThread; ++j) {
          std::string value = std::to_string(j) + std::string(16 + j % 850, char('a' + i));
          std::u16string units(value.begin(), value.end());
          Payload text{units.size(), units.data()};
          auto link = Emit({}, "encode", "test", {}, false, {}, &text);
          assert(link && link.span <= expected.size());
          units.assign(units.size(), u'!');
          expected[link.span - 1] = ",\"length\":" + std::to_string(value.size()) +
                                    ",\"payload\":\"" + value + "\"}";
        }
      });
    }
    for (auto& producer : producers) producer.join();
  }
  rows = Read(payloads);
  assert(rows.size() == expected.size());
  for (size_t i = 0; i < rows.size(); ++i) {
    assert(rows[i].find("\"span_id\":" + std::to_string(i + 1) + ",") != std::string::npos);
    assert(!expected[i].empty() && rows[i].ends_with(expected[i]));
  }
  unsetenv("RUYIJS_KEYPATH_PAYLOADS");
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
  // A failing write must not terminate the process with SIGXFSZ.
  auto limited = file("limited");
  rlimit original{};
  assert(getrlimit(RLIMIT_FSIZE, &original) == 0);
  rlimit small{64, original.rlim_max};
  assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
  {
    Process process;
    assert(!Settings() && WorkerDescriptor() < 0);
  }
  assert(setrlimit(RLIMIT_FSIZE, &original) == 0);
  assert(!fs::exists(limited));
  {
    Process process;
    assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
    assert(Emit({}, "script", "root"));
  }
  assert(setrlimit(RLIMIT_FSIZE, &original) == 0);
  assert(fs::file_size(limited) <= 64);
  auto pending = file("pending");
  std::shared_ptr<void> pin;
  std::weak_ptr<void> lifetime;
  {
    Process process;
    pin = KeepAlive();
    lifetime = pin;
    assert(Emit({}, "script", "root"));
  }
  assert(!lifetime.expired() && !Enabled() && !KeepAlive());
  assert(!Emit({}, "script", "late"));
  pin.reset();
  assert(lifetime.expired() && Read(pending).size() == 1);
}
