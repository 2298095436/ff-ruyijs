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
  deferredBytes_ -= frame->size();
  *received = true;
  return PipeResult::Ready;
}
bool Child::Exchange(std::string_view request, std::string* reply) {
  if (request.size() >= Pipe::kMaxFrame)
    return WebKit::Fail(cx_, "Worker service request exceeds the frame limit");
  std::string outgoing(1, kServiceRequest);
  outgoing.append(request);
#ifdef RUYIJS_KEYPATH
  if (outgoing.size() <= Pipe::kMaxFrame - 8) {
    if (auto link = keypath::Current()) {
      outgoing.front() = kTracedService;
      for (auto word : {link.trace, link.span})
        for (unsigned i = 0; i < 4; ++i) outgoing.push_back(char(word >> (8 * i)));
    }
  }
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
           frame[0] == kSharedMessage || frame[0] == kSharedClose || (service() && frame[0] >= '\x10'));
      if (!deferrable || deferred_.size() >= Pipe::kMaxQueuedFrames ||
          frame.size() > Pipe::kMaxFrame - deferredBytes_) break;
      deferredBytes_ += frame.size();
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
