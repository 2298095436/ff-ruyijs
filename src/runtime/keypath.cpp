#ifdef RUYIJS_KEYPATH
#include "runtime/keypath_sink.h"
#ifdef RUYIJS_BYTECODE
#include "bytecode/recorder.h"
#endif

#include "js/String.h"
#include "vm/BoundFunctionObject.h"
#include "vm/FrameIter.h"
#include "vm/JSContext.h"
#include "vm/JSFunction.h"
#include "vm/JSScript.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <unordered_map>

namespace ruyijs::keypath {
namespace {
struct Context {
  JSContext* cx;
  std::unordered_map<uint32_t, Link> scripts;
  std::map<std::string, Link, std::less<>> blobs;
  uint64_t boundaries = 0;
  uint32_t lastDerived = 0;
};

// Each Engine session owns one JS thread. Transport threads only need a Link.
thread_local Context* context = nullptr;
thread_local Link current;
// Each asynchronous transport runs on its own thread. Its final attempt
// identifies the send responsible for this completion, even after a retry.
thread_local Link lastSend;
// This activation belongs to the dispatcher, outside the current callback.
thread_local const void* outerActivation = nullptr;

Link Lookup(uint32_t id) noexcept {
  if (!context) return {};
  auto it = context->scripts.find(id);
  return it == context->scripts.end() ? Link{} : it->second;
}

Link Remember(uint32_t id, Link link) noexcept {
  if (link && context && (context->scripts.size() < 65536 || context->scripts.contains(id))) {
    try { context->scripts.insert_or_assign(id, link); } catch (...) {}
  }
  return link;
}

Link Blob(std::string_view url) noexcept {
  if (!context || !url.starts_with("blob:")) return {};
  // Match ObjectUrlCatalog::Read. Revoke still requires the exact URL.
  auto it = context->blobs.find(url.substr(0, url.find('#')));
  return it == context->blobs.end() ? Link{} : it->second;
}
}  // namespace

Session::Session(JSContext* cx) noexcept {
#ifdef RUYIJS_BYTECODE
  bytecode::OpenSession(cx);
#endif
  if (Settings()) {
    try { context = new Context{cx, {}, {}}; } catch (...) {}
  }
}

Session::~Session() {
#ifdef RUYIJS_BYTECODE
  bytecode::CloseSession();
#endif
  delete context;
  context = nullptr;
  current = {};
  outerActivation = nullptr;
}

static Link JsonCurrent() noexcept {
  if (!Enabled()) return {};
  if (!context || context->scripts.empty()) return current;
  // A Function created inside the currently running scope can already be
  // executing. A later resume takes precedence over its creation site.
  if (current && context->lastDerived <= current.span) return current;
  // A previously defined function can be re-entered by an uncoloured caller
  // and call through shared helpers. Visit only this task's native metadata,
  // including inlined Ion frames. Never follow a nested event into its sender.
  js::NonBuiltinScriptFrameIter frame(context->cx);
  for (unsigned depth = 0; depth < 32 && !frame.done() &&
       frame.activation() != outerActivation; ++depth, ++frame) {
    auto source = Lookup(frame.script()->scriptSource()->id());
    if (!source) continue;
    if (!current || (source.trace == current.trace && source.span > current.span))
      return source;
    break;
  }
  return current;
}

Link Current() noexcept {
  auto link = JsonCurrent();
#ifdef RUYIJS_BYTECODE
  link.source = bytecode::Current();
#endif
  return link;
}

// An exported callback may be handed to a scheduler by a different script.
// Read only existing function metadata. No property access or delazification.
static Link CallbackLink(Link parent, JSObject* callback) noexcept {
  if (!context || context->scripts.empty() || !callback || !Enabled()) return parent;
  if (parent && context->lastDerived <= parent.span) return parent;
  // Bound functions keep their target in an internal slot. Never inspect a
  // proxy or invoke a getter to resolve a user-supplied callback.
  for (unsigned i = 0; i < 8 && callback->is<js::BoundFunctionObject>(); ++i)
    callback = callback->as<js::BoundFunctionObject>().getTarget();
  if (!callback->is<JSFunction>()) return parent;
  auto& fun = callback->as<JSFunction>();
  auto* script = fun.hasBaseScript() ? fun.baseScript() : nullptr;
  Link source = script ? Lookup(script->scriptSource()->id()) : Link{};
  if (!parent || (source.trace == parent.trace && source.span > parent.span)) return source;
  return parent;
}

Link CallbackParent(JSObject* callback) noexcept {
  auto link = CallbackLink(JsonCurrent(), callback);
#ifdef RUYIJS_BYTECODE
  link.source = bytecode::Callback(callback);
#endif
  return link;
}

Link Schedule(const char* kind, JSObject* callback) noexcept {
  Link parent = callback ? CallbackParent(callback) : Current();
  Link result = parent.trace ? Emit(parent, "schedule", kind) : Link{};
#ifdef RUYIJS_BYTECODE
  result.source = bytecode::Task(parent.source, kind, false);
#endif
  return result;
}

static Link JsonPromise(Link registered, JSObject* handler) noexcept {
  // An unrelated resolver must neither colour a foreign reaction nor erase
  // its registration. A same-chain resolution links successive .then jobs.
  registered = CallbackLink(registered, handler);
  if (!registered) return {};
  auto resolver = JsonCurrent();
  if (resolver.trace == registered.trace && resolver.span > registered.span)
    registered = resolver;
  return Emit(registered, "schedule", execution_scheduling::PromiseJobKind(handler));
}

Link EnqueuePromise(Link registered, JSObject* handler) noexcept {
  auto result = JsonPromise({registered.trace, registered.span}, handler);
#ifdef RUYIJS_BYTECODE
  auto source = registered.source ? registered.source : bytecode::Callback(handler, false);
  if (source) result.source = bytecode::Task(source, execution_scheduling::PromiseJobKind(handler), false);
#endif
  return result;
}

Scope::Scope(Link parent, const char* resume, Link trigger) noexcept
    : previous_(current), previousActivation_(outerActivation) {
#ifdef RUYIJS_BYTECODE
  previousSource_ = bytecode::Exchange(resume ? bytecode::Task(parent.source, resume, true) : parent.source);
  parent.source = 0;
#endif
  // The listener registration and the dispatch can be different branches of
  // the same trace. Keep both edges without colouring a foreign listener.
  if (parent && resume && !std::strcmp(resume, "event")) trigger = Current();
  outerActivation = context ? context->cx->activation() : nullptr;
  current = parent && resume ? Emit(parent, "resume", resume, {}, false, trigger) : parent;
}
Scope::~Scope() {
#ifdef RUYIJS_BYTECODE
  bytecode::Exchange(previousSource_);
#endif
  current = previous_;
  outerActivation = previousActivation_;
}

static Link JsonScript(JSScript* script, std::string_view url, Link parent) noexcept {
  const auto* config = Settings();
  if (!script || !context || !config || !Enabled()) return {};
  if (!parent) parent = Blob(url);
  if (!parent && (!Match(config->scripts, url) || !Sample())) return {};
  return Remember(script->scriptSource()->id(), Emit(parent, "script", parent ? "child" : "root", url));
}

Link Script(JSScript* script, std::string_view url, Link parent, const char* kind) noexcept {
  auto result = JsonScript(script, url, {parent.trace, parent.span});
#ifdef RUYIJS_BYTECODE
  result.source = bytecode::Source(script, url, parent.source, kind);
#endif
  return result;
}

Link Derive(uint32_t source, const char* kind) noexcept {
  if (!context || !Enabled()) return {};
  Link parent = JsonCurrent();
  if (!parent) return {};
  auto link = Remember(source, Emit(parent, "derive", kind));
  if (link) context->lastDerived = link.span;
  return link;
}

void EvalLiteral() noexcept {
  // TryEvalJSON succeeds without creating a ScriptSource or running JS.
  if (auto parent = JsonCurrent()) Emit(parent, "derive", "eval");
}

void RememberBlob(std::string_view url, Link parent) noexcept {
#ifdef RUYIJS_BYTECODE
  bytecode::BlobURL(url, parent.source);
  parent.source = 0;
#endif
  if (!parent || !context || !Enabled() || context->blobs.size() >= 4096 || url.size() > 4096)
    return;
  try { context->blobs.emplace(url, Emit(parent, "derive", "blob")); } catch (...) {}
}

void ForgetBlob(std::string_view url) noexcept {
#ifdef RUYIJS_BYTECODE
  bytecode::Revoke(url);
#endif
  if (!context) return;
  auto it = context->blobs.find(url);
  if (it != context->blobs.end()) context->blobs.erase(it);
}

Link WorkerParent(std::string_view url) noexcept {
  Link parent = Blob(url);
  if (!parent) parent = JsonCurrent();
  auto result = parent ? Emit(parent, "schedule", "worker", url) : Link{};
#ifdef RUYIJS_BYTECODE
  result.source = bytecode::Worker(url);
#endif
  return result;
}

bool Selected(uint32_t source) noexcept { return Enabled() && Lookup(source); }

bool DisableIon(uint32_t source) noexcept {
  const auto* config = Settings();
  return config && config->noIon && Selected(source);
}

void NoteIonDisabled(uint32_t source) noexcept {
  if (auto parent = Lookup(source)) Emit(parent, "jit", "ion.disabled");
}

// Sample only leaf events. Losing a schedule or a source span would orphan
// every later event that points to it.
static const Config* SampleLeaf() noexcept {
  const auto* config = Settings();
  if (!config || !context) return nullptr;
  if (config->boundaryEvery > 1 && context->boundaries++ % config->boundaryEvery) return nullptr;
  return config;
}

void Boundary(const char* kind, std::string_view name) noexcept {
  if (Link parent = JsonCurrent(); parent && SampleLeaf()) Emit(parent, kind, name);
}

StringBoundary::StringBoundary(const char* kind, const char* name) noexcept
    : kind_(kind), name_(name) {
  if (Link parent = JsonCurrent()) {
    if (const auto* config = SampleLeaf()) {
      if (config->payloads) parent_ = parent;
      else Emit(parent, kind, name);
    }
  }
}

StringBoundary::~StringBoundary() {
  if (parent_) Emit(parent_, kind_, name_);
}

void StringBoundary::Capture(JSString* text) noexcept {
  // StringBuilder, ArgToLinearString and btoa's character loop have
  // already linearized the result. Never flatten a rope or call JS here.
  if (!parent_ || !JS_StringIsLinear(text)) return;
  JS::AutoCheckCannotGC nogc;
  auto* linear = JS_ASSERT_STRING_IS_LINEAR(text);
  Payload payload{JS_GetStringLength(text), nullptr};
  if (JS::LinearStringHasLatin1Chars(linear))
    payload.latin1 = JS::GetLatin1LinearStringChars(nogc, linear);
  else
    payload.twoByte = JS::GetTwoByteLinearStringChars(nogc, linear);
  Emit(parent_, kind_, name_, {}, false, {}, &payload);
  parent_ = {};
}

void StringBoundary::Capture(std::u16string_view text) noexcept {
  if (!parent_) return;
  Payload payload{text.size(), text.data()};
  Emit(parent_, kind_, name_, {}, false, {}, &payload);
  parent_ = {};
}

void Access(const char* iface, const char* member, int type) noexcept {
  if (type == 0) {
    if (Link parent = JsonCurrent()) {
      char name[96];
      std::snprintf(name, sizeof(name), "%.42s.%.52s", iface, member);
      const auto* config = Settings();
      if (config && (config->reads.empty() || Match(config->reads, name)) && SampleLeaf())
        Emit(parent, "read", name);
    }
  } else if (type == 2) {
    if (std::strcmp(iface, "Performance") == 0 && std::strcmp(member, "now") == 0)
      Boundary("time", "performance.now");
    else if (!std::strcmp(member, "atob")) Boundary("decode", member);
    else if (!std::strcmp(member, "structuredClone")) Boundary("serialize", member);
  }
}

void Send(std::string_view method, std::string_view url) noexcept {
  Link parent = JsonCurrent();
  lastSend = parent ? Emit(parent, "necko.send", method, url, true) : Link{};
}

Link LastSend() noexcept { return lastSend; }
}  // namespace ruyijs::keypath
#endif
