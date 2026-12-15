#include "document_model/html_select.h"
#include "document_model/foreign_adoption.h"
#include "js/Conversions.h"
#include "js/Realm.h"
#include "js/Wrapper.h"
#include <cstring>

namespace ruyijs::document_model {
namespace {
// Cap implicit creation only. Explicit add() calls still use the model's limits.
constexpr uint32_t kMaxImplicitOptions = 100000;

Wrapper* OptionArgument(JSContext* cx, JS::HandleValue value, bool group) {
  auto* entry = NodeReceiver(cx, value);
  if (!entry) return nullptr;
  State& state = *entry->owner;
  JSAutoRealm realm(cx, state.page);
  NodeSnapshot node;
  if (!state.Check(state.model.Inspect(entry->key, &node, Model::kInspectNames))) return nullptr;
  if (!std::strcmp(node.interface_name, "HTMLOptionElement") ||
      (group && !std::strcmp(node.interface_name, "HTMLOptGroupElement"))) return entry;
  TypeError(cx, group ? "Expected an option or optgroup" : "Expected an option");
  return nullptr;
}

bool Place(CollectionRecord& record, Wrapper& child, NodeKey ref, bool replace) {
  State& state = *record.dataOwner;
  JSAutoRealm realm(state.cx, state.page);
  NodeKey parent = record.scope;
  if (ref.node) {
    if (child.owner == &state && Same(child.key, ref)) return true;
    NodeSnapshot node;
    if (!state.Check(state.model.Inspect(ref, &node, Model::kInspectTree))) return false;
    parent = node.parent;
  }
  if (child.owner != &state) {
    JS::RootedValue value(state.cx);
    if (!state.Wrap(parent, &value)) return false;
    auto* target = state.Find(parent);
    if (!target) return TypeError(state.cx, "Missing parent for option insertion");
    return InsertForeign(*target, child, replace ? NodeKey{} : ref, replace ? ref : NodeKey{});
  }
  std::vector<std::pair<NodeKey, NodeKey>> rekey;
  const auto status = replace ? state.model.Replace(parent, child.key, ref, &rekey)
                              : state.model.Insert(parent, child.key, ref, &rekey);
  state.Rekey(rekey);
  return state.Check(status);
}

bool Detach(State& state, NodeKey option) {
  NodeSnapshot node;
  if (!state.Check(state.model.Inspect(option, &node, Model::kInspectTree))) return false;
  return !node.parent.node || state.Check(state.model.Remove(node.parent, option));
}
}  // namespace

bool RemoveOption(CollectionRecord& record, int32_t index) {
  if (index < 0 || size_t(index) >= record.items.size()) return true;
  State& state = *record.dataOwner;
  JSAutoRealm realm(state.cx, state.page);
  return Detach(state, record.items[index]);
}

bool ResizeOptions(CollectionRecord& record, uint32_t length) {
  State& state = *record.dataOwner;
  JSAutoRealm realm(state.cx, state.page);
  const auto count = record.items.size();
  if (length == count) return true;
  if (length < count) {
    // A live list changes during removal; take a copy of each key before mutating.
    for (size_t i = count; i > length; --i) {
      if (i <= record.items.size() && !Detach(state, record.items[i - 1])) return false;
    }
    return true;
  }
  if (length > kMaxImplicitOptions)
    return RangeError(state.cx, "Requested select length exceeds the option limit");
  NodeSnapshot select;
  if (!state.Check(state.model.Inspect(record.scope, &select, Model::kInspectTree))) return false;
  // Build off-tree so a large sparse assignment publishes the new options once.
  Draft fragment;
  JS::RootedValue root(state.cx);
  if (!state.Check(state.model.CreateFragment(select.owner_document, &fragment)) ||
      !state.Commit(fragment, &root)) return false;
  for (size_t i = count; i < length; ++i) {
    Draft option;
    if (!state.Check(state.model.Create(select.owner_document,
                                        {NodeKind::Element, u"option", {}}, &option))) return false;
    const auto status = state.model.Insert(fragment.root, option.root);
    if (status.code != ErrorCode::None) {
      state.model.Rollback(option.token);
      return state.Check(status);
    }
    state.model.Publish(option.token);
  }
  return state.Check(state.model.Insert(record.scope, fragment.root));
}

bool SetOptionAt(CollectionRecord& record, uint32_t index, JS::HandleValue value) {
  if (value.isNullOrUndefined())
    return index >= record.items.size() || RemoveOption(record, int32_t(index));
  auto* entry = OptionArgument(record.dataOwner->cx, value, false);
  if (!entry) return false;
  if (index < record.items.size()) return Place(record, *entry, record.items[index], true);
  if (index > record.items.size() && !ResizeOptions(record, index)) return false;
  return Place(record, *entry, {}, false);
}

bool AddOption(JSContext* cx, CollectionRecord& record, const JS::CallArgs& args) {
  auto* child = OptionArgument(cx, args.get(0), true);
  if (!child) return false;
  NodeKey ref;
  if (args.get(1).isObject()) {
    auto* before = NodeReceiver(cx, args[1], NodeKind::Element);
    if (!before) return false;
    State& state = *record.dataOwner;
    JSAutoRealm realm(cx, state.page);
    bool inside = false;
    if (before->owner == &state && !Same(before->key, record.scope) &&
        !state.Check(state.model.Contains(record.scope, before->key, &inside))) return false;
    if (!inside) return ThrowDOM(state, "NotFoundError", "Reference is not in this select");
    ref = before->key;
  } else if (!args.get(1).isNullOrUndefined()) {
    int32_t index;
    if (!JS::ToInt32(cx, args[1], &index)) return false;
    if (index >= 0 && size_t(index) < record.items.size()) ref = record.items[index];
  }
  return Place(record, *child, ref, false);
}
}  // namespace ruyijs::document_model
