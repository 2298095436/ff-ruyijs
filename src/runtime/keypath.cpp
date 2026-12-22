#ifdef RUYIJS_KEYPATH
#include "runtime/keypath_sink.h"

#include "vm/FrameIter.h"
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
};

// Each Engine session owns one JS thread. Transport threads only need a Link.
thread_local Context* context = nullptr;
thread_local Link current;

Link Lookup(uint32_t id) noexcept {
  if (!context) return {};
  auto it = context->scripts.find(id);
  return it == context->scripts.end() ? Link{} : it->second;
}

Link Remember(uint32_t id, Link link) noexcept {
  if (link && context && context->scripts.size() < 65536) {
    try { context->scripts.insert_or_assign(id, link); } catch (...) {}
  }
  return link;
}

Link Blob(std::string_view url) noexcept {
  if (!context || !url.starts_with("blob:")) return {};
  auto it = context->blobs.find(url);
  return it == context->blobs.end() ? Link{} : it->second;
}
}  // namespace

Session::Session(JSContext* cx) noexcept {
  if (Settings()) {
    try { context = new Context{cx, {}, {}}; } catch (...) {}
  }
}

Session::~Session() {
  delete context;
  context = nullptr;
  current = {};
}

Link Current() noexcept {
  if (!Enabled()) return {};
  if (current || !context || context->scripts.empty()) return current;
  // A previously defined function can be re-entered by an uncoloured caller.
  // Read native metadata only, including inlined Ion frames. Do not walk past
  // an uncoloured callback into an unrelated dispatcher's stack.
  js::NonBuiltinScriptFrameIter frame(context->cx);
  return frame.done() ? Link{} : Lookup(frame.script()->scriptSource()->id());
}

Link Schedule(const char* kind) noexcept {
  Link parent = Current();
  return parent ? Emit(parent, "schedule", kind) : Link{};
}

Scope::Scope(Link parent, const char* resume) noexcept : previous_(current) {
  current = parent && resume ? Emit(parent, "resume", resume) : parent;
}
Scope::~Scope() { current = previous_; }

Link Script(JSScript* script, std::string_view url, Link parent) noexcept {
  const auto* config = Settings();
  if (!script || !context || !config || !Enabled()) return {};
  if (!parent) parent = Blob(url);
  if (!parent && (!Match(config->scripts, url) || !Sample())) return {};
  return Remember(script->scriptSource()->id(), Emit(parent, "script", parent ? "child" : "root", url));
}

Link Derive(uint32_t source, const char* kind) noexcept {
  Link parent = Current();
  if (!parent) return {};
  return Remember(source, Emit(parent, "derive", kind));
}

void RememberBlob(std::string_view url, Link parent) noexcept {
  if (!parent || !context || !Enabled() || context->blobs.size() >= 4096 || url.size() > 4096)
    return;
  try { context->blobs.emplace(url, Emit(parent, "derive", "blob")); } catch (...) {}
}

void ForgetBlob(std::string_view url) noexcept {
  if (!context) return;
  auto it = context->blobs.find(url);
  if (it != context->blobs.end()) context->blobs.erase(it);
}

Link WorkerParent(std::string_view url) noexcept {
  Link parent = Blob(url);
  if (!parent) parent = Current();
  return parent ? Emit(parent, "schedule", "worker", url) : Link{};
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
static void Leaf(Link parent, const char* kind, std::string_view name) noexcept {
  const auto* config = Settings();
  if (!config || !context) return;
  if (!config->reads.empty() && !std::strcmp(kind, "read") && !Match(config->reads, name)) return;
  if (config->boundaryEvery > 1 && context->boundaries++ % config->boundaryEvery) return;
  Emit(parent, kind, name);
}

void Boundary(const char* kind, std::string_view name) noexcept {
  if (Link parent = Current()) Leaf(parent, kind, name);
}

void Access(const char* iface, const char* member, int type) noexcept {
  if (type == 0) {
    if (Link parent = Current()) {
      char name[96];
      std::snprintf(name, sizeof(name), "%.42s.%.52s", iface, member);
      Leaf(parent, "read", name);
    }
  } else if (type == 2) {
    if (std::strcmp(iface, "Performance") == 0 && std::strcmp(member, "now") == 0)
      Boundary("time", "performance.now");
    else if (!std::strcmp(member, "atob") || !std::strcmp(member, "btoa") ||
             !std::strcmp(member, "structuredClone"))
      Boundary("encode", member);
  }
}

void Send(std::string_view method, std::string_view url) noexcept {
  if (Link parent = Current()) Emit(parent, "necko.send", method, url, true);
}
}  // namespace ruyijs::keypath
#endif
