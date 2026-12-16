#ifndef NSFW_INOTIFY_HUB_H
#define NSFW_INOTIFY_HUB_H

#include <sys/inotify.h>
#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../WatchError.h"
#include "EventFd.h"
#include "FileDescriptor.h"
#include "InotifyDispatch.h"

class InotifySubscription;

inline const WatchError INOTIFY_QUEUE_OVERFLOW = {
  "Inotify event queue overflowed, events were lost", WatchErrorReason::EVENTS_LOST
};

// An inotify instance for the subscriptions that watch through it: each directory has one kernel watch, whichever of
// them watch it, and each event read goes to the ones it is for, see InotifyDispatch.
//
// Its only subscription reads the instance from its own event loop, which the kernel then wakes as it does the loop of
// a watcher with an instance of its own. From the second one on, a thread of the hub's reads it instead, so each loop
// only wakes for its own events.
class InotifyHub {
public:
  // Null when the instance can't be had. shared: whether this instance is meant to be published for other
  // subscriptions to join, see InotifySubscription::create(); classifies a kernel overflow it sees, see
  // overflowSource().
  static std::shared_ptr<InotifyHub> create(bool shared);

  InotifyHub(const InotifyHub &) = delete;
  InotifyHub &operator=(const InotifyHub &) = delete;
  ~InotifyHub();

private:
  friend class InotifySubscription;

  explicit InotifyHub(bool shared);
  bool startThread();
  void work();
  // Where to attribute a kernel IN_Q_OVERFLOW this instance reads, see InotifySubscription::queue().
  LossSource overflowSource() const { return mShared ? LossSource::SHARED_INOTIFY_QUEUE : LossSource::PRIVATE_INOTIFY_QUEUE; }
  struct RegistrationBoundary {
    InotifyDispatch::Subscriber subscriber;
    int kernelDescriptor;
    uint32_t mask;
    std::optional<int> registered = std::nullopt;
    bool recheck = false;
    // This member's records since a prospective join first received one. Descriptor zero marks those
    // belonging only to the join. The finite kernel prefix bounds the temporary storage.
    std::vector<char> pending = {};
  };
  void saveRegistrationEvent(RegistrationBoundary &boundary, int descriptor, const inotify_event &event, const char *name);
  void finishRegistrationEvents(RegistrationBoundary &boundary, int descriptor);
  // A normal reader takes one batch. A membership change or exact byte-position query also takes the finite
  // prefix that was ready on entry, before changing which subscriptions own those events. False if a read failed
  // or the snapshot could not establish the end of that prefix.
  bool pump(bool snapshot = true, RegistrationBoundary *boundary = nullptr);
  ssize_t readBatch(RegistrationBoundary *boundary, size_t *eventsRead = nullptr);
  void fail(int error);
  int queueLimit() const;
  void removeKernelWatch(int descriptor);
  // The instance, for a thread to wait for events on; -1 for none, which poll() skips.
  int kernelDescriptor();

  // Not event bits: what every kernel watch is added with, whichever subscription adds it. With IN_MASK_ADD a watch
  // keeps the flags and the events it has, so a call never takes away what another subscription's asked for.
  static constexpr uint32_t WATCH_FLAGS = IN_MASK_ADD | IN_ONLYDIR;
  static constexpr size_t READ_SIZE = 16 * 1024;

  // Whether this instance is published for other subscriptions to join, as opposed to one kept private: by
  // NSFW_LINUX_SHARED_INOTIFY=0, or always for a libinotify backend, see PRIVATE_LIBINOTIFY.
  const bool mShared;
  FileDescriptor mKernel;
  // Has the thread look again at what it waits for, and stop.
  EventFd mWake;
  // Linux sets the capacity at instance creation. Native FreeBSD also applies subsequent sysctl changes.
  const int mInitialQueueLimit;
  int mQueueLimit;
  bool mMergeEvents;
  // Started with the second subscription.
  std::thread mThread;

  // Guards the rest, and the queue of every subscription. Taken after the event handling lock of a watcher, see
  // InotifyEventLoop::lockEventHandling(), and never held while taking another lock.
  std::mutex mMutex;
  std::condition_variable mClosed;
  InotifyDispatch mDispatch;
  // By their number in the dispatch, null where there is none.
  std::vector<InotifySubscription *> mSubscriptions;
  std::vector<InotifyDispatch::Delivery> mDeliveries;
  std::unique_ptr<char[]> mReadBuffer;
  size_t mPartialBytes = 0;
  bool mStopping = false;
  // Reading the instance failed, with this error, 0 for an end of file: every subscription's read() fails with it.
  bool mFailed = false;
  int mFailure = 0;
#ifdef NSFW_TEST_SLOW_1
  std::chrono::steady_clock::time_point mHeldUntil{};
  std::string mReleaseFile;
#endif
  bool isHeld();
};

// What a watcher has of an inotify hub: its watches, and a queue of the events for them, with the calls and the
// guarantees of an inotify instance of its own, which InotifyTree relies on. A watch descriptor is the subscription's,
// removing a watch queues its IN_IGNORED before the call returns, behind what the watch queued until then, and the
// queue merges an event that repeats the one before it and overflows like the kernel's.
//
// Every call is safe from any thread, and none is a cancellation point, see ~InotifyEventLoop(): a thread cancelled
// with the hub's lock held would leave it locked for every watcher.
class InotifySubscription {
public:
  // Null when it can't be had: no inotify instance, or no descriptor left.
  static std::unique_ptr<InotifySubscription> create(bool shared);

  InotifySubscription(const InotifySubscription &) = delete;
  InotifySubscription &operator=(const InotifySubscription &) = delete;
  ~InotifySubscription();

  // Like inotify_add_watch() with IN_MASK_ADD. A failed stream also supplies the subscription's terminal cause.
  int addWatch(const char *path, uint32_t mask, WatchError &streamError);
  // Like inotify_rm_watch(): 0, or -1 with errno set to EINVAL for a watch that is gone.
  int removeWatch(int descriptor);
  // What the queue holds, in bytes, once it has everything the kernel queued so far. A private libinotify
  // socket can be readable without exposing its byte count.
  static constexpr size_t UNKNOWN_QUEUE_SIZE = SIZE_MAX;
  bool queuedBytes(size_t &bytes, WatchError &error);
  static std::string readError(int error);
  // The terminal events-lost error, once an overflow has been recorded: its lossSource, if any, reflects where
  // that overflow was first recorded, see loseEvents().
  WatchError overflowError();
  // Like read() on a non-blocking inotify descriptor: whole events, or -1 with errno set, EAGAIN when none is queued.
  ssize_t read(char *buffer, size_t size);
  // Readable while read() has something to return, an error included.
  int readyDescriptor() const { return mReady.get(); }
  // What the event loop waits on besides readyDescriptor(), asked before each wait: the instance, while this is its
  // first and only subscription. Once the hub has a reader thread, poll() skips this descriptor.
  int instanceDescriptor();
  // Waits for read() to have something to return, for at most timeout milliseconds: whether it has.
  bool waitReadable(int timeout);
  int maxQueuedEvents() const { return mHub->queueLimit(); }

#ifdef NSFW_TEST_SLOW_1
  // Has the next reads fail with EBADF.
  void failReads();
  void failNextQueueAllocation();
  // Stops the reader until the fixture creates its release file or one minute passes.
  void holdHub(const std::string &directory);
  void failHubRead(int error);
#endif

private:
  friend class InotifyHub;

  InotifySubscription();
  bool subscribe();
  ssize_t take(char *buffer, size_t size);
  void queue(int descriptor, const inotify_event &event, const char *name);
  // source: where this loss comes from, absent for a synthetic marker raised by an allocation failure or an
  // uncertain registration boundary, see WatchError.h. A later call, once mOverflowQueued is set, never
  // overwrites the first cause.
  void loseEvents(std::optional<LossSource> source = std::nullopt);
  bool append(const inotify_event &event, const char *name);
  size_t bufferedSize() const { return mQueue.size() - mHead; }
  size_t queuedSize() const { return bufferedSize() + (mPendingOverflow ? sizeof(inotify_event) : 0); }
  void setReadable(bool readable);

  static constexpr size_t NO_EVENT = SIZE_MAX;
  // What the queue's storage keeps once it is read empty.
  static constexpr size_t RETAINED_QUEUE_SIZE = 64 * 1024;

  EventFd mReady;
  std::shared_ptr<InotifyHub> mHub;
  InotifyDispatch::Subscriber mSubscriber = InotifyDispatch::NO_SUBSCRIBER;
  // With the hub's lock: the events not read yet, as the kernel lays them out, from mHead on.
  std::vector<char> mQueue;
  size_t mHead = 0;
  // Where the last event queued starts, NO_EVENT once it is read or when it can't be repeated.
  size_t mLastEvent = NO_EVENT;
  size_t mQueuedEvents = 0;
  bool mOverflowQueued = false;
  // Set alongside mOverflowQueued, see loseEvents(); nullopt once it is set from an unclassified cause.
  std::optional<LossSource> mLossSource = std::nullopt;
  // A terminal marker after the buffered records, even if growing mQueue failed.
  bool mPendingOverflow = false;
  bool mReadable = false;
#ifdef NSFW_TEST_SLOW_1
  bool mFailingReads = false;
  bool mFailNextQueueAllocation = false;
  bool isFailingReads() const { return mFailingReads; }
#else
  bool isFailingReads() const { return false; }
#endif
};

#endif
