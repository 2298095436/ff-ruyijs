// White-box checks use the real slot state to model a producer killed after
// its CAS without adding fault injection branches in the production recorder.
#include "bytecode/sink.cpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <vector>

namespace bc = ruyijs::bytecode;
namespace fs = std::filesystem;

template<typename T>
T Read(std::ifstream& in) {
  T value{};
  assert(in.read(reinterpret_cast<char*>(&value), sizeof(T)));
  return value;
}

void Check(const fs::path& path, bc::Stop expected, uint32_t count) {
  std::ifstream input(path, std::ios::binary);
  auto header = Read<bc::FileHeader>(input);
  assert(!std::memcmp(header.magic, "RUYIBC\r\n", 8));
  assert(header.version == 1 && header.engine == 160);
  assert(fs::file_size(path) <= header.maxBytes);
  std::map<uint32_t, uint32_t> seq;
  for (uint32_t i = 0; i < count; ++i) {
    auto block = Read<bc::Block>(input);
    assert(block.pid == uint32_t(getpid()) && block.stream);
    assert(block.sequence == seq[block.stream]++);
    assert(block.bytes == 12);
    assert(Read<uint16_t>(input) == 12);
    assert(Read<bc::Kind>(input) == bc::Kind::Task);
    assert(!Read<uint8_t>(input));
    assert(Read<uint32_t>(input) == block.sequence);
    assert(Read<uint32_t>(input) == ~block.sequence);
  }
  auto footer = Read<bc::Block>(input);
  assert(!footer.bytes && !footer.stream && footer.sequence == count);
  assert(footer.pid == uint32_t(expected));
  assert(input.peek() == EOF);
  if (count) assert(seq.size() == 8);
}

void WriteMany() {
  bc::Stream stream;
  for (uint32_t i = 0; i < 5000; ++i) {
    stream.begin(bc::Kind::Task, 8);
    stream.put(i);
    stream.put(~i);
    stream.end();
    stream.flush();
  }
}

int main(int argc, char** argv) {
  assert(argc == 2);
  const fs::path dir(argv[1]);
  auto start = [&](const char* file) {
    setenv("RUYIJS_BYTECODE_FILE", (dir / file).c_str(), 1);
    bc::Start(false);
  };
  start("off");
  assert(!bc::Active() && bc::Descriptor() == -1);
  setenv("RUYIJS_BYTECODE_TRACE", "1", 1);
  setenv("RUYIJS_BYTECODE_SCRIPTS", "*/a.js,root", 1);
  start("quiet");
  assert(bc::Active() && bc::Descriptor() >= 5);
  assert(bc::Matches("dir/a.js") && !bc::Matches("dir/b.js"));
  bc::Finish();
  assert(!fs::exists(dir / "quiet"));
  start("threads");
  std::vector<std::thread> writers;
  for (int i = 0; i < 8; ++i) writers.emplace_back(WriteMany);
  for (auto& writer : writers) writer.join();
  bc::Finish();
  Check(dir / "threads", bc::Stop::Complete, 40000);
  start("threads");
  WriteMany();
  bc::Finish();
  Check(dir / "threads", bc::Stop::Complete, 40000);
  start("orphan");
  bc::owner->ring->tail.fetch_add(1);
  bc::Finish();
  Check(dir / "orphan", bc::Stop::Producer, 0);
  setenv("RUYIJS_BYTECODE_MAX_BYTES", "48", 1);
  start("budget");
  WriteMany();
  bc::Finish();
  Check(dir / "budget", bc::Stop::Budget, 0);
}
