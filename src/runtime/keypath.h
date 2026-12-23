#pragma once
// Compiled only into the opt-in Linux shell. The engine hooks use the same
// two integers as native callbacks. No GC pointers cross a task or thread.
#include <cstdint>
#include <string_view>

struct JSContext;
class JSScript;
class JSObject;
class JSString;

namespace ruyijs::execution_scheduling {
const char* PromiseJobKind(JSObject* handler) noexcept;
}

namespace ruyijs::keypath {
struct Link {
  uint32_t trace = 0;
  uint32_t span = 0;
#ifdef RUYIJS_BYTECODE
  uint32_t source = 0;
  explicit operator bool() const noexcept { return trace || source; }
#else
  explicit operator bool() const noexcept { return trace != 0; }
#endif
};

class Process final {
 public:
  explicit Process(bool worker = false) noexcept;
  ~Process();
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;
};

class Session final {
 public:
  explicit Session(JSContext* cx) noexcept;
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
};

bool Enabled() noexcept;
#ifdef RUYIJS_BYTECODE
bool LinksEnabled() noexcept;
#else
inline bool LinksEnabled() noexcept { return Enabled(); }
#endif
int WorkerDescriptor() noexcept;
Link Current() noexcept;
Link CallbackParent(JSObject* callback) noexcept;
Link Schedule(const char* kind, JSObject* callback = nullptr) noexcept;
Link EnqueuePromise(Link registered, JSObject* handler) noexcept;
Link Derive(uint32_t source, const char* kind) noexcept;
void EvalLiteral() noexcept;
Link Script(JSScript* script, std::string_view url, Link parent = {},
            const char* kind = nullptr) noexcept;
void RememberBlob(std::string_view url, Link parent) noexcept;
void ForgetBlob(std::string_view url) noexcept;
Link WorkerParent(std::string_view url) noexcept;
bool Selected(uint32_t source) noexcept;
bool DisableIon(uint32_t source) noexcept;
void NoteIonDisabled(uint32_t source) noexcept;
void Boundary(const char* kind, std::string_view name) noexcept;
// Sample once at entry. In payload mode defer the leaf until the native
// operation has produced its string. Failure still records the original leaf.
class StringBoundary final {
 public:
  StringBoundary(const char* kind, const char* name) noexcept;
  ~StringBoundary();
  StringBoundary(const StringBoundary&) = delete;
  StringBoundary& operator=(const StringBoundary&) = delete;
  void Capture(JSString* text) noexcept;
  void Capture(std::u16string_view text) noexcept;

 private:
  Link parent_;
  const char* kind_;
  const char* name_;
};
void Access(const char* iface, const char* member, int type) noexcept;
void Send(std::string_view method, std::string_view url) noexcept;
Link LastSend() noexcept;

// Empty contexts mask outer callbacks too. A drain may mix jobs from many
// independent scripts in one realm.
class Scope final {
 public:
  explicit Scope(Link parent, const char* resume = nullptr, Link trigger = {}) noexcept;
  ~Scope();
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  Link previous_;
  const void* previousActivation_;
#ifdef RUYIJS_BYTECODE
  uint32_t previousSource_;
#endif
};
}  // namespace ruyijs::keypath
