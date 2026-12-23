#include "bytecode/recorder.h"

#include "bytecode/sink.h"

#include "js/CallArgs.h"
#include "js/String.h"
#include "mozilla/XorShift128PlusRNG.h"
#include "vm/BoundFunctionObject.h"
#include "vm/BytecodeUtil.h"
#include "vm/JSFunction.h"
#include "vm/JSScript.h"
#include "vm/Stack.h"
#include "vm/StringType.h"
#include "gc/StableCellHasher-inl.h"
#include "vm/JSScript-inl.h"
#include "vm/Stack-inl.h"

#include <algorithm>
#include <array>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace ruyijs::bytecode {
namespace {
constexpr uint32_t kValueBytes = 6 + kPreview * 2;
constexpr uint32_t kMaxSources = 65536;
constexpr uint32_t kMaxArgs = 128;
static_assert(sizeof(JS::Value) == 8);

struct Frame {
  // Interpreter frames are stable for the lifetime of their activation.
  // Never retain a JS::Value, JSString*, JSScript* or bytecode pointer here.
  js::InterpreterFrame* fp;
  uint32_t previous, source, id;
  bool pending = false;
  uint8_t defs = 0;
  uint32_t base = 0;
};

struct Session {
  Stream out;
  uint32_t current = 0;
  uint32_t serial = 0;
  bool started = false;
  const bool objectIds = Want(ObjectIds);
  std::array<bool, 256> dictionary{};
  std::unordered_map<uint32_t, uint32_t> selected;
  std::unordered_map<uint32_t, uint32_t> borrowed;
  std::map<std::array<uint32_t, 5>, uint32_t> scripts;
  std::map<std::string, uint32_t, std::less<>> blobs;
  std::vector<Frame> frames;
  mozilla::non_crypto::XorShift128PlusRNG random{Seed(), 0x9e3779b97f4a7c15ULL};
  uint64_t jit[5]{};

  uint32_t lookup(uint32_t id) const noexcept {
    auto p = selected.find(id);
    return p == selected.end() ? 0 : p->second;
  }

  uint32_t blob(std::string_view url) const noexcept {
    if (!url.starts_with("blob:")) return 0;
    auto it = blobs.find(url.substr(0, url.find('#')));
    return it == blobs.end() ? 0 : it->second;
  }

  uint32_t next() noexcept {
    if (!++serial) StopRecording(Stop::Limit);
    return serial;
  }
};

thread_local Session* session = nullptr;

// A full or unwritable trace must not change seeded execution. Keep only
// selection and frame state after the writer stops, never resume publishing.
bool Tracking() noexcept { return Active() || Want(Seeded); }

void String(Stream& out, JSString* text) noexcept {
  out.put(Tag::String);
  const uint32_t length = uint32_t(JS_GetStringLength(text));
  out.put(length);
  if (!JS_StringIsLinear(text)) {
    out.put(uint8_t(0));
    return;
  }
  JS::AutoCheckCannotGC nogc;
  auto* linear = JS_ASSERT_STRING_IS_LINEAR(text);
  const auto n = uint8_t(std::min<uint32_t>(kPreview, length));
  out.put(n);
  if (JS::LinearStringHasLatin1Chars(linear)) {
    auto* data = JS::GetLatin1LinearStringChars(nogc, linear);
    for (uint8_t i = 0; i < n; ++i) out.put(uint16_t(data[i]));
  } else {
    out.raw(JS::GetTwoByteLinearStringChars(nogc, linear), n * 2);
  }
}

void Name(Stream& out, JSObject& object) noexcept {
  if (object.is<JSFunction>()) {
    if (auto* atom = object.as<JSFunction>().maybePartialDisplayAtom())
      return String(out, atom);
  }
  out.put(Tag::Object);
  auto label = std::string_view(object.getClass()->name).substr(0, kPreview);
  out.put(uint8_t(label.size()));
  out.raw(label.data(), label.size());
}

uint64_t Identity(JSObject* obj) noexcept {
  uint64_t id = 0;
  if (!js::gc::GetOrCreateUniqueId(obj, &id)) StopRecording(Stop::Allocation);
  return id;
}

void Value(Stream& out, const JS::Value& v) noexcept {
  if (v.isInt32()) {
    out.put(Tag::Int32);
    out.put(v.toInt32());
  } else if (v.isDouble()) {
    out.put(Tag::Double);
    out.put(v.toDouble());
  } else if (v.isString()) {
    String(out, v.toString());
  } else if (v.isObject()) {
    if (session->objectIds) {
      out.put(Tag::ObjectId);
      out.put(Identity(&v.toObject()));
    } else {
      out.put(Tag::Object);
    }
    auto label = std::string_view(v.toObject().getClass()->name).substr(0, kPreview);
    out.put(uint8_t(label.size()));
    out.raw(label.data(), label.size());
  } else if (v.isUndefined()) out.put(Tag::Undefined);
  else if (v.isNull()) out.put(Tag::Null);
  else if (v.isBoolean()) out.put(v.toBoolean() ? Tag::True : Tag::False);
  else if (v.isSymbol()) out.put(Tag::Symbol);
  else if (v.isBigInt()) out.put(Tag::BigInt);
  else {
    out.put(Tag::Magic);
    out.put(v.isMagic() ? v.magicUint32() : UINT32_MAX);
  }
}

void Args(Stream& out, uint32_t id, const JS::Value* values, uint32_t count) noexcept {
  for (uint32_t offset = 0; offset < count && Active();) {
    uint32_t n = std::min(kMaxArgs, count - offset);
    out.begin(Kind::Arguments, 10 + kValueBytes * n);
    out.put(id);
    out.put(offset);
    out.put(uint16_t(n));
    for (uint32_t i = 0; i < n; ++i) Value(out, values[offset + i]);
    out.end();
    offset += n;
  }
}

uint32_t Save(Origin origin, uint32_t parent, uint32_t source, std::string_view url,
              Encoding encoding, const void* data, size_t size, bool failed = false) noexcept {
  if (!Active()) return 1;
  if (size > UINT32_MAX) {
    StopRecording(Stop::Limit);
    return 0;
  }
  if (!Want(Vault) || (!data && size)) {
    size = 0;
    encoding = Encoding::Missing;
  }
  auto& out = session->out;
  uint32_t id = NewId();
  session->started = true;
  auto name = url.substr(0, 8192);
  out.begin(Kind::Source, 20 + name.size(), (name.size() != url.size()) | (failed << 1));
  out.put(id);
  out.put(parent);
  out.put(source);
  out.put(uint32_t(size));
  out.put(origin);
  out.put(encoding);
  out.put(uint16_t(name.size()));
  out.raw(name.data(), name.size());
  out.end();
  if (size) out.chunks(Kind::SourceData, id, data, size);
  return id;
}

uint32_t Register(JSScript* script, std::string_view url, uint32_t parent, Origin origin) noexcept {
  auto& table = origin == Origin::Chain ? session->borrowed : session->selected;
  auto* src = script->scriptSource();
  uint32_t source = src->id();
  if (auto it = table.find(source); it != table.end()) return it->second;
  if (table.size() >= kMaxSources) {
    StopRecording(Stop::Limit);
    return 0;
  }
  // Hold source storage only while copying. nullptr avoids populating the
  // realm cache or reporting a pending JS exception on decompression failure.
  js::ScriptSource::DataReader reader(src);
  js::UncompressedSourceCache::AutoHoldEntry holder;
  Encoding encoding = Encoding::Missing;
  const void* data = nullptr;
  size_t bytes = 0;
  if (Active() && Want(Vault) && reader.hasSourceText()) {
    size_t n = reader->length();
    if (reader.isTwoByteString()) {
      encoding = Encoding::Utf16;
      if (n) data = reader->units<char16_t>(nullptr, holder, 0, n);
      bytes = n * sizeof(char16_t);
    } else {
      encoding = Encoding::Utf8;
      if (n) data = reader->units<mozilla::Utf8Unit>(nullptr, holder, 0, n);
      bytes = n;
    }
  }
  auto id = Save(origin, parent, source, url, encoding, data, bytes);
  try {
    table.emplace(source, id);
  } catch (...) {
    StopRecording(Stop::Allocation);
    return 0;
  }
  return id;
}

std::string_view Filename(JSScript* script) noexcept {
  return script->filename() ? script->filename() : "";
}

uint32_t Script(JSScript* script, uint32_t source) {
  // Source extents survive collections and relazification. Do not key by
  // JSScript* (reused after GC) or by function display name (not unique).
  if (script->length() > UINT32_MAX || script->mainOffset() > UINT32_MAX) {
    StopRecording(Stop::Limit);
    return 0;
  }
  std::array<uint32_t, 5> key{source, script->sourceStart(), script->sourceEnd(),
                              uint32_t(script->length()), uint32_t(script->mainOffset())};
  auto& scripts = session->scripts;
  if (auto it = scripts.find(key); it != scripts.end()) return it->second;
  if (scripts.size() >= kMaxSources) {
    StopRecording(Stop::Limit);
    return 0;
  }
  uint32_t id = session->next();
  scripts.emplace(key, id);
  auto& out = session->out;
  const bool function = script->isFunction();
  const bool mapped = function && script->argsObjAliasesFormals();
  out.begin(Kind::Script, 30 + kValueBytes,
            script->selfHosted() | (mapped << 1) | (function << 2));
  out.put(id);
  for (auto v : key) out.put(v);
  out.put(script->lineno());
  if (function) {
    Name(out, *script->function());
    out.put(uint16_t(script->function()->nargs()));
  } else {
    out.put(Tag::Null);
  }
  out.end();
  out.chunks(Kind::Code, id, script->code(), script->length());
  // GC-thing indices are script-local. Preserve names once, never resolving
  // properties or retaining atom pointers across a dispatch.
  for (auto* pc = script->code(); pc < script->codeEnd() && Active();
       pc += js::GetBytecodeLength(pc)) {
    if (!js::IsAtomOp(JSOp(*pc))) continue;
    out.begin(Kind::Atom, 8 + kValueBytes);
    out.put(id);
    out.put(uint32_t(pc - script->code()));
    String(out, script->getAtom(pc));
    out.end();
  }
  return id;
}

void Dictionary(JSOp op) noexcept {
  auto& seen = session->dictionary[uint8_t(op)];
  if (seen) return;
  seen = true;
  auto& out = session->out;
  auto name = std::string_view(js::CodeName(op));
  auto& spec = js::CodeSpec(op);
  out.begin(Kind::Opcode, 8 + name.size());
  out.put(op);
  out.put(spec.length);
  out.put(spec.nuses);
  out.put(spec.ndefs);
  out.put(spec.format);
  out.raw(name.data(), name.size());
  out.end();
}

}  // namespace

void OpenSession(JSContext*) noexcept {
  if (!Tracking()) return;
  try { session = new Session; }
  catch (...) { StopRecording(Stop::Allocation); }
}

void CloseSession() noexcept {
  if (!session) return;
  if (!session->frames.empty()) StopRecording(Stop::Invalid);
  if (session->started && Want(Stats) && Active()) {
    auto& out = session->out;
    out.begin(Kind::Stats, sizeof(session->jit));
    for (auto count : session->jit) out.put(count);
    out.end();
  }
  delete session;
  session = nullptr;
}

uint32_t Current() noexcept {
  return session && Tracking() ? session->current : 0;
}

uint32_t Exchange(uint32_t source) noexcept {
  if (!session) return 0;
  auto previous = session->current;
  session->current = source;
  return previous;
}

uint32_t Callback(JSObject* fn, bool inherit) noexcept {
  if (!session || !Tracking()) return 0;
  if (inherit && session->current && Want(Follow)) return session->current;
  if (!fn) return 0;
  for (uint8_t depth = 0; depth < 8 && fn->is<js::BoundFunctionObject>(); ++depth)
    fn = fn->as<js::BoundFunctionObject>().getTarget();
  if (!fn->is<JSFunction>()) return 0;
  auto& fun = fn->as<JSFunction>();
  return fun.hasBaseScript() ? session->lookup(fun.baseScript()->scriptSource()->id()) : 0;
}

uint32_t Source(JSScript* script, std::string_view url, uint32_t parent, const char* kind) noexcept {
  if (!session || !script || !Tracking()) return 0;
  if (!parent) parent = session->blob(url);
  if (!parent && !Matches(url)) return 0;
  Origin origin = parent ? Origin::Child : Origin::Root;
  if (script->isModule()) origin = Origin::Module;
  if (url == "ruyijs:timer") origin = Origin::Timer;
  if (kind && !std::strcmp(kind, "worker")) origin = Origin::Worker;
  if (kind && !std::strcmp(kind, "import")) origin = Origin::Import;
  return Register(script, url, parent, origin);
}

uint32_t Derived(JSScript* script, const char* kind) noexcept {
  auto parent = Current();
  if (!parent || !script) return 0;
  return Register(script, Filename(script), parent,
                  !std::strcmp(kind, "eval") ? Origin::Eval : Origin::Function);
}

static void SaveString(JSString* text, Origin origin, bool failed) noexcept {
  auto parent = Current();
  if (!parent || !Active() || !JS_StringIsLinear(text)) return;
  auto length = JS_GetStringLength(text);
  auto label = origin == Origin::Function ? "Function" : "eval";
  JS::AutoCheckCannotGC nogc;
  auto* linear = JS_ASSERT_STRING_IS_LINEAR(text);
  if (JS::LinearStringHasLatin1Chars(linear)) {
    Save(origin, parent, 0, label, Encoding::Latin1,
         JS::GetLatin1LinearStringChars(nogc, linear), length, failed);
  } else {
    Save(origin, parent, 0, label, Encoding::Utf16,
         JS::GetTwoByteLinearStringChars(nogc, linear), length * 2, failed);
  }
}

void Literal(JSString* text) noexcept { SaveString(text, Origin::Literal, false); }

void FailedDynamic(JSString* text, bool eval) noexcept {
  SaveString(text, eval ? Origin::Eval : Origin::Function, true);
}

void FailedWorker(std::string_view url, std::string_view bytes, bool imported) noexcept {
  if (!session || !Active()) return;
  auto parent = Current();
  if (!parent && !Matches(url)) return;
  Save(imported ? Origin::Import : Origin::Worker, parent, 0, url,
       Encoding::Utf8, bytes.data(), bytes.size(), true);
  session->out.flush();
}

uint32_t Blob(std::string_view bytes) noexcept {
  auto parent = Current();
  if (!parent) return 0;
  return Save(Origin::Blob, parent, 0, {}, Encoding::Bytes, bytes.data(), bytes.size());
}

void BlobURL(std::string_view url, uint32_t parent) noexcept {
  if (!parent || !session || !Tracking()) return;
  if (session->blobs.size() >= 4096) return StopRecording(Stop::Limit);
  try { session->blobs.emplace(url, parent); }
  catch (...) { StopRecording(Stop::Allocation); }
}

void Revoke(std::string_view url) noexcept {
  if (!session) return;
  auto it = session->blobs.find(url);
  if (it != session->blobs.end()) session->blobs.erase(it);
}

uint32_t Worker(std::string_view url) noexcept {
  if (!session || !Tracking()) return 0;
  auto parent = session->blob(url);
  // Publish the creator before the child receives its source id.
  if (!parent) parent = Current();
  if (parent) session->out.flush();
  return parent;
}

uint32_t Task(uint32_t parent, const char* name, bool resume) noexcept {
  if (!session || !parent || !Tracking()) return 0;
  if (!Active()) return parent;
  auto& out = session->out;
  auto label = std::string_view(name).substr(0, 64);
  uint32_t id = NewId();
  out.begin(Kind::Task, 8 + label.size(), resume);
  out.put(id);
  out.put(parent);
  out.raw(label.data(), label.size());
  out.end();
  if (!resume && label == "worker.message") out.flush();
  return id;
}

bool Selected(uint32_t source) noexcept {
  return session && Want(Force) && Tracking() && session->lookup(source);
}

bool Interpret(JSScript* script) noexcept {
  return session && Want(Force) && Tracking() &&
         ((session->current && Want(Follow)) || session->lookup(script->scriptSource()->id()));
}

bool SkipEager(JSScript* script) noexcept {
  return session && Want(Force) && Tracking() && (session->current || Matches(Filename(script)));
}

bool Random(double& value) noexcept {
  if (!session || !session->current || !Want(Seeded)) return false;
  value = session->random.nextDouble();
  return true;
}

void JitEntry(JSScript* script, bool osr) noexcept {
  if (!session || !Want(Stats) || !Active()) return;
  if (session->lookup(script->scriptSource()->id()) || (Want(Follow) && session->current))
    ++session->jit[4];
  ++session->jit[osr ? 3 : script->hasIonScript() ? 2 : script->hasBaselineScript() ? 1 : 0];
}

JitScope::JitScope(JSScript* script) noexcept {
  if (session && session->current && !Want(Follow) &&
      !session->lookup(script->scriptSource()->id())) {
    previous_ = Exchange(0);
  }
}

bool Enter(js::InterpreterFrame* fp, bool direct) noexcept {
  if (!session || !Tracking()) return false;
  auto* script = fp->script();
  uint32_t source = session->lookup(script->scriptSource()->id());
  uint32_t parent = session->current;
  if (!source && parent && Want(Follow))
    source = Active() ? Register(script, Filename(script), parent, Origin::Chain) : parent;
  if (!source && !parent && session->frames.empty()) return false;
  try {
    auto& frames = session->frames;
    auto caller = frames.empty() || !parent ? 0 : frames.back().id;
    auto id = source && Active() ? session->next() : 0;
    frames.push_back({fp, parent, source, id});
    session->current = source;
    if (!id) return false;
    auto scriptId = Script(script, source);
    auto& out = session->out;
    const bool function = fp->isFunctionFrame();
    uint32_t argc = function ? fp->numActualArgs() : 0;
    out.begin(Kind::Enter, 20 + kValueBytes,
              uint8_t(function) | (uint8_t(fp->isResumingGenerator()) << 1) |
                  (uint8_t(direct && caller) << 2));
    out.put(id);
    out.put(caller);
    out.put(scriptId);
    out.put(parent);
    out.put(argc);
    if (function) Value(out, fp->thisArgument());
    out.end();
    if (argc) Args(out, id, fp->argv(), argc);
    return true;
  } catch (...) {
    StopRecording(Stop::Allocation);
    return false;
  }
}

bool Leave(js::InterpreterFrame* fp, bool ok) noexcept {
  if (!session || session->frames.empty()) return false;
  auto& frames = session->frames;
  auto& frame = frames.back();
  if (frame.fp != fp) return false;
  if (frame.source && Active()) {
    auto& out = session->out;
    out.begin(Kind::Leave, 4 + kValueBytes, ok);
    out.put(frame.id);
    if (ok) {
      if (fp->hasReturnValue()) Value(out, fp->returnValue());
      else out.put(Tag::Undefined);
    }
    out.end();
  }
  session->current = frame.previous;
  frames.pop_back();
  if (frames.empty()) session->out.flush();
  return !frames.empty() && frames.back().source && Active();
}

void Error() noexcept {
  if (!session || session->frames.empty() || !Active()) return;
  auto& frame = session->frames.back();
  if (!frame.pending) return;
  auto& out = session->out;
  out.begin(Kind::Result, 1, 1);
  out.put(uint8_t(0));
  out.end();
  frame.pending = false;
}

void Dispatch(const js::InterpreterRegs& regs) noexcept {
  if (!Active()) return;
  auto& frame = session->frames.back();
  auto& out = session->out;
  uint32_t depth = regs.stackDepth();
  // Use the actual next stack, including branches and calls. A return or
  // suspension ends the frame and is represented by Leave instead.
  if (frame.pending && frame.defs) {
    // JSOp::Case discards the discriminant on the taken edge.
    auto produced = depth > frame.base ? depth - frame.base : 0;
    uint8_t n = uint8_t(std::min<uint32_t>(produced, frame.defs));
    out.begin(Kind::Result, 1 + kValueBytes * n);
    out.put(n);
    for (auto* v = regs.sp - n; v != regs.sp; ++v) Value(out, *v);
    out.end();
  }
  auto op = JSOp(*regs.pc);
  Dictionary(op);
  uint32_t uses = js::StackUses(op, regs.pc);
  frame.pending = true;
  frame.defs = uint8_t(js::StackDefs(op));
  const uint32_t available = std::min(uses, depth);
  frame.base = depth - available;
  const auto n = uint8_t(std::min(available, kMaxArgs));
  bool binding = session->objectIds && (op == JSOp::GetAliasedVar ||
      op == JSOp::SetAliasedVar || op == JSOp::InitAliasedLexical);
  out.begin(Kind::Op, 26 + kValueBytes * n,
            (available != uses) | ((available > n) << 1) | (binding << 2));
  out.put(uint32_t(regs.pc - regs.fp()->script()->code()));
  out.put(depth);
  out.put(op);
  out.put(n);
  if (available > n) out.put(available);
  if (binding) {
    js::EnvironmentCoordinate coord(regs.pc);
    out.put(Identity(&regs.fp()->aliasedEnvironment(coord)));
    out.put(coord.slot());
  }
  for (auto* v = regs.sp - available; v != regs.sp - available + n; ++v) Value(out, *v);
  out.end();
  if (available > n) Args(out, 0, regs.sp - available + n, available - n);
}

uint32_t NativeEnter(const JS::CallArgs& args) noexcept {
  if (!Current() || !Active() || !Want(Natives) || session->frames.empty()) return 0;
  auto frame = session->frames.back().id;
  if (!frame) return 0;
  uint32_t id = session->next();
  auto& out = session->out;
  out.begin(Kind::Native, 12 + 2 * kValueBytes, args.isConstructing());
  out.put(id);
  out.put(frame);
  out.put(uint32_t(args.length()));
  Name(out, args.callee());
  if (args.isConstructing()) Value(out, args.newTarget());
  else Value(out, args.thisv());
  out.end();
  if (args.length()) Args(out, id, args.array(), args.length());
  return id;
}

void NativeLeave(uint32_t id, const JS::CallArgs& args, bool ok) noexcept {
  if (!Active()) return;
  auto& out = session->out;
  out.begin(Kind::NativeEnd, 4 + kValueBytes, ok);
  out.put(id);
  if (ok) Value(out, args.rval());
  out.end();
}

}  // namespace ruyijs::bytecode
