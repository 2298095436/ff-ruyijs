#pragma once
#include "document_model/html_control.h"

namespace ruyijs::document_model {
bool SelectOptions(Wrapper&, JS::MutableHandleValue);
Collection* SelectList(Wrapper&);
bool ResizeOptions(CollectionRecord&, uint32_t);
bool SetOptionAt(CollectionRecord&, uint32_t, JS::HandleValue);
bool AddOption(JSContext*, CollectionRecord&, const JS::CallArgs&);
bool RemoveOption(CollectionRecord&, int32_t);
bool OptionsView(JSContext*, JS::HandleObject, JS::MutableHandleValue);
bool SelectWillValidate(Wrapper&, bool*);
bool InstallSelectAttributes(State&);
bool InstallSelectMethods(State&);
bool InstallOptionsCollection(State&);
}
