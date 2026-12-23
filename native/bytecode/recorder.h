#pragma once

#include "js/TypeDecls.h"

#include <cstdint>
#include <string_view>

namespace JS { class CallArgs; }
namespace js { class InterpreterRegs; class InterpreterFrame; }

namespace ruyijs::bytecode {

void OpenSession(JSContext* cx) noexcept;
void CloseSession() noexcept;
uint32_t Current() noexcept;
uint32_t Exchange(uint32_t source) noexcept;
uint32_t Callback(JSObject* fn, bool inherit = true) noexcept;
uint32_t Source(JSScript* script, std::string_view url, uint32_t parent,
                const char* kind = nullptr) noexcept;
uint32_t Derived(JSScript* script, const char* kind) noexcept;
void Literal(JSString* text) noexcept;
void FailedDynamic(JSString* text, bool eval) noexcept;
void FailedWorker(std::string_view url, std::string_view bytes, bool imported) noexcept;
uint32_t Blob(std::string_view bytes) noexcept;
void BlobURL(std::string_view url, uint32_t parent) noexcept;
void Revoke(std::string_view url) noexcept;
uint32_t Worker(std::string_view url) noexcept;
uint32_t Task(uint32_t parent, const char* name, bool resume) noexcept;

bool Selected(uint32_t source) noexcept;
bool Interpret(JSScript* script) noexcept;
bool SkipEager(JSScript* script) noexcept;
bool Random(double& value) noexcept;
void JitEntry(JSScript* script, bool osr) noexcept;

class JitScope final {
 public:
  explicit JitScope(JSScript* script) noexcept;
  ~JitScope() { if (previous_) Exchange(previous_); }
  JitScope(const JitScope&) = delete;
  JitScope& operator=(const JitScope&) = delete;

 private:
  uint32_t previous_ = 0;
};

bool Enter(js::InterpreterFrame* fp, bool direct = false) noexcept;
bool Leave(js::InterpreterFrame* fp, bool ok) noexcept;
void Dispatch(const js::InterpreterRegs& regs) noexcept;
void Error() noexcept;
uint32_t NativeEnter(const JS::CallArgs& args) noexcept;
void NativeLeave(uint32_t id, const JS::CallArgs& args, bool ok) noexcept;

}  // namespace ruyijs::bytecode
