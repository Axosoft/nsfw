#ifndef NSFW_WATCH_ERROR_H
#define NSFW_WATCH_ERROR_H

#include <optional>
#include <string>

enum class WatchErrorReason { ROOT_CHANGED, EVENTS_LOST, BACKEND_ERROR };

// Where an EVENTS_LOST error originated, when known. Absent for a synthetic overflow marker raised by an
// allocation failure or an uncertain registration boundary: the event loop can't tell those apart from a real
// kernel overflow once they reach it, so they stay unclassified rather than risk misreporting the source.
enum class LossSource { SHARED_INOTIFY_QUEUE, PRIVATE_INOTIFY_QUEUE, INOTIFY_SUBSCRIPTION_QUEUE, DELIVERY_QUEUE };

struct WatchError {
  std::string message;
  WatchErrorReason reason = WatchErrorReason::BACKEND_ERROR;
  std::optional<LossSource> lossSource = std::nullopt;
};

inline const WatchError EVENT_QUEUE_OVERFLOW = {
  "Event queue exceeded maxQueuedEvents, events were lost", WatchErrorReason::EVENTS_LOST, LossSource::DELIVERY_QUEUE
};

#endif
