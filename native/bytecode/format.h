#pragma once

#include <bit>
#include <cstdint>
#include <type_traits>

namespace ruyijs::bytecode {

// Version 1 is little-endian, without C++ struct padding or JS heap addresses.
static_assert(std::endian::native == std::endian::little);
inline constexpr uint16_t kVersion = 1;
inline constexpr uint32_t kBlockBytes = 16384;
inline constexpr uint8_t kPreview = 24;

enum class Kind : uint8_t {
  Opcode = 1, Source, SourceData, Script, Code, Enter, Leave, Op, Result,
  Native, NativeEnd, Arguments, Stats, Task, Atom
};
enum class Tag : uint8_t {
  Undefined, Null, False, True, Int32, Double, String, Object, Symbol, BigInt, Magic,
  ObjectId
};
enum class Origin : uint8_t {
  Root = 1, Child, Eval, Function, Literal, Blob, Worker, Import, Chain, Module, Timer
};
enum class Encoding : uint8_t { Missing, Utf8, Utf16, Bytes, Latin1 };
enum class Stop : uint32_t {
  Complete, Budget, Queue, Producer, Allocation, Invalid, Io, Limit
};
enum Option : uint32_t {
  Follow = 1, Natives = 2, Vault = 4, Seeded = 8, Force = 16, Stats = 32, ObjectIds = 64
};

struct FileHeader {
  char magic[8] = {'R','U','Y','I','B','C','\r','\n'};
  uint16_t version = kVersion;
  uint16_t engine = 160;
  uint32_t options;
  uint64_t seed;
  uint64_t maxBytes;
};
struct Block {
  uint32_t bytes;
  uint32_t stream;
  uint32_t pid;
  uint32_t sequence;
};
// The final empty block has stream=0, pid=Stop, sequence=number of blocks.
static_assert(sizeof(FileHeader) == 32 && sizeof(Block) == 16);
static_assert(std::has_unique_object_representations_v<FileHeader>);
static_assert(std::has_unique_object_representations_v<Block>);

}  // namespace ruyijs::bytecode
