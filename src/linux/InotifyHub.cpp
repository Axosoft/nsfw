#include "../../includes/linux/InotifyHub.h"

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <system_error>

namespace {

// Holds off the cancellation of the thread while it lives, see InotifySubscription.
class CancellationGuard {
public:
  CancellationGuard() { pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &mPrevious); }
  ~CancellationGuard() { pthread_setcancelstate(mPrevious, nullptr); }
  CancellationGuard(const CancellationGuard &) = delete;
  CancellationGuard &operator=(const CancellationGuard &) = delete;

private:
  int mPrevious = PTHREAD_CANCEL_ENABLE;
};

int readMaxQueuedEvents() {
  // The default, where /proc can't tell.
  int maxQueuedEvents = 16384;
  FILE *file = fopen("/proc/sys/fs/inotify/max_queued_events", "r");
  if (file != NULL) {
    int value;
    if (fscanf(file, "%d", &value) == 1 && value > 0) {
      maxQueuedEvents = value;
    }
    fclose(file);
  }
  return maxQueuedEvents;
}

// An eventfd is readable from a write until the next read.
void signalEvent(int descriptor) {
  const uint64_t one = 1;
  ssize_t written;
  do {
    written = write(descriptor, &one, sizeof(one));
  } while (written == -1 && errno == EINTR);
}

void clearEvent(int descriptor) {
  uint64_t count;
  ssize_t taken;
  do {
    taken = read(descriptor, &count, sizeof(count));
  } while (taken == -1 && errno == EINTR);
}

#ifdef NSFW_TEST_SLOW_1
std::string testPath(const char *name) {
  return "/tmp/nsfw-test-" + std::string(name) + "-" + std::to_string(getpid());
}
#endif

}

InotifyHub::InotifyHub():
  // Non-blocking: a read tells when nothing is queued, see pump().
  mKernel(inotify_init1(IN_CLOEXEC | IN_NONBLOCK)),
  mWake(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
  mMaxQueuedEvents(readMaxQueuedEvents()),
  mReadBuffer(new char[READ_SIZE]) {}

std::shared_ptr<InotifyHub> InotifyHub::create() {
  std::shared_ptr<InotifyHub> hub(new InotifyHub());
  return hub->mKernel.isOpen() && hub->mWake.isOpen() ? hub : nullptr;
}

// With the lock held.
bool InotifyHub::startThread() {
  if (mThread.joinable()) {
    return true;
  }
  try {
    mThread = std::thread([this]() { work(); });
  } catch (const std::system_error &) {
    return false;
  }
  return true;
}

InotifyHub::~InotifyHub() {
  if (!mThread.joinable()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mMutex);
    mStopping = true;
  }
  signalEvent(mWake.get());
  mThread.join();
}

int InotifyHub::kernelDescriptor() {
  return isHeld() ? -1 : mKernel.get();
}

// Moves what the kernel queues to the subscriptions it is for as it comes, so each event loop only wakes for its own
// events. The subscriptions read the instance themselves when they need what is queued right now, see pump().
void InotifyHub::work() {
  std::unique_lock<std::mutex> lock(mMutex);
  while (!mStopping && !mFailed) {
    pollfd inputs[] = { { kernelDescriptor(), POLLIN, 0 }, { mWake.get(), POLLIN, 0 } };
    const int timeout = inputs[0].fd == -1 ? 50 : -1;
    lock.unlock();
    const int ready = poll(inputs, 2, timeout);
    const int error = errno;
    lock.lock();
    if (mStopping) {
      break;
    }
    if (ready == -1 && error != EINTR) {
      fail(error);
      break;
    }
    if (ready > 0 && inputs[1].revents) {
      clearEvent(mWake.get());
    }
    pump();
  }
}

// Reads the instance until nothing is queued and gives each event to the subscriptions it is for, with the lock held.
// Whatever the kernel queued before the call is in their queues once it returns, which is what lets a subscription
// tell how much it has queued, or that nothing is. Reading until it fails costs the same as asking FIONREAD first, and
// works where that isn't supported.
void InotifyHub::pump() {
  if (mFailed || isHeld()) {
    return;
  }
  try {
    for (;;) {
      ssize_t bytesRead;
      do {
        bytesRead = read(mKernel.get(), mReadBuffer.get(), READ_SIZE);
      } while (bytesRead == -1 && errno == EINTR);
      if (bytesRead == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return;
      }
      if (bytesRead <= 0) {
        fail(bytesRead == 0 ? 0 : errno);
        return;
      }
      for (ssize_t position = 0; position < bytesRead;) {
        inotify_event event;
        std::memcpy(&event, mReadBuffer.get() + position, sizeof(event));
        const char *name = mReadBuffer.get() + position + sizeof(event);
        position += sizeof(event) + event.len;
        mDeliveries.clear();
        mDispatch.route(event.wd, event.mask, mDeliveries);
        for (const InotifyDispatch::Delivery &delivery : mDeliveries) {
          // None for one that is going away, see ~InotifySubscription().
          InotifySubscription *subscription = mSubscriptions[delivery.subscriber];
          if (subscription != nullptr) {
            subscription->queue(delivery.descriptor, event, name);
          }
        }
      }
    }
  } catch (const std::exception &) {
    // Out of memory with events read and not queued: no subscription can tell which ones it lost.
    fail(ENOMEM);
  }
}

void InotifyHub::fail(int error) {
  mFailed = true;
  mFailure = error;
  for (InotifySubscription *subscription : mSubscriptions) {
    if (subscription != nullptr) {
      subscription->setReadable(true);
    }
  }
}

// Whether a spec holds the hub, see InotifySubscription::holdHub(): until its release file shows up.
bool InotifyHub::isHeld() {
#ifdef NSFW_TEST_SLOW_1
  if (mHeldUntil == std::chrono::steady_clock::time_point{}) return false;
  if (std::chrono::steady_clock::now() < mHeldUntil && access(testPath("release-inotify-hub").c_str(), F_OK) != 0) {
    return true;
  }
  mHeldUntil = {};
  return false;
#else
  return false;
#endif
}

InotifySubscription::InotifySubscription():
  mReady(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

std::unique_ptr<InotifySubscription> InotifySubscription::create(bool shared) {
  std::unique_ptr<InotifySubscription> subscription(new InotifySubscription());
  if (!subscription->mReady.isOpen()) return nullptr;

  // Worker threads load the same addon. The registry owns no instance, so stop() on the last subscription closes it.
  static std::mutex registryMutex;
  static std::weak_ptr<InotifyHub> sharedHub;
  std::unique_lock<std::mutex> registryLock(registryMutex, std::defer_lock);
  if (shared) {
    registryLock.lock();
    subscription->mHub = sharedHub.lock();
    if (subscription->mHub) {
      std::lock_guard<std::mutex> lock(subscription->mHub->mMutex);
      if (!subscription->mHub->mStopping && !subscription->mHub->mFailed) {
        return subscription->subscribe() ? std::move(subscription) : nullptr;
      }
    }
  }
  subscription->mHub = InotifyHub::create();
  if (!subscription->mHub || !subscription->subscribe()) return nullptr;
  if (shared) sharedHub = subscription->mHub;
  return subscription;
}

// With the hub's lock held or before publishing a new hub.
bool InotifySubscription::subscribe() {
  if (mHub->mDispatch.subscribers() != 0 && !mHub->startThread()) return false;
  const InotifyDispatch::Subscriber subscriber = mHub->mDispatch.subscribe();
  if (subscriber == InotifyDispatch::NO_SUBSCRIBER) {
    return false;
  }
  mSubscriber = subscriber;
  if (subscriber >= mHub->mSubscriptions.size()) {
    mHub->mSubscriptions.resize(subscriber + 1, nullptr);
  }
  mHub->mSubscriptions[subscriber] = this;
  return true;
}

void InotifyHub::removeKernelWatch(int descriptor) {
  // The kernel may already have removed it. Only a successful removal queues an acknowledgement of our own.
  if (inotify_rm_watch(mKernel.get(), descriptor) == 0) {
    mDispatch.removalQueued(descriptor);
  }
}

InotifySubscription::~InotifySubscription() {
  if (!mHub || mSubscriber == InotifyDispatch::NO_SUBSCRIBER) return;
  std::unique_lock<std::mutex> lock(mHub->mMutex);
  if (mSubscriber < mHub->mSubscriptions.size()) mHub->mSubscriptions[mSubscriber] = nullptr;
  if (mHub->mDispatch.subscribers() == 1) {
    // close() releases the whole tree in one operation. An overlapping start() acquires a fresh instance.
    mHub->mStopping = true;
    return;
  }
  try {
    std::vector<int> unwatched;
    // Leave room for filesystem changes as well as the IN_IGNORED from these removals. Pump between batches so
    // stopping a large watcher doesn't itself overflow the kernel queue for the watchers that stay.
    const size_t batch = std::clamp(mHub->mMaxQueuedEvents / 4, 1, 128);
    bool more;
    do {
      mHub->pump();
      if (mHub->mFailed) return;
      unwatched.clear();
      more = mHub->mDispatch.leave(mSubscriber, batch, unwatched);
      for (int descriptor : unwatched) mHub->removeKernelWatch(descriptor);
      if (more) {
        lock.unlock();
        lock.lock();
      }
    } while (more);
    mHub->mDispatch.unsubscribe(mSubscriber);
  } catch (const std::exception &) {
    mHub->fail(ENOMEM);
  }
}

int InotifySubscription::instanceDescriptor() {
  CancellationGuard uncancelled;
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  return mHub->mThread.joinable() ? -1 : mHub->kernelDescriptor();
}

int InotifySubscription::addWatch(const char *path, uint32_t mask) {
  int descriptor = -1;
  int error = 0;
  {
    CancellationGuard uncancelled;
    std::lock_guard<std::mutex> lock(mHub->mMutex);
    // Drain old registrations before the new member can receive anything from them.
    mHub->pump();
    if (mHub->mFailed) {
      errno = mHub->mFailure ? mHub->mFailure : EIO;
      return -1;
    }
    const int kernelDescriptor = inotify_add_watch(mHub->mKernel.get(), path, mask | InotifyHub::WATCH_FLAGS);
    if (kernelDescriptor == -1) {
      error = errno;
    } else {
      try {
        descriptor = mHub->mDispatch.add(mSubscriber, kernelDescriptor, mask);
        if (descriptor == -1) {
          if (!mHub->mDispatch.isWatched(kernelDescriptor)) mHub->removeKernelWatch(kernelDescriptor);
          error = ENOSPC;
        }
      } catch (const std::exception &) {
        mHub->fail(ENOMEM);
        error = ENOMEM;
      }
    }
  }
  if (descriptor == -1) {
    errno = error;
  }
  return descriptor;
}

int InotifySubscription::removeWatch(int descriptor) {
  bool removed;
  {
    CancellationGuard uncancelled;
    std::lock_guard<std::mutex> lock(mHub->mMutex);
    // First what the kernel queued for the watch so far, which goes ahead of its IN_IGNORED: the kernel's own, if it
    // removed the watch already, or the one queued here.
    mHub->pump();
    if (mHub->mFailed) { errno = EIO; return -1; }
    const InotifyDispatch::Removal removal = mHub->mDispatch.remove(mSubscriber, descriptor);
    removed = removal.kernelDescriptor != -1;
    if (removed) {
      inotify_event ignored = {};
      ignored.mask = IN_IGNORED;
      try {
        queue(descriptor, ignored, "");
        if (removal.last) mHub->removeKernelWatch(removal.kernelDescriptor);
      } catch (const std::exception &) {
        mHub->fail(ENOMEM);
      }
    }
  }
  if (!removed) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}

int InotifySubscription::queuedBytes() {
  CancellationGuard uncancelled;
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mHub->pump();
  return static_cast<int>(std::min<size_t>(queuedSize(), INT_MAX));
}

ssize_t InotifySubscription::read(char *buffer, size_t size) {
  ssize_t taken = 0;
  int error = 0;
  {
    CancellationGuard uncancelled;
    std::lock_guard<std::mutex> lock(mHub->mMutex);
    mHub->pump();
    if (isFailingReads()) {
      taken = -1;
      error = EBADF;
    } else if (mHub->mFailed) {
      taken = mHub->mFailure == 0 ? 0 : -1;
      error = mHub->mFailure;
    } else if (queuedSize() == 0) {
      taken = -1;
      error = EAGAIN;
    } else {
      taken = take(buffer, size);
      error = EINVAL;
    }
  }
  if (taken == -1) {
    errno = error;
  }
  return taken;
}

// Moves the whole events that fit in size bytes out of the queue: their size, -1 if the first one doesn't fit.
ssize_t InotifySubscription::take(char *buffer, size_t size) {
  size_t taken = 0;
  while (taken < queuedSize()) {
    inotify_event event;
    std::memcpy(&event, mQueue.data() + mHead + taken, sizeof(event));
    const size_t eventSize = sizeof(event) + event.len;
    if (eventSize > size - taken) {
      break;
    }
    if (event.mask & IN_Q_OVERFLOW) {
      mOverflowQueued = false;
    }
    taken += eventSize;
    --mQueuedEvents;
  }
  if (taken == 0) {
    return -1;
  }
  std::memcpy(buffer, mQueue.data() + mHead, taken);
  mHead += taken;
  if (queuedSize() == 0) {
    // A burst may have grown it far beyond what it holds between reads.
    if (mQueue.capacity() > RETAINED_QUEUE_SIZE) {
      std::vector<char>().swap(mQueue);
    } else {
      mQueue.clear();
    }
    mHead = 0;
    mLastEvent = NO_EVENT;
    setReadable(false);
  } else if (mHead >= queuedSize()) {
    // What was read is at least half of the storage: the rest moves to its start, so a queue that is never read
    // empty doesn't keep growing.
    mQueue.erase(mQueue.begin(), mQueue.begin() + mHead);
    if (mLastEvent != NO_EVENT) {
      mLastEvent -= mHead;
    }
    mHead = 0;
  }
  return static_cast<ssize_t>(taken);
}

bool InotifySubscription::waitReadable(int timeout) {
  CancellationGuard uncancelled;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  for (;;) {
    int kernelDescriptor;
    {
      std::lock_guard<std::mutex> lock(mHub->mMutex);
      mHub->pump();
      if (mReadable) {
        return true;
      }
      kernelDescriptor = mHub->kernelDescriptor();
    }
    const auto left = deadline - std::chrono::steady_clock::now();
    if (left.count() <= 0) {
      return false;
    }
    // The instance too, read here as soon as it has something: the wait is a short one, for the other half of a
    // move, and doesn't depend on when the hub's thread runs.
    pollfd inputs[] = { { mReady.get(), POLLIN, 0 }, { kernelDescriptor, POLLIN, 0 } };
    const int ready = poll(inputs, 2, static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(left).count()));
    if (ready == -1 && errno != EINTR) {
      return false;
    }
  }
}

// An event for this subscription, with the hub's lock held. Queued as the kernel queues it, see fsnotify_insert_event()
// and inotify_merge(): dropped once the queue holds as many events as the kernel's may, with one IN_Q_OVERFLOW to tell
// so, and dropped when it repeats the last one queued. The hub empties the kernel's queue as it fills, so without the
// latter a file written a thousand times between two reads would queue a thousand events instead of one.
void InotifySubscription::queue(int descriptor, const inotify_event &kernelEvent, const char *name) {
  if (kernelEvent.mask & IN_Q_OVERFLOW) {
    queueOverflow();
    return;
  }
  if (mQueuedEvents >= mHub->mMaxQueuedEvents) {
    queueOverflow();
    return;
  }
  inotify_event event = kernelEvent;
  event.wd = descriptor;
  if (mLastEvent != NO_EVENT) {
    inotify_event last;
    const char *lastStart = mQueue.data() + mLastEvent;
    std::memcpy(&last, lastStart, sizeof(last));
    if (last.wd == event.wd && last.mask == event.mask && last.cookie == event.cookie && last.len == event.len &&
      std::memcmp(lastStart + sizeof(last), name, event.len) == 0) {
      return;
    }
  }
  append(event, name);
  // Nothing repeats the end of a watch.
  mLastEvent = event.mask & IN_IGNORED ? NO_EVENT : mQueue.size() - sizeof(event) - event.len;
}

void InotifySubscription::queueOverflow() {
  if (mOverflowQueued) {
    return;
  }
  inotify_event overflow = {};
  overflow.wd = -1;
  overflow.mask = IN_Q_OVERFLOW;
  append(overflow, "");
  mOverflowQueued = true;
  mLastEvent = NO_EVENT;
}

void InotifySubscription::append(const inotify_event &event, const char *name) {
  const char *header = reinterpret_cast<const char *>(&event);
  mQueue.insert(mQueue.end(), header, header + sizeof(event));
  mQueue.insert(mQueue.end(), name, name + event.len);
  ++mQueuedEvents;
  setReadable(true);
}

void InotifySubscription::setReadable(bool readable) {
  if (readable == mReadable) {
    return;
  }
  mReadable = readable;
  if (readable) {
    signalEvent(mReady.get());
  } else {
    clearEvent(mReady.get());
  }
}

#ifdef NSFW_TEST_SLOW_1
void InotifySubscription::failReads() {
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mFailingReads = true;
  setReadable(true);
}

void InotifySubscription::holdHub() {
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mHub->mHeldUntil = std::chrono::steady_clock::now() + std::chrono::minutes(1);
  signalEvent(mHub->mWake.get());
  // Tells the spec that nothing is read from now on.
  int held = open(testPath("inotify-hub-held").c_str(), O_CREAT | O_WRONLY | O_NOFOLLOW, 0644);
  if (held != -1) {
    close(held);
  }
}
#endif
