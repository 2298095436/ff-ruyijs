// Window name matching over the existing document tree; no parallel index.
#include "document_model/model_internal.h"

namespace ruyijs::document_model {
// HTMLDocument exposes named elements, not every Window id. A named object
// may also contribute a distinct id, but never duplicates itself in a group.
Status Model::DocumentNamed(NodeKey root, const DomStringView* name, std::vector<NodeKey>* nodes,
                            std::vector<DomString>* names) const noexcept {
  return Protect([&] {
    nodes->clear();
    if (names) names->clear();
    const auto& owner = State().owner(root);
    for (auto id : owner.descendants(root.node)) {
      const auto* element = owner.get_element(id);
      if (!element || !element->tag_name().html()) continue;
      const auto tag = element->tag_name().local16();
      if (tag != u"form" && tag != u"img" && tag != u"embed" && tag != u"object") continue;
      const auto append = [&](const auto& value) {
        if (!value || value->empty() || (name && DomStringView(*value) != *name)) return;
        nodes->push_back(Key(root.document, id));
        if (names) names->emplace_back(*value);
      };
      const auto value = element->get_attribute16(u"name");
      append(value);
      if (tag == u"object") {
        const auto objectId = element->get_attribute16(u"id");
        if (objectId != value) append(objectId);
      }
    }
  });
}

Status Model::WindowNamed(NodeKey root, DomStringView name,
                          std::vector<NodeKey>* nodes) const noexcept {
  return Protect([&] {
    nodes->clear();
    if (name.empty()) return;
    const auto& owner = State().owner(root);
    for (auto id : owner.descendants(root.node)) {
      const auto* element = owner.get_element(id);
      if (!element || !element->tag_name().html()) continue;
      const auto tag = element->tag_name().local16();
      if (tag != u"embed" && tag != u"form" && tag != u"img" && tag != u"object") continue;
      const auto value = element->get_attribute16(u"name");
      if (value && DomStringView(*value) == name) nodes->push_back(Key(root.document, id));
    }
  });
}
}
