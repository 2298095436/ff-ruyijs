// Application adaptation only: DOM state, resources and the task queue keep ownership.
// A dynamically inserted external classic script is fetched in the background
// (one speculative request on the Context's asynchronous transport, the same
// table parser scripts use) and delivered by a task once its response arrived,
// so the inserting script and other fetches are not held for the network, as
// in Firefox. Force-async scripts use completion order; async=false classic
// scripts execute in insertion order within their original document. A
// frame's fetch runs on its own request context's source. With an enforced CSP
// the original synchronous preparation is kept unchanged.
#include "runtime/page_load.h"
#include "runtime/browsing_context.h"
#include "runtime/module_session.h"
#include "document_model/realm.h"
#include "browser_environment/environment.h"
#include "interaction/realm.h"
#include "execution_scheduling/realm.h"
#include "jsapi.h"
#include "jsfriendapi.h"
#include "js/CallArgs.h"
#include "js/CharacterEncoding.h"
#include "js/Object.h"
#include "js/Realm.h"
#include "domain/document_model/script_state.h"
#include "resource_network/page_http.h"
namespace ruyijs {
namespace {
enum Slot { Page, Script, Code, Filename, Document, Environment, Events, Generation, Loader, Url, Module, Ordered, Count };
// How long a delivery task waits before looking at its in-flight fetch again.
constexpr double kFetchPollMs = 2;
const JSClass kTask={"Script load task",JSCLASS_HAS_RESERVED_SLOTS(Count)};
}
bool PageLoad::ScriptPort(void* context,document_model::Realm& document,interaction::Realm& events,
    browser_environment::Environment& environment,JS::HandleObject page,JS::HandleObject script,bool external) {
  auto& loader=*static_cast<PageLoad*>(context);
  auto* target = loader.Find(document);
  if (!target) {
    JS_ReportErrorASCII(loader.cx_, "Script document owner is not registered"); return false;
  }
  Owners owners{loader.cx_,page,environment,document,events,loader.Network(*target),*target->platform};
  return loader.Dynamic(owners,script,external);
}
bool PageLoad::DocumentStreamPort(void* raw, document_model::Realm& document,
                                 document_model::DocumentStreamAction action) {
  auto& loader = *static_cast<PageLoad*>(raw);
  BrowsingContext* target = loader.Find(document);
  if (!target) return true;
  JSContext* cx = loader.cx_;
  JSAutoRealm realm(cx, target->page);
  Owners owners = loader.OwnersOf(*target, target->page);
  if (action == document_model::DocumentStreamAction::Open) {
    target->loadCompletion = nullptr;
    target->orderedDynamicScripts.clear();
    // Opening the initial same-origin blank frame from its creator gives the
    // written document the creator's URL, so relative scripts use that origin.
    JS::RootedValue href(cx);
    std::string url;
    if (!target->environment->URL(&href)) return false;
    if (href.isString()) {
      JS::RootedString text(cx, href.toString());
      if (!ToUTF8(cx, text, &url)) return false;
    }
    if (target->parent && (url.empty() || url == "about:blank")) {
      BrowsingContext* source = target->parent;
      for (;;) {
        if (!source->environment->URL(&href)) return false;
        JS::RootedString text(cx, href.toString());
        if (!ToUTF8(cx, text, &url)) return false;
        if (url != "about:blank" || !source->parent) break;
        source = source->parent;
      }
      url = url.substr(0, url.find('#'));
      if (!target->environment->SetFrameLocation(url)) return false;
    }
    if (target->moduleSession) {
      target->moduleSession->Retire();
      target->retiredModuleSessions.push_back(std::move(target->moduleSession));
    }
    target->moduleSession = std::make_unique<ModuleSession>(cx, owners.resources);
    loader.RunDocumentStart(owners);
    return true;
  }
  if (loader.streamDepth_ >= 32) {
    JS_ReportErrorASCII(cx, "Document stream script nesting limit exceeded");
    return false;
  }
  struct Guard { uint32_t& depth; ~Guard() { --depth; } } guard{loader.streamDepth_};
  ++loader.streamDepth_;
  const uint64_t generation = document.ScriptGeneration();
  for (size_t count = 0; count < 10000; ++count) {
    JS::RootedObject script(cx);
    bool complete = false;
    if (!document.WrittenScript(action == document_model::DocumentStreamAction::Close,
                                &script, &complete)) return false;
    if (!script) {
      if (complete) {
        JS::RootedObject node(cx, document.document()), completion(cx);
        if (!node || !document.SetReadyState(document_model::ReadyState::Interactive) ||
            !owners.events.Fire(node, "readystatechange", false, false) ||
            !owners.events.Fire(node, "DOMContentLoaded", true, false)) return false;
        return loader.QueueCompletion(owners, target->parent != nullptr, &completion);
      }
      return true;
    }
    JS::RootedValue href(cx), src(cx);
    JS::RootedString code(cx);
    std::string base, filename;
    bool defer = false, module = false;
    if (!owners.environment.URL(&href)) return false;
    JS::RootedString text(cx, href.toString());
    if (!ToUTF8(cx, text, &base) ||
        !loader.Source(owners, script, base, &code, &filename, &defer, nullptr, &module)) return false;
    if (code) {
      uint32_t executed = 0;
      if (module || defer) {
        if (!document.ScriptAttribute(script, u"src", &src) ||
            !loader.Dynamic(owners, script, !src.isNull())) return false;
      } else if (!loader.Execute(owners, script, code, filename, &executed, 1)) return false;
    }
    if (document.ScriptGeneration() != generation) return true;
  }
  JS_ReportErrorASCII(cx, "Document stream exceeded the script budget");
  return false;
}
bool PageLoad::Dynamic(Owners& owners,JS::HandleObject script,bool external) {
  auto* cx=owners.cx;
  JSAutoRealm realm(cx,owners.page);
  JS::RootedValue href(cx);
  if(!owners.environment.URL(&href)||!href.isString())return false;
  JS::RootedString baseValue(cx,href.toString()),code(cx);
  std::string base,filename,url;bool defer=false,failed=false,module=false;
  if(!ToUTF8(cx,baseValue,&base))return false;
  resource_network::Realm* frame=nullptr;
  if(BrowsingContext* context=Find(owners.document);context&&context->resources&&
     &context->resources->Resources()!=&resources_)frame=context->resources.get();
  const bool background=external&&DynamicPreloadUrl(owners,script,base,&url)&&
      (StartPreload(url,frame),PreloadPending(PreloadKey(owners.resources,url)));
  if(!background&&!Source(owners,script,base,&code,&filename,&defer,&failed,&module))return false;
  if(!external&&!module){uint32_t count=0;return !code||Execute(owners,script,code,filename,&count,1,{},"injectedScript");}
  JS::RootedObject data(cx,JS_NewObjectWithGivenProto(cx,&kTask,nullptr));
  JS::RootedString name(cx,JS_NewStringCopyN(cx,filename.data(),filename.size()));
  JS::RootedFunction fn(cx,js::NewFunctionWithReserved(cx,DeliverDynamic,0,0,"Script load task"));
  if(!data||!name||!fn)return false;
  JS::SetReservedSlot(data,Page,JS::ObjectValue(*owners.page));
  JS::SetReservedSlot(data,Script,JS::ObjectValue(*script));
  JS::SetReservedSlot(data,Code,code?JS::StringValue(code):JS::NullValue());
  JS::SetReservedSlot(data,Filename,JS::StringValue(name));
  JS::SetReservedSlot(data,Document,JS::PrivateValue(&owners.document));
  JS::SetReservedSlot(data,Environment,JS::PrivateValue(&owners.environment));
  JS::SetReservedSlot(data,Events,JS::PrivateValue(&owners.events));
  JS::SetReservedSlot(data,Generation,JS::DoubleValue(owners.document.ScriptGeneration()));
  JS::SetReservedSlot(data,Loader,JS::PrivateValue(this));
  JS::SetReservedSlot(data,Module,JS::BooleanValue(module));
  bool ordered=false;
  BrowsingContext* document=Find(owners.document);
  if(external&&document){
    bool async=true;
    JS::RootedValue type(cx);
    std::string kind;
    if(!owners.document.ScriptAsync(script,&async)||
       !owners.document.ScriptAttribute(script,u"type",&type))return false;
    if(type.isString()){
      JS::RootedString text(cx,type.toString());
      if(!ToUTF8(cx,text,&kind))return false;
    }
    ordered=!async&&ruyijs::domain::document_model::script_classic<char>(kind);
  }
  JS::SetReservedSlot(data,Ordered,JS::BooleanValue(ordered));
  // The task polls its preload by key; Source takes it by the same key.
  const std::string polled=PreloadKey(owners.resources,url);
  JS::RootedString pending(cx,JS_NewStringCopyN(cx,polled.data(),polled.size()));
  if(!pending)return false;
  JS::SetReservedSlot(data,Url,background?JS::StringValue(pending):JS::NullValue());
  JS::RootedObject callback(cx,JS_GetFunctionObject(fn));
  js::SetFunctionNativeReserved(callback,0,JS::ObjectValue(*data));
  if(ordered&&!document->orderedDynamicScripts.append(data))return false;
  if(scheduling_.PostTask(callback))return true;
  if(ordered)document->orderedDynamicScripts.popBack();
  return false;
}
bool PageLoad::DeliverDynamic(JSContext* cx,unsigned argc,JS::Value* vp) {
  auto args=JS::CallArgsFromVp(argc,vp);
  // rval() shares the callee slot: keep the callee (re-posted while the fetch
  // is in flight) before writing the result.
  JS::RootedObject self(cx,&args.callee());
  JS::RootedObject data(cx,&js::GetFunctionNativeReserved(self,0).toObject());
  args.rval().setUndefined();
  auto& loader=*static_cast<PageLoad*>(JS::GetReservedSlot(data,Loader).toPrivate());
  JS::RootedObject page(cx,&JS::GetReservedSlot(data,Page).toObject());
  JS::RootedObject script(cx,&JS::GetReservedSlot(data,Script).toObject());
  // The task may wait several turns for its fetch, so the stored document
  // pointer is only compared, never dereferenced: a document that is no
  // longer registered, or whose global retired, has no script left to run.
  auto* stored=static_cast<const document_model::Realm*>(JS::GetReservedSlot(data,Document).toPrivate());
  auto* target=loader.Find(*stored);
  if(!target||target->page.get()!=page.get()||loader.scheduling_.Retired(page))return true;
  auto& document=*target->document;
  if(document.ScriptGeneration()!=uint64_t(JS::GetReservedSlot(data,Generation).toNumber()))return true;
  const bool ordered=JS::GetReservedSlot(data,Ordered).toBoolean();
  auto& queue=target->orderedDynamicScripts;
  if(ordered){
    if(queue.empty())return true;
    if(queue[0]!=data)return loader.scheduling_.PostDelayedTask(self,kFetchPollMs);
  }
  auto& environment=*target->environment;
  auto& events=*target->interaction;
  JSAutoRealm realm(cx,page);
  Owners owners=loader.OwnersOf(*target,page);
  JS::RootedValue url(cx,JS::GetReservedSlot(data,Url));
  if(url.isString()){
    // The background fetch: wait (without blocking the loop) for its response,
    // then prepare the element through the one Source path, which takes it.
    std::string reference;
    JS::RootedString text(cx,url.toString());
    if(!ToUTF8(cx,text,&reference))return false;
    if(loader.PreloadPending(reference))return loader.scheduling_.PostDelayedTask(self,kFetchPollMs);
  }
  const auto finish=[&](bool ok){
    if(ordered&&!queue.empty()&&queue[0]==data)queue.erase(queue.begin());
    return ok;
  };
  if(url.isString()){
    JS::RootedValue href(cx);
    if(!environment.URL(&href)||!href.isString())return finish(false);
    JS::RootedString baseValue(cx,href.toString()),code(cx);
    std::string base,filename;bool defer=false,failed=false,module=false;
    if(!ToUTF8(cx,baseValue,&base)||!loader.Source(owners,script,base,&code,&filename,&defer,&failed,&module))return finish(false);
    if(!code)return finish(!failed||events.Fire(script,"error",false,false));
    uint32_t count=0;
    return finish((module ? loader.ExecuteModule(owners,script,code,filename,&count)
                   : loader.Execute(owners,script,code,filename,&count,2))&&events.Fire(script,"load",false,false));
  }
  JS::RootedValue value(cx,JS::GetReservedSlot(data,Code));
  if(!value.isString())return finish(events.Fire(script,"error",false,false));
  JS::RootedString code(cx,value.toString()),name(cx,JS::GetReservedSlot(data,Filename).toString());
  std::string filename;uint32_t count=0;
  const bool module=JS::GetReservedSlot(data,Module).toBoolean();
  return finish(ToUTF8(cx,name,&filename)&&(module ? loader.ExecuteModule(owners,script,code,filename,&count)
      : loader.Execute(owners,script,code,filename,&count,2))&&
      events.Fire(script,"load",false,false));
}
bool PageLoad::DynamicPreloadUrl(Owners& owners,JS::HandleObject script,const std::string& base,std::string* url){
  BrowsingContext* context=Find(owners.document);
  if(!transport_||!context||(context->security&&context->security->Enforcing()))return false;
  JSContext* cx=owners.cx;
  JS::RootedValue type(cx),skip(cx),src(cx);
  std::string text,reference;
  if(!owners.document.ScriptAttribute(script,u"type",&type)||!owners.document.ScriptAttribute(script,u"nomodule",&skip)||
     !owners.document.ScriptAttribute(script,u"src",&src))return false;
  if(type.isString()){JS::RootedString value(cx,type.toString());if(!ToUTF8(cx,value,&text))return false;}
  // The root bytes can use the same asynchronous transport for classic and
  // module scripts; the module owner still resolves and links the import graph.
  const bool module=text=="module";
  if((!module&&!ruyijs::domain::document_model::script_classic<char>(text))||
      (!module&&!skip.isNull())||!src.isString())return false;
  JS::RootedString value(cx,src.toString());
  if(!ToUTF8(cx,value,&reference)||reference.empty())return false;
  if(reference.rfind("//",0)==0)reference=base.substr(0,base.find("://")+1)+reference;
  return resource_network::ResolveURL(base,reference,url);
}
}
