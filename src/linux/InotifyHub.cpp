#include "../../includes/linux/InotifyHub.h"

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#ifdef NSFW_FREEBSD_SYSTEM_INOTIFY
#include <sys/sysctl.h>
#endif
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

// libinotify can acknowledge a command while older events are still in its producer queue, out of sight of
// FIONREAD on the socket. Keep its stream private and use its own descriptors and removal acknowledgements.
#if defined(__FreeBSD__) && !defined(NSFW_FREEBSD_SYSTEM_INOTIFY)
constexpr bool PRIVATE_LIBINOTIFY = true;
#else
constexpr bool PRIVATE_LIBINOTIFY = false;
#endif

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
  // Keep a stalled member bounded even in a container that hides the kernel's setting.
  constexpr int fallback = 16384;
  int maxQueuedEvents = fallback;
#ifdef NSFW_FREEBSD_SYSTEM_INOTIFY
  size_t size = sizeof(maxQueuedEvents);
  if (sysctlbyname("vfs.inotify.max_queued_events", &maxQueuedEvents, &size, nullptr, 0) == 0 && maxQueuedEvents >= 0) {
    return maxQueuedEvents;
  }
  return fallback;
#else
  const char *limitFile = "/proc/sys/fs/inotify/max_queued_events";
#ifdef NSFW_TEST_SLOW_1
  if (access("nsfw-test-hide-inotify-limit", F_OK) == 0) limitFile = "";
#endif
  FILE *file = fopen(limitFile, "r");
  if (file != NULL) {
    int value;
    if (fscanf(file, "%d", &value) == 1 && value >= 0) {
      maxQueuedEvents = value;
    }
    fclose(file);
  }
  return maxQueuedEvents;
#endif
}

bool mergeEvents() {
#ifdef NSFW_FREEBSD_SYSTEM_INOTIFY
  int enabled = 1;
  size_t size = sizeof(enabled);
  return sysctlbyname("vfs.inotify.coalesce", &enabled, &size, nullptr, 0) != 0 || enabled != 0;
#else
  return true;
#endif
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
// Pauses the first add on this fixture between its kernel-prefix read and the syscall. A peer can overflow the
// instance before the new subscription has any watch.
void pauseTestRegistration(const char *path) {
  const char *name = std::strrchr(path, '/');
  if (!name || std::strcmp(name + 1, "nsfw-test-pause-before-add") != 0) return;
  const std::string directory(path);
  FileDescriptor waiting(open((directory + "/waiting").c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (!waiting.isOpen()) return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(1);
  const std::string release = directory + "/release";
  while (std::chrono::steady_clock::now() < deadline && access(release.c_str(), F_OK) < 0 && errno == ENOENT) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}
#endif

}

InotifyHub::InotifyHub():
  // Non-blocking: a read tells when nothing is queued, see pump().
  mKernel(inotify_init1(IN_CLOEXEC | IN_NONBLOCK)),
  mWake(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
  mInitialQueueLimit(readMaxQueuedEvents()),
  mQueueLimit(mInitialQueueLimit),
  mMergeEvents(mergeEvents()),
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
    pump(false);
  }
}

// A single nonblocking read under the hub lock. libinotify uses a stream socket, so a read may end inside a record.
ssize_t InotifyHub::readBatch(RegistrationBoundary *boundary) {
  char *buffer = mReadBuffer.get();
  ssize_t received;
  do {
    received = read(mKernel.get(), buffer + mPartialBytes, READ_SIZE - mPartialBytes);
  } while (received < 0 && errno == EINTR);
  if (received <= 0) {
    if (received == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) fail(received == 0 ? 0 : errno);
    return 0;
  }
#ifdef NSFW_FREEBSD_SYSTEM_INOTIFY
  // These FreeBSD tunables apply to live kernel instances too.
  mQueueLimit = queueLimit();
  mMergeEvents = mergeEvents();
#endif
  const size_t size = mPartialBytes + received;
  size_t position = 0;
  while (size - position >= sizeof(inotify_event)) {
    inotify_event event;
    std::memcpy(&event, buffer + position, sizeof(event));
    if (event.len > READ_SIZE - sizeof(event)) {
      fail(EIO);
      return 0;
    }
    const size_t length = sizeof(event) + event.len;
    if (length > size - position) break;
    if (boundary && ((event.mask & IN_Q_OVERFLOW) || (event.wd == boundary->descriptor && (event.mask & IN_IGNORED)))) {
      boundary->invalidated = true;
    }
    const char *name = buffer + position + sizeof(event);
    if constexpr (PRIVATE_LIBINOTIFY) {
      // libinotify already applied its queue policy before writing to the socket.
      auto *subscription = mSubscriptions.front();
      if (!subscription->mOverflowQueued) {
        subscription->append(event, name);
        subscription->mOverflowQueued = (event.mask & IN_Q_OVERFLOW) != 0;
      }
    } else {
      mDeliveries.clear();
      mDispatch.route(event.wd, event.mask, mDeliveries);
      for (const auto &delivery : mDeliveries) {
        auto *subscription = mSubscriptions[delivery.subscriber];
        if (subscription) subscription->queue(delivery.descriptor, event, name);
      }
    }
    position += length;
  }
  mPartialBytes = size - position;
  if (mPartialBytes) std::memmove(buffer, buffer + position, mPartialBytes);
  return received;
}

void InotifyHub::pump(bool snapshot, RegistrationBoundary *boundary) {
  if (mFailed || isHeld()) return;
  try {
    // The usual case is an empty instance. Ask its size only after the first successful read.
    if (readBatch(boundary) == 0 || !snapshot) return;
    int pending = 0;
    int result;
    do {
      result = ioctl(mKernel.get(), FIONREAD, &pending);
    } while (result == -1 && errno == EINTR);
    if (result == 0 && pending >= 0) {
      while (pending > 0) {
        const auto taken = readBatch(boundary);
        if (!taken) break;
        pending -= static_cast<int>(taken);
      }
    } else {
      // Both native inotify implementations and the libinotify socket implement FIONREAD.
      // A broken byte-count query cannot establish an ordered stream boundary.
      fail(result == -1 ? errno : EOVERFLOW);
    }
  } catch (const std::exception &) {
    fail(ENOMEM);
  }
}

void InotifyHub::fail(int error) {
  if (mFailed) return;
  mFailed = true;
  mFailure = error;
  // No further operation can use the instance. Outstanding polls have the wake fd or a subscriber's ready fd
  // in the same set. All reads and registration changes check mFailed under this lock.
  mKernel.reset();
  signalEvent(mWake.get());
  for (InotifySubscription *subscription : mSubscriptions) {
    if (subscription != nullptr) {
      subscription->setReadable(true);
    }
  }
}

int InotifyHub::queueLimit() const {
#ifdef NSFW_FREEBSD_SYSTEM_INOTIFY
  return readMaxQueuedEvents();
#else
  return mInitialQueueLimit;
#endif
}

// Whether a spec holds the hub, see InotifySubscription::holdHub(): until its release file shows up.
bool InotifyHub::isHeld() {
#ifdef NSFW_TEST_SLOW_1
  if (mHeldUntil == std::chrono::steady_clock::time_point{}) return false;
  if (std::chrono::steady_clock::now() < mHeldUntil && access(mReleaseFile.c_str(), F_OK) != 0) {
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
  if constexpr (PRIVATE_LIBINOTIFY) shared = false;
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
      std::unique_lock<std::mutex> lock(subscription->mHub->mMutex);
      if (!subscription->mHub->mStopping && !subscription->mHub->mFailed) {
        return subscription->subscribe() ? std::move(subscription) : nullptr;
      }
      if (subscription->mHub->mStopping) {
        subscription->mHub->mClosed.wait(lock, [&] { return !subscription->mHub->mKernel.isOpen(); });
      }
      lock.unlock();
      subscription->mHub.reset();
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
    try {
      mDispatch.removalQueued(descriptor);
    } catch (const std::exception &) {
      fail(ENOMEM);
    }
  }
}

InotifySubscription::~InotifySubscription() {
  if (!mHub || mSubscriber == InotifyDispatch::NO_SUBSCRIBER) return;
  std::unique_lock<std::mutex> lock(mHub->mMutex);
  if (mSubscriber < mHub->mSubscriptions.size()) mHub->mSubscriptions[mSubscriber] = nullptr;
  if (mHub->mFailed) return;
  if (std::none_of(mHub->mSubscriptions.begin(), mHub->mSubscriptions.end(),
        [](const auto *member) { return member != nullptr; })) {
    // close() releases the whole tree in one operation. An overlapping start() acquires a fresh instance.
    mHub->mStopping = true;
    signalEvent(mHub->mWake.get());
    lock.unlock();
    if (mHub->mThread.joinable()) mHub->mThread.join();
    lock.lock();
    mHub->mKernel.reset();
    mHub->mClosed.notify_all();
    return;
  }
  try {
    std::vector<int> unwatched;
    // Leave room for filesystem changes as well as the IN_IGNORED from these removals. Pump between batches so
    // stopping a large watcher doesn't itself overflow the kernel queue for the watchers that stay.
    bool more;
    do {
      if (mHub->mStopping) return;
      mHub->pump();
      if (mHub->mFailed) return;
      unwatched.clear();
      const size_t batch = std::clamp(maxQueuedEvents() / 4, 1, 128);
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

int InotifySubscription::addWatch(const char *path, uint32_t mask, WatchError &streamError) {
  int descriptor = -1;
  int error = 0;
  {
    CancellationGuard uncancelled;
    std::unique_lock<std::mutex> lock(mHub->mMutex);
    if constexpr (PRIVATE_LIBINOTIFY) {
      if (!mHub->mFailed) return inotify_add_watch(mHub->mKernel.get(), path, mask);
    }
    for (;;) {
      mHub->pump();
      if (mHub->mFailed) break;
#ifdef NSFW_TEST_SLOW_1
      pauseTestRegistration(path);
#endif
      const int kernelDescriptor = inotify_add_watch(mHub->mKernel.get(), path,
        mask | InotifyHub::WATCH_FLAGS);
      if (kernelDescriptor == -1) {
        error = errno;
        break;
      }
      if (mHub->mDispatch.isWatched(kernelDescriptor) ||
          (mHub->mDispatch.subscribers() > 1 && !mHub->mDispatch.hasWatches(mSubscriber))) {
        // Account for an old generation's IN_IGNORED or a global overflow before publishing a join. Even a
        // first watch on a disjoint directory can overlap a peer's overflow during the syscall.
        InotifyHub::RegistrationBoundary boundary{kernelDescriptor};
        mHub->pump(true, &boundary);
        if (mHub->mFailed) break;
        if (boundary.invalidated) {
          // Revalidate at the path. Loss could have hidden removal of the watch that add_watch returned.
          if (!mHub->mDispatch.isWatched(kernelDescriptor)) {
            mHub->removeKernelWatch(kernelDescriptor);
          }
          lock.unlock();
          lock.lock();
          continue;
        }
      }
      try {
        descriptor = mHub->mDispatch.add(mSubscriber, kernelDescriptor, mask);
        if (descriptor == -1) {
          if (!mHub->mDispatch.isWatched(kernelDescriptor)) mHub->removeKernelWatch(kernelDescriptor);
          error = ENOSPC;
        }
      } catch (const std::exception &) {
        mHub->fail(ENOMEM);
      }
      break;
    }
    if (descriptor == -1 && mHub->mFailed) {
      // Processing a directory creation ahead of an overflow can get here after a peer failed the instance.
      // Preserve the subscription's first terminal cause even if its event loop hasn't reached the marker yet.
      streamError = mOverflowQueued ? INOTIFY_QUEUE_OVERFLOW : WatchError{readError(mHub->mFailure)};
      error = EIO;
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
    if constexpr (PRIVATE_LIBINOTIFY) return inotify_rm_watch(mHub->mKernel.get(), descriptor);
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
#ifdef NSFW_FREEBSD_SYSTEM_INOTIFY
        mHub->mQueueLimit = mHub->queueLimit();
#endif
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

std::string InotifySubscription::readError(int error) {
  return error == 0 ? "Inotify read failed: unexpected end of file" :
    "Inotify read failed: " + std::generic_category().message(error);
}

bool InotifySubscription::queuedBytes(size_t &bytes, WatchError &error) {
  CancellationGuard uncancelled;
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mHub->pump();
  bytes = queuedSize();
  if (mHub->mFailed && mOverflowQueued && !isFailingReads()) {
    if (bytes != 0) return true;
    error = INOTIFY_QUEUE_OVERFLOW;
    return false;
  }
  if (isFailingReads() || mHub->mFailed) {
    error = {readError(isFailingReads() ? EBADF : mHub->mFailure)};
    return false;
  }
  return true;
}

ssize_t InotifySubscription::read(char *buffer, size_t size) {
  ssize_t taken = 0;
  int error = 0;
  {
    CancellationGuard uncancelled;
    std::lock_guard<std::mutex> lock(mHub->mMutex);
    if (!queuedSize()) mHub->pump(false);
    if (isFailingReads()) {
      taken = -1;
      error = EBADF;
    } else if (mHub->mFailed && !(mOverflowQueued && queuedSize())) {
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
    setReadable(mHub->mFailed || isFailingReads());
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
      mHub->pump(false);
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
  if (mOverflowQueued) return;  // This subscription's run ends at that record.
  if (kernelEvent.mask & IN_Q_OVERFLOW) {
    queueOverflow();
    return;
  }
  if (mQueuedEvents >= static_cast<size_t>(mHub->mQueueLimit)) {
    queueOverflow();
    return;
  }
  inotify_event event = kernelEvent;
  event.wd = descriptor;
  if (mHub->mMergeEvents && mLastEvent != NO_EVENT) {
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
  const size_t start = mQueue.size();
  mQueue.resize(start + sizeof(event) + event.len);
  std::memcpy(mQueue.data() + start, &event, sizeof(event));
  std::memcpy(mQueue.data() + start + sizeof(event), name, event.len);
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

void InotifySubscription::failHubRead(int error) {
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mHub->fail(error);
}

void InotifySubscription::holdHub(const std::string &directory) {
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mHub->mReleaseFile = directory + "/nsfw-test-release-inotify-hub";
  mHub->mHeldUntil = std::chrono::steady_clock::now() + std::chrono::minutes(1);
  signalEvent(mHub->mWake.get());
  // Tells the spec that nothing is read from now on.
  int held = open((directory + "/nsfw-test-inotify-hub-held").c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0600);
  if (held != -1) {
    close(held);
  }
}
#endif
