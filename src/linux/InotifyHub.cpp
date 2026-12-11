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
#include <new>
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
  struct stat fixture;
  if (lstat("nsfw-test-inotify-limit", &fixture) == 0) limitFile = "nsfw-test-inotify-limit";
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

int pendingBytes(int descriptor) {
#ifdef NSFW_TEST_SLOW_1
  if (access("nsfw-test-deny-fionread", F_OK) == 0) {
    errno = EPERM;
    return -1;
  }
#endif
  int pending = -1;
  int result;
  do {
    result = ioctl(descriptor, FIONREAD, &pending);
  } while (result == -1 && errno == EINTR);
  if (result == 0 && pending >= 0) return pending;
  if (result != -1) errno = EOVERFLOW;
  return -1;
}

#ifdef NSFW_TEST_SLOW_1
// Pauses one registration on either side of the syscall while the hub lock keeps other readers out.
void pauseTestRegistration(const char *path, const char *fixture) {
  const char *name = std::strrchr(path, '/');
  if (!name || std::strcmp(name + 1, fixture) != 0) return;
  // Keep the handshake outside this watch so it can't supply the first event for a newly installed descriptor.
  const std::string prefix(path);
  FileDescriptor waiting(open((prefix + ".waiting").c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (!waiting.isOpen()) return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(1);
  const std::string release = prefix + ".release";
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
ssize_t InotifyHub::readBatch(RegistrationBoundary *boundary, size_t *eventsRead) {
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
  size_t events = 0;
  while (size - position >= sizeof(inotify_event)) {
    inotify_event event;
    std::memcpy(&event, buffer + position, sizeof(event));
    if (event.len > READ_SIZE - sizeof(event)) {
      fail(EIO);
      return 0;
    }
    const size_t length = sizeof(event) + event.len;
    if (length > size - position) break;
    const char *name = buffer + position + sizeof(event);
    if constexpr (PRIVATE_LIBINOTIFY) {
      // libinotify already applied its queue policy before writing to the socket.
      auto *subscription = mSubscriptions.front();
      if (!subscription->mOverflowQueued && subscription->append(event, name)) {
        subscription->mOverflowQueued = (event.mask & IN_Q_OVERFLOW) != 0;
      }
    } else {
      bool forJoin = false;
      if (boundary) {
        if (event.mask & IN_Q_OVERFLOW) {
          // This loss follows the pre-add drain. Every event for the new member could have been dropped,
          // even if its watch still exists and no record for its descriptor survives.
          finishRegistrationEvents(*boundary, -1);
          mSubscriptions[boundary->subscriber]->loseEvents();
        } else if (event.wd == boundary->kernelDescriptor && !mDispatch.removalPending(event.wd)) {
          if (event.mask & IN_IGNORED) {
            finishRegistrationEvents(*boundary, -1);
            boundary->recheck = true;
          } else if (!boundary->registered) {
            boundary->recheck = false;
            if (mDispatch.isWatched(event.wd)) {
              // The syscall can return an old descriptor after the kernel reused it. Keep this member's
              // events in order until the prefix tells whether the existing generation ended.
              forJoin = (event.mask & (boundary->mask & IN_ALL_EVENTS)) || (event.mask & IN_UNMOUNT);
            } else {
              // Only this add could have installed the watch that generated this record.
              boundary->registered = mDispatch.add(boundary->subscriber, event.wd, boundary->mask);
            }
          }
        }
      }
      mDeliveries.clear();
      mDispatch.route(event.wd, event.mask, mDeliveries);
      int existing = 0;
      for (const auto &delivery : mDeliveries) {
        auto *subscription = mSubscriptions[delivery.subscriber];
        if (boundary && delivery.subscriber == boundary->subscriber) existing = delivery.descriptor;
        else if (subscription) subscription->queue(delivery.descriptor, event, name);
      }
      if (existing || forJoin) {
        if (existing && boundary->pending.empty()) mSubscriptions[boundary->subscriber]->queue(existing, event, name);
        else saveRegistrationEvent(*boundary, existing, event, name);
      }
    }
    position += length;
    ++events;
  }
  mPartialBytes = size - position;
  if (mPartialBytes) std::memmove(buffer, buffer + position, mPartialBytes);
  if (eventsRead) *eventsRead = events;
  return received;
}

void InotifyHub::saveRegistrationEvent(RegistrationBoundary &boundary, int descriptor, const inotify_event &event,
  const char *name) {
  auto *subscription = mSubscriptions[boundary.subscriber];
  if (subscription->mOverflowQueued) return;
  const auto offset = boundary.pending.size();
  try {
    boundary.pending.resize(offset + sizeof(event) + event.len);
  } catch (const std::exception &) {
    finishRegistrationEvents(boundary, -1);
    subscription->loseEvents();
    return;
  }
  inotify_event stored = event;
  stored.wd = descriptor;
  std::memcpy(boundary.pending.data() + offset, &stored, sizeof(stored));
  std::memcpy(boundary.pending.data() + offset + sizeof(stored), name, stored.len);
}

void InotifyHub::finishRegistrationEvents(RegistrationBoundary &boundary, int descriptor) {
  auto *subscription = mSubscriptions[boundary.subscriber];
  size_t offset = 0;
  while (offset < boundary.pending.size()) {
    inotify_event event;
    std::memcpy(&event, boundary.pending.data() + offset, sizeof(event));
    const int destination = event.wd == 0 ? descriptor : event.wd;
    if (event.wd != 0 || descriptor != -1) {
      subscription->queue(destination, event, boundary.pending.data() + offset + sizeof(event));
    }
    offset += sizeof(event) + event.len;
  }
  boundary.pending.clear();
}

bool InotifyHub::pump(bool snapshot, RegistrationBoundary *boundary) {
  if (mFailed || isHeld()) return !mFailed;
  try {
    // The usual case is an empty instance. Ask its size only after the first successful read.
    if (readBatch(boundary) == 0 || !snapshot) return !mFailed;
    int pending = pendingBytes(mKernel.get());
    if (pending >= 0) {
      while (pending > 0) {
        const auto taken = readBatch(boundary);
        if (!taken) break;
        pending -= static_cast<int>(taken);
      }
      return !mFailed;
    }

    // A sandbox can deny FIONREAD on a readable instance. A finite queue (including its overflow marker)
    // drains to EAGAIN. Keep a producer from holding the lock indefinitely if it refills the queue as we read.
    const size_t budget = static_cast<size_t>(mQueueLimit) + 1;
    for (size_t taken = 0; taken < budget;) {
      size_t events = 0;
      if (!readBatch(boundary, &events)) return !mFailed;
      taken += events;
    }
    return readBatch(boundary) == 0 && !mFailed;
  } catch (const std::exception &) {
    fail(ENOMEM);
    return false;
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
      // A departing member needs no exact boundary for its own events. Still drain the prefix for its peers.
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
    std::lock_guard<std::mutex> lock(mHub->mMutex);
    if constexpr (PRIVATE_LIBINOTIFY) {
      if (!mHub->mFailed) return inotify_add_watch(mHub->mKernel.get(), path, mask);
    }
#ifdef NSFW_TEST_SLOW_1
    pauseTestRegistration(path, "nsfw-test-pause-before-add");
#endif
    bool exact = mHub->pump();
    if (!exact && !mHub->mFailed) loseEvents();
    int previous = -1;
    while (exact) {
#ifdef NSFW_TEST_SLOW_1
      pauseTestRegistration(path, "nsfw-test-pause-after-drain");
#endif
      const int kernelDescriptor = inotify_add_watch(mHub->mKernel.get(), path,
        mask | InotifyHub::WATCH_FLAGS);
      if (kernelDescriptor == -1) error = errno;
      if (previous != -1 && previous != kernelDescriptor && !mHub->mDispatch.isWatched(previous)) {
        mHub->removeKernelWatch(previous);
      }
      if (kernelDescriptor == -1 || mHub->mFailed) break;
#ifdef NSFW_TEST_SLOW_1
      pauseTestRegistration(path, "nsfw-test-pause-after-add");
      if (mHub->mDispatch.isWatched(kernelDescriptor)) pauseTestRegistration(path, "nsfw-test-pause-after-join");
#endif
      InotifyHub::RegistrationBoundary boundary{mSubscriber, kernelDescriptor, mask};
      if (previous != -1 || mHub->mDispatch.isWatched(kernelDescriptor) ||
          (mHub->mDispatch.subscribers() > 1 && !mHub->mDispatch.hasWatches(mSubscriber))) {
        // A stable join starts at the pre-syscall drain. Ignore the previous generation if the kernel
        // recycled its descriptor during the syscall. A fresh generation starts at its first record.
        exact = mHub->pump(true, &boundary);
        if (mHub->mFailed) {
          mHub->finishRegistrationEvents(boundary, -1);
          break;
        }
        if (exact && boundary.recheck && !boundary.registered && previous == -1) {
          // An IN_IGNORED can end the previous generation during the syscall. Confirm the watch at its
          // path without interrupting the events that a live replacement can still queue.
          previous = kernelDescriptor;
          continue;
        }
        // A second ambiguous end may belong to the registration we just confirmed.
        if (boundary.recheck && previous != -1) exact = false;
        if (!exact) {
          mHub->finishRegistrationEvents(boundary, -1);
          loseEvents();
          if (boundary.registered && *boundary.registered != -1) {
            mHub->mDispatch.remove(mSubscriber, *boundary.registered);
          }
          if (!mHub->mDispatch.isWatched(kernelDescriptor)) mHub->removeKernelWatch(kernelDescriptor);
          break;
        }
      }
      try {
        descriptor = boundary.registered ? *boundary.registered :
          mHub->mDispatch.add(mSubscriber, kernelDescriptor, mask);
        if (descriptor == -1) {
          if (!mHub->mDispatch.isWatched(kernelDescriptor)) mHub->removeKernelWatch(kernelDescriptor);
          error = ENOSPC;
        }
      } catch (const std::exception &) {
        mHub->fail(ENOMEM);
      }
      mHub->finishRegistrationEvents(boundary, descriptor);
      break;
    }
    if (descriptor == -1 && (mHub->mFailed || !exact)) {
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
    if (!mHub->pump()) {
      if (!mHub->mFailed) loseEvents();
      errno = EIO;
      return -1;
    }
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
  if constexpr (PRIVATE_LIBINOTIFY) {
    // Leave the backlog on the private socket. A scan can ask many times before the event loop reads again.
    bytes = queuedSize();
    if (!mHub->mFailed && !isFailingReads() && !mOverflowQueued) {
      bytes += mHub->mPartialBytes;
      const int pending = pendingBytes(mHub->mKernel.get());
      if (pending >= 0) {
        bytes += static_cast<size_t>(pending);
      } else {
        pollfd input = { mHub->mKernel.get(), POLLIN, 0 };
        int ready;
        do {
          ready = poll(&input, 1, 0);
        } while (ready == -1 && errno == EINTR);
        if (ready == -1) mHub->fail(errno);
        else if (input.revents & POLLNVAL) mHub->fail(EBADF);
        else if (input.revents & POLLIN) bytes = UNKNOWN_QUEUE_SIZE;
        else if (input.revents & POLLERR) mHub->fail(EIO);
        else if (input.revents & POLLHUP) mHub->fail(0);
      }
    }
  } else {
    if (!mOverflowQueued && !mHub->pump() && !mHub->mFailed) loseEvents();
    bytes = queuedSize();
  }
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
  if (!bufferedSize() && mPendingOverflow) {
    inotify_event marker = {};
    if (size < sizeof(marker)) return -1;
    marker.wd = -1;
    marker.mask = IN_Q_OVERFLOW;
    std::memcpy(buffer, &marker, sizeof(marker));
    mPendingOverflow = false;
    setReadable(mHub->mFailed || isFailingReads());
    return sizeof(marker);
  }
  size_t taken = 0;
  while (taken < bufferedSize()) {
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
  if (bufferedSize() == 0) {
    // A burst may have grown it far beyond what it holds between reads.
    if (mQueue.capacity() > RETAINED_QUEUE_SIZE) {
      std::vector<char>().swap(mQueue);
    } else {
      mQueue.clear();
    }
    mHead = 0;
    mLastEvent = NO_EVENT;
    setReadable(mPendingOverflow || mHub->mFailed || isFailingReads());
  } else if (mHead >= bufferedSize()) {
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
      if (!mReadable) mHub->pump(false);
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
    loseEvents();
    return;
  }
  if (mQueuedEvents >= static_cast<size_t>(mHub->mQueueLimit)) {
    loseEvents();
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
  if (!append(event, name)) return;
  // Nothing repeats the end of a watch.
  mLastEvent = event.mask & IN_IGNORED ? NO_EVENT : mQueue.size() - sizeof(event) - event.len;
}

void InotifySubscription::loseEvents() {
  if (mOverflowQueued) return;
  mOverflowQueued = true;
  mPendingOverflow = true;
  mLastEvent = NO_EVENT;
  setReadable(true);
}

bool InotifySubscription::append(const inotify_event &event, const char *name) {
  const size_t start = mQueue.size();
  try {
#ifdef NSFW_TEST_SLOW_1
    if (mFailNextQueueAllocation) {
      mFailNextQueueAllocation = false;
      throw std::bad_alloc();
    }
#endif
    mQueue.resize(start + sizeof(event) + event.len);
  } catch (const std::exception &) {
    // This subscriber missed its record. Deliver its error without allocating or interrupting its peers.
    loseEvents();
    return false;
  }
  std::memcpy(mQueue.data() + start, &event, sizeof(event));
  std::memcpy(mQueue.data() + start + sizeof(event), name, event.len);
  ++mQueuedEvents;
  setReadable(true);
  return true;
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

void InotifySubscription::failNextQueueAllocation() {
  std::lock_guard<std::mutex> lock(mHub->mMutex);
  mFailNextQueueAllocation = true;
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
