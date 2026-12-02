#ifndef NSFW_WATCH_ERROR_H
#define NSFW_WATCH_ERROR_H

#include <string>

enum class WatchErrorReason { ROOT_CHANGED, EVENTS_LOST, BACKEND_ERROR };

struct WatchError {
  std::string message;
  WatchErrorReason reason = WatchErrorReason::BACKEND_ERROR;
};

inline const WatchError EVENT_QUEUE_OVERFLOW = {
  "Event queue exceeded maxQueuedEvents, events were lost", WatchErrorReason::EVENTS_LOST
};

#endif
