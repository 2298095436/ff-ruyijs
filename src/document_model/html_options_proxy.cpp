// HTMLOptionsCollection has a Web IDL indexed setter. Keep the live, GC-traced
// collection as the only storage, and put its public indexed operations here.
#include "document_model/html_select.h"
#include "js/Class.h"
#include "js/Object.h"
#include "js/Proxy.h"
#include "js/PropertyAndElement.h"
#include "js/PropertyDescriptor.h"
#include "js/Realm.h"
#include "jsfriendapi.h"
#include <set>

namespace ruyijs::document_model {
namespace {
char optionsFamily;
constexpr size_t kOptionsViewSlot = 3;
JSObject* Target(JSObject* object) { return &js::GetProxyPrivate(object).toObject(); }

bool Write(JSContext* cx, JS::HandleObject proxy, uint32_t index, JS::HandleValue value) {
  JS::RootedValue target(cx, js::GetProxyPrivate(proxy));
  auto* record = CollectionReceiver(cx, target, CollectionKind::HTMLCollection);
  return record && SetOptionAt(*record, index, value);
}

// Named options are virtual properties. A rename does not change tree order,
// so neither the descriptor nor mutation checks can rely on cached names.
bool NamedOption(JSContext* cx, JS::HandleObject target, JS::HandleId id,
                 JS::MutableHandleValue value) {
  value.setUndefined();
  if (!id.isString()) return true;
  bool present = false;
  if (!JS_HasPropertyById(cx, target, id, &present)) return false;
  if (present) return true;
  JS::RootedValue key(cx), object(cx, JS::ObjectValue(*target));
  DomString name;
  if (!JS_IdToValue(cx, id, &key) || !String(cx, key, &name)) return false;
  auto* record = CollectionReceiver(cx, object, CollectionKind::HTMLCollection);
  if (!record) return false;
  State& state = *record->dataOwner;
  NodeKey found;
  {
    JSAutoRealm realm(cx, state.page);
    if (!CollectionNamedItem(state, *record, name, &found)) return false;
  }
  return !found.node || state.Wrap(found, value);
}

class OptionsHandler final : public js::BaseProxyHandler {
 public:
  constexpr OptionsHandler() : BaseProxyHandler(&optionsFamily) {}
  bool getOwnPropertyDescriptor(JSContext* cx, JS::HandleObject proxy, JS::HandleId id,
      JS::MutableHandle<mozilla::Maybe<JS::PropertyDescriptor>> desc) const override {
    JS::RootedObject target(cx, Target(proxy));
    if (!JS_GetOwnPropertyDescriptorById(cx, target, id, desc)) return false;
    if (id.isInt() && desc.isSome() && desc->isDataDescriptor()) {
      JS::RootedValue value(cx, desc->value());
      desc.set(mozilla::Some(JS::PropertyDescriptor::Data(value,
          {JS::PropertyAttribute::Enumerable, JS::PropertyAttribute::Configurable,
           JS::PropertyAttribute::Writable})));
    } else if (id.isString() && desc.isNothing()) {
      JS::RootedValue value(cx);
      if (!NamedOption(cx, target, id, &value)) return false;
      if (value.isObject()) {
        desc.set(mozilla::Some(JS::PropertyDescriptor::Data(value,
            {JS::PropertyAttribute::Configurable})));
      }
    }
    return true;
  }
  bool defineProperty(JSContext* cx, JS::HandleObject proxy, JS::HandleId id,
      JS::Handle<JS::PropertyDescriptor> desc, JS::ObjectOpResult& result) const override {
    if (id.isInt()) {
      if (desc.isAccessorDescriptor()) return result.failNotDataDescriptor();
      JS::RootedValue value(cx, desc.hasValue() ? desc.value() : JS::UndefinedValue());
      return Write(cx, proxy, uint32_t(id.toInt()), value) && result.succeed();
    }
    JS::RootedObject target(cx, Target(proxy));
    JS::RootedValue named(cx);
    if (!NamedOption(cx, target, id, &named)) return false;
    if (named.isObject()) return result.failCantRedefineProp();
    return JS_DefinePropertyById(cx, target, id, desc, result);
  }
  bool set(JSContext* cx, JS::HandleObject proxy, JS::HandleId id, JS::HandleValue value,
           JS::HandleValue receiver, JS::ObjectOpResult& result) const override {
    if (id.isInt() && receiver.isObject() && &receiver.toObject() == proxy)
      return Write(cx, proxy, uint32_t(id.toInt()), value) && result.succeed();
    return BaseProxyHandler::set(cx, proxy, id, value, receiver, result);
  }
  bool ownPropertyKeys(JSContext* cx, JS::HandleObject proxy,
                       JS::MutableHandleIdVector keys) const override {
    JS::RootedObject target(cx, Target(proxy));
    JS::RootedIdVector own(cx);
    if (!js::GetPropertyKeys(cx, target, JSITER_OWNONLY | JSITER_HIDDEN | JSITER_SYMBOLS, &own))
      return false;
    for (size_t i = 0; i < own.length(); ++i)
      if (own[i].isInt() && !keys.append(own[i])) return false;
    JS::RootedValue object(cx, JS::ObjectValue(*target));
    auto* record = CollectionReceiver(cx, object, CollectionKind::HTMLCollection);
    if (!record) return false;
    State& state = *record->dataOwner;
    std::set<DomString> seen;
    // Gecko lists each option's name before its id, then user properties.
    for (const auto option : record->items) {
      for (const auto attr : {u"name", u"id"}) {
        std::optional<DomString> name;
        if (!state.Check(state.model.GetAttribute(option, attr, &name))) return false;
        if (!name || name->empty() || !seen.insert(*name).second) continue;
        JS::RootedValue text(cx);
        JS::RootedId id(cx);
        bool present = false;
        if (!Value(cx, DomStringView(*name), &text) || !JS_ValueToId(cx, text, &id) ||
            !JS_HasPropertyById(cx, target, id, &present)) return false;
        if (!present && !keys.append(id)) return false;
      }
    }
    for (size_t i = 0; i < own.length(); ++i)
      if (!own[i].isInt() && !keys.append(own[i])) return false;
    return true;
  }
  bool delete_(JSContext* cx, JS::HandleObject proxy, JS::HandleId id,
               JS::ObjectOpResult& result) const override {
    JS::RootedObject target(cx, Target(proxy));
    if (id.isInt()) {
      bool present;
      if (!JS_AlreadyHasOwnPropertyById(cx, target, id, &present)) return false;
      if (present) return result.failCantDelete();
    } else if (id.isString()) {
      JS::RootedValue named(cx);
      if (!NamedOption(cx, target, id, &named)) return false;
      if (named.isObject()) return result.failCantDelete();
    }
    return JS_DeletePropertyById(cx, target, id, result);
  }
  bool getPrototypeIfOrdinary(JSContext* cx, JS::HandleObject proxy, bool* ordinary,
                              JS::MutableHandleObject proto) const override {
    *ordinary = true;
    return JS_GetPrototype(cx, proxy, proto);
  }
  bool preventExtensions(JSContext*, JS::HandleObject, JS::ObjectOpResult& result) const override {
    return result.failCantPreventExtensions();
  }
  bool isExtensible(JSContext*, JS::HandleObject, bool* extensible) const override {
    *extensible = true;
    return true;
  }
  const char* className(JSContext*, JS::HandleObject) const override { return "HTMLOptionsCollection"; }
};
const OptionsHandler handler;
}  // namespace

JSObject* OptionsTarget(JSObject* object) {
  return js::IsProxy(object) && js::GetProxyHandler(object) == &handler ? Target(object) : object;
}

bool OptionsView(JSContext* cx, JS::HandleObject collection, JS::MutableHandleValue out) {
  const auto cached = JS::GetReservedSlot(collection, kOptionsViewSlot);
  if (cached.isObject()) {
    out.set(cached);
    return true;
  }
  JS::RootedObject proto(cx);
  if (!JS_GetPrototype(cx, collection, &proto)) return false;
  JS::RootedValue target(cx, JS::ObjectValue(*collection));
  JS::RootedObject proxy(cx, js::NewProxyObject(cx, &handler, target, proto));
  if (!proxy) return false;
  out.setObject(*proxy);
  JS::SetReservedSlot(collection, kOptionsViewSlot, JS::ObjectValue(*proxy));
  return true;
}
}  // namespace ruyijs::document_model
