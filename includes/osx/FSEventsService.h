#ifndef NSFW_FS_EVENTS_SERVICE_H
#define NSFW_FS_EVENTS_SERVICE_H

#include "FSEventsBarrier.h"
#include "RunLoop.h"
#include "../Queue.h"
#include "../WatchError.h"

#include <CoreServices/CoreServices.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <list>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include <atomic>
#include <condition_variable>

void FSEventsServiceCallback(
  ConstFSEventStreamRef streamRef,
  void *clientCallBackInfo,
  size_t numEvents,
  void *eventPaths,
  const FSEventStreamEventFlags eventFlags[],
  const FSEventStreamEventId eventIds[]
);

class RunLoop;

// What the filter judges an entry as once it is gone, and what is reported, see EventQueue::enqueue(). Outside the
// class: its member initializers have to be known where the class's default arguments use them.
struct FSEventsKinds {
  PathFilter::Kind filter = PathFilter::Kind::UNKNOWN;
  PathFilter::Kind reported = PathFilter::Kind::UNKNOWN;
  PathFilter::Kind entry = reported;
};

class FSEventsService {
public:
  // filter: what a directory that moves in holds and the filter ignores isn't scanned.
  FSEventsService(std::shared_ptr<EventQueue> queue, std::string path, const std::vector<std::string> &excludedPaths,
    std::shared_ptr<PathFilter> filter, bool recursive);

  friend void FSEventsServiceCallback(
    ConstFSEventStreamRef streamRef,
    void *clientCallBackInfo,
    size_t numEvents,
    void *eventPaths,
    const FSEventStreamEventFlags eventFlags[],
    const FSEventStreamEventId eventIds[]
  );
  WatchError getError();
  bool hasErrored();
  bool isWatching();
  // The run loop thread ended: on its own it can't report anything anymore, which hasErrored() tells.
  void runLoopExited();
  // Whether path is the marker flush() waits for, which is then taken as seen once the batch is handled.
  bool isBarrierMarker(const std::string &path);
  void barrierPassed();
  void updateExcludedPaths(const std::vector<std::string> &excludedPaths);
  // Handles the changes made before the call before returning, see the definition.
  void flush();

  ~FSEventsService();
private:
  // One FSEvents event. inode: the file system object it is about, 0 when FSEvents didn't tell.
  struct Event {
    std::string path;
    FSEventStreamEventFlags flags;
    FSEventStreamEventId id;
    uint64_t inode;
    bool excluded = false;
  };

  using Kinds = FSEventsKinds;

  // Why FSEvents lost events this watcher would have reported, see lostEventsOf().
  enum class LostEvents { NONE, DROPPED, COALESCED };

  // What the path of an event with the renamed flag holds now, and the other side of its rename once paired.
  struct RenameSide {
    bool renamed = false;
    bool exists = false;
    // It holds the entry the event is about: FSEvents didn't tell which, or it is the same.
    bool present = false;
    uint64_t inode = 0;
    Kinds kinds;
    bool isDirectory = false;
    // The volume of the entry, or of the nearest directory still there above the place it left.
    dev_t device = 0;
    bool hardLinked = false;
    long partner = -1;
    bool from = false;
    // A path the entry only passed through, in a chain of renames within the batch.
    bool transient = false;
    // The entry left the path and came back within the batch.
    bool returned = false;
    // Another event in the batch at the same path, about the same entry if renamed, speaks for this one.
    bool repeated = false;
    bool creationObserved = false;
    // What the path holds now is not the entry, and another side in the batch reports it.
    bool replaced = false;
  };

  static Kinds kindsFromMode(mode_t mode);
  static Kinds kindsOf(FSEventStreamEventFlags flags);
  static PathFilter::Kind reportedKindAt(FSEventStreamEventFlags flags, const std::string &path);
  static bool readEventData(const void *data, std::string &path, uint64_t &inode);
  LostEvents lostEventsOf(const Event &event);
  bool reportsBelow(std::string directory);
#ifdef NSFW_TEST_SLOW_1
  void runTestHook(Event &event);
#endif
  void handle(std::vector<Event> events);
  void pairRenames(const std::vector<Event> &events, std::vector<RenameSide> &sides);
  static void pairSides(std::vector<RenameSide> &sides, size_t from, size_t to);
  void pairCaseRenames(const std::vector<Event> &events, const std::vector<size_t> &present, size_t source,
    std::vector<RenameSide> &sides);
  std::string storedName(const std::string &path);
  void arrive(const Event &event, const RenameSide &side);
  void depart(const Event &event, const RenameSide &side);
  void appear(const std::string &path, const RenameSide &side);
  void createContents(const std::string &directory, uint64_t inode, dev_t device);
  bool locate(uint64_t inode, std::string &path, PathFilter::Kind &entryKind);
  void passThrough(const Event &event, const RenameSide &side);
  bool isSinceStart(const struct timespec &time) const;
  bool readAddedTime(const std::string &path, uint64_t inode, struct timespec &added) const;
  bool appearedWhileWatching(const Event &event, const struct stat &file) const;
  void classify(const Event &event, Kinds kinds);
  void noteExcluded(const Event &event);
  void noteExcludedRules(const std::string &path);
  void create(const std::string &path, uint64_t inode, Kinds kinds = {});
  void dispatch(EventType action, std::string path, Kinds kinds = {});
  void modify(std::string path, PathFilter::Kind kind);
  // inode: of the entry gone, 0 if unknown.
  void remove(std::string path, Kinds kinds = {}, uint64_t inode = 0);
  void noteGone(const std::string &path, uint64_t inode);
  void rememberMissing(const std::string &path, uint64_t inode, bool pendingCreation);
  void reportPendingCreation(const std::string &path, uint64_t inode, Kinds kinds);
  void forgetGone(const std::string &path);
  bool wasReportedGone(const Event &event) const;
  void rename(const std::string &from, const std::string &to, uint64_t inode, Kinds kinds);
  bool lookUpReported(const std::string &path, uint64_t &inode);
  void noteReported(const std::string &path, uint64_t inode);
  void splitFilePath(std::string &directory, std::string &name, const std::string &path);
  bool isExcluded(const std::string &path);
  bool isOutsideChildren(const char *filePath) const;
  CFStringCompareFlags pathCompareFlags() const;
  std::vector<CFStringRef> createExcludedPaths(const std::vector<std::string> &excludedPaths) const;
  bool excludesRoot(const std::vector<CFStringRef> &excludedPaths) const;
  static void releaseExcludedPaths(const std::vector<CFStringRef> &excludedPaths);

  std::string mPath;
  // Watched by the stream too, see flush(); empty if it couldn't be made.
  std::string mBarrierDirectory;
  // The marker flush() waits for, empty when none, and whether the stream reported it.
  std::mutex mBarrierLock;
  std::condition_variable mBarrierPassed;
  std::string mBarrierMarker;
  bool mBarrierSeen = false;
  uint64_t mBarriers = 0;
  RunLoop *mRunLoop;
  std::shared_ptr<EventQueue> mQueue;
  std::shared_ptr<PathFilter> mFilter;
  // Read on the FSEvents run loop thread, replaced from a worker thread by updateExcludedPaths.
  std::mutex mExcludedPathsLock;
  std::vector<CFStringRef> mExcludedPaths;
  bool mRootExcluded;
  // Both set on the FSEvents run loop thread and read by the thread that reports errors.
  std::atomic<bool> mRootChanged;
  std::atomic<LostEvents> mLostEvents{LostEvents::NONE};
  std::atomic<bool> mStopping{false};
  bool mCaseSensitive;
  bool mRecursive;
  // When the stream started: an entry born before then was there before watching.
  struct timespec mStartTime;

  // The inode of the entry the watcher reported at each path where it reported one that it didn't report gone since,
  // with the directory it is in, or saw one appear while excluded. FSEvents repeats the flags of the earlier changes
  // of a path with each new one, so this tells a change from the creation or the removal reported before it. It grows
  // with the entries that appeared while watching and are still there, not with the watched tree. Ordered, so what a
  // directory holds is a range.
  std::map<std::string, uint64_t> mReported;
  // The inode of what the watcher reported gone at each of the latest paths it did, 0 if it didn't know: FSEvents
  // repeats the flags of that removal with the next events of the path, which then aren't news. Bounded, as
  // forgetting one only risks reporting that removal again; the oldest first.
  struct GoneEntry {
    uint64_t inode;
    bool pendingCreation;
    std::list<std::string>::iterator position;
  };
  std::unordered_map<std::string, GoneEntry> mGone;
  std::list<std::string> mGoneOrder;
  // The latest event id when the stream was created: an event up to it is about a change made before watching.
  FSEventStreamEventId mStartEventId;

  // The device and absolute path as returned by the same lookup used in locate().
  fsid_t mVolume;
  dev_t mDevice;
  std::string mVolumePath;
  bool mCanLocate;
};

#endif
