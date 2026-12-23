#include "web_platform/state.h"
#ifdef RUYIJS_KEYPATH
#include "runtime/keypath.h"
#endif
#include "web_platform/object_url_store.h"
#include "web_platform/object_url_remote.h"
#include "jsapi.h"
#include "js/Object.h"
#include "js/Realm.h"
#include "js/Wrapper.h"
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#endif

namespace ruyijs::web_platform {
namespace {
bool Uuid(JSContext* cx, std::string* result) {
  unsigned char bytes[16];
#ifdef _WIN32
  if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
#else
  if (getentropy(bytes, sizeof(bytes)) != 0)
#endif
    return WebKit::Fail(cx, "Object URL random source failed");
  bytes[6] = (bytes[6] & 15) | 64;
  bytes[8] = (bytes[8] & 63) | 128;
  constexpr char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(bytes); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) result->push_back('-');
    result->push_back(hex[bytes[i] >> 4]); result->push_back(hex[bytes[i] & 15]);
  }
  return true;
}
}
bool ObjectUrlOrigin(State& state, std::string* result) {
  if (!state.objectUrlOrigin) return WebKit::Fail(state.cx, "Object URL origin owner is not bound");
  return state.objectUrlOrigin(state.objectUrlOriginContext, result);
}
bool CreateObjectUrl(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  auto& state = *static_cast<State*>(WebKit::Owner(args));
  JS::RootedObject object(cx, argc && args[0].isObject()
      ? js::CheckedUnwrapStatic(&args[0].toObject()) : nullptr);
  if (!object) return WebKit::Fail(cx, "URL.createObjectURL requires a Blob or MediaSource");
  size_t bytes = 0;
  {
    JSAutoRealm realm(cx, object);
    const auto* shape = JS::GetClass(object);
    if (shape == &kBlobClass || shape == &kFileClass) {
      const uint8_t* data = nullptr;
      if (!BlobBytes(cx, object, &data, &bytes)) return false;
    } else if (!state.objectUrlMediaBrand || !state.objectUrlMediaBrand(object)) {
      return WebKit::Fail(cx, "URL.createObjectURL requires a Blob or MediaSource");
    }
  }
  std::string origin, url;
  if (!ObjectUrlOrigin(state, &origin)) return false;
  url = "blob:" + origin + "/";
  if (!Uuid(cx, &url) || !Value(cx, url, args.rval())) return false;
#ifdef RUYIJS_KEYPATH
  if (state.objectUrlExchange ? !RetainRemoteObjectUrl(state, object, url)
                              : !state.objectUrls->Retain(object, bytes, url, origin, state.objectUrlOwner))
    return false;
  auto parent = keypath::Current();
  if (JS::GetClass(object) == &kBlobClass) {
    const auto trace = JS::GetReservedSlot(object, kFileSlotName);
    const auto span = JS::GetReservedSlot(object, kFileSlotModified);
    if (!parent.trace && trace.isInt32() && span.isInt32()) {
      parent.trace = uint32_t(trace.toInt32());
      parent.span = uint32_t(span.toInt32());
    }
#ifdef RUYIJS_BYTECODE
    const auto source = JS::GetReservedSlot(object, kBlobSlotCount);
    if (source.isInt32() && source.toInt32()) parent.source = uint32_t(source.toInt32());
#endif
  }
  keypath::RememberBlob(url, parent);
  return true;
#else
  if (state.objectUrlExchange) return RetainRemoteObjectUrl(state, object, url);
  return state.objectUrls->Retain(object, bytes, url, origin, state.objectUrlOwner);
#endif
}
bool RevokeObjectUrl(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  auto& state = *static_cast<State*>(WebKit::Owner(args));
  if (!argc) return WebKit::Fail(cx, "URL.revokeObjectURL requires a URL");
  std::string url, origin;
  if (!Convert(cx, args[0], &url) || !ObjectUrlOrigin(state, &origin)) return false;
  if (state.objectUrlExchange) {
    if (!RevokeRemoteObjectUrl(state, url)) return false;
  } else state.objectUrls->Revoke(url, origin, state.objectUrlOwner);
#ifdef RUYIJS_KEYPATH
  keypath::ForgetBlob(url);
#endif
  args.rval().setUndefined();
  return true;
}
}
