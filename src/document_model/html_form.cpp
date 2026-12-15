#include "document_model/html_form.h"
#include "js/Object.h"
#include "js/PropertyDescriptor.h"
#include "js/Realm.h"
#include "js/Symbol.h"
#include <cstring>

namespace ruyijs::document_model {
namespace {
constexpr int8_t kHtmlDocument = 2;
Wrapper* FormObject(JS::HandleObject object) {
  auto* entry = static_cast<Wrapper*>(JS::GetReservedSlot(object, 0).toPrivate());
  if (!entry || entry->dead || !entry->owner || entry->owner->syncing) return nullptr;
  if (entry->owner->Find(entry->key) != entry) return nullptr;
  // Every property lookup that misses a node's own properties (nodeType, id,
  // ...) passes here: read the interface once per wrapper, never the siblings (#35).
  if (entry->isForm < 0) {
    NodeSnapshot node;
    if (entry->owner->model.Inspect(entry->key, &node, Model::kInspectNames).code != ErrorCode::None)
      return nullptr;
    entry->isForm = node.kind == NodeKind::Document && node.document_mode == DocumentMode::Html
        ? kHtmlDocument : int(!std::strcmp(node.interface_name, "HTMLFormElement"));
  }
  return entry->isForm ? entry : nullptr;
}
}
bool FormResolve(JSContext* cx, JS::HandleObject object, JS::HandleId id, bool* resolved) {
  *resolved = false;
  if (id.isSymbol()) return true;
  auto* entry = FormObject(object);
  if (!entry) return true;
  if (entry->isForm == kHtmlDocument) {
    if (!FormCollection(*entry->owner, entry->key, CollectionFilter::DocumentForms, u"form")) return false;
  } else if (!FormCollection(*entry->owner, entry->key)) return false;
  return JS_AlreadyHasOwnPropertyById(cx, object, id, resolved);
}
bool FormDelete(JSContext* cx, JS::HandleObject object, JS::HandleId id, JS::ObjectOpResult& result) {
  if (id.isSymbol()) return result.succeed();
  auto* entry = FormObject(object);
  if (!entry || entry->isForm != kHtmlDocument) return result.succeed();
  auto* list = entry->owner->FindCollection(CollectionKind::HTMLCollection, entry->key,
                                            CollectionFilter::DocumentForms, u"form");
  if (!list) return result.succeed();
  JS::RootedValue slot(cx, JS::GetReservedSlot(list->object, 3));
  if (!slot.isObject()) return result.succeed();
  JS::RootedObject names(cx, &slot.toObject());
  bool generated = false;
  if (!JS_AlreadyHasOwnPropertyById(cx, names, id, &generated)) return false;
  if (!generated) return result.succeed();
  JS::RootedValue original(cx);
  JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(cx);
  if (!JS_GetPropertyById(cx, names, id, &original) ||
      !JS_GetOwnPropertyDescriptorById(cx, object, id, &desc)) return false;
  if (desc.isSome() && desc->isDataDescriptor() && !desc->writable() &&
      desc->enumerable() && desc->value() == original)
    return result.failCantDelete();
  return result.succeed();
}
bool FormEnumerate(JSContext*, JS::HandleObject object, JS::MutableHandleIdVector, bool) {
  auto* entry = FormObject(object);
  if (!entry) return true;
  return entry->isForm == kHtmlDocument
      ? FormCollection(*entry->owner, entry->key, CollectionFilter::DocumentForms, u"form") != nullptr
      : FormCollection(*entry->owner, entry->key) != nullptr;
}
Collection* FormCollection(State& state, NodeKey form, CollectionFilter filter, DomStringView name) {
  const auto kind = filter == CollectionFilter::RadioGroup ? CollectionKind::NodeList : CollectionKind::HTMLCollection;
  auto* list = state.FindCollection(kind, form, filter, name);
  // The document wrapper owns the live view. Its parent slot and generated
  // properties are already valid until a relevant edit invalidates them.
  if (list && filter == CollectionFilter::DocumentForms && !list->record->stale &&
      list->record->revision == state.model.DocumentFormsRevision() &&
      state.syncedRevision == state.model.StructureRevision())
    return list;
  bool previous = state.syncing;
  state.syncing = true;
  if (!list) list = state.NewCollection(kind, form, filter, name, true);
  if (list) {
    JS::RootedValue scope(state.cx);
    if (!state.Wrap(form, &scope)) list = nullptr;
    else JS::SetReservedSlot(list->object, 2, scope);
  }
  state.syncing = previous;
  if (list && !previous && !state.SyncCollections()) return nullptr;
  if (list && !previous && !FreshCollection(state, *list->record)) return nullptr;
  return list;
}
bool FormNamed(State& state, NodeKey form, DomStringView name, JS::MutableHandleValue out) {
  std::vector<NodeKey> nodes;
  if (!state.Check(state.model.FormNodes(form, &name, &nodes))) return false;
  if (nodes.empty()) { out.setNull(); return true; }
  if (nodes.size() == 1) return state.Wrap(nodes[0], out);
  auto* list = FormCollection(state, form, CollectionFilter::RadioGroup, name);
  if (!list) return false;
  out.setObject(*list->object); return true;
}
bool InstallFormElements(State& state) {
  if (!InstallFormMembers(state) || !InstallFormCollections(state)) return false;
  JS::RootedObject array(state.cx, JS::GetRealmArrayPrototype(state.cx));
  JS::RootedValue values(state.cx);
  JS::RootedObject prototype(state.cx, state.Find("HTMLFormElement")->prototype);
  JS::RootedId iterator(state.cx, JS::PropertyKey::Symbol(
      JS::GetWellKnownSymbol(state.cx, JS::SymbolCode::iterator)));
  return JS_GetProperty(state.cx, array, "values", &values) &&
      JS_DefinePropertyById(state.cx, prototype, iterator, values, 0);
}
}
