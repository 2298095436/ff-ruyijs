#include "document_model/html_select.h"
#include "js/Conversions.h"
#include "js/Object.h"
#include "js/Realm.h"
#include "js/Wrapper.h"
#include <cstring>

namespace ruyijs::document_model {
namespace {
CollectionRecord* Receiver(JSContext* cx, const JS::CallArgs& args) {
  auto* record = CollectionReceiver(cx, args.thisv(), CollectionKind::HTMLCollection);
  if (!record) return nullptr;
  if (record->filter != CollectionFilter::SelectOptions) {
    TypeError(cx, "HTMLOptionsCollection receiver is incompatible"); return nullptr;
  }
  return record;
}
bool Get(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  int field = FunctionSlot(args);
  auto* record = Receiver(cx, args);
  if (!record) return false;
  if (!field) {
    args.rval().setNumber(double(CollectionCount(*record)));
    return true;
  }
  State& state = *record->dataOwner;
  JSAutoRealm realm(cx, state.page);
  int32_t index;
  if (!state.Check(state.model.SelectIndex(record->scope, &index))) return false;
  args.rval().setInt32(index);
  return true;
}
bool Set(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  int field = FunctionSlot(args);
  auto* record = Receiver(cx, args);
  if (!record) return false;
  uint32_t length = 0; int32_t index = 0;
  if (field ? !JS::ToInt32(cx, args.get(0), &index) : !JS::ToUint32(cx, args.get(0), &length)) return false;
  State& state = *record->dataOwner;
  JSAutoRealm realm(cx, state.page);
  if (field ? !state.Check(state.model.SetSelectIndex(record->scope, index))
            : !ResizeOptions(*record, length)) return false;
  args.rval().setUndefined(); return true;
}
bool Call(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  int op = FunctionSlot(args);
  auto* record = Receiver(cx, args);
  if (!record) return false;
  if (!argc) return TypeError(cx, "HTMLOptionsCollection method requires an argument");
  if (op == 0) {
    if (!AddOption(cx, *record, args)) return false;
  } else {
    int32_t index;
    if (!JS::ToInt32(cx, args[0], &index) || !RemoveOption(*record, index)) return false;
  }
  args.rval().setUndefined(); return true;
}
}
Collection* SelectList(Wrapper& entry) {
  auto& state = *entry.owner;
  auto* list = state.FindCollection(CollectionKind::HTMLCollection, entry.key, CollectionFilter::SelectOptions, u"option");
  if (!list) list = state.NewCollection(CollectionKind::HTMLCollection, entry.key, CollectionFilter::SelectOptions, u"option", true);
  return list && state.SyncCollections() ? list : nullptr;
}
bool SelectOptions(Wrapper& entry, JS::MutableHandleValue out) {
  auto* list = SelectList(entry);
  if (!list) return false;
  JSContext* cx = entry.owner->cx;
  JS::RootedObject object(cx, list->object);
  {
    JSAutoRealm realm(cx, object);
    if (!OptionsView(cx, object, out)) return false;
  }
  return JS_WrapValue(cx, out);
}
bool InstallOptionsCollection(State& state) {
  return state.Accessor("HTMLOptionsCollection", "length", Get, 0, Set) &&
      state.Accessor("HTMLOptionsCollection", "selectedIndex", Get, 1, Set) &&
      state.Method("HTMLOptionsCollection", "add", Call, 1, 0) &&
      state.Method("HTMLOptionsCollection", "remove", Call, 1, 1) &&
      InstallCollectionIterator(state, "HTMLOptionsCollection", int32_t(CollectionIteration::Values), 0);
}
}
