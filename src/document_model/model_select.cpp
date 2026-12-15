#include "document_model/model_internal.h"
#include "domain/document_model/select_values.h"
#include "domain/document_model/select_state.h"

namespace ruyijs::document_model {
Status Model::SelectNodes(NodeKey key, bool selected, std::vector<NodeKey>* out) const noexcept {
  return Protect([&] {
    const auto& doc = State().owner(key);
    const auto nodes = selected ? domain::select_selected_options(doc, key.node)
                                : domain::select_options(doc, key.node);
    out->clear();
    out->reserve(nodes.size());
    for (auto id : nodes) out->push_back(Key(key.document, id));
  });
}
Status Model::OptionIndex(NodeKey key, int32_t* out) const noexcept {
  return Protect([&] {
    *out = 0;
    const auto& doc = State().owner(key);
    const auto select = domain::option_select_owner(doc, key.node);
    if (!select) return;
    const auto nodes = domain::select_options(doc, select);
    auto it = std::find(nodes.begin(), nodes.end(), key.node);
    if (it != nodes.end()) *out = int32_t(it - nodes.begin());
  });
}
Status Model::InitializeOption(NodeKey key, bool selected) noexcept {
  return Protect([&] { State().element(key).initialize_option_selected(selected); });
}
Status Model::OptionSelected(NodeKey key, bool* out) const noexcept {
  return Protect([&] {
    const auto& doc = State().owner(key);
    const auto owner = domain::option_select_owner(doc, key.node);
    if (!owner) { *out = State().element(key).option_selected(); return; }
    const auto selected = domain::select_selected_options(doc, owner);
    *out = std::find(selected.begin(), selected.end(), key.node) != selected.end();
  });
}
Status Model::SetOptionSelected(NodeKey key, bool value) noexcept {
  return Protect([&] {
    domain::select_set_option(State().owner(key), key.node, value);
    State().TouchAttribute(State().IsComposedConnected(key));
  });
}
Status Model::SelectIndex(NodeKey key, int32_t* out) const noexcept {
  return Protect([&] { *out = domain::select_selected_index(State().owner(key), key.node); });
}
Status Model::SetSelectIndex(NodeKey key, int32_t value) noexcept {
  return Protect([&] {
    domain::select_set_index(State().owner(key), key.node, value);
    State().TouchAttribute(State().IsComposedConnected(key));
  });
}
Status Model::SetSelectValue(NodeKey key, DomStringView value) noexcept {
  return Protect([&] {
    domain::select_set_value(State().owner(key), key.node, value);
    State().TouchAttribute(State().IsComposedConnected(key));
  });
}
Status Model::OptionText(NodeKey key, DomString* out) const noexcept {
  std::optional<DomString> text;
  Status status = TextContent(key, &text);
  if (status.code != ErrorCode::None) return status;
  return Protect([&] { *out = domain::option_text(text.value_or(u"")); });
}
Status Model::SelectSize(NodeKey key, uint32_t* out) const noexcept {
  return Protect([&] {
    *out = domain::select_size(State().element(key).get_attribute16(u"size").value_or(u""));
  });
}
Status Model::SetSelectSize(NodeKey key, uint32_t value) noexcept {
  DomString text;
  Status status = Protect([&] { text = domain::from_utf8(std::to_string(domain::select_size(value))); });
  return status.code == ErrorCode::None ? SetAttribute(key, u"size", text) : status;
}
Status Model::SetSelectAutocomplete(NodeKey key, DomStringView value) noexcept {
  return domain::select_autocomplete(value) ? SetAttribute(key, u"autocomplete", value) : Status{};
}
}
