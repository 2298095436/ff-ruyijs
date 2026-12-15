#include "document_model/html_select.h"
#include "js/Conversions.h"
#include "runtime/native_constructor_trace.h"
#include "runtime/page_helpers.h"

namespace ruyijs::document_model {
bool SelectWillValidate(Wrapper& entry, bool* out) {
  std::optional<DomString> disabled;
  if (!entry.owner->Check(entry.owner->model.GetAttribute(entry.key, u"disabled", &disabled))) return false;
  *out = !disabled.has_value(); return true;
}
namespace {
bool Option(JSContext* cx, unsigned argc, JS::Value* vp) {
  auto args = JS::CallArgsFromVp(argc, vp);
  NativeConstructorTrace trace(cx, args);
  if (!args.isConstructing())
    return TypeError(cx, "Failed to construct 'Option': Constructor Option requires 'new'");
  State& state = *FunctionState(args);
  DomString text, value;
  const bool hasValue = !args.get(1).isUndefined();
  if ((!args.get(0).isUndefined() && !String(cx, args[0], &text)) ||
      (hasValue && !String(cx, args[1], &value))) return false;
  const bool defaultSelected = JS::ToBoolean(args.get(2));
  const bool selected = JS::ToBoolean(args.get(3));
  Draft draft;
  if (!state.Check(state.model.Create(state.main, {NodeKind::Element, u"option", {}}, &draft)) ||
      !state.Commit(draft, args.rval())) return false;
  const auto key = draft.root;
  // The third argument controls the attribute; the fourth controls current selection.
  if ((!text.empty() && !state.Check(state.model.SetTextContent(key, text))) ||
      (hasValue && !state.Check(state.model.SetAttribute(key, u"value", value))) ||
      (defaultSelected && !state.Check(state.model.SetAttribute(key, u"selected", u""))) ||
      !state.Check(state.model.SetOptionSelected(key, selected))) return false;
  return trace.Finish(true);
}
}
bool InstallSelectElements(State& state) {
  if (!InstallSelectAttributes(state) || !InstallSelectMethods(state) ||
      !InstallOptionsCollection(state) || !InstallControlValidity(state)) return false;
  JS::RootedObject factory(state.cx, state.Function(Option, "Option", 0, 0, JSFUN_CONSTRUCTOR));
  JS::RootedObject prototype(state.cx, state.Find("HTMLOptionElement")->prototype);
  return factory && JS_DefineProperty(state.cx, factory, "prototype", prototype,
      JSPROP_READONLY | JSPROP_PERMANENT) &&
      JS_DefineProperty(state.cx, state.page, "Option", factory, 0) &&
      state.helpers.Constructor("Option", factory);
}
}
