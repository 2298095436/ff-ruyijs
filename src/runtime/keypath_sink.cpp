#ifdef RUYIJS_KEYPATH
#include "runtime/keypath_sink.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/futex.h>
#include <memory>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace ruyijs::keypath {
namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t kCapacity = 4096;
constexpr auto kExitBudget = std::chrono::milliseconds(200);

struct Event {
  uint64_t us;
  uint32_t pid, trace, span, parent, trigger;
  char kind[24], name[96], url[256];
};
struct Slot {
  std::atomic<bool> ready{false};
  Event event;
};

// One reader in the main process. Sessions, transports and worker processes
// publish by ticket, with no mutex a killed worker could leave locked.
static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
struct Ring {
  const Clock::time_point start = Clock::now();
  alignas(64) std::atomic<uint32_t> write{0};
  std::atomic<uint32_t> samples{0};
  std::atomic<bool> overflow{false};
  std::atomic<bool> stopped{false};
  alignas(64) std::atomic<uint32_t> read{0};
  std::atomic<uint32_t> waiting{0};
  Slot slots[kCapacity];
};

// FUTEX_PRIVATE would lose wakeups from child workers sharing the memfd.
// Only the writer waits. Producers make a syscall only when it is asleep.
void Wake(Ring& ring) noexcept {
  if (ring.waiting.load() && ring.waiting.exchange(0))
    syscall(SYS_futex, &ring.waiting, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

struct Sink {
  int fd = -1;
  Config config;
  Ring* ring = nullptr;
  pthread_t thread{};
  std::atomic<bool> closing{false};
  bool worker = false;

  ~Sink() {
    if (ring) munmap(ring, sizeof(Ring));
    if (fd >= 0) close(fd);
  }
};
// The process starts before any JS session and outlives their joins. Only
// transports and the bounded-shutdown writer can outlive that owner. Pin
// once per task, keeping shared_ptr operations off the event hot path.
std::shared_ptr<Sink> owner;
std::atomic<Sink*> active{nullptr};

bool Recording(const Sink& sink) noexcept {
  return !sink.ring->stopped.load() && !sink.ring->overflow.load();
}

uint64_t Age(const Ring& ring) noexcept {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - ring.start).count();
}

template<size_t N>
void Copy(char (&out)[N], std::string_view text) noexcept {
  size_t size = std::min(text.size(), N - 1);
  for (size_t i = 0; i < size; ++i) {
    unsigned char c = text[i];
    out[i] = c >= 32 && c < 127 && c != '"' && c != '\\' ? char(c) : '_';
  }
  out[size] = 0;
}

std::string_view Address(std::string_view url) noexcept {
  // No credentials, query, fragment, inline text, or data: payloads.
  url = url.substr(0, url.find_first_of("?#"));
  auto prefix = [url](std::string_view lower) {
    if (url.size() < lower.size()) return false;
    for (size_t i = 0; i < lower.size(); ++i) {
      char c = url[i];
      if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      if (c != lower[i]) return false;
    }
    return true;
  };
  if (prefix("blob:")) return "blob:";
  if (prefix("data:")) return "data:";
  if (prefix("javascript:")) return "javascript:";
  auto scheme = url.find("://");
  if (scheme != url.npos) {
    auto begin = scheme + 3;
    auto host = url.substr(begin, url.find('/', begin) - begin);
    if (auto at = host.rfind('@'); at != host.npos) url.remove_prefix(begin + at + 1);
  }
  return url;
}

bool Write(int fd, const char* data, size_t size) noexcept {
  for (unsigned tries = 0; size && tries < 8; ++tries) {
    ssize_t n = write(fd, data, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    data += n;
    size -= size_t(n);
  }
  return !size;
}

// Only the consumer owns this buffer. Flush before sleeping as well as at
// capacity so a quiet session does not hold its last few records until exit.
struct Batch {
  char data[16384];
  size_t used = 0;

  bool Flush(int fd) noexcept {
    auto size = used;
    used = 0;
    return !size || Write(fd, data, size);
  }

  bool Append(int fd, const char* line, size_t length) noexcept {
    if (used + length > sizeof(data) && !Flush(fd)) return false;
    std::memcpy(data + used, line, length);
    used += length;
    return true;
  }
};

int Open(const Config& config) noexcept {
  return open(config.file.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC |
              O_NOFOLLOW | O_NONBLOCK, 0600);
}

void* Drain(void* opaque) noexcept {
  std::unique_ptr<std::shared_ptr<Sink>> pin(static_cast<std::shared_ptr<Sink>*>(opaque));
  auto& sink = **pin;
  Ring& ring = *sink.ring;
  // A per-process file size limit can signal the thread that exceeded it.
  // Keep this local to the writer and let write() report EFBIG instead.
  sigset_t blocked;
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGXFSZ);
  if (pthread_sigmask(SIG_BLOCK, &blocked, nullptr) != 0) {
    ring.stopped.store(true);
    return nullptr;
  }
  int fd = -1;
  Batch batch;
  uint32_t count = 0, bytes = 0;
  const char* reason = nullptr;
  // The terminal marker consumes both an event and its actual file bytes.
  constexpr size_t reserve = 48;
  unsigned stalled = 0;
  for (;;) {
    const uint32_t head = ring.read.load(std::memory_order_relaxed);
    auto& slot = ring.slots[head % kCapacity];
    if (!slot.ready.load(std::memory_order_acquire)) {
      if (!batch.Flush(fd)) break;
      const bool finishing = sink.closing.load() || ring.overflow.load();
      const bool pending = head != ring.write.load();
      // A worker may die after reserving its ticket. Preserve the contiguous
      // prefix, including when the missing ticket is the very first one.
      if (pending && ++stalled >= (finishing ? 10u : 1000u)) {
        reason = "queue";
        break;
      }
      if (!pending && finishing) {
        if (ring.overflow.load()) reason = "queue";
        break;
      }
      ring.waiting.store(1);
      // Recheck after arming so a publication between checks isn't lost.
      if (!slot.ready.load(std::memory_order_acquire) &&
          (pending || (!sink.closing.load() && !ring.overflow.load()))) {
        const timespec pause{0, pending ? 1000000L : 50000000L};
        syscall(SYS_futex, &ring.waiting, FUTEX_WAIT, 1, &pause, nullptr, 0);
      }
      ring.waiting.store(0);
      continue;
    }
    stalled = 0;
    if (fd < 0) {
      fd = Open(sink.config);
      if (fd < 0) break;
    }
    if (count + 1 >= sink.config.maxEvents) { reason = "events"; break; }
    Event event = slot.event;
    slot.ready.store(false, std::memory_order_release);
    ring.read.store(head + 1, std::memory_order_release);
    char line[640];
    uint32_t requestId = 0;
    if (!std::strcmp(event.kind, "necko.send")) requestId = event.span;
    if (!std::strcmp(event.kind, "resume") && !std::strcmp(event.name, "http"))
      requestId = event.trigger;
    int len = std::snprintf(line, sizeof(line),
        "{\"us\":%llu,\"pid\":%u,\"trace_id\":%u,\"span_id\":%u,\"parent_span_id\":%u,"
        "\"trigger_span_id\":%u,\"kind\":\"%s\",\"name\":\"%s\",\"url\":\"%s\",\"request_id\":%u}\n",
        static_cast<unsigned long long>(event.us), event.pid, event.trace, event.span,
        event.parent, event.trigger, event.kind, event.name, event.url, requestId);
    if (len <= 0 || size_t(len) >= sizeof(line) ||
        bytes + size_t(len) + reserve > sink.config.maxBytes) { reason = "bytes"; break; }
    if (!batch.Append(fd, line, size_t(len))) break;
    ++count;
    bytes += uint32_t(len);
  }
  ring.stopped.store(true);
  if (reason && fd < 0) fd = Open(sink.config);
  if (fd >= 0) {
    if (batch.Flush(fd) && reason) {
      char marker[reserve];
      int len = std::snprintf(marker, sizeof(marker),
          "{\"kind\":\"truncated\",\"reason\":\"%s\"}\n", reason);
      if (len > 0 && size_t(len) < sizeof(marker)) Write(fd, marker, size_t(len));
    }
    close(fd);
  }
  return nullptr;
}

void Start(bool worker) {
  auto sink = std::make_shared<Sink>();
  if (!sink->config.Read()) return;
  sink->worker = worker;
  // ftruncate on a memfd is subject to RLIMIT_FSIZE too. Do not change the
  // JS thread's signal mask or attempt a mapping that cannot fit.
  rlimit limit{};
  if (!worker && (getrlimit(RLIMIT_FSIZE, &limit) || limit.rlim_cur < sizeof(Ring))) return;
  int fd = worker ? kChildFd : memfd_create("ruyijs-keypath", MFD_CLOEXEC);
  if (fd < 0) return;
  if (worker) {
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != sizeof(Ring) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return;
  } else if (ftruncate(fd, sizeof(Ring)) != 0) {
    close(fd);
    return;
  }
  void* memory = mmap(nullptr, sizeof(Ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (memory == MAP_FAILED) { close(fd); return; }
  sink->fd = fd;
  sink->ring = worker ? static_cast<Ring*>(memory) : new (memory) Ring;
  if (!worker) {
    auto* pin = new std::shared_ptr<Sink>(sink);
    if (pthread_create(&sink->thread, nullptr, Drain, pin) != 0) {
      delete pin;
      return;
    }
  }
  owner = std::move(sink);
  active.store(owner.get());
}
}  // namespace

Process::Process(bool worker) noexcept {
  try { Start(worker); } catch (...) { /* Optional diagnostics fail closed. */ }
}

Process::~Process() {
  Sink* sink = active.exchange(nullptr);
  if (!sink) return;
  if (!sink->worker) {
    sink->closing.store(true);
    Wake(*sink->ring);
    auto deadline = Clock::now() + kExitBudget;
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count();
    timespec end{ns / 1000000000, ns % 1000000000};
    if (pthread_clockjoin_np(sink->thread, nullptr, CLOCK_MONOTONIC, &end) != 0)
      pthread_detach(sink->thread);
  }
  owner.reset();
}

std::shared_ptr<void> KeepAlive() noexcept { return owner; }

int WorkerDescriptor() noexcept {
  auto* sink = active.load();
  return sink ? sink->fd : -1;
}

const Config* Settings() noexcept {
  auto* sink = active.load();
  return sink && Recording(*sink) ? &sink->config : nullptr;
}

bool Enabled() noexcept {
  auto* sink = active.load();
  if (!sink || !Recording(*sink)) return false;
  const Config& config = sink->config;
  return (!config.startMs && !config.durationMs) || config.InWindow(Age(*sink->ring) / 1000);
}

bool Sample() noexcept {
  auto* sink = active.load();
  return sink && (sink->config.sampleEvery == 1 ||
                  sink->ring->samples.fetch_add(1) % sink->config.sampleEvery == 0);
}

Link Emit(Link parent, const char* kind, std::string_view name,
          std::string_view url, bool request, Link trigger) noexcept {
  auto* sink = active.load();
  if (!sink || !Recording(*sink)) return {};
  if (request && !sink->config.requests.empty() && !Match(sink->config.requests, url)) return {};
  auto& ring = *sink->ring;
  const auto now = Age(ring);
  if (!sink->config.InWindow(now / 1000)) return {};
  uint32_t ticket = ring.write.load(std::memory_order_relaxed);
  for (unsigned tries = 0; tries < 32; ++tries) {
    if (ticket >= sink->config.maxEvents) return {};
    const auto head = ring.read.load(std::memory_order_acquire);
    if (ticket < head) { ticket = ring.write.load(); continue; }
    if (ticket - head >= kCapacity) break;
    if (!ring.write.compare_exchange_weak(ticket, ticket + 1)) continue;
    Slot& slot = ring.slots[ticket % kCapacity];
    // Reserve the last ticket for the marker. Stop producers immediately,
    // even if the writer is busy flushing an earlier batch to disk.
    if (ticket + 1 == sink->config.maxEvents) {
      ring.stopped.store(true);
      slot.ready.store(true, std::memory_order_release);
      Wake(ring);
      return {};
    }
    Event& event = slot.event;
    event.us = now;
    event.pid = uint32_t(getpid());
    const Link link{parent ? parent.trace : ticket + 1, ticket + 1};
    event.trace = link.trace;
    event.span = link.span;
    event.parent = parent.span;
    event.trigger = parent && parent.trace == trigger.trace ? trigger.span : 0;
    Copy(event.kind, kind);
    Copy(event.name, name);
    Copy(event.url, Address(url));
    slot.ready.store(true, std::memory_order_release);
    // The reader may release the slot to a different producer immediately.
    Wake(ring);
    return link;
  }
  if (ticket >= sink->config.maxEvents) return {};
  ring.overflow.store(true);
  Wake(ring);
  return {};
}
}  // namespace ruyijs::keypath
#endif
