#ifdef RUYIJS_KEYPATH
#include "runtime/keypath_sink.h"
#ifdef RUYIJS_BYTECODE
#include "bytecode/sink.h"
#endif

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
  uint32_t length, payloadBytes;
  char kind[24], name[96], url[256];
};
struct Slot {
  std::atomic<bool> ready{false};
  Event event;
};

// One reader in the main process. Sessions, transports and worker processes
// publish by ticket, with no mutex a killed worker could leave locked.
static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
struct Ring {
  const Clock::time_point start = Clock::now();
  // Reserve the ticket (low 32 bits) and payload end (high 32 bits) in
  // one CAS. The reader consumes the two streams in exactly the same order.
  alignas(64) std::atomic<uint64_t> write{0};
  std::atomic<uint32_t> samples{0};
  std::atomic<bool> overflow{false};
  std::atomic<bool> stopped{false};
  alignas(64) std::atomic<uint32_t> read{0};
  std::atomic<uint32_t> waiting{0};
  Slot slots[kCapacity];
};

// A sparse extension of the same memfd, shared with workers. There is no
// per-slot string limit or pointer into another process's heap.
constexpr size_t kPageBatch = 1024 * 1024;
constexpr size_t kTextStart = (sizeof(Ring) + kPageBatch - 1) / kPageBatch * kPageBatch;

// FUTEX_PRIVATE would lose wakeups from child workers sharing the memfd.
// Producers only issue a wakeup when the reader is asleep.
void Wake(Ring& ring) noexcept {
  if (ring.waiting.load() && ring.waiting.exchange(0))
    syscall(SYS_futex, &ring.waiting, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

struct Sink {
  int fd = -1;
  Config config;
  Ring* ring = nullptr;
  size_t mappingBytes = 0;
  char* text = nullptr;
  pthread_t thread{};
  std::atomic<bool> closing{false};
  bool worker = false;

  ~Sink() {
    if (ring) munmap(ring, mappingBytes);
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

// Measure and then copy while the JS string is still pinned. Escape code
// units, including isolated surrogates, so JSON decoding recovers the input
// exactly and no embedded control character can start a new JSONL record.
uint32_t Quote(const Payload& text, char* out, uint32_t limit) noexcept {
  static constexpr char hex[] = "0123456789abcdef";
  if (text.length > limit) return UINT32_MAX;
  uint32_t size = 2;  // quotes, including for an empty string
  if (out) *out++ = '"';
  for (size_t i = 0; i < text.length; ++i) {
    const char16_t c = text[i];
    if (c < 32 || c >= 127) {
      size += 6;
      if (out) {
        *out++ = '\\';
        *out++ = 'u';
        *out++ = hex[c >> 12];
        *out++ = hex[(c >> 8) & 15];
        *out++ = hex[(c >> 4) & 15];
        *out++ = hex[c & 15];
      }
    } else {
      if (c == '"' || c == '\\') {
        ++size;
        if (out) *out++ = '\\';
      }
      ++size;
      if (out) *out++ = char(c);
    }
    if (size > limit) return UINT32_MAX;
  }
  if (out) *out = '"';
  return size;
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
    if (length > sizeof(data)) return Write(fd, line, length);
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
  size_t consumed = 0, released = 0;
  const char* reason = nullptr;
  // The terminal marker consumes both an event and its actual file bytes.
  constexpr size_t reserve = 48;
  Clock::time_point stalled{};
  for (;;) {
    const uint32_t head = ring.read.load(std::memory_order_relaxed);
    auto& slot = ring.slots[head % kCapacity];
    if (!slot.ready.load(std::memory_order_acquire)) {
      if (!batch.Flush(fd)) break;
      const bool finishing = sink.closing.load() || ring.overflow.load();
      const bool pending = head != uint32_t(ring.write.load());
      // A worker may die after reserving its ticket. Preserve the contiguous
      // prefix, including when the missing ticket is the very first one.
      if (pending) {
        // Other producers can wake the reader many times while one large
        // string is being copied. Count elapsed time, not wakeups.
        const auto now = Clock::now();
        if (stalled == Clock::time_point{}) stalled = now;
        const auto grace = sink.config.payloads ? std::chrono::seconds(5)
                                               : std::chrono::milliseconds(finishing ? 10 : 1000);
        if (now - stalled >= grace) {
          reason = "queue";
          break;
        }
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
    stalled = {};
    if (fd < 0) {
      fd = Open(sink.config);
      if (fd < 0) break;
    }
    if (count + 1 >= sink.config.maxEvents) { reason = "events"; break; }
    if (slot.event.payloadBytes == UINT32_MAX) { reason = "bytes"; break; }
    Event event = slot.event;
    slot.ready.store(false, std::memory_order_release);
    ring.read.store(head + 1, std::memory_order_release);
    char line[704];
    uint32_t requestId = 0;
    if (!std::strcmp(event.kind, "necko.send")) requestId = event.span;
    if (!std::strcmp(event.kind, "resume") && !std::strcmp(event.name, "http"))
      requestId = event.trigger;
    int len = std::snprintf(line, sizeof(line),
        "{\"us\":%llu,\"pid\":%u,\"trace_id\":%u,\"span_id\":%u,\"parent_span_id\":%u,"
        "\"trigger_span_id\":%u,\"kind\":\"%s\",\"name\":\"%s\",\"url\":\"%s\",\"request_id\":%u",
        static_cast<unsigned long long>(event.us), event.pid, event.trace, event.span,
        event.parent, event.trigger, event.kind, event.name, event.url, requestId);
    if (len <= 0 || size_t(len) >= sizeof(line)) { reason = "bytes"; break; }
    if (event.payloadBytes) {
      int extra = std::snprintf(line + len, sizeof(line) - len,
          ",\"length\":%u,\"payload\":", event.length);
      if (extra <= 0 || size_t(extra) >= sizeof(line) - len) { reason = "bytes"; break; }
      len += extra;
    }
    const size_t total = size_t(len) + event.payloadBytes + 2;
    if (bytes + total + reserve > sink.config.maxBytes) { reason = "bytes"; break; }
    if (!batch.Append(fd, line, size_t(len))) break;
    if (event.payloadBytes) {
      if (!batch.Append(fd, sink.text + consumed, event.payloadBytes)) break;
      consumed += event.payloadBytes;
      // Append has copied or written these pages. Only discard whole pages
      // strictly before the next ticket, never a concurrent producer's data.
      const size_t end = consumed / kPageBatch * kPageBatch;
      if (end > released) {
        madvise(sink.text + released, end - released, MADV_REMOVE);
        released = end;
      }
    }
    if (!batch.Append(fd, "}\n", 2)) break;
    ++count;
    bytes += uint32_t(total);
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
  const size_t size = sink->config.payloads ? kTextStart + sink->config.maxBytes : sizeof(Ring);
  // ftruncate on a memfd is subject to RLIMIT_FSIZE too. Do not change the
  // JS thread's signal mask or attempt a mapping that cannot fit.
  rlimit limit{};
  if (!worker && (getrlimit(RLIMIT_FSIZE, &limit) || limit.rlim_cur < size)) return;
  int fd = worker ? kChildFd : memfd_create("ruyijs-keypath", MFD_CLOEXEC);
  if (fd < 0) return;
  if (worker) {
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != off_t(size) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return;
  } else if (ftruncate(fd, off_t(size)) != 0) {
    close(fd);
    return;
  }
  void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (memory == MAP_FAILED) { close(fd); return; }
  sink->fd = fd;
  sink->mappingBytes = size;
  if (sink->config.payloads) sink->text = static_cast<char*>(memory) + kTextStart;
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
#ifdef RUYIJS_BYTECODE
  bytecode::Start(worker);
#endif
}

Process::~Process() {
#ifdef RUYIJS_BYTECODE
  bytecode::Finish();
#endif
  Sink* sink = active.exchange(nullptr);
  if (!sink) return;
  if (!sink->worker) {
    sink->closing.store(true);
    Wake(*sink->ring);
    auto deadline = Clock::now() + (sink->config.payloads ? std::chrono::seconds(5) : kExitBudget);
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

#ifdef RUYIJS_BYTECODE
bool LinksEnabled() noexcept {
  // A replaced event handler can still inherit a deterministic random
  // stream after the bytecode writer has exhausted its budget.
  return bytecode::Active() || bytecode::Want(bytecode::Seeded) || Enabled();
}
#endif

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
          std::string_view url, bool request, Link trigger, const Payload* payload) noexcept {
  auto* sink = active.load();
  if (!sink || !Recording(*sink)) return {};
  if (request && !sink->config.requests.empty() && !Match(sink->config.requests, url)) return {};
  auto& ring = *sink->ring;
  const auto now = Age(ring);
  if (!sink->config.InWindow(now / 1000)) return {};
  const uint32_t limit = sink->config.maxBytes;
  if (!sink->config.payloads) payload = nullptr;
  const uint32_t size = payload ? Quote(*payload, nullptr, limit) : 0;
  uint64_t position = ring.write.load(std::memory_order_relaxed);
  Clock::time_point deadline{};
  for (unsigned tries = 0; ; ++tries) {
    const uint32_t ticket = uint32_t(position);
    if (ticket >= sink->config.maxEvents || !Recording(*sink)) return {};
    const auto head = ring.read.load(std::memory_order_acquire);
    if (ticket < head) { position = ring.write.load(); continue; }
    if (ticket - head >= kCapacity || tries >= 32) {
      if (!sink->config.payloads) break;
      // An occasional large write can fill the queue. In payload mode give
      // the reader time to catch up without holding a ticket or a mutex.
      if (deadline == Clock::time_point{}) deadline = Clock::now() + std::chrono::seconds(2);
      if (Clock::now() >= deadline) break;
      const timespec pause{0, 500000L};
      nanosleep(&pause, nullptr);
      tries = 0;
      position = ring.write.load();
      continue;
    }
    const uint32_t offset = uint32_t(position >> 32);
    const bool tooLarge = size > limit - offset;
    const uint64_t next = position + 1 + (tooLarge ? 0 : uint64_t(size) << 32);
    if (!ring.write.compare_exchange_weak(position, next)) continue;
    Slot& slot = ring.slots[ticket % kCapacity];
    // Reserve the last ticket for the marker. Stop producers immediately,
    // even if the writer is busy flushing an earlier batch to disk.
    if (ticket + 1 == sink->config.maxEvents || tooLarge) {
      ring.stopped.store(true);
      slot.event.payloadBytes = UINT32_MAX;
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
    event.length = payload ? uint32_t(payload->length) : 0;
    event.payloadBytes = size;
    if (payload) Quote(*payload, sink->text + offset, size);
    Copy(event.kind, kind);
    Copy(event.name, name);
    Copy(event.url, Address(url));
    slot.ready.store(true, std::memory_order_release);
    // The reader may release the slot to a different producer immediately.
    Wake(ring);
    return link;
  }
  if (uint32_t(position) >= sink->config.maxEvents) return {};
  ring.overflow.store(true);
  Wake(ring);
  return {};
}
}  // namespace ruyijs::keypath
#endif
