#pragma once

#include "../format.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef __linux__
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ruyijs::bytecode::offline {

using Bytes = std::span<const uint8_t>;
using std::string;
using std::string_view;

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct Incomplete : Error {
  using Error::Error;
};

inline void require(bool ok, const char* what) {
  if (!ok) [[unlikely]] throw Error(what);
}

[[noreturn]] inline void ioError(const string& name) {
  throw std::system_error(errno, std::generic_category(), name);
}

template <typename T>
inline T load(const uint8_t* p) {
  static_assert(std::is_trivially_copyable_v<T>);
  T v;
  std::memcpy(&v, p, sizeof(T));
  return v;
}

template <typename T>
Bytes bytesOf(const T& v) {
  static_assert(std::is_trivially_copyable_v<T>);
  return {reinterpret_cast<const uint8_t*>(&v), sizeof(v)};
}

template <typename T>
void append(std::vector<uint8_t>& out, const T& value) {
  auto b = bytesOf(value);
  out.insert(out.end(), b.begin(), b.end());
}

struct Cursor {
  const uint8_t* p;
  const uint8_t* end;

  explicit Cursor(Bytes bytes) : p(bytes.data()), end(p + bytes.size()) {}

  size_t left() const { return size_t(end - p); }

  Bytes take(size_t n) {
    require(n <= left(), "short record");
    p += n;
    return {p - n, n};
  }

  template <typename T>
  T get() { return load<T>(take(sizeof(T)).data()); }

  string text(size_t n, bool ascii = false) {
    auto b = take(n);
    if (ascii)
      for (auto c : b) require(c < 128, "invalid ASCII");
    return {reinterpret_cast<const char*>(b.data()), n};
  }

  void finish() const { require(p == end, "trailing record data"); }
};

struct FileId {
  uint64_t dev, inode, bytes;
  int64_t mtime, ctime;
  bool operator==(const FileId&) const = default;
};
static_assert(sizeof(FileId) == 40);

class File {
  string name_;
  struct Close {
    void operator()(FILE* fp) const { std::fclose(fp); }
  };
  std::unique_ptr<FILE, Close> fp_;
  uint64_t pos_ = 0;
  std::vector<char> buffer_;

 public:
  explicit File(const string& path, bool create = false, size_t buffer = 256 * 1024)
      : name_(path), buffer_(buffer) {
    int flags = create ? O_CREAT | O_WRONLY | O_EXCL : O_RDONLY | O_NONBLOCK;
    int fd = open(path.c_str(), flags | O_CLOEXEC, 0600);
    if (fd < 0) ioError(path);
    fp_.reset(fdopen(fd, create ? "wb" : "rb"));
    if (!fp_) {
      int saved = errno;
      close(fd);
      errno = saved;
      ioError(path);
    }
    if (!create) id();
    std::setvbuf(fp_.get(), buffer_.data(), _IOFBF, buffer_.size());
  }

  ~File() { fp_.reset(); }

  FileId id() const {
    struct stat s{};
    if (fstat(fileno(fp_.get()), &s)) ioError(name_);
    require(S_ISREG(s.st_mode), "expected a regular file");
#ifdef __APPLE__
    auto m = s.st_mtimespec, c = s.st_ctimespec;
#else
    auto m = s.st_mtim, c = s.st_ctim;
#endif
    return {uint64_t(s.st_dev), uint64_t(s.st_ino), uint64_t(s.st_size),
            int64_t(m.tv_sec * 1000000000ULL + m.tv_nsec),
            int64_t(c.tv_sec * 1000000000ULL + c.tv_nsec)};
  }

  uint64_t pos() const { return pos_; }

  int fd() const { return fileno(fp_.get()); }

  void seek(uint64_t offset) {
    require(offset <= uint64_t(std::numeric_limits<off_t>::max()), "invalid file offset");
    if (pos_ != offset && fseeko(fp_.get(), off_t(offset), SEEK_SET)) ioError(name_);
    pos_ = offset;
  }

  void read(void* p, size_t n, const char* message = "unexpected end of file") {
    if (n && std::fread(p, 1, n, fp_.get()) != n) {
      if (ferror(fp_.get())) ioError(name_);
      throw Incomplete(message);
    }
    pos_ += n;
  }

  template <typename T>
  T get(const char* message = "unexpected end of file") {
    static_assert(std::is_trivially_copyable_v<T>);
    T v;
    read(&v, sizeof(v), message);
    return v;
  }

  void write(const void* p, size_t n) {
    if (n && std::fwrite(p, 1, n, fp_.get()) != n) ioError(name_);
    pos_ += n;
  }

  template <typename T>
  void put(const T& t) {
    static_assert(std::is_trivially_copyable_v<T>);
    write(&t, sizeof(t));
  }

  void finish() {
    if (std::fclose(fp_.release())) ioError(name_);
  }
};

// On Linux the work of populating the page cache can be substantial even
// with fast storage. Let one helper issue advisory hints up to 32 MiB ahead.
// It never seeks or reads the FILE stream. The decoder owns all record data.
class ReadAhead {
#ifdef __linux__
  static constexpr uint64_t step = 1 << 20, ahead = 32 * step;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::thread thread_;
  uint64_t wake_ = UINT64_MAX, requested_ = 0;
  bool done_ = false;

  void run(int fd, uint64_t size) {
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    uint64_t next = 0;
    while (next < size) {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [&] { return done_ || next < requested_ + ahead; });
      if (done_) return;
      next = std::max(next, requested_ / step * step);
      auto last = std::min(size, requested_ + ahead);
      lock.unlock();
      while (next < last) {
        posix_fadvise(fd, next, step, POSIX_FADV_WILLNEED);
        next += step;
      }
    }
  }

 public:
  ReadAhead(const File& file, uint64_t size) {
    if (size < 2 * ahead) return;
    try {
      thread_ = std::thread(&ReadAhead::run, this, file.fd(), size);
      wake_ = 4 * step;
    } catch (const std::system_error&) {
      // The regular synchronous read path needs no helper.
    }
  }
  void advance(uint64_t offset) {
    if (offset < wake_) return;
    wake_ = offset + 4 * step;
    {
      std::lock_guard lock(mutex_);
      requested_ = offset;
    }
    cv_.notify_one();
  }
  ~ReadAhead() {
    if (!thread_.joinable()) return;
    {
      std::lock_guard lock(mutex_);
      done_ = true;
    }
    cv_.notify_one();
    thread_.join();
  }
#else
 public:
  ReadAhead(const File&, uint64_t) {}
  void advance(uint64_t) {}
#endif
};

// Publish only fully written artifacts. link() fails if anything (including a
// symlink) already occupies the destination, even if another job raced us.
class Output {
  string path_, temp_;
  static string temporary(const string& path) {
    require(!path.empty(), "expected an output path");
    struct stat st{};
    if (!lstat(path.c_str(), &st))
      throw std::system_error(EEXIST, std::generic_category(), path);
    if (errno != ENOENT) ioError(path);
    return path + ".tmp-" + std::to_string(getpid());
  }

 public:
  File file;
  explicit Output(const string& path)
      : path_(path), temp_(temporary(path)), file(temp_, true) {}
  ~Output() { unlink(temp_.c_str()); }
  void publish() {
    file.finish();
    if (link(temp_.c_str(), path_.c_str())) ioError(path_);
  }
};

inline void validate(const FileHeader& h) {
  FileHeader expected{};
  require(!std::memcmp(h.magic, expected.magic, sizeof(h.magic)) &&
          h.version == kVersion && h.engine == expected.engine, "unsupported format");
  require(h.options < 2 * ObjectIds, "unknown header option");
  require(h.maxBytes >= sizeof(FileHeader) + sizeof(Block) && h.maxBytes <= (1ULL << 40),
          "invalid file budget");
  require(h.options & Seeded ? h.options & Force : !h.seed, "invalid seed");
}

struct Record {
  Kind kind;
  uint8_t flags;
  Bytes bytes;

  static Record next(Cursor& block) {
    require(block.left() >= 4, "short record header");
    auto n = load<uint16_t>(block.p);
    require(n >= 4 && n <= block.left(), "invalid record size");
    auto b = block.take(n);
    return {Kind(b[2]), b[3], b};
  }

  Cursor body() const { return Cursor(bytes.subspan(4)); }
  bool event() const {
    return kind != Kind::Opcode && kind != Kind::SourceData && kind != Kind::Code &&
           kind != Kind::Atom;
  }
};

}  // namespace ruyijs::bytecode::offline
