#include "web_workers/child.h"
#include "web_workers/service.h"
#include "web_workers/clone.h"
#include "runtime/pipe.h"
#include "jsapi.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <chrono>
#include <cstdint>
#include <unistd.h>
using ULONGLONG = uint64_t;
inline ULONGLONG GetTickCount64() {
  return ULONGLONG(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}
#endif

namespace ruyijs::web_workers {
PipeResult Child::NextFrame(std::string* frame, bool* received) {
  if (deferred_.empty()) return pipe_.Poll(frame, received);
  *frame = std::move(deferred_.front());
  deferred_.pop_front();
#ifdef RUYIJS_KEYPATH
  deferredBytes_ -= MessageBytes(*frame);
#else
  deferredBytes_ -= frame->size();
#endif
  *received = true;
  return PipeResult::Ready;
}
bool Child::Exchange(std::string_view request, std::string* reply) {
  if (request.size() >= Pipe::kMaxFrame)
    return WebKit::Fail(cx_, "Worker service request exceeds the frame limit");
  std::string outgoing(1, kServiceRequest);
  outgoing.append(request);
#ifdef RUYIJS_KEYPATH
  if (LinkFits(outgoing.size(), pipe_.queuedBytes()) && AppendLink(outgoing, keypath::Current()))
    outgoing.front() = kTracedService;
#endif
  if (!pipe_.Queue(std::move(outgoing)))
    return WebKit::Fail(cx_, "Worker service queue is full or closed");
  const ULONGLONG deadline = GetTickCount64() + 30000;
  while (GetTickCount64() < deadline) {
    std::string frame;
    bool received = false;
    const auto status = pipe_.Poll(&frame, &received);
    if (received) {
      if (!frame.empty() && frame[0] == kServiceReply) {
        reply->assign(frame.data() + 1, frame.size() - 1);
        return true;
      }
      // A synchronous native method must not dispatch a nested event: messages
      // and service worker frames wait for the serve loop.
      const bool deferrable = !frame.empty() &&
          (frame[0] == '\x01' || frame[0] == '\x07' || frame[0] == kSharedConnect ||
#ifdef RUYIJS_KEYPATH
           frame[0] == kTracedMessage || frame[0] == kTracedToken ||
#endif
           frame[0] == kSharedMessage || frame[0] == kSharedClose || (service() && frame[0] >= '\x10'));
#ifdef RUYIJS_KEYPATH
      const size_t bytes = MessageBytes(frame);
#else
      const size_t bytes = frame.size();
#endif
      if (!deferrable || deferred_.size() >= Pipe::kMaxQueuedFrames ||
          bytes > Pipe::kMaxFrame - deferredBytes_) break;
      deferredBytes_ += bytes;
      deferred_.push_back(std::move(frame));
    } else if (status == PipeResult::Closed || status == PipeResult::Failed) break;
#ifdef _WIN32
    else Sleep(2);
#else
    else usleep(2000);
#endif
  }
  closed_ = true;
  return WebKit::Fail(cx_, "Worker service channel closed, exceeded its queue, or timed out");
}
}
