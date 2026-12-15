#pragma once
#include "domain/document_model/form_tree.h"
#include "domain/document_model/select_values.h"

namespace ruyijs::domain::document_model {
inline NodeId option_select_owner(const DocumentAggregate& doc, NodeId id) {
  for (auto parent = doc.require(id).parent_id(); parent; parent = doc.require(parent).parent_id()) {
    if (form_tag(doc, parent, u"select")) return parent;
    if (!form_tag(doc, parent, u"optgroup")) break;
  }
  return 0;
}
inline std::vector<NodeId> select_options(const DocumentAggregate& doc, NodeId id) {
  std::vector<NodeId> out;
  for (auto child : doc.descendants(id))
    if (form_tag(doc, child, u"option") && option_select_owner(doc, child) == id)
      out.push_back(child);
  return out;
}
inline bool select_option_disabled(const DocumentAggregate& doc, NodeId id) {
  const auto& option = *doc.get_element(id);
  if (option.get_attribute16(u"disabled")) return true;
  auto parent = option.parent_id();
  return form_tag(doc, parent, u"optgroup") && doc.get_element(parent)->get_attribute16(u"disabled");
}
inline DomString select_option_value(const DocumentAggregate& doc, NodeId id) {
  const auto& option = *doc.get_element(id);
  const auto value = option.get_attribute16(u"value");
  return value ? *value : option_text(doc.text_content16(id));
}
inline std::vector<NodeId> select_selected_options(const DocumentAggregate& doc, NodeId id) {
  const auto& select = *doc.get_element(id);
  const auto options = select_options(doc, id);
  const bool multiple = select.get_attribute16(u"multiple").has_value();
  std::vector<NodeId> selected;
  for (auto option : options) {
    if (!doc.get_element(option)->option_selected()) continue;
    if (!multiple) selected.clear();
    selected.push_back(option);
  }
  // A one-line single select defaults to its first enabled option. IDL reads,
  // FormData and native submission must agree on this effective selectedness.
  if (selected.empty() && !multiple && !select.select_explicitly_empty() &&
      select_size(select.get_attribute16(u"size").value_or(u"")) <= 1) {
    for (auto option : options) if (!select_option_disabled(doc, option)) {
      selected.push_back(option);
      break;
    }
  }
  return selected;
}
inline int32_t select_selected_index(const DocumentAggregate& doc, NodeId id) {
  const auto selected = select_selected_options(doc, id);
  if (selected.empty()) return -1;
  const auto options = select_options(doc, id);
  const auto found = std::find(options.begin(), options.end(), selected.front());
  return found == options.end() ? -1 : int32_t(found - options.begin());
}
// Store effective selectedness on the options, including an implicit first
// choice. A removed node retains that state and a newly inserted selected
// option takes precedence even if it is inserted before the current one.
inline void select_children_changed(DocumentAggregate& doc, NodeId parent,
                                    const std::vector<NodeId>& added) {
  const auto id = form_tag(doc, parent, u"select") ? parent :
      (form_tag(doc, parent, u"optgroup") ? option_select_owner(doc, parent) : 0);
  if (!id) return;
  auto& select = *doc.get_element(id);
  if (select.get_attribute16(u"multiple")) return;
  select.set_select_explicitly_empty(false);
  NodeId chosen = 0;
  for (auto node : added) {
    if (form_tag(doc, node, u"option") && doc.get_element(node)->option_selected()) {
      chosen = node;
    } else if (form_tag(doc, node, u"optgroup")) {
      for (auto option : doc.descendants(node)) {
        if (form_tag(doc, option, u"option") && option_select_owner(doc, option) == id &&
            doc.get_element(option)->option_selected()) chosen = option;
      }
    }
  }
  if (!chosen) {
    const auto selected = select_selected_options(doc, id);
    if (selected.empty()) return;
    chosen = selected.front();
  }
  for (auto option : select_options(doc, id)) {
    auto* element = doc.get_element(option);
    if (element->option_selected() != (option == chosen))
      element->adjust_option_selected(option == chosen);
  }
}
inline void select_set_index(DocumentAggregate& doc, NodeId id, int32_t index) {
  const auto options = select_options(doc, id);
  const bool present = index >= 0 && size_t(index) < options.size();
  for (size_t i = 0; i < options.size(); ++i) {
    auto* option = doc.get_element(options[i]);
    if (present && i == size_t(index)) option->set_option_selected(true);
    else option->adjust_option_selected(false);
  }
  doc.get_element(id)->set_select_explicitly_empty(!present);
}
inline void select_set_value(DocumentAggregate& doc, NodeId id, DomStringView value) {
  const auto options = select_options(doc, id);
  int32_t chosen = -1;
  for (size_t i = 0; i < options.size(); ++i)
    if (select_option_value(doc, options[i]) == value) { chosen = int32_t(i); break; }
  select_set_index(doc, id, chosen);
}
inline void select_set_option(DocumentAggregate& doc, NodeId id, bool value) {
  const auto owner = option_select_owner(doc, id);
  if (owner) {
    auto& select = *doc.get_element(owner);
    if (value && !select.get_attribute16(u"multiple"))
      for (auto option : select_options(doc, owner)) doc.get_element(option)->adjust_option_selected(false);
    select.set_select_explicitly_empty(false);
  }
  doc.get_element(id)->set_option_selected(value);
}
inline void select_reset(DocumentAggregate& doc, NodeId id) {
  doc.get_element(id)->set_select_explicitly_empty(false);
  for (auto option : select_options(doc, id)) doc.get_element(option)->reset_option_selected();
  select_children_changed(doc, id, {});
}
}
