#include "bytecode/sink.h"

#include "runtime/keypath_config.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <linux/futex.h>
#include <memory>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace ruyijs::bytecode {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kCapacity = 512;
constexpr uint32_t kMagic = 0x31434252;
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

struct Slot {
  std::atomic<uint32_t> ready{0};
  Block block;
  char data[kBlockBytes];
};

struct Ring {
  uint32_t magic = kMagic;
  std::atomic<uint32_t> ids{1};
  std::atomic<uint32_t> reason{0};
  alignas(64) std::atomic<uint64_t> tail{0};
  alignas(64) std::atomic<uint64_t> head{0};
  std::atomic<uint32_t> waiting{0};
  Slot slots[kCapacity];
};

struct Sink {
  FileHeader header{};
  std::string file;
  keypath::Patterns patterns;
  Ring* ring = nullptr;
  int share = -1;
  bool child = false;
  std::atomic<bool> closing{false};
  pthread_t writer{};

  ~Sink() {
    if (ring) munmap(ring, sizeof(Ring));
    if (share >= 0) close(share);
  }
};
std::shared_ptr<Sink> owner;
std::atomic<Sink*> active{nullptr};

std::string_view Env(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

bool Parse(std::string_view input, uint64_t& result) {
  const auto* end = input.data() + input.size();
  auto parsed = std::from_chars(input.data(), end, result);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool Configure(Sink& sink) {
  if (Env("RUYIJS_BYTECODE_TRACE") != "1") return false;
  sink.file = Env("RUYIJS_BYTECODE_FILE");
  if (sink.file.empty() || sink.file.size() > 4095 ||
      !keypath::ParsePatterns(Env("RUYIJS_BYTECODE_SCRIPTS"), sink.patterns)) return false;
  auto pid = std::to_string(getpid());
  for (auto i = sink.file.find("{pid}"); i != sink.file.npos; i = sink.file.find("{pid}", i + pid.size()))
    sink.file.replace(i, 5, pid);
  auto& h = sink.header;
  h.maxBytes = 256ULL << 20;
  auto budget = Env("RUYIJS_BYTECODE_MAX_BYTES");
  if (!budget.empty() && (!Parse(budget, h.maxBytes) ||
      h.maxBytes < sizeof(FileHeader) + sizeof(Block) || h.maxBytes > (1ULL << 40))) return false;
  auto option = [&](const char* name, Option flag, bool on) {
    auto text = Env(name);
    if (!text.empty() && text != "0" && text != "1") return false;
    if (text.empty() ? on : text == "1") h.options |= flag;
    return true;
  };
  auto seed = Env("RUYIJS_BYTECODE_SEED");
  if (!seed.empty()) {
    if (!Parse(seed, h.seed)) return false;
    h.options |= Seeded;
  }
  return option("RUYIJS_BYTECODE_CHAIN", Follow, true) &&
         option("RUYIJS_BYTECODE_NATIVE", Natives, true) &&
         option("RUYIJS_BYTECODE_VAULT", Vault, true) &&
         option("RUYIJS_BYTECODE_OBJECT_IDS", ObjectIds, false) &&
         option("RUYIJS_BYTECODE_INTERPRET", Force, true) &&
         (!(h.options & Seeded) || (h.options & Force)) &&
         option("RUYIJS_BYTECODE_STATS", Stats, false);
}

void Wake(Ring& ring) noexcept {
  if (ring.waiting.load() && ring.waiting.exchange(0))
    syscall(SYS_futex, &ring.waiting, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void Fail(Ring& ring, Stop reason) noexcept {
  uint32_t expected = 0;
  ring.reason.compare_exchange_strong(expected, uint32_t(reason));
  Wake(ring);
}

bool Write(int fd, const void* ptr, size_t length) noexcept {
  auto* bytes = static_cast<const char*>(ptr);
  while (length) {
    auto n = write(fd, bytes, length);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    bytes += n;
    length -= size_t(n);
  }
  return true;
}

void* Drain(void* arg) noexcept {
  std::unique_ptr<std::shared_ptr<Sink>> pin(static_cast<std::shared_ptr<Sink>*>(arg));
  Sink& sink = **pin;
  Ring& ring = *sink.ring;
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGXFSZ);
  if (pthread_sigmask(SIG_BLOCK, &signals, nullptr)) {
    Fail(ring, Stop::Io);
    return nullptr;
  }
  uint64_t bytes = sizeof(FileHeader);
  uint64_t head = 0;
  int fd = -1;
  auto openFile = [&]() {
    if (fd >= 0) return true;
    fd = open(sink.file.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW |
              O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd >= 0 && Write(fd, &sink.header, sizeof(sink.header))) return true;
    Fail(ring, Stop::Io);
    return false;
  };
  Clock::time_point stalled{};
  for (;;) {
    Slot& slot = ring.slots[head % kCapacity];
    if (!slot.ready.load(std::memory_order_acquire)) {
      ring.waiting.store(1);
      if (!slot.ready.load(std::memory_order_acquire)) {
        const bool closing = sink.closing.load() || ring.reason.load();
        if (head != ring.tail.load()) {
          // A Worker can die between reserving a slot and publishing it.
          // A later ticket cannot be consumed before this one.
          auto now = Clock::now();
          if (stalled == Clock::time_point{}) stalled = now;
          if (closing || now - stalled > std::chrono::seconds(1)) {
            if (slot.ready.load(std::memory_order_acquire)) continue;
            Fail(ring, Stop::Producer);
            openFile();
            break;
          }
        } else if (closing) {
          break;
        }
        const timespec limit{0, 50000000};
        syscall(SYS_futex, &ring.waiting, FUTEX_WAIT, 1, &limit, nullptr, 0);
      }
      ring.waiting.store(0);
      continue;
    }
    stalled = {};
    if (!openFile()) break;
    const Block block = slot.block;
    if (block.bytes > kBlockBytes || !block.bytes || !block.stream) {
      Fail(ring, Stop::Invalid);
      break;
    }
    if (head == UINT32_MAX) {
      Fail(ring, Stop::Limit);
      break;
    }
    if (bytes + sizeof(Block) * 2 + block.bytes > sink.header.maxBytes) {
      Fail(ring, Stop::Budget);
      break;
    }
    if (!Write(fd, &block, sizeof(block)) || !Write(fd, slot.data, block.bytes)) {
      Fail(ring, Stop::Io);
      break;
    }
    bytes += sizeof(Block) + block.bytes;
    slot.ready.store(0, std::memory_order_release);
    ring.head.store(++head, std::memory_order_release);
  }
  if (fd >= 0) {
    Block footer{0, 0, ring.reason.load(), uint32_t(head)};
    Write(fd, &footer, sizeof(footer));
    close(fd);
  }
  return nullptr;
}

void Init(bool child) {
  auto sink = std::make_shared<Sink>();
  if (!Configure(*sink)) return;
  sink->child = child;
  if (child) {
    int fd = 4;
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != off_t(sizeof(Ring)) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC)) return;
    sink->share = fd;
  } else {
    rlimit limit{};
    if (getrlimit(RLIMIT_FSIZE, &limit) || limit.rlim_cur < sizeof(Ring)) return;
    sink->share = memfd_create("ruyijs-bytecode", MFD_CLOEXEC);
    if (sink->share < 0 || ftruncate(sink->share, sizeof(Ring))) return;
    if (sink->share < 5) {
      int copy = fcntl(sink->share, F_DUPFD_CLOEXEC, 5);
      if (copy < 0) return;
      close(sink->share);
      sink->share = copy;
    }
  }
  auto* mapping = mmap(nullptr, sizeof(Ring), PROT_READ | PROT_WRITE, MAP_SHARED, sink->share, 0);
  if (mapping == MAP_FAILED) return;
  sink->ring = child ? static_cast<Ring*>(mapping) : new (mapping) Ring;
  if (sink->ring->magic != kMagic) return;
  if (!child) {
    auto pin = std::make_unique<std::shared_ptr<Sink>>(sink);
    if (pthread_create(&sink->writer, nullptr, Drain, pin.get())) return;
    pin.release();
  }
  owner = std::move(sink);
  active.store(owner.get());
}
}  // namespace

void Start(bool child) noexcept {
  try { Init(child); } catch (...) {}
}

void Finish() noexcept {
  auto* sink = active.exchange(nullptr);
  if (!sink) return;
  if (!sink->child) {
    sink->closing.store(true);
    Wake(*sink->ring);
    timespec deadline{};
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += 5;
    if (pthread_clockjoin_np(sink->writer, nullptr, CLOCK_MONOTONIC, &deadline))
      pthread_detach(sink->writer);
  }
  owner.reset();
}

int Descriptor() noexcept {
  auto* sink = active.load();
  return sink ? sink->share : -1;
}

bool Active() noexcept {
  auto* sink = active.load(std::memory_order_acquire);
  return sink && !sink->ring->reason.load(std::memory_order_relaxed);
}

uint32_t Options() noexcept {
  auto* sink = active.load();
  return sink ? sink->header.options : 0;
}

uint64_t Seed() noexcept {
  auto* sink = active.load();
  return sink ? sink->header.seed : 0;
}

bool Matches(std::string_view url) noexcept {
  auto* sink = active.load();
  return sink && keypath::Match(sink->patterns, url);
}

uint32_t NewId() noexcept {
  auto* sink = active.load();
  if (!sink) return 0;
  auto id = sink->ring->ids.fetch_add(1, std::memory_order_relaxed);
  if (!id) Fail(*sink->ring, Stop::Limit);
  return id;
}

void StopRecording(Stop reason) noexcept {
  if (auto* sink = active.load()) Fail(*sink->ring, reason);
}

Stream::Stream() noexcept : block_{0, NewId(), uint32_t(getpid()), 0} {}

void Stream::flush() noexcept {
  if (!used_) return;
  block_.bytes = used_;
  used_ = 0;
  auto* sink = active.load();
  if (!sink) return;
  auto& ring = *sink->ring;
  auto tail = ring.tail.load(std::memory_order_relaxed);
  Clock::time_point deadline{};
  while (!ring.reason.load()) {
    const auto head = ring.head.load(std::memory_order_acquire);
    if (tail < head) {
      tail = ring.tail.load();
      continue;
    }
    if (tail - head >= kCapacity) {
      if (deadline == Clock::time_point{}) deadline = Clock::now() + std::chrono::milliseconds(250);
      if (Clock::now() >= deadline) {
        Fail(ring, Stop::Queue);
        return;
      }
      const timespec pause{0, 100000};
      nanosleep(&pause, nullptr);
      tail = ring.tail.load();
      continue;
    }
    if (!ring.tail.compare_exchange_weak(tail, tail + 1)) continue;
    Slot& slot = ring.slots[tail % kCapacity];
    slot.block = block_;
    ++block_.sequence;
    std::memcpy(slot.data, bytes_, block_.bytes);
    slot.ready.store(1, std::memory_order_release);
    Wake(ring);
    return;
  }
}

void Stream::chunks(Kind kind, uint32_t id, const void* data, size_t length) noexcept {
  if (length > UINT32_MAX) return StopRecording(Stop::Limit);
  for (uint32_t offset = 0; offset < length && Active();) {
    uint32_t n = std::min(kBlockBytes - 12, uint32_t(length) - offset);
    begin(kind, n + 8);
    put(id);
    put(offset);
    raw(static_cast<const char*>(data) + offset, n);
    end();
    offset += n;
  }
}

}  // namespace ruyijs::bytecode
