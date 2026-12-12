#include "../../includes/linux/InotifyTree.h"
#include <cstdio>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/vfs.h>
#endif
#include <climits>
#include <cstddef>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <memory>

// Whether a failed lookup or read of a directory tells that it isn't there, or may not be read.
static bool isLastingError(int error) {
  return error == ENOENT || error == ENOTDIR || error == ELOOP || error == EACCES || error == EPERM;
}

namespace {
// What scandir() lists, or readDirectory() reads from a descriptor, released on any way out of the scope that holds
// it, an exception included.
struct DirectoryListing {
  dirent **entries = NULL;
  int countOrError = 0;
  // From a descriptor: each entry's d_type followed by its name and a NUL, and the names in their sorted order.
  std::vector<char> read;
  std::vector<const char *> names;
  // Whether it named a .gitignore, when the scan asked.
  bool namesIgnoreFile = false;

  DirectoryListing() = default;
  DirectoryListing(const DirectoryListing &) = delete;
  DirectoryListing &operator=(const DirectoryListing &) = delete;
  ~DirectoryListing() {
    if (entries == NULL) return;
    for (int i = 0; i < countOrError; ++i) {
      free(entries[i]);
    }
    free(entries);
  }

  const char *name(int i) const { return entries != NULL ? entries[i]->d_name : names[i]; }
  unsigned char type(int i) const {
    return entries != NULL ? entries[i]->d_type : static_cast<unsigned char>(names[i][-1]);
  }
};

// Whether path is still on device, and a listing on that filesystem names every entry a lookup finds, and inotify
// reports every change made through it. Not so for a network or FUSE filesystem, which may list from a cache and doesn't report
// another machine's changes, nor for an overlay, whose layers may be either, nor for zfs, which may match names by
// Unicode normalization. Both from one descriptor, so they are of the same directory.
bool listsWhatLookupsFind(const std::string &path, dev_t device) {
#ifdef __linux__
  const int descriptor = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor == -1) return false;
  struct stat file;
  struct statfs filesystem;
  const bool known = fstat(descriptor, &file) == 0 && file.st_dev == device && fstatfs(descriptor, &filesystem) == 0;
  close(descriptor);
  if (!known) return false;
  switch (static_cast<uint32_t>(filesystem.f_type)) {
    case 0xEF53u:     // ext2, ext3, ext4
    case 0x58465342u: // xfs
    case 0x9123683Eu: // btrfs
    case 0xF2F52010u: // f2fs
    case 0x01021994u: // tmpfs
    case 0x858458F6u: // ramfs
    case 0xCA451A4Eu: // bcachefs
      return true;
    default:
      return false;
  }
#else
  (void)path;
  (void)device;
  return false;
#endif
}

bool isChildName(const char *name) {
  return std::strcmp(name, ".") != 0 && std::strcmp(name, "..") != 0;
}

bool mayBeDirectoryType(unsigned char type) {
  return type == DT_DIR || type == DT_LNK || type == DT_UNKNOWN;
}

int isChildEntry(const dirent *entry) {
  return isChildName(entry->d_name);
}

int mayBeDirectory(const dirent *entry) {
  return mayBeDirectoryType(entry->d_type) && isChildName(entry->d_name);
}

#ifdef __linux__
// A record getdents64 reads, as the kernel lays it out: the name, NUL terminated, starts at d_name.
struct LinuxDirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[1];
};

// alphasort()'s order, which is strcoll()'s in the process's locale.
int compareNames(const void *a, const void *b) {
  return std::strcoll(*static_cast<const char *const *>(a), *static_cast<const char *const *>(b));
}

// Calls take(name, type) for each record in what getdents64 read that scandir() would list with that filter.
// namesIgnoreFile, if given: set if a record is a .gitignore.
template <typename Take> void forEachListed(const char *buffer, long length, bool listsFiles, bool *namesIgnoreFile,
  const Take &take) {
  for (long offset = 0; offset < length;) {
    const LinuxDirent64 *record = reinterpret_cast<const LinuxDirent64 *>(buffer + offset);
    const char *name = buffer + offset + offsetof(LinuxDirent64, d_name);
    offset += record->d_reclen;
#ifdef __GLIBC__
    // glibc's readdir() skips these, musl's doesn't.
    if (record->d_ino == 0) continue;
#endif
    if (namesIgnoreFile != nullptr && filterpaths::isIgnoreFileName(name)) *namesIgnoreFile = true;
    if ((listsFiles || mayBeDirectoryType(record->d_type)) && isChildName(name)) {
      take(name, record->d_type);
    }
  }
}

// What scandir(path, listsFiles ? isChildEntry : mayBeDirectory, alphasort) lists, read from the directory open at
// descriptor: the entries readdir() returns, in its order, sorted by the same qsort() on pointers, which places the
// ones strcoll() finds equal as scandir() does. Without opendir()'s allocations, and with one buffer for a whole
// creation. The count, or -1 with errno set. notesIgnoreFile: sets listing.namesIgnoreFile.
int readDirectory(int descriptor, char *buffer, size_t size, bool listsFiles, bool notesIgnoreFile,
  DirectoryListing &listing) {
  size_t count = 0;
  for (;;) {
    const long length = syscall(SYS_getdents64, descriptor, buffer, size);
    if (length < 0 && errno != ENOENT) {
      return -1;
    }
    // ENOENT: the directory was removed, which readdir() takes as its end too.
    if (length <= 0) {
      break;
    }
    // Kept while the scan creates the children: sized exactly for what the first batch keeps, which is the whole
    // listing of nearly any directory, then at least doubled, so a listing of many batches is copied a linear number
    // of times.
    size_t bytes = 0;
    bool *namesIgnoreFile = notesIgnoreFile ? &listing.namesIgnoreFile : nullptr;
    forEachListed(buffer, length, listsFiles, namesIgnoreFile, [&bytes, &count](const char *name, unsigned char) {
      bytes += std::strlen(name) + 2;
      ++count;
    });
    const size_t needed = listing.read.size() + bytes;
    if (needed > listing.read.capacity()) {
      listing.read.reserve(listing.read.empty() ? needed : std::max(needed, 2 * listing.read.capacity()));
    }
    forEachListed(buffer, length, listsFiles, nullptr, [&listing](const char *name, unsigned char type) {
      listing.read.push_back(static_cast<char>(type));
      listing.read.insert(listing.read.end(), name, name + std::strlen(name) + 1);
    });
  }
  // Once read whole, which no longer moves the names.
  listing.names.reserve(count);
  for (size_t at = 0; at < listing.read.size();) {
    const char *name = listing.read.data() + at + 1;
    listing.names.push_back(name);
    at += 2 + std::strlen(name);
  }
  if (listing.names.size() > 1) {
    std::qsort(listing.names.data(), listing.names.size(), sizeof(const char *), compareNames);
  }
  return static_cast<int>(listing.names.size());
}
#endif
}

static const WatchError ROOT_CHANGED_ERROR = {
  "Service shutdown: root path changed (renamed or deleted)", WatchErrorReason::ROOT_CHANGED
};

#ifdef __linux__
static constexpr bool PHYSICAL_DIRECTORY_EXCLUSIONS = true;
#else
static constexpr bool PHYSICAL_DIRECTORY_EXCLUSIONS = false;
#endif

/**
 * InotifyTree ---------------------------------------------------------------------------------------------------------
 */
// Whether path (or the symlink at it, when throughSymlink) leads to the directory with inodeNumber on device.
static bool leadsTo(const std::string &path, bool throughSymlink, dev_t device, ino_t inodeNumber) {
  struct stat file;
  int result = throughSymlink ? stat(path.c_str(), &file) : lstat(path.c_str(), &file);
  return result == 0 && S_ISDIR(file.st_mode) && file.st_dev == device && file.st_ino == inodeNumber;
}

// The target of the symlink at path, false if it can't be read whole.
static bool readLinkTarget(const std::string &path, std::string &target) {
  char buffer[PATH_MAX];
  ssize_t length = readlink(path.c_str(), buffer, sizeof(buffer));
  if (length <= 0 || length >= (ssize_t)sizeof(buffer)) {
    return false;
  }
  target.assign(buffer, length);
  return true;
}

// Takes value out of the set at key, and the key out of the index once its set is empty.
template <typename Index>
static void eraseFromIndex(Index &index, const typename Index::key_type &key,
  const typename Index::mapped_type::value_type &value) {
  auto values = index.find(key);
  if (values != index.end() && values->second.erase(value) > 0 && values->second.empty()) {
    index.erase(values);
  }
}

InotifyTree::InotifyTree(InotifySubscription &subscription, std::string path,
  const std::vector<std::string> &excludedPaths, std::shared_ptr<PathFilter> filter,
  std::function<void()> errorRecorded, LinkFound linkFound):
  mErrorRecorded(std::move(errorRecorded)),
  mSubscription(subscription),
  mRoot(NULL),
  mFilter(std::move(filter)),
  mLinkFound(std::move(linkFound)) {
  std::string directory;
  std::string watchName;
  if (path.length() == 1 && path[0] == '/') {
    directory = "/";
    watchName = "";
  } else {
    uint32_t location = path.find_last_of("/");
    directory = (location == 0) ? "" : path.substr(0, location);
    watchName = path.substr(location + 1);
  }

  mWatchedPath = path;
#ifdef NSFW_TEST_SLOW_1
  if (access((path + ".nsfw-test-one-marker").c_str(), F_OK) == 0) {
    mMarkerBatch = mMarkerCredit = 1;
  }
#endif

  struct stat file;
  if (stat(mWatchedPath.c_str(), &file) < 0) {
    return;
  }
  mWatchedDirectory = { file.st_dev, file.st_ino };
  mListsWhatLookupsFind = listsWhatLookupsFind(mWatchedPath, mWatchedDirectory.first);
  setExcludedPaths(excludedPaths);

  auto root = std::make_unique<InotifyNode>(this, nullptr, watchName, mWatchedDirectory, true);
  if (!root->start(InotifyNode::createFullPath(directory, watchName))) {
    return;
  }
  // Nothing moved during the initial scan has events coming: a directory seen twice is seen through a symlink or a
  // mount. Where the tree has it at the symlink, its own place is kept, for its node to take once the symlink no longer
  // has it, see takeOwnPlace().
  for (auto sighting = mSightings.begin(); sighting != mSightings.end();) {
    int watchDescriptor = (sighting++)->first;
    bool kept = knowsOwnPlace(watchDescriptor);
    if (!kept) {
      eraseSighting(watchDescriptor);
    }
  }
  mRoot = root.get();
  // With every node there: what an excluded path named or didn't while the scan ran, by a way that led elsewhere
  // once the directories on it were watched, see followWay().
  revalidateRejected(nullptr);
  // The scan asked the filter about every directory already.
  excludeNamed(root.get(), mExcludedNames, nullptr, false);
  revalidateLinks(true, nullptr);
  root.release();
}

// By identity, not only existence: a directory above the watched path that is renamed, with another one put in its
// place that holds the same path, has the path lead elsewhere without any event in the tree.
InotifyTree::WatchedPathStatus InotifyTree::watchedPathStatus() const {
  struct stat file;
  if (stat(mWatchedPath.c_str(), &file) != 0) {
    return errno == ENOENT || errno == ENOTDIR ? WatchedPathStatus::CHANGED : WatchedPathStatus::UNAVAILABLE;
  }
  return file.st_dev == mWatchedDirectory.first && file.st_ino == mWatchedDirectory.second
    ? WatchedPathStatus::SAME_DIRECTORY : WatchedPathStatus::CHANGED;
}

void InotifyTree::addDirectory(int wd, std::string name, EmitCreatedEvent emitCreatedEvent) {
  InotifyNode *node = mInotifyNodeByWatchDescriptor.find(wd);
  if (node == NULL) {
    return;
  }

  bool gone = node->createChild(node->getFullPath(), name, emitCreatedEvent);
  if (gone) {
    // Gone before its event was handled; a rename of this directory may have taken it, see rescanIncomplete().
    markScanIncomplete(node);
  }
}

WatchError InotifyTree::getError() {
  // A watched path that is gone, or leads to another directory, explains the failure better than what was recorded
  // first: restarting won't help, and an overflow may have dropped the root's own deletion events. Only when it's
  // really so, though: a stat() that fails for another reason (permissions, a network filesystem hiccup) mustn't hide
  // the recorded cause.
  if (watchedPathStatus() == WatchedPathStatus::CHANGED) {
    return ROOT_CHANGED_ERROR;
  }

  std::lock_guard<std::mutex> lock(mErrorMutex);
  return mError;
}

bool InotifyTree::getPath(std::string &out, int wd) {
  InotifyNode *node = mInotifyNodeByWatchDescriptor.find(wd);
  if (node == NULL) {
    return false;
  }

  out = node->getFullPath();
  return true;
}

// Where the tree has a node at path, its events are reported there. Only a directory it holds elsewhere is looked up
// on disk, which may be ahead of the events: a directory renamed over path would be taken for it. A directory still
// being scanned for the first time isn't found that way: its node is only reserved, see createChild().
bool InotifyTree::reportedPathOf(const std::string &path, std::string &reported) {
  InotifyNode *node = findNodeAtTreePath(path);
  if (node != NULL && node->getWatchDescriptor() != -1) {
    reported = path;
    return true;
  }
  node = findNodeByPath(path);
  if (node == NULL || node->getWatchDescriptor() == -1 ||
    findNodeByWatchDescriptor(node->getWatchDescriptor()) != node) {
    return false;
  }
  reported = node->getFullPath();
  return true;
}

bool InotifyTree::isRootExcluded() const {
  return mRootExcluded;
}

bool InotifyTree::excludesRoot(const std::vector<std::string> &excludedPaths) const {
  return std::find(excludedPaths.begin(), excludedPaths.end(), mWatchedPath) != excludedPaths.end();
}

bool InotifyTree::suppressesRootEvent(int wd, uint32_t mask, size_t offset) const {
  if ((!mRootExcluded && readPosition(offset) > mSuppressedRootThrough) ||
      (mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF))) {
    return false;
  }
  InotifyNode *root = mRoot.load();
  return root != nullptr && wd == root->getWatchDescriptor();
}

bool InotifyTree::hasErrored() {
  {
    std::lock_guard<std::mutex> lock(mErrorMutex);
    if (!mError.message.empty()) return true;
  }

  // stat() outside the lock, so a slow filesystem doesn't hold up the other threads' error checks.
  const auto status = watchedPathStatus();
  if (status == WatchedPathStatus::SAME_DIRECTORY) {
    return false;
  }

  setError(status == WatchedPathStatus::CHANGED ? ROOT_CHANGED_ERROR : WatchError{ROOT_CHANGED_ERROR.message});
  return true;
}

// By time, not by count: a scan whose directories each take long still checks the root before every one of them.
bool InotifyTree::hasErroredSince() {
  {
    std::lock_guard<std::mutex> lock(mErrorMutex);
    if (!mError.message.empty()) return true;
  }
  if (std::chrono::steady_clock::now() - mRootCheckedAt < ROOT_CHECK_INTERVAL) {
    return false;
  }
  const bool errored = hasErrored();
  mRootCheckedAt = std::chrono::steady_clock::now();
  return errored;
}

bool InotifyTree::isRootAlive() {
  return mRoot != NULL;
}

bool InotifyTree::nodeExists(int wd) {
  return mInotifyNodeByWatchDescriptor.find(wd) != NULL;
}

void InotifyTree::removeDirectory(int wd, EmitCreatedEvent emitCreatedEvent) {
  InotifyNode *node = mInotifyNodeByWatchDescriptor.find(wd);
  if (node != NULL) {
    InotifyNode *parent = node->getParent();
    if (parent == NULL) {
      // The error goes first, so the delivery thread never finds the root gone without it and reports a generic one.
      setError(ROOT_CHANGED_ERROR);
      delete mRoot.exchange(NULL);
    } else {
      // The directories it held at symlinks aren't deleted with it.
      DiscardSteps steps;
      keepSightedBelow(node, Departure::LEFT, steps);
      // A directory that is deleted wasn't the one a scan saw elsewhere: that one got its inode number.
      auto found = mSightings.find(wd);
      if (found != mSightings.end()) {
        steps.reborn.push_back(found->second);
      }
      parent->removeChild(node->getName());
      // The kernel removed its watch, or is removing it: there's none left to remove, and its IN_IGNORED may be read
      // already.
      mDroppedWatches.erase(wd);
      settleKept(steps, emitCreatedEvent);
    }
  }
}

// The directory `name` left the directory with watch descriptor wd for a place its watches can't follow: outside the
// watched path, or into an excluded directory. Its nodes would keep reporting its events under the old path, and keep
// its inode claimed, so a directory moved back in later would not be watched.
void InotifyTree::removeMovedDirectory(int wd, std::string name, EmitCreatedEvent emitCreatedEvent,
  uint64_t movePosition) {
  InotifyNode *moved = findMovedNode(wd, name);
  if (moved != NULL) {
    // The departure may predate the watch installed here by the other half of an exchange. Otherwise the inode
    // could have gone out and come back with events queued outside: reclaim it behind the usual quarantine.
    if (!moved->isThroughSymlink() && moved->leadsToItself()) {
      auto replacement = mReplacementQueuedThrough.find(moved);
      if (replacement != mReplacementQueuedThrough.end() && movePosition != 0 && movePosition <= replacement->second) {
        return;
      }
      mRetries.push_back({ wd, name, moved->getDevice(), moved->getInodeNumber(), false, false });
    }
    discard(moved, emitCreatedEvent);
  }
}

// The node of the directory that moved from `name` in the directory with wd: there, or at a symlink scanned before
// it, which led to it by that path and leads nowhere now.
InotifyTree::InotifyNode *InotifyTree::findMovedNode(int wd, const std::string &name) {
  InotifyNode *directory = findNodeByWatchDescriptor(wd);
  if (directory == NULL) {
    return NULL;
  }
  InotifyNode *child = directory->findDescendant(name);
  if (child != NULL) {
    return child;
  }
  InotifyNode *holder = findSightedAt(wd, name);
  return holder != NULL && holder->isAtStaleLink() ? holder : NULL;
}

// How many bytes of events are waiting to be read, with everything the kernel queued so far among them.
size_t InotifyTree::getQueuedBytes() {
  size_t bytes;
  WatchError error;
  if (!mSubscription.queuedBytes(bytes, error)) setError(error);
  return bytes;
}

// Removes the kernel watches of the directories dropped from the tree. Each removal queues an IN_IGNORED event, and
// removing thousands at once would overflow the inotify queue, whose limit counts events, so no more go than half the
// eventsRead the event loop just took from it and didn't spend on removeDroppedWatch() (a small batch more when nothing
// is queued), and only while at most a read waits: the queue still shrinks. Their own IN_IGNORED events wake the event
// loop up, which calls this again after each read. Busy excluded directories' watches go at their next event anyway,
// see removeDroppedWatch(), and the others only take room in fs.inotify.max_user_watches meanwhile, see
// freeDroppedWatch().
void InotifyTree::removeDroppedWatches(int eventsRead) {
  if (mDroppedWatches.empty() || mDeferred) return;
  const size_t queuedBytes = getQueuedBytes();
  if (queuedBytes <= READ_SIZE) {
    int budget = std::min(eventsRead / 2 + (queuedBytes == 0 ? DROPPED_WATCHES_PER_BATCH : 0),
      roomInQueue(queuedBytes, mSubscription.maxQueuedEvents()));
    budget = std::min(budget, mMarkerCredit);
    for (int removed = 0; removed < budget && !mDroppedWatches.empty();) {
      if (removeWatch(mDroppedWatches.begin()->first, 0)) {
        ++removed;
        --mMarkerCredit;
      }
    }
  }
}

// After a read, with no move pending: watches the directories that couldn't be watched for lack of room, see
// InotifyNode::inotifyInit(), and the ones a scan saw elsewhere whose node went when its watch made a marker, once it's
// read, see releaseSighted(). A move pending may be one of them going to a watched path, where its other half adds a
// node for it, and a retry before that would watch it at the sighted place instead. What they hold then is reported as
// created, also for one that updateExcludedPaths() included again, whose creation isn't otherwise reported: what was
// created in it until now has no event of its own.
void InotifyTree::retryWatches(EmitCreatedEvent emitCreatedEvent) {
  std::vector<Sighting> retries;
  retries.swap(mRetries);
  for (const Sighting &sighting : retries) {
    watchSighted(sighting, emitCreatedEvent);
  }
}

bool InotifyTree::hasPendingFilterWork() const {
  return !mFound.empty() || !mChangedEntries.empty() || !mRetries.empty() ||
    !mSightedBehindMarker.empty() || !mQuarantined.empty() || mLinksAwaitScans || !mIncompleteScans.empty();
}

void InotifyTree::beginFilterReload() {
  mCheckingFilterReload = true;
  mFilterScanError.clear();
}

void InotifyTree::endFilterReload() {
  mCheckingFilterReload = false;
}

#ifdef NSFW_TEST_SLOW_1
static bool signalTestHold(const std::string &hold) {
  if (access(hold.c_str(), F_OK) != 0) return false;
  const int ready = open((hold + ".ready").c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (ready != -1) close(ready);
  return true;
}

bool InotifyTree::testHoldFilterReload() const {
  return signalTestHold(mWatchedPath + ".nsfw-test-hold-reload");
}
#endif

bool InotifyTree::recordFilterScanFailure(int error, const std::string &path) {
  if (error == 0 || (!mRestoringExclusions && !mCheckingFilterReload) ||
    error == ENOENT || error == ENOTDIR || error == ELOOP) {
    return false;
  }
  if (mCheckingFilterReload && mFilterScanError.empty()) {
    mFilterScanError = "Could not restore a watch after reloading Git ignore rules: " + path;
  }
  return true;
}

// How many more events the queue takes, less a margin for other processes' events (a quarter of the queue at most, for
// a small one): the queued bytes over the smallest event size count the queued ones at most.
int InotifyTree::roomInQueue(size_t queuedBytes, int limit) {
  if (queuedBytes == InotifySubscription::UNKNOWN_QUEUE_SIZE) return 0;
  // A required removal at a measured limit of zero must still attempt its marker and signal events-lost.
  const int capacity = std::max(1, limit - std::min(QUEUE_MARGIN, limit / 4));
  const size_t events = queuedBytes / sizeof(struct inotify_event);
  return events < static_cast<size_t>(capacity) ? capacity - static_cast<int>(events) : 0;
}

// Removes a dropped watch when the limit of watches is reached: they still count against it. An excluded directory's
// first if one is among the first few, since one that moved away may come back and take its watch back (behind the
// marker of its pass, see InotifyNode::inotifyInit()). Only while the queue is less than half full, so that a burst of
// directories created at the limit doesn't fill it with the IN_IGNORED of a watch each, besides their own events.
// Whether one was removed.
bool InotifyTree::freeDroppedWatch() {
  if (mDroppedWatches.empty()) return false;
  const int limit = mSubscription.maxQueuedEvents();
  if (roomInQueue(getQueuedBytes(), limit) <= limit / 2) return false;
  int wd = mDroppedWatches.begin()->first;
  int looked = 0;
  for (auto dropped = mDroppedWatches.begin(); dropped != mDroppedWatches.end() && looked < DROPPED_WATCHES_PER_BATCH;
       ++dropped, ++looked) {
    if (dropped->second.excluded) {
      wd = dropped->first;
      break;
    }
  }
  removeWatch(wd, 0);
  return true;
}

// A removed watch keeps its marker until IN_IGNORED, which arrives after the events queued for that watch.
bool InotifyTree::removeWatch(int wd, uint64_t marker) {
  auto dropped = mDroppedWatches.find(wd);
  if (dropped == mDroppedWatches.end()) {
    return false;
  }
  mDroppedWatches.erase(dropped);
  bool queued = mSubscription.removeWatch(wd) == 0;
  mRemovedWatches[wd] = { queued ? ++mLastRemoval : 0, queued ? marker : 0 };
  return queued;
}

// An excluded directory whose watch still has events: its watch goes now, for one IN_IGNORED instead of all its events.
// Whether that IN_IGNORED was queued. Not one that moved away: it may come back, and keep its watch.
bool InotifyTree::removeDroppedWatch(int wd) {
  auto dropped = mDroppedWatches.find(wd);
  if (dropped == mDroppedWatches.end() || !dropped->second.excluded) {
    return false;
  }
  return removeWatch(wd, 0);
}

void InotifyTree::removeNodeReferenceByWD(int wd, InotifyNode *node) {
  if (mInotifyNodeByWatchDescriptor.erase(node)) {
    // Its events are dropped from now on. The watch itself goes later, see mDroppedWatches.
    mDroppedWatches[wd] = { mExcluding };
    eraseSighting(wd);
    mQuarantined.erase(wd);
    mScanReports.erase(wd);
    directoryChanged({ node->getDevice(), node->getInodeNumber() }, NULL);
  }
}

namespace {
// Creations held back until what has to be reported before them is, then emitted in order. Shared with the callback
// that holds them, which the tree may keep for scans that run later: it emits directly once they are released.
struct HeldCreations {
  struct Creation {
    std::string directory, file;
    PathFilter::Kind kind;
  };
  bool holding = true;
  std::vector<Creation> created;

  static EmitCreatedEvent hold(const std::shared_ptr<HeldCreations> &held, EmitCreatedEvent emitCreatedEvent) {
    return [held, emitCreatedEvent](std::string directory, std::string file, PathFilter::Kind kind) {
      if (held->holding) {
        held->created.push_back({ std::move(directory), std::move(file), kind });
      } else {
        emitCreatedEvent(directory, file, kind);
      }
    };
  }

  void release(const EmitCreatedEvent &emitCreatedEvent) {
    holding = false;
    for (auto &entry : created) {
      emitCreatedEvent(entry.directory, entry.file, entry.kind);
    }
    created.clear();
  }
};
}

// The directory moved from fromName in fromWd to toName in toWd, both in the tree. reportMove is told whether it is
// still watched there, once the tree has the destination at its own path, before anything is reported below it. False
// if it left for a place that isn't watched, see untangleMove(): it's dropped.
bool InotifyTree::renameDirectory(
  int fromWd,
  std::string fromName,
  int toWd,
  std::string toName,
  EmitCreatedEvent emitCreatedEvent,
  const ReportMove &reportMove
) {
  auto held = std::make_shared<HeldCreations>();
  bool untangled = untangleMove(fromWd, fromName, toWd, HeldCreations::hold(held, emitCreatedEvent));
  reportMove(untangled);
  held->release(emitCreatedEvent);
  entryChanged(fromWd, fromName, true, emitCreatedEvent);
  if (!untangled) {
    removeMovedDirectory(fromWd, fromName, emitCreatedEvent);
    return false;
  }
  entryChanged(toWd, toName, false, emitCreatedEvent);

  InotifyNode *fromNode = mInotifyNodeByWatchDescriptor.find(fromWd);
  InotifyNode *toNode = mInotifyNodeByWatchDescriptor.find(toWd);
  if (fromNode == NULL || toNode == NULL) {
    return true;
  }

  InotifyNode *child = fromNode->findDescendant(fromName);
  if (!child) {
    // Rejected by the filter where it was: that name is gone.
    forgetFilterRejection(fromNode, fromName);
    // Where a scan saw it, if the tree has it at a symlink: that place moves with it, for the node to take or, if an
    // excluded path names it, to go, see settleLink(). Before anything else, so that a later move of it from there
    // finds it, see removeMovedDirectory().
    InotifyNode *sighted = findSightedAt(fromWd, fromName);
    if (sighted != NULL) {
      moveSighting(sighted->getWatchDescriptor(), toWd, toName);
    }
    // It wasn't watched where it was, most likely because that path is excluded, so what it holds wasn't reported.
    const std::string toPath = toNode->getFullPath();
    bool gone = toNode->createChild(toPath, toName, emitCreatedEvent);
    if (gone) {
      markScanIncomplete(toNode);
    }
    // Or the tree has it at a symlink scanned before it, while its own path is the one that changed: the symlink may
    // not lead to it anymore, and what the excluded paths name below it may have changed too. Watched only now, it may
    // be where such symlinks led below it.
    struct stat file;
    InotifyNode *holder = NULL;
    if (
      toNode->leadsToItself(toPath) &&
      lstat(InotifyNode::createFullPath(toPath, toName).c_str(), &file) == 0
    ) {
      holder = findNodeOf(file);
    }
    if (holder == NULL || holder->getParent() == NULL) {
      return true;
    }
    if (!holder->isThroughSymlink()) {
      settleLinksTo(holder, emitCreatedEvent);
    } else if (holder->leadsToItself()) {
      applyExclusions(holder, emitCreatedEvent);
    } else {
      settleLink(holder, emitCreatedEvent);
    }
    return true;
  }

  int childWatchDescriptor = child->getWatchDescriptor();
  // Nothing can hang from itself: untangleMove() made sure of that, and this keeps a tangle it missed from looping.
  if (isAncestorOrSelf(child, toNode)) {
    discard(child, emitCreatedEvent);
    return false;
  }
  if (rejectsChild(toNode, toName)) {
    discard(child, emitCreatedEvent);
    return true;
  }

  // A scan saw it where this takes it, or where it was: its events tell the rest.
  auto sighting = mSightings.find(childWatchDescriptor);
  if (sighting != mSightings.end() && (
    (sighting->second.parentWatchDescriptor == fromWd && sighting->second.name == fromName) ||
    (sighting->second.parentWatchDescriptor == toWd && sighting->second.name == toName)
  )) {
    eraseSighting(childWatchDescriptor);
  }

  // What it replaces may still exist (exchanged, or what a symlink there led to), so its watch is removed, not assumed
  // dropped. It's discarded after the child takes the place, so that directories a scan saw below the child can take
  // theirs.
  fromNode->pullChild(fromName);
  InotifyNode *replaced = toNode->pullChild(toName);
  toNode->takeChildAsName(child, toName);
  if (replaced != NULL) {
    discardNode(replaced, Departure::REPLACED, emitCreatedEvent);
  }
  child = findNodeByWatchDescriptor(childWatchDescriptor);
  if (child == NULL) {
    return true;
  }
  applyExclusions(child, emitCreatedEvent);
  child = findNodeByWatchDescriptor(childWatchDescriptor);
  if (child != NULL) {
    settleLinksTo(child, emitCreatedEvent);
  }
  // The excluded directories it held may have taken it along, with the places they went to.
  child = findNodeByWatchDescriptor(childWatchDescriptor);
  if (child != NULL && !mIncompleteScans.empty()) {
    rescanIncomplete(child, emitCreatedEvent);
  }
  return true;
}

// A directory that moves into one the tree only has below it, at a symlink it holds, can't hang from there: the holder
// on the way takes its own place first. When that place is below the moved directory too, at another symlink, the
// holder of that one goes first, and so on. Done before the rename is reported, so that its destination is the
// directory's own path. False if the destination stays below the moved directory: no holder on the way has a place to
// take outside it, so the directory left for a place that isn't watched.
bool InotifyTree::untangleMove(int fromWd, const std::string &fromName, int toWd, EmitCreatedEvent emitCreatedEvent) {
  InotifyNode *child = findMovedNode(fromWd, fromName);
  InotifyNode *toNode = findNodeByWatchDescriptor(toWd);
  if (child == NULL || toNode == NULL || !isAncestorOrSelf(child, toNode)) {
    return true;
  }
  const int movedWatchDescriptor = child->getWatchDescriptor();
  // The nodes to get out of the moved directory, the last one first. Each place waited for once: one asked for again
  // is below a holder that waits for it, a loop that only a holder further up can untangle.
  std::vector<int> tangled = { toWd };
  std::set<int> waitedFor = { toWd };
  while (!tangled.empty()) {
    InotifyNode *moved = findNodeByWatchDescriptor(movedWatchDescriptor);
    InotifyNode *below = findNodeByWatchDescriptor(tangled.back());
    if (moved == NULL || below == NULL) {
      return false;
    }
    if (!isAncestorOrSelf(moved, below)) {
      tangled.pop_back();
      continue;
    }
    // The nearest holder first. One with no place to take (its symlink leads out of the watched path, say) may be
    // carried out by one further up that has: taking no place changes nothing in the tree.
    bool untangling = false;
    for (InotifyNode *holder = below; holder != moved; holder = holder->getParent()) {
      if (!holder->isThroughSymlink()) {
        continue;
      }
      auto seen = mSightings.find(holder->getWatchDescriptor());
      InotifyNode *place = seen == mSightings.end() || seen->second.throughSymlink ? NULL : findPlace(seen->second);
      if (place != NULL && isAncestorOrSelf(moved, place)) {
        if (waitedFor.insert(place->getWatchDescriptor()).second) {
          tangled.push_back(place->getWatchDescriptor());
          untangling = true;
          break;
        }
      } else if (moveToOwnPlace(holder, emitCreatedEvent) == OwnPlace::TAKEN) {
        // Settling it may have changed the tree: the next pass looks again.
        untangling = true;
        break;
      }
    }
    if (!untangling) {
      return false;
    }
  }
  return true;
}

// Whether the event loop drops an event for wd, taken back behind a marker not read yet. Events about the kernel watch
// itself are kept.
bool InotifyTree::isQuarantined(int wd, uint32_t mask) {
  return !(mask & (uint32_t)(IN_IGNORED | IN_DELETE_SELF)) && mQuarantined.count(wd) > 0;
}

// The IN_IGNORED of wd, read: all its events were. A marker lifts the quarantines up to it; a dropped watch the kernel
// removed (its directory deleted, or unmounted) is forgotten.
void InotifyTree::watchIgnored(int wd) {
  mDroppedWatches.erase(wd);
  auto removed = mRemovedWatches.find(wd);
  if (removed == mRemovedWatches.end()) {
    return;
  }
  mReadRemoval = std::max(mReadRemoval, removed->second.removal);
  uint64_t marker = removed->second.marker;
  mRemovedWatches.erase(removed);
  if (marker != 0) {
    for (auto i = mQuarantined.begin(); i != mQuarantined.end();) {
      i = i->second <= marker ? mQuarantined.erase(i) : std::next(i);
    }
    releaseSighted(marker);
  }
}

// The marker with this sequence was read, or every one was lost: the sightings behind it are watched after a read
// that leaves no move pending, see retryWatches().
void InotifyTree::releaseSighted(uint64_t marker) {
  for (auto i = mSightedBehindMarker.begin(); i != mSightedBehindMarker.end();) {
    if (i->first <= marker) {
      mRetries.push_back(i->second);
      i = mSightedBehindMarker.erase(i);
    } else {
      ++i;
    }
  }
}

// After the event loop handled a read. rm_watch queues its IN_IGNORED before it returns, so a queue read empty with
// IN_IGNORED events still expected lost them (an overflow ends the watcher anyway): what they would end, ends.
void InotifyTree::finishRead(int eventsRead, size_t bytesRead) {
  mBytesHandled += bytesRead;
  if (!mScanReports.empty()) {
    expireScanReports();
  }
  // Most reads have no maintenance to do. Check headroom when a pass actually asks to queue a marker.
  if (mRemovedWatches.empty() && mDroppedWatches.empty() && !mDeferred) {
    mMarkerCredit = mMarkerBatch;
    return;
  }
  const size_t queued = getQueuedBytes();
  mMarkerCredit = queued == 0 ? mMarkerBatch : std::min(mMarkerBatch, std::max(1, eventsRead / 2));
  if (!mRemovedWatches.empty() && queued == 0) {
    mRemovedWatches.clear();
    for (auto i = mQuarantined.begin(); i != mQuarantined.end();) {
      i = i->second <= mMarkerSequence ? mQuarantined.erase(i) : std::next(i);
    }
    releaseSighted(mMarkerSequence);
  }
}

// A marker queued now, for the pass that ends: a dropped watch is removed, which no node of the pass holds (one that a
// later pass finds then gets a new watch), or else a node of the pass gets a new watch, its old one being the marker.
// Its sequence number, 0 if none could be queued: every node of the pass is then gone, see InotifyNode::rewatch().
uint64_t InotifyTree::queueMarker(std::vector<Found> &pass) {
  uint64_t sequence = mMarkerSequence + 1;
  while (!mDroppedWatches.empty()) {
    if (removeWatch(mDroppedWatches.begin()->first, sequence)) {
      return mMarkerSequence = sequence;
    }
  }
  for (Found &found : pass) {
    InotifyNode *node = findNodeByWatchDescriptor(found.watchDescriptor);
    if (node == NULL) {
      continue;
    }
    RestorationScope restoration(this, node->foundByExclusionUpdate());
    int replaced = 0;
    // Where a scan saw its directory meanwhile, which its own events may never tell, see sight().
    auto sighted = mSightings.find(found.watchDescriptor);
    bool hasSighting = sighted != mSightings.end();
    Sighting sighting = hasSighting ? sighted->second : Sighting();
    if (hasSighting) {
      eraseSighting(found.watchDescriptor);
      sighting.fromExclusionUpdate = sighting.fromExclusionUpdate || mRestoringExclusions;
    }
    int oldWatchDescriptor = found.watchDescriptor;
    bool kept = node->rewatch(sequence, replaced);
    // Still scanned after the marker, by its new watch descriptor.
    found.watchDescriptor = kept ? node->getWatchDescriptor() : -1;
    if (kept && found.watchDescriptor != oldWatchDescriptor) {
      // A rename into it may have moved a sighting there already, see renameDirectory().
      moveSightingsIn(oldWatchDescriptor, found.watchDescriptor);
    }
    if (hasSighting && kept) {
      setSighting(found.watchDescriptor, sighting);
    } else if (hasSighting && replaced != 0) {
      // Its node goes: its directory left this path before it was watched again, so the events that tell where it went
      // are mostly queued before this marker: once that's read, a move to a watched path has a node there, and the
      // sighted place is watched only if nothing holds it, see releaseSighted(). The kernel queues the halves of a
      // move one after the other, after the move. The marker may come between them: the event loop doesn't retry while
      // a move is pending, for its pairing wait at most. Or before both, if the move happened just before the marker,
      // which nothing here can tell.
      mSightedBehindMarker.push_back({ sequence, sighting });
    } else if (hasSighting) {
      // No marker: the kernel removed its watch already, its directory is gone.
      mRetries.push_back(sighting);
    }
    if (replaced != 0) {
      mMarkerSequence = sequence;
    }
    if (!kept) {
      // Gone or replaced: what its parent holds there is up to the events still queued, or a rescan.
      InotifyNode *parent = node->getParent();
      if (parent != NULL) {
        if (node->registrationChanged()) {
          deferChangedEntry({ parent, node->getName(), found.emitCreatedEvent, node->foundByExclusionUpdate(), found.update, mLastRemoval, 0 });
        }
        if (mUnscannedRestorations.count(node)) setRejected(parent, node->getName(), Rejected::BY_FILTER);
        parent->removeChild(node->getName());
        markScanIncomplete(parent);
      }
    }
    if (replaced != 0) {
      return sequence;
    }
  }
  return 0;
}

void InotifyTree::deferChangedEntry(ChangedEntry entry) {
  for (auto &pending : mChangedEntries) {
    if (pending.parent == entry.parent && pending.name == entry.name) {
      if (entry.emitCreatedEvent) pending.emitCreatedEvent = entry.emitCreatedEvent;
      pending.afterRemoval = entry.afterRemoval;
      pending.afterBytes = 0;
      if (!pending.update) pending.update = entry.update;
      pending.restoring = pending.restoring || entry.restoring;
      return;
    }
  }
  mChangedEntries.push_back(std::move(entry));
}

void InotifyTree::retryChangedEntry() {
  if (mChangedEntries.empty()) return;
  // Only the reader samples this prefix, between dispatched reads. Later events cannot extend it.
  auto &first = mChangedEntries.front();
  if (mReadRemoval <= first.afterRemoval && (!first.afterBytes || mBytesHandled < first.afterBytes)) {
    const size_t queued = getQueuedBytes();
    if (queued != 0) {
      if (!first.afterBytes && queued != InotifySubscription::UNKNOWN_QUEUE_SIZE) {
        first.afterBytes = mBytesHandled + queued;
      }
      return;
    }
  }
  ChangedEntry entry = std::move(mChangedEntries.front());
  mChangedEntries.pop_front();

  RestorationScope restoration(this, entry.restoring);
  const std::string parentPath = entry.parent->getFullPath();
  if (!entry.parent->leadsToItself(parentPath)) {
    markScanIncomplete(entry.parent);
    return;
  }
  if (entry.parent->awaitsScan()) {
    deferChangedEntry(std::move(entry));
    return;
  }
  if (entry.parent->findDescendant(entry.name)) return;
  mCurrentUpdate = std::move(entry.update);
  entry.parent->createChild(parentPath, entry.name, entry.emitCreatedEvent);
  mCurrentUpdate.reset();
  removeDroppedWatches(0);
}

void InotifyTree::cancelFound() {
  mChangedEntries.clear();
  mFound.clear();
  mDeferred = false;
  mLinksAwaitScans = false;
  mLinkUpdate.reset();
}

void InotifyTree::resumeFound() {
  if (!mDeferred) return;
  mDeferred = false;
  settleFound();
}

// When the outermost creation returns: the directories found again with a dropped watch get a marker queued after all
// of them were found, then are scanned. What those scans find again is the next pass. A directory is then watched like
// one that moves in for the first time: none of what its old watch queued before that marker is reported, and the
// scan after it finds what's there.
void InotifyTree::settleFound() {
  if (mSettling || mDeferred) {
    return;
  }
  mSettling = true;
  while (!mFound.empty()) {
    if (hasErrored()) {
      mFound.clear();
      break;
    }
    if (mMarkerCredit == 0 || roomInQueue(getQueuedBytes(), mSubscription.maxQueuedEvents()) == 0) {
#ifdef NSFW_TEST_SLOW_1
      if (mMarkerBatch == 1) {
        int signal = open((mWatchedPath + ".nsfw-test-one-marker").c_str(), O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
        if (signal != -1) {
          ssize_t written = write(signal, "1", 1);
          (void)written;
          close(signal);
        }
      }
#endif
      mDeferred = true;
      break;
    }
    std::vector<Found> pass;
    pass.swap(mFound);
    pass.erase(std::remove_if(pass.begin(), pass.end(), [this](const Found &found) {
      auto node = findNodeByWatchDescriptor(found.watchDescriptor);
      return node == NULL || adoptionOf(node) != found.adoption;
    }), pass.end());
    if (pass.empty()) break;
    uint64_t marker = queueMarker(pass);
    if (marker != 0) --mMarkerCredit;
    for (const Found &found : pass) {
      auto quarantined = mQuarantined.find(found.watchDescriptor);
      if (quarantined != mQuarantined.end() && quarantined->second == PASS_PENDING) {
        quarantined->second = marker;
      }
    }
    for (const Found &found : pass) {
      InotifyNode *node = findNodeByWatchDescriptor(found.watchDescriptor);
      bool fromExclusionUpdate;
      if (node == NULL || adoptionOf(node) != found.adoption || !node->takeFoundAgain(fromExclusionUpdate)) {
        continue;
      }
      RestorationScope restoration(this, fromExclusionUpdate);
      // Its path may lead to another directory by now, which a rename still queued put there: the scan would hang that
      // one's contents below this node. Gone meanwhile, or elsewhere: a rename still queued may have taken it, and the
      // rescan after it finds what it holds, see rescanIncomplete().
      auto previous = std::move(mCurrentUpdate);
      mCurrentUpdate = found.update;
      const std::string fullPath = node->getFullPath();
      if (!node->leadsToItself(fullPath) || !node->scan(fullPath, found.emitCreatedEvent)) {
        // What it holds is reported by the rescan instead, if this scan would have.
        markScanIncomplete(node, (bool)found.emitCreatedEvent);
      }
      mCurrentUpdate = std::move(previous);
    }
  }
  mSettling = false;
}

void InotifyTree::markScanIncomplete(InotifyNode *node, bool unreported) {
  IncompleteScan &mark = mIncompleteScans[node];
  mark.since = std::chrono::steady_clock::time_point();
  mark.unreported = mark.unreported || unreported;
  mark.fromExclusionUpdate = mark.fromExclusionUpdate || mRestoringExclusions;
}

// Once no event is queued, the renames that may have taken a directory from a scan have been handled, except one the
// kernel hasn't queued yet: it does right after it moves the directory. A node whose path doesn't lead to it anymore
// keeps its mark for that one, for a while.
void InotifyTree::forgetIncompleteScans() {
  if (mIncompleteScans.empty() || getQueuedBytes() != 0) {
    return;
  }
  auto now = std::chrono::steady_clock::now();
  for (auto mark = mIncompleteScans.begin(); mark != mIncompleteScans.end();) {
    std::chrono::steady_clock::time_point &since = mark->second.since;
    if (mark->first->leadsToItself() || (
      since != std::chrono::steady_clock::time_point() && now - since > STALE_SCAN_MARK_LIFETIME
    )) {
      mark = mIncompleteScans.erase(mark);
    } else {
      if (since == std::chrono::steady_clock::time_point()) {
        since = now;
      }
      ++mark;
    }
  }
}

// Whether a scan reported `name` in the directory with wd as created since the last creation, removal or move of it
// handled, which its IN_CREATE doesn't need to again: the kernel queues it before a scan can list the entry, and a
// creation after the scan comes after the event that told the name went. Not a move in, which can replace the entry the
// scan reported without one.
bool InotifyTree::isReportedByScan(int wd, const std::string &name) const {
  auto reports = mScanReports.find(wd);
  return reports != mScanReports.end() && reports->second.untilBytes > mBytesHandled &&
    reports->second.names.count(name) > 0;
}

// The event loop took a read from the queue and handles it now.
void InotifyTree::startRead(size_t bytesRead) {
  mBytesTaken = mBytesHandled + bytesRead;
}

// Position just after the current read and everything still queued, or zero when unknown or already handled.
// A filter scan between a read and its handling can miss that read, shortening the prefix.
uint64_t InotifyTree::queuedThrough() {
  const size_t queued = getQueuedBytes();
  if (queued == InotifySubscription::UNKNOWN_QUEUE_SIZE) return 0;
  const uint64_t until = mBytesTaken + queued;
  return until <= mBytesHandled ? 0 : until;
}

void InotifyTree::forgetScanReport(int wd, const std::string &name) {
  auto reports = mScanReports.find(wd);
  if (reports != mScanReports.end() && reports->second.names.erase(name) > 0 && reports->second.names.empty()) {
    mScanReports.erase(reports);
  }
}

void InotifyTree::expireScanReports() {
  for (auto reports = mScanReports.begin(); reports != mScanReports.end();) {
    if (reports->second.untilBytes <= mBytesHandled) {
      reports = mScanReports.erase(reports);
    } else {
      ++reports;
    }
  }
}

// Scans again the nodes moved with `moved` whose scan missed a directory that went away meanwhile: the rename may be
// what took it away, if it happened while they were being scanned. Only while a node's path leads to it, since a rename
// still queued may have put another directory there; the mark stays for that rename.
void InotifyTree::rescanIncomplete(InotifyNode *moved, EmitCreatedEvent emitCreatedEvent) {
  std::vector<InotifyNode *> marked;
  for (const auto &mark : mIncompleteScans) {
    marked.push_back(mark.first);
  }
  for (InotifyNode *node : marked) {
    // A rescan may drop marked nodes, or move them out from under `moved`.
    if (mIncompleteScans.count(node) == 0) {
      continue;
    }
    InotifyNode *ancestor = node;
    while (ancestor != NULL && ancestor != moved) {
      ancestor = ancestor->getParent();
    }
    if (ancestor == NULL) {
      continue;
    }
    const std::string fullPath = node->getFullPath();
    if (!node->leadsToItself(fullPath)) {
      continue;
    }

    IncompleteScan mark = mIncompleteScans[node];
    mIncompleteScans.erase(node);
    RestorationScope restoration(this, mark.fromExclusionUpdate);
    Creating creating(this);
    if (!node->scan(fullPath, emitCreatedEvent, true, mark.unreported)) {
      markScanIncomplete(node, mark.unreported);
    }
  }
}

void InotifyTree::setError(const WatchError &error) {
  bool first;
  {
    std::lock_guard<std::mutex> lock(mErrorMutex);
    // Errors are terminal and the delivery thread reports only one, so the first is kept: it's the cause, and the ones
    // after it tend to come from the same failure (say, the queue overflowing in the mkdir flood that hit the watch
    // limit). getError() still reports a watched path that is gone over it.
    first = mError.message.empty();
    if (first) {
      mError = error;
    }
  }
  if (first && mErrorRecorded) {
    mErrorRecorded();
  }
}

// A node reserves its directory before it scans, but lookups may use it only after the scan succeeds.
InotifyTree::InotifyNode *InotifyTree::findStartedNode(const Directory &directory) {
  InotifyNode *node = mNodesByDirectory.find(directory);
  return node != nullptr && node->isAlive() ? node : nullptr;
}

InotifyTree::InotifyNode * InotifyTree::findNodeOf(const struct stat &file) {
  return S_ISDIR(file.st_mode) ? findStartedNode({ file.st_dev, file.st_ino }) : nullptr;
}

InotifyTree::InotifyNode * InotifyTree::findNodeByPath(const std::string path) {
  struct stat file;
  return stat(path.c_str(), &file) == 0 ? findNodeOf(file) : NULL;
}

// The node the tree has at path, the path it got from the events handled so far, wherever its directory is now.
InotifyTree::InotifyNode *InotifyTree::findNodeAtTreePath(const std::string &path) {
  InotifyNode *root = mRoot.load();
  if (root == NULL || path == mWatchedPath) {
    return root;
  }
  std::string prefix = mWatchedPath == "/" ? mWatchedPath : mWatchedPath + "/";
  if (path.size() <= prefix.size() || path.compare(0, prefix.size(), prefix) != 0) {
    return NULL;
  }
  return root->findDescendant(path.substr(prefix.size()));
}

InotifyTree::InotifyNode *InotifyTree::findAttachedAlias(const std::string &path) {
  InotifyNode *node = findNodeByPath(path);
  if (node == NULL) {
    return NULL;
  }
  const std::string fullPath = node->getFullPath();
  if (findNodeAtTreePath(fullPath) != node || !node->leadsToItself(fullPath)) {
    return NULL;
  }
  return node;
}

InotifyTree::~InotifyTree() {
  mStopping = true;
  delete mRoot.exchange(NULL);
}

InotifyTree::InotifyNode *InotifyTree::findNodeByWatchDescriptor(int watchDescriptor) {
  return mInotifyNodeByWatchDescriptor.find(watchDescriptor);
}

// A scan found, at `name` in `scanning`, a directory another node holds. Either the directory moved here
// and the events of that move aren't handled yet, or it's seen twice (through a symlink or a bind mount). Nothing is
// decided now: the place is remembered, and the directory is watched there if the holder's own events say it left for a
// place that can't be watched, see discard().
void InotifyTree::sight(InotifyNode *scanning, const std::string &scanningPath, const std::string &name,
  const struct stat &file, bool throughSymlink) {
  InotifyNode *holder = findNodeOf(file);
  if (
    holder == NULL || holder->getParent() == NULL ||
    holder->getWatchDescriptor() == -1 || isAncestorOrSelf(holder, scanning) ||
    holder->getParent()->findDescendant(holder->getName()) != holder
  ) {
    return;
  }
  if (throughSymlink) {
    // A symlink never takes the place of where the directory itself was seen.
    auto seen = mSightings.find(holder->getWatchDescriptor());
    if (
      seen != mSightings.end() && !seen->second.throughSymlink && findPlace(seen->second) != NULL
    ) {
      return;
    }
    // A symlink to a directory that is still where its node is is just another way there, which a link-heavy tree
    // (pnpm) has plenty of; it's only worth remembering once the directory left.
    if (holder->leadsToItself()) {
      return;
    }
  }
  // A scanning node whose path leads elsewhere listed another directory: a rename of it is still queued, and the
  // rescan after it finds what it holds then.
  if (!scanning->leadsToItself(scanningPath)) {
    markScanIncomplete(scanning);
    return;
  }
  setSighting(holder->getWatchDescriptor(), {
    scanning->getWatchDescriptor(), name, file.st_dev, file.st_ino, throughSymlink, mRestoringExclusions
  });
}

// The node a scan saw at `name` in the directory with watch descriptor wd, by that name itself rather than through a
// symlink, while the tree has it elsewhere. NULL if there is none.
InotifyTree::InotifyNode *InotifyTree::findSightedAt(int wd, const std::string &name) {
  auto sightedIn = mSightedIn.find(wd);
  if (sightedIn == mSightedIn.end()) {
    return NULL;
  }
  for (int holder : sightedIn->second) {
    auto seen = mSightings.find(holder);
    if (seen == mSightings.end() || seen->second.throughSymlink || seen->second.name != name) {
      continue;
    }
    InotifyNode *node = findNodeByWatchDescriptor(holder);
    if (node != NULL) {
      return node;
    }
  }
  return NULL;
}

// The node of the directory a scan saw the sighted one in, NULL once that directory left the tree.
InotifyTree::InotifyNode *InotifyTree::findPlace(const Sighting &sighting) {
  return findNodeByWatchDescriptor(sighting.parentWatchDescriptor);
}

void InotifyTree::setSighting(int holder, const Sighting &sighting) {
  placeSighting(holder, sighting);
  traceLinkWay(holder);
}

// The sighting alone, see traceLinkWay() for the way of its holder.
void InotifyTree::placeSighting(int holder, const Sighting &sighting) {
  unlinkSighting(holder);
  mSightings[holder] = sighting;
  mSightedIn[sighting.parentWatchDescriptor].insert(holder);
}

// The directory a scan saw the holder's directory in had an entry renamed to it: that place is now toName in toWd.
// The holder's path is the same, and so is its way.
void InotifyTree::moveSighting(int holder, int toWd, const std::string &toName) {
  Sighting sighting = mSightings.at(holder);
  sighting.parentWatchDescriptor = toWd;
  sighting.name = toName;
  placeSighting(holder, sighting);
}

// The directory with watch descriptor fromWd, where scans saw directories, has toWd now: also for the ones still to
// be watched there, see mRetries and mSightedBehindMarker.
void InotifyTree::moveSightingsIn(int fromWd, int toWd) {
  auto sightedIn = mSightedIn.find(fromWd);
  if (sightedIn != mSightedIn.end()) {
    std::set<int> holders = sightedIn->second;
    for (int holder : holders) {
      moveSighting(holder, toWd, mSightings.at(holder).name);
    }
  }
  auto repoint = [fromWd, toWd](Sighting &sighting) {
    if (sighting.parentWatchDescriptor == fromWd) {
      sighting.parentWatchDescriptor = toWd;
    }
  };
  for (Sighting &retry : mRetries) {
    repoint(retry);
  }
  for (auto &behind : mSightedBehindMarker) {
    repoint(behind.second);
  }
}

void InotifyTree::eraseSighting(int holder) {
  untraceLinkWay(holder);
  unlinkSighting(holder);
}

void InotifyTree::unlinkSighting(int holder) {
  auto seen = mSightings.find(holder);
  if (seen == mSightings.end()) {
    return;
  }
  auto sightedIn = mSightedIn.find(seen->second.parentWatchDescriptor);
  sightedIn->second.erase(holder);
  if (sightedIn->second.empty()) {
    mSightedIn.erase(sightedIn);
  }
  mSightings.erase(seen);
}

// Whether holder is at a symlink and a scan saw its directory's own place, which it can take, see takeOwnPlace().
bool InotifyTree::knowsOwnPlace(int holder) {
  InotifyNode *node = findNodeByWatchDescriptor(holder);
  auto seen = mSightings.find(holder);
  return node != NULL && node->isThroughSymlink() && seen != mSightings.end() && !seen->second.throughSymlink;
}

// For a holder that knows its own place: the entries its path looks up on disk, indexed so that a change of any of
// them settles it, see settleChangedLinks(). Its own entry and the directories the tree has on the way would tell that
// too, but not another symlink to the same directory that its symlink leads through: the tree has no node there.
// From its own entry on, when no node above it is at a symlink: a change of the tree's own names above it is a rename,
// which settles the holders below what it moves, see settleLinksTo(). From the watched path otherwise.
void InotifyTree::traceLinkWay(int holder) {
  untraceLinkWay(holder);
  if (!knowsOwnPlace(holder)) {
    return;
  }
  InotifyNode *node = findNodeByWatchDescriptor(holder);
  InotifyNode *from = node->getParent();
  for (InotifyNode *above = from; above != NULL && above->getParent() != NULL; above = above->getParent()) {
    if (above->isThroughSymlink()) {
      from = NULL;
      break;
    }
  }
  const std::string path = node->getFullPath();
  std::vector<Lookup> lookups = from == NULL ?
    traceLinkLookups(mWatchedPath, mWatchedDirectory, path.substr(findNamesBelowWatchedPath(path))) :
    traceLinkLookups(from->getFullPath(), { from->getDevice(), from->getInodeNumber() }, node->getName());
  for (const Lookup &lookup : lookups) {
    mLinkWaysByLookup[lookup].insert(holder);
  }
  mLinkWays[holder] = std::move(lookups);
}

void InotifyTree::untraceLinkWay(int holder) {
  auto way = mLinkWays.find(holder);
  if (way == mLinkWays.end()) {
    return;
  }
  for (const Lookup &lookup : way->second) {
    eraseFromIndex(mLinkWaysByLookup, lookup, holder);
  }
  mLinkWays.erase(way);
}

// The entry `name` of a node's directory changed: the holders whose ways looked it up are settled, see
// settleChangedLinks().
void InotifyTree::queueLinksLookingUp(InotifyNode *directory, const std::string &name) {
  auto holders = mLinkWaysByLookup.empty() ? mLinkWaysByLookup.end() :
    mLinkWaysByLookup.find({ { directory->getDevice(), directory->getInodeNumber() }, name });
  if (holders == mLinkWaysByLookup.end()) {
    return;
  }
  for (int holder : holders->second) {
    InotifyNode *node = findNodeByWatchDescriptor(holder);
    if (node != NULL) {
      mLinksToSettle.insert({ node->getDevice(), node->getInodeNumber() });
    }
  }
}

// The holders whose ways looked up an entry that changed since: settled once the event that changed it is handled,
// when the tree has the paths it tells of. By directory, which a holder keeps when it's watched again under another
// watch descriptor. The ones above first: a holder below another one that takes its own place moves with it, and its
// symlink may lead to it from there, see settleLinksTo(). One that awaits a move above it stays queued, in case the
// event of that move is dropped, see isQuarantined().
void InotifyTree::settleChangedLinks(EmitCreatedEvent emitCreatedEvent) {
  auto findHolder = [this](const Directory &directory) -> InotifyNode * {
    InotifyNode *holder = findStartedNode(directory);
    return holder == NULL || findNodeByWatchDescriptor(holder->getWatchDescriptor()) != holder ? NULL : holder;
  };
  std::vector<std::pair<size_t, Directory>> byDepth;
  for (const Directory &directory : mLinksToSettle) {
    size_t depth = 0;
    for (InotifyNode *above = findHolder(directory); above != NULL; above = above->getParent()) {
      ++depth;
    }
    byDepth.push_back({ depth, directory });
  }
  mLinksToSettle.clear();
  std::sort(byDepth.begin(), byDepth.end());
  for (const auto &queued : byDepth) {
    InotifyNode *holder = findHolder(queued.second);
    if (holder == NULL) {
      continue;
    }
    if (awaitsMoveAbove(holder)) {
      mLinksToSettle.insert(queued.second);
    } else {
      settleLinkOf(holder->getWatchDescriptor(), emitCreatedEvent);
    }
  }
}

// Whether holder's path leads elsewhere because of a directory above it whose own events are still queued: renamed or
// removed, which settles holder with it, see settleLinksTo() and keepSightedBelow(). Not because of a symlink above it
// that leads elsewhere, which nothing else settles.
bool InotifyTree::awaitsMoveAbove(InotifyNode *holder) {
  InotifyNode *moved = NULL;
  for (
    InotifyNode *above = holder->getParent();
    above != NULL && above->getParent() != NULL && !above->leadsToItself();
    above = above->getParent()
  ) {
    moved = above;
  }
  return moved != NULL && !moved->isThroughSymlink();
}

// holder, a node at a symlink, can't stay there: the symlink doesn't lead to its directory anymore, or goes with
// `leaving`. Where a scan saw the directory itself, and it still is, the node takes that place with what is below it,
// unless the place goes with `leaving` or an excluded path names it. No watch is dropped, so no event is: from then on
// they are reported at the directory's own path. Unlike rebornSighted(), which is for a directory that moved: this one
// never left that place, so its watch and what it queued stay good. The caller settles it there, see
// settleAtOwnPlace().
InotifyTree::OwnPlace InotifyTree::takeOwnPlace(InotifyNode *holder, InotifyNode *leaving) {
  int watchDescriptor = holder->getWatchDescriptor();
  auto seen = mSightings.find(watchDescriptor);
  // The root, not any node without a parent: one a rename replaced is out of the tree when it's discarded.
  if (!holder->isThroughSymlink() || holder == mRoot.load() || seen == mSightings.end() ||
    seen->second.throughSymlink) {
    return OwnPlace::NONE;
  }
  const std::string name = seen->second.name;
  InotifyNode *place = findPlace(seen->second);
  if (
    place == NULL || isAncestorOrSelf(holder, place) || isAncestorOrSelf(leaving, place) ||
    !isAncestorOrSelf(mRoot.load(), place)
  ) {
    return OwnPlace::NONE;
  }
  const std::string placePath = place->getFullPath();
  if (
    !place->leadsToItself(placePath) ||
    !leadsTo(InotifyNode::createFullPath(placePath, name), false, holder->getDevice(), holder->getInodeNumber())
  ) {
    return OwnPlace::NONE;
  }
  if (rejectsChild(place, name)) {
    return OwnPlace::EXCLUDED;
  }
  // A node left there is of a directory that is gone, whose events are still queued. Not one holder is below: those
  // events are then about holder too.
  InotifyNode *replaced = place->findDescendant(name);
  if (replaced != NULL && isAncestorOrSelf(replaced, holder)) {
    return OwnPlace::NONE;
  }
  place->removeChild(name);
  eraseSighting(watchDescriptor);
  if (holder->getParent() != NULL) {
    holder->getParent()->pullChild(holder->getName());
  }
  place->takeChildAsName(holder, name);
  mLinkNodes.erase(holder);
  holder->setThroughSymlink(false);
  mWaysChanged = true;
  return OwnPlace::TAKEN;
}

// node took its own place: the directories below it that an excluded path names by that path go. The names rejected
// by the symlink's path stay so until an update or a rename asks about them: they were excluded all along, and a
// symlink removed is often made again right away. What a scan below it missed while its path led nowhere is scanned
// again, see rescanIncomplete(). And the other symlinks that led below it by its old path may lead nowhere now, see
// settleLinksTo().
void InotifyTree::settleAtOwnPlace(InotifyNode *node, EmitCreatedEvent emitCreatedEvent) {
  int watchDescriptor = node->getWatchDescriptor();
  if (mFilter->isActive()) {
    // Unlike an excluded path, the filter answers by the path the node now has: what it ignored by the symlink's may
    // be watched here, silently like a path an update includes again, once what it ignores here is dropped, not to be
    // watched in between.
    excludeNamed(node, mExcludedNames, emitCreatedEvent);
    node = findNodeByWatchDescriptor(watchDescriptor);
    if (node == NULL) {
      return;
    }
    Creating creating(this);
    RestorationScope restoration(this, true);
    includeRejected(node, Rejections::BY_FILTER);
  }
  node = findNodeByWatchDescriptor(watchDescriptor);
  if (node == NULL) {
    return;
  }
  excludeNamed(node, mExcludedNames, emitCreatedEvent, !mFilter->isActive());
  node = findNodeByWatchDescriptor(watchDescriptor);
  if (node != NULL && !mIncompleteScans.empty()) {
    rescanIncomplete(node, emitCreatedEvent);
  }
  node = findNodeByWatchDescriptor(watchDescriptor);
  if (node != NULL) {
    settleLinksTo(node, emitCreatedEvent);
  }
}

InotifyTree::OwnPlace InotifyTree::moveToOwnPlace(InotifyNode *holder, EmitCreatedEvent emitCreatedEvent) {
  OwnPlace place = takeOwnPlace(holder, NULL);
  if (place == OwnPlace::TAKEN) {
    settleAtOwnPlace(holder, emitCreatedEvent);
  }
  return place;
}

// The symlink holder is at may not lead to its directory anymore, after a rename of what it led through. Nothing can
// be watched below a path that leads nowhere, so the node takes the directory's own place, or goes if the rename took
// the directory to an excluded one. With no such place known it stays, and its events keep the symlink's path.
void InotifyTree::settleLink(InotifyNode *holder, EmitCreatedEvent emitCreatedEvent) {
  if (!holder->isAtStaleLink()) {
    return;
  }
  if (moveToOwnPlace(holder, emitCreatedEvent) == OwnPlace::EXCLUDED) {
    discard(holder, emitCreatedEvent);
  }
}

// settleLink() for the node with watchDescriptor, if it's still in the tree. One that stays may be at another path
// now, which looks up other entries, see traceLinkWay().
void InotifyTree::settleLinkOf(int watchDescriptor, EmitCreatedEvent emitCreatedEvent) {
  InotifyNode *holder = findNodeByWatchDescriptor(watchDescriptor);
  if (holder != NULL) {
    settleLink(holder, emitCreatedEvent);
    if (mLinkWays.count(watchDescriptor) > 0) {
      traceLinkWay(watchDescriptor);
    }
  }
}

// moved has another path now: the symlinks that moved with it, and the ones that led to it or below it by its old
// path, may lead nowhere, see settleLink(). Only the nodes it has are looked at, not every sighting: a link-heavy tree
// has thousands.
void InotifyTree::settleLinksTo(InotifyNode *moved, EmitCreatedEvent emitCreatedEvent) {
  SightedBelow sighted = findSightedBelow(moved);
  for (int watchDescriptor : sighted.held) {
    settleLinkOf(watchDescriptor, emitCreatedEvent);
  }
  for (int watchDescriptor : sighted.seenIn) {
    settleLinkOf(watchDescriptor, emitCreatedEvent);
  }
}

// An entry changed at `name` in the directory with wd, removed if it went: the ways that looked it up may lead
// elsewhere. And if the tree has a node there at a symlink that was removed or repointed, the node takes its
// directory's own place. With none to take it stays, also where that place is excluded: a symlink made again finds its
// directory watched.
void InotifyTree::entryChanged(int wd, const std::string &name, bool removed, EmitCreatedEvent emitCreatedEvent) {
  forgetScanReport(wd, name);
  InotifyNode *parent = findNodeByWatchDescriptor(wd);
  if (parent == NULL) {
    return;
  }
  refreshEntryLookups(parent, name);
  if (removed) {
    // A name the filter rejected that is gone needn't be asked about again.
    forgetFilterRejection(parent, name);
  }
  auto rejected = mRejectedLinks.find(parent);
  const bool skipped = rejected != mRejectedLinks.end() && rejected->second.count(name) > 0;
  InotifyNode *child = parent->findDescendant(name);
  const bool held = child != NULL && child->isThroughSymlink();
  if (!removed && !mFilteredLinksChanged && mFilter->isActive() && (!mFilteredLinks.empty() || !mLinkNodes.empty())) {
    // A symlink made or replaced here may be on the way of another one, see recheckFilteredLinks(). Not for one that
    // went, like the links above: a tree can hold thousands, removed one event each.
    struct stat file;
    const std::string path = InotifyNode::createFullPath(parent->getFullPath(), name);
    // Or a directory where a symlink on another one's way may have been.
    mFilteredLinksChanged = skipped || held || (lstat(path.c_str(), &file) == 0 &&
      (S_ISLNK(file.st_mode) || (S_ISDIR(file.st_mode) && !mFilteredLinks.empty())));
  }
  // A symlink that is there may lead elsewhere now, and so may the ones that lead through it: every link is looked at
  // again, see revalidateLinks(). Not for one that went, which tells nothing about where the directories are: a tree
  // can hold thousands, removed one event each. A skipped one keeps its name until then, for a symlink made again.
  if (!removed && PHYSICAL_DIRECTORY_EXCLUSIONS && (skipped || held)) {
    mLinksChanged = true;
  }
  if (held && child->isAtStaleLink()) {
    moveToOwnPlace(child, emitCreatedEvent);
  }
}

// An event about `name` in the directory with wd was dropped, see isQuarantined(): what it told a way is not.
// A scan report outlives it, since the scans of a directory found again come after its marker.
void InotifyTree::entryDropped(int wd, const std::string &name) {
  InotifyNode *directory = findNodeByWatchDescriptor(wd);
  if (directory != NULL) {
    refreshEntryLookups(directory, name);
  }
}

// The nodes held at node or below it that a scan saw elsewhere, and the ones elsewhere that a scan saw at node or below
// it, by watch descriptors. Looked for in its subtree rather than among every sighting, which a bind mount of a large
// tree makes as many as its directories, and a link-heavy tree (pnpm) thousands.
InotifyTree::SightedBelow InotifyTree::findSightedBelow(InotifyNode *node) {
  SightedBelow sighted;
  if (mSightings.empty()) {
    return sighted;
  }
  auto collect = [this, &sighted](InotifyNode *below) {
    int watchDescriptor = below->getWatchDescriptor();
    if (mSightings.count(watchDescriptor) > 0) {
      sighted.held.push_back(watchDescriptor);
    }
    auto sightedIn = mSightedIn.find(watchDescriptor);
    if (sightedIn != mSightedIn.end()) {
      sighted.seenIn.insert(sighted.seenIn.end(), sightedIn->second.begin(), sightedIn->second.end());
    }
  };
  collect(node);
  node->forEachBelow(collect);
  return sighted;
}

// For node, which goes with what is below it: the directories held below it that a scan saw elsewhere take their own
// place, or else are watched where they were seen once node is deleted, see settleKept(). The ones held at symlinks
// elsewhere that a scan saw in it are handed to settleStranded(), which settles them at their own place or discards
// them. Not for a node a rename replaced: its directory may still be in the watched path, exchanged with the one that
// replaced it.
void InotifyTree::keepSightedBelow(InotifyNode *node, Departure departure, DiscardSteps &steps) {
  SightedBelow sighted = findSightedBelow(node);
  if (departure == Departure::LEFT) {
    for (int watchDescriptor : sighted.seenIn) {
      InotifyNode *holder = findNodeByWatchDescriptor(watchDescriptor);
      if (holder != NULL && !isAncestorOrSelf(node, holder) && !mSightings.at(watchDescriptor).throughSymlink) {
        steps.stranded.push_back(watchDescriptor);
      }
    }
  }
  for (int watchDescriptor : sighted.held) {
    InotifyNode *holder = findNodeByWatchDescriptor(watchDescriptor);
    // Not node itself (see rebornSighted()), nor one no longer below it (it left with a holder above it).
    if (holder == NULL || holder == node || !isAncestorOrSelf(node, holder)) {
      continue;
    }
    if (takeOwnPlace(holder, node) == OwnPlace::TAKEN) {
      steps.rehomed.push_back(watchDescriptor);
    } else {
      rebornSighted(watchDescriptor, node, steps);
    }
  }
}

void InotifyTree::settleKept(const DiscardSteps &steps, EmitCreatedEvent emitCreatedEvent) {
  for (int watchDescriptor : steps.rehomed) {
    InotifyNode *rehomed = findNodeByWatchDescriptor(watchDescriptor);
    if (rehomed != NULL) {
      settleAtOwnPlace(rehomed, emitCreatedEvent);
    }
  }
  {
    // One pass for all of them, so one marker: there may be as many sightings as directories.
    Creating creating(this);
    for (const Sighting &sighting : steps.reborn) {
      watchSighted(sighting, emitCreatedEvent);
    }
  }
  settleStranded(steps.stranded, emitCreatedEvent);
}

// The nodes at symlinks whose directories a scan saw in a subtree that left, and whose symlink leads nowhere now: if
// that place left with it, so did their directories. If it stayed in the tree (it took its own place, or is watched
// again where a scan saw it too, see rebornSighted()), they take theirs there, see settleLink().
void InotifyTree::settleStranded(const std::vector<int> &stranded, EmitCreatedEvent emitCreatedEvent) {
  for (int watchDescriptor : stranded) {
    InotifyNode *holder = findNodeByWatchDescriptor(watchDescriptor);
    if (holder == NULL || !holder->isAtStaleLink()) {
      continue;
    }
    auto seen = mSightings.find(watchDescriptor);
    if (seen != mSightings.end() && findPlace(seen->second) == NULL) {
      discard(holder, emitCreatedEvent);
    } else {
      settleLink(holder, emitCreatedEvent);
    }
  }
}

// For the holder with watchDescriptor, which leaves: if a scan saw its directory at a place that still holds it, that
// sighting goes to steps.reborn, to be watched there once the holder is deleted, like a directory found there for the
// first time (watchSighted() takes its dropped watch back behind a marker, see InotifyNode::inotifyInit()). The
// holder's node never moves there: its watch's events since it left may be from where it couldn't be watched.
void InotifyTree::rebornSighted(int watchDescriptor, InotifyNode *leaving, DiscardSteps &steps) {
  auto found = mSightings.find(watchDescriptor);
  if (found == mSightings.end()) {
    return;
  }
  Sighting sighting = found->second;
  eraseSighting(watchDescriptor);
  RestorationScope restoration(this, sighting.fromExclusionUpdate);

  InotifyNode *holder = findNodeByWatchDescriptor(watchDescriptor);
  InotifyNode *place = findPlace(sighting);
  if (
    holder == NULL || place == NULL || holder == mRoot.load() ||
    (place == holder->getParent() && sighting.name == holder->getName()) ||
    // Not into itself, nor into what leaves with it, nor into a subtree already dropped.
    isAncestorOrSelf(holder, place) || isAncestorOrSelf(leaving, place) ||
    !isAncestorOrSelf(mRoot.load(), place)
  ) {
    return;
  }
  if (rejectsChild(place, sighting.name)) {
    return;
  }
  // Only to a place checked to hold the directory. One whose path leads elsewhere has a rename still queued, whose
  // rescan finds the directory there if it still is.
  const std::string placePath = place->getFullPath();
  if (!place->leadsToItself(placePath)) {
    markScanIncomplete(place);
    return;
  }
  // Still there (or one that got its inode number since: watched there all the same, once the holder no longer claims
  // the number).
  std::string path = InotifyNode::createFullPath(placePath, sighting.name);
  if (leadsTo(path, sighting.throughSymlink, sighting.device, sighting.inodeNumber)) {
    steps.reborn.push_back(sighting);
  }
}

// Watches a sighted directory after its previous holder has been discarded or a watch retry becomes possible.
void InotifyTree::watchSighted(const Sighting &sighting, EmitCreatedEvent emitCreatedEvent) {
  RestorationScope restoration(this, sighting.fromExclusionUpdate);
  InotifyNode *place = findPlace(sighting);
  if (place == NULL) {
    return;
  }
  const std::string placePath = place->getFullPath();
  if (!place->leadsToItself(placePath)) {
    // A rename of it is still queued, and the rescan after it finds the directory, see rescanIncomplete().
    markScanIncomplete(place);
    return;
  }
  std::string path = InotifyNode::createFullPath(placePath, sighting.name);
  if (
    leadsTo(path, sighting.throughSymlink, sighting.device, sighting.inodeNumber) &&
    place->createChild(placePath, sighting.name, emitCreatedEvent)
  ) {
    markScanIncomplete(place);
  }
}

// node left, as far as its events tell, for a place that can't be watched: outside the watched path, or into an
// excluded directory, or an excluded path names it now. Unless it's no longer the tree's node of its directory, or is
// the root.
void InotifyTree::discard(InotifyNode *node, EmitCreatedEvent emitCreatedEvent) {
  if (findNodeByWatchDescriptor(node->getWatchDescriptor()) != node || node->getParent() == NULL) {
    return;
  }
  discardNode(node, Departure::LEFT, emitCreatedEvent);
}

// node goes, with its subtree: one that left, see discard(), or one a rename replaced, already out of the tree, see
// renameDirectory(). Where a scan saw its directory, or one of the directories below it, at a place that still holds
// it, that directory stays: at a symlink until now, its node takes its own place, see takeOwnPlace(); moved there, it
// is watched like one found there for the first time, see rebornSighted().
void InotifyTree::discardNode(InotifyNode *node, Departure departure, EmitCreatedEvent emitCreatedEvent) {
  if (node->getParent() != NULL) {
    // What the filter read below it may change while nothing watches it.
    mFilter->forget(node->getParent()->getFullPath(), node->getName());
  }
  if (moveToOwnPlace(node, emitCreatedEvent) == OwnPlace::TAKEN) {
    return;
  }
  DiscardSteps steps;
  keepSightedBelow(node, departure, steps);
  rebornSighted(node->getWatchDescriptor(), node, steps);
  if (node->getParent() != NULL) {
    node->getParent()->pullChild(node->getName());
  }
  delete node;
  settleKept(steps, emitCreatedEvent);
}

// The watch on the root detects when the watched directory disappears, even while delivery is suppressed.
bool InotifyTree::isExcluded(const std::string &path) const {
  return path != mWatchedPath && mExcluded.count(path) > 0;
}

bool InotifyTree::isExcludedEntry(const std::string &directory, const std::string &name) const {
  return isRootExcluded() ||
    (mExcludedNames.count(name) > 0 && isExcluded(InotifyNode::createFullPath(directory, name)));
}

// Where the names below ancestor start in path, the end of path if it is ancestor itself, 0 if neither.
static size_t findNamesBelow(const std::string &path, const std::string &ancestor) {
  const size_t length = ancestor == "/" ? 0 : ancestor.size();
  if (ancestor.empty() || path.compare(0, length, ancestor, 0, length) != 0) {
    return 0;
  }
  return path.size() == length ? length : (path[length] == '/' ? length + 1 : 0);
}

// Where the names below the watched path start in path, 0 if it isn't below it.
size_t InotifyTree::findNamesBelowWatchedPath(const std::string &path) const {
  size_t names = findNamesBelow(path, mWatchedPath);
  return names < path.size() ? names : 0;
}

// The names of path from start on, last first, onto names.
static void pushNames(std::vector<std::string> &names, const std::string &path, size_t start) {
  for (size_t end = path.size(); end > start;) {
    size_t slash = path.find_last_of('/', end - 1);
    size_t name = slash == std::string::npos || slash < start ? start : slash + 1;
    if (name < end) {
      names.push_back(path.substr(name, end - name));
    }
    end = name == start ? start : name - 1;
  }
}

void InotifyTree::setExcludedPaths(const std::vector<std::string> &excludedPaths) {
  mPhysicalExclusionsLoaded = false;
  for (auto &link : mLinkNodes) {
    link.second.searched = false;
  }
  mExcludedPaths = excludedPaths;
  mExcluded = std::unordered_set<std::string>(excludedPaths.begin(), excludedPaths.end());
  mRootExcluded = mExcluded.count(mWatchedPath) > 0;
  mExcludedNames.clear();
  InotifyNode *root = mRoot.load();
  std::unordered_set<std::string> ways;
  for (const std::string &path : mExcludedPaths) {
    if (mRootExcluded) break;
    mExcludedNames.insert(path.substr(path.find_last_of('/') + 1));
    // Every directory it goes through, from the last one up to the watched path, or to one another path gave.
    const size_t names = findNamesBelowWatchedPath(path);
    for (size_t end = path.find_last_of('/'); names != 0; end = path.find_last_of('/', end - 1)) {
      const std::string way = end == 0 ? "/" : path.substr(0, end);
      if (!ways.insert(way).second) {
        break;
      }
      // The ways an update keeps are not followed again.
      auto added = mWays.insert({ way, { way, false, Directory(), {} } });
      if (added.second) {
        followWay(added.first->second, root);
      }
      if (end < names) {
        break;
      }
    }
  }
  for (auto way = mWays.begin(); way != mWays.end();) {
    if (ways.count(way->first) > 0) {
      ++way;
    } else {
      indexWay(way->second, false);
      way = mWays.erase(way);
    }
  }
}

// Puts a way in the indexes, or takes it out of them.
void InotifyTree::indexWay(Way &way, bool indexed) {
  auto change = [&way, indexed](auto &ways, const auto &key) {
    if (indexed) {
      ways[key].insert(&way);
      return;
    }
    auto found = ways.find(key);
    if (found != ways.end() && found->second.erase(&way) > 0 && found->second.empty()) {
      ways.erase(found);
    }
  };
  if (way.leads) {
    change(mWaysTo, way.directory);
  }
  for (const auto &lookup : way.lookups) {
    change(mWaysByLookup, lookup);
  }
}

// Follows a way on disk, name by name from the watched path. It leads to a directory if it never leaves the watched
// path, nor looks a name up in a directory nothing watches: one the tree rejected and has at no other path. One with
// no node yet is about to be scanned. So whatever makes it lead elsewhere changes one of its lookups, an entry of a
// watched directory or a directory that gets watched, rejected or dropped, and it is followed again then, see
// lookupChanged() and directoryChanged(). An absolute symlink stays in the watched path if it spells it as this
// watcher has it, which leads to it for as long as the watcher works.
void InotifyTree::followWay(Way &way, InotifyNode *root) {
  struct Followed {
    std::string path;
    Directory directory;
    InotifyNode *node;
    bool watched;
  };
  indexWay(way, false);
  const bool led = way.leads;
  const Directory was = way.directory;
  way.leads = true;
  way.lookups.clear();
  // The directories followed so far, the watched path first, and the names still to follow, last first.
  std::vector<Followed> followed = { { mWatchedPath, mWatchedDirectory, root, true } };
  std::vector<std::string> names;
  pushNames(names, way.path, findNamesBelow(way.path, mWatchedPath));
  for (int links = 0; way.leads && !names.empty();) {
    const std::string name = names.back();
    names.pop_back();
    if (name == ".") {
      continue;
    }
    if (name == "..") {
      followed.pop_back();
      way.leads = !followed.empty();
      continue;
    }
    const Followed in = followed.back();
    const std::string next = InotifyNode::createFullPath(in.path, name);
    way.lookups.push_back({ in.directory, name });
    struct stat file;
    if (!in.watched || lstat(next.c_str(), &file) != 0) {
      way.leads = false;
    } else if (S_ISLNK(file.st_mode)) {
      std::string linked;
      way.leads = readLinkTarget(next, linked) && ++links <= MAX_LINKS_FOLLOWED;
      const size_t start = way.leads && linked[0] == '/' ? findNamesBelow(linked, mWatchedPath) : 0;
      way.leads = way.leads && (linked[0] != '/' || start != 0);
      if (way.leads && linked[0] == '/') {
        followed.erase(followed.begin() + 1, followed.end());
      }
      if (way.leads) {
        pushNames(names, linked, start);
      }
    } else if (S_ISDIR(file.st_mode)) {
      InotifyNode *node = findNodeOf(file);
      // A directory the filter ignores isn't watched either, but the ways of the excluded paths go through it, for
      // the fewest watches: what changes in it goes unseen until the way is followed again.
      bool watched = node != NULL || in.node == NULL || !isRejected(in.node, name) || isFilterRejectedOnly(in.node, name);
      followed.push_back({ next, { file.st_dev, file.st_ino }, node, watched });
    } else {
      way.leads = false;
    }
  }
  if (way.leads) {
    way.directory = followed.back().directory;
  }
  indexWay(way, true);
  mWaysChanged = mWaysChanged || led != way.leads || (led && was != way.directory);
}

// The entries that resolving `path` from the directory `from` looks up, once each, followed as the kernel follows
// it: through every symlink, also one that leaves the watched path and leads back into it, which followWay() gives up
// on. All of them, by directory: the tree may watch one outside the watched path, at a symlink to it, and one that no
// node watches, outside the watched path or excluded, sends no event. A holder is settled again once an update
// includes a directory, see updateExcludedPaths(). At most MAX_LINK_LOOKUPS names are looked up, whatever the
// symlinks spell.
std::vector<InotifyTree::Lookup> InotifyTree::traceLinkLookups(
  const std::string &from,
  const Directory &directory,
  const std::string &path
) {
  struct Followed {
    std::string path;
    Directory directory;
  };
  std::vector<Lookup> lookups;
  // The directories followed so far, by their physical paths, and the names still to follow, last first.
  std::vector<Followed> followed = { { from, directory } };
  std::vector<std::string> names;
  pushNames(names, path, 0);
  struct stat file;
  for (int links = 0; !names.empty() && lookups.size() < MAX_LINK_LOOKUPS;) {
    const std::string name = names.back();
    names.pop_back();
    if (name == ".") {
      continue;
    }
    if (name == "..") {
      if (followed.size() > 1) {
        followed.pop_back();
        continue;
      }
      const std::string parent = getParentPath(followed.back().path);
      if (parent == followed.back().path) {
        continue;
      }
      if (lstat(parent.c_str(), &file) != 0) {
        break;
      }
      followed.back() = { parent, { file.st_dev, file.st_ino } };
      continue;
    }
    const std::string next = InotifyNode::createFullPath(followed.back().path, name);
    lookups.push_back({ followed.back().directory, name });
    std::string linked;
    if (lstat(next.c_str(), &file) != 0) {
      break;
    } else if (S_ISLNK(file.st_mode)) {
      if (!readLinkTarget(next, linked) || ++links > MAX_LINKS_FOLLOWED) {
        break;
      }
      if (linked[0] == '/') {
        if (lstat("/", &file) != 0) {
          break;
        }
        followed = { { "/", { file.st_dev, file.st_ino } } };
      }
      pushNames(names, linked, 0);
    } else if (S_ISDIR(file.st_mode)) {
      followed.push_back({ next, { file.st_dev, file.st_ino } });
    } else {
      break;
    }
  }
  std::sort(lookups.begin(), lookups.end());
  lookups.erase(std::unique(lookups.begin(), lookups.end()), lookups.end());
  return lookups;
}

// The root, also while it is being built: reached from node then, which may be NULL.
InotifyTree::InotifyNode *InotifyTree::findRoot(InotifyNode *node) {
  InotifyNode *root = mRoot.load();
  while (root == NULL && node != NULL && node->getParent() != NULL) {
    node = node->getParent();
  }
  return root != NULL ? root : node;
}

// The entry `name` of a node's directory may be another now, or its directory rejected when it wasn't, or the other
// way around: the ways that looked it up are followed again.
bool InotifyTree::lookupChanged(InotifyNode *directory, const std::string &name) {
  auto ways = mWaysByLookup.empty() ? mWaysByLookup.end() :
    mWaysByLookup.find({ { directory->getDevice(), directory->getInodeNumber() }, name });
  if (ways == mWaysByLookup.end()) {
    return false;
  }
  mLinksChanged = true;
  InotifyNode *root = findRoot(directory);
  for (Way *way : std::vector<Way *>(ways->second.begin(), ways->second.end())) {
    followWay(*way, root);
  }
  return true;
}

// A scan or a lookup found an excluded entry, with no event of its own handled for it: one dropped with a quarantined
// watch, or queued for the watch that made a marker. The directory there may be where a link held elsewhere leads.
// With excludedPath empty when the entry is excluded by another path than the tree's.
void InotifyTree::excludedEntryFound(const std::string &excludedPath) {
  if (!PHYSICAL_DIRECTORY_EXCLUSIONS || mLinkNodes.empty()) {
    return;
  }
  mLinksChanged = true;
  if (excludedPath.empty()) {
    mAllLinkRootsChanged = true;
  } else {
    mChangedLinkRoots.insert(excludedPath);
  }
}

void InotifyTree::refreshEntryLookups(InotifyNode *directory, const std::string &name) {
  queueLinksLookingUp(directory, name);
  bool exclusionLookup = lookupChanged(directory, name);
  if (!PHYSICAL_DIRECTORY_EXCLUSIONS || (mLinkNodes.empty() && mRejectedLinks.empty())) {
    return;
  }
  // A directory the filter ignores leads no symlink to an exclusion.
  Rejected exclusion = exclusionOfChild(directory, name, Link::UNKNOWN, false);
  if (exclusion == Rejected::BY_PATH && !exclusionLookup) {
    mChangedLinkRoots.insert(InotifyNode::createFullPath(directory->getFullPath(), name));
  } else {
    mAllLinkRootsChanged = mAllLinkRootsChanged || exclusionLookup || exclusion != Rejected::NO;
  }
  mLinksChanged = mLinksChanged || exclusion != Rejected::NO;
}

// A node has that directory from now on, or none does anymore: no event told what happened in it until now, or none
// will from now on, so every way that looked a name up in it is followed again. Not without a root, when the tree goes.
void InotifyTree::directoryChanged(const Directory &directory, InotifyNode *node) {
  InotifyNode *root = findRoot(node);
  std::set<Way *> ways;
  for (
    auto lookup = mWaysByLookup.lower_bound({ directory, std::string() });
    root != NULL && lookup != mWaysByLookup.end() && lookup->first.first == directory;
    ++lookup
  ) {
    ways.insert(lookup->second.begin(), lookup->second.end());
  }
  for (Way *way : ways) {
    followWay(*way, root);
  }
  mLinksChanged = mLinksChanged || !ways.empty();
}

// Whether an excluded path names `name` in parent's directory by another path than the tree's: two paths can lead to
// one directory, and the tree has it at one only. One of the ways leads to the directory of parent, or of a node above
// it, and the excluded path goes on from there by the names the tree has down to `name`: on disk those may not exist
// yet, or name another directory by now. The way is looked up once more, in case it wasn't followed again in time,
// and the node's own path has to lead to its directory too, since one that is gone may have left its inode number to
// what is on disk.
bool InotifyTree::namesThroughAlias(InotifyNode *parent, const std::string &name) {
  std::string names = name;
  for (InotifyNode *node = parent; node != NULL; node = node->getParent()) {
    auto ways = mWaysTo.find({ node->getDevice(), node->getInodeNumber() });
    if (ways != mWaysTo.end()) {
      for (const Way *way : ways->second) {
        if (
          mExcluded.count(InotifyNode::createFullPath(way->path, names)) > 0 &&
          leadsTo(way->path, true, node->getDevice(), node->getInodeNumber()) && node->leadsToItself()
        ) {
          return true;
        }
      }
    }
    names = node->getName() + "/" + names;
  }
  return false;
}

// Whether the holder's directory is physically at or below one of directories (relative to the watched path, "" for
// all of it), or above one, so that rules changed there may judge what it holds.
bool InotifyTree::leadsBelowAny(InotifyNode *holder, const std::vector<std::string> &directories) {
  std::string physical;
  if (!physicalPathOf(holder, physical)) {
    return false;
  }
  for (const std::string &directory : directories) {
    const std::string changed = directory.empty() ? mWatchedPath : InotifyNode::createFullPath(mWatchedPath, directory);
    if (directory.empty() || findNamesBelow(physical, changed) != 0 || findNamesBelow(changed, physical) != 0) {
      return true;
    }
  }
  return false;
}

// Whether an excluded path names `name` in parent's directory, or the filter ignores the directory there, which is
// recorded, see setRejected(). By the tree's own path first, which takes no lookup on disk.
// link: whether name is a symlink, if the caller knows. askFilter: false for the excluded paths only.
// throughLink, if given: set to whether the filter rejected it for where it leads, or for its physical path, which
// another symlink can change, see recheckFilteredLinks(). A scan can also ask about a physical exclusion when the
// lexical path already matches, to decide whether to report the symlink without descending into its target.
InotifyTree::Rejected InotifyTree::exclusionOfChild(InotifyNode *parent, const std::string &name, Link link,
  bool askFilter, bool *throughLink, bool *physicalPatternExclusion) {
  if (throughLink != NULL) {
    *throughLink = false;
  }
  if (mExcludedNames.count(name) > 0) {
    if (isExcluded(InotifyNode::createFullPath(parent->getFullPath(), name))) {
      return Rejected::BY_PATH;
    }
    if (namesThroughAlias(parent, name)) {
      return Rejected::BY_ALIAS;
    }
  }
  // Only asked about directories, below a parent that is watched, so not ignored.
  if (askFilter && mFilter->isActive()) {
    const std::string parentPath = parent->getFullPath();
    if (mFilter->isChildIgnored(parentPath, name, true, parent == mListedWithoutIgnoreFile)) {
      if (physicalPatternExclusion != nullptr) ignoresPhysicalChild(parent, name, link, physicalPatternExclusion);
      return Rejected::BY_FILTER;
    }
    // Git judges a directory by its physical path, which differs below a symlink: one that either path ignores isn't
    // watched, for the fewest watches.
    if (ignoresPhysicalChild(parent, name, link, physicalPatternExclusion)) {
      if (throughLink != NULL) {
        *throughLink = true;
      }
      return Rejected::BY_FILTER;
    }
  }
  return Rejected::NO;
}

bool InotifyTree::ignoresPhysicalChild(InotifyNode *parent, const std::string &name, Link link,
  bool *excludedByPatterns) {
  const bool targetIgnored = link != Link::NO &&
    leadsToIgnored(InotifyNode::createFullPath(parent->getFullPath(), name), link == Link::YES, excludedByPatterns);
  if (targetIgnored && (excludedByPatterns == nullptr || *excludedByPatterns)) return true;

  std::string physical;
  const bool physicalIgnored = physicalPathOf(parent, physical) &&
    mFilter->isDirectoryIgnored(physical, name, true, excludedByPatterns);
  return targetIgnored || physicalIgnored;
}

// The physical path of node's directory, when it differs from the tree's because node or one of its ancestors is held
// at a symlink, and is below the watched path. False otherwise.
// From the physical path the closest holder was found at, see mLinkNodes, checked to still lead to node's directory,
// and resolved again otherwise.
bool InotifyTree::physicalPathOf(InotifyNode *node, std::string &physical) {
  InotifyNode *holder = node;
  std::vector<const std::string *> names;
  for (; holder != NULL && holder->getParent() != NULL && !holder->isThroughSymlink(); holder = holder->getParent()) {
    names.push_back(&holder->getName());
  }
  if (holder == NULL || holder->getParent() == NULL) {
    return false;
  }
  auto link = mLinkNodes.find(holder);
  if (link != mLinkNodes.end() && !link->second.target.empty()) {
    physical = link->second.target;
    for (auto name = names.rbegin(); name != names.rend(); ++name) {
      physical = InotifyNode::createFullPath(physical, **name);
    }
  }
  if (physical.empty() || !leadsTo(physical, false, node->getDevice(), node->getInodeNumber())) {
    char resolved[PATH_MAX];
    if (realpath(node->getFullPath().c_str(), resolved) == NULL ||
      !leadsTo(resolved, false, node->getDevice(), node->getInodeNumber())) {
      return false;
    }
    physical = resolved;
  }
  return findNamesBelow(physical, mWatchedPath) != 0;
}

bool InotifyTree::physicalPathOf(int wd, std::string &physical) {
  InotifyNode *node = findNodeByWatchDescriptor(wd);
  return node != NULL && physicalPathOf(node, physical);
}

// Whether path is a symlink to a directory the filter ignores in the watched path, whose watches it would take all the
// same: the filter answers by paths, not by where they lead.
bool InotifyTree::leadsToIgnored(const std::string &path, bool knownLink, bool *excludedByPatterns) {
  struct stat file;
  char physical[PATH_MAX];
  if ((!knownLink && (lstat(path.c_str(), &file) != 0 || !S_ISLNK(file.st_mode))) ||
    realpath(path.c_str(), physical) == NULL) {
    return false;
  }
  const std::string target = physical;
  // Still where the symlink leads, as excludesLink() checks: one repointed meanwhile is asked about again once its
  // own event comes, see recheckFilteredLinks().
  struct stat linked;
  if (stat(path.c_str(), &linked) != 0 || !leadsTo(target, false, linked.st_dev, linked.st_ino) ||
    findNamesBelowWatchedPath(target) == 0) {
    return false;
  }
  const size_t slash = target.find_last_of('/');
  return mFilter->isDirectoryIgnored(slash == 0 ? "/" : target.substr(0, slash), target.substr(slash + 1),
    true, excludedByPatterns);
}

InotifyTree::Rejected InotifyTree::rejectionOfChild(InotifyNode *parent, const std::string &name, Link link,
  bool *physicalPatternExclusion) {
  bool throughLink = false;
  Rejected rejected = exclusionOfChild(parent, name, link, true, &throughLink, physicalPatternExclusion);
  setRejected(parent, name, rejected);
  if (throughLink) {
    mFilteredLinks[parent].insert(name);
  } else {
    eraseFromIndex(mFilteredLinks, parent, name);
  }
  return rejected;
}

// A symlink anywhere changed: what the filter rejected for where a symlink leads, and the directories held at
// symlinks, are asked about again, since the change may be on the way of any of them.
void InotifyTree::recheckFilteredLinks(EmitCreatedEvent emitCreatedEvent) {
  if (!mFilteredLinksChanged || !mFilter->isActive()) {
    mFilteredLinksChanged = false;
    return;
  }
  mFilteredLinksChanged = false;
  // Where each holder's directory physically is may have changed with the symlink, see physicalPathOf().
  for (auto &link : mLinkNodes) {
    char physical[PATH_MAX];
    if (realpath(link.first->getFullPath().c_str(), physical) != NULL &&
      leadsTo(physical, false, link.first->getDevice(), link.first->getInodeNumber())) {
      link.second.target = physical;
    }
  }
  std::vector<std::pair<int, std::string>> rejected;
  for (const auto &names : mFilteredLinks) {
    for (const std::string &name : names.second) {
      rejected.push_back({ names.first->getWatchDescriptor(), name });
    }
  }
  {
    // One pass for all of them, see applyExclusions(). Silent, like any inclusion the filter's answers make.
    Creating creating(this);
    RestorationScope restoration(this, true);
    for (const auto &name : rejected) {
      InotifyNode *parent = findNodeByWatchDescriptor(name.first);
      if (parent != NULL && isRejected(parent, name.second) && !rejectsChild(parent, name.second) &&
        parent->findDescendant(name.second) == NULL) {
        restoreRejectedChild(parent, name.second, nullptr);
      }
    }
  }
  excludeFiltered({}, emitCreatedEvent, false);
}

bool InotifyTree::rejectsChild(InotifyNode *parent, const std::string &name, Link link) {
  return rejectionOfChild(parent, name, link) != Rejected::NO;
}

bool InotifyTree::hadDirectoryAt(int wd, const std::string &name) {
  InotifyNode *parent = findNodeByWatchDescriptor(wd);
  if (parent == NULL) {
    return false;
  }
  auto skipped = mRejectedLinks.find(parent);
  return parent->findDescendant(name) != NULL || isRejected(parent, name) ||
    (skipped != mRejectedLinks.end() && skipped->second.count(name) > 0) || findSightedAt(wd, name) != NULL;
}

// The root counts as reached through a symlink, but the watched path is the directory itself.
bool InotifyTree::isHeldAtLink(int wd) {
  InotifyNode *node = findNodeByWatchDescriptor(wd);
  return node != NULL && node != mRoot.load() && node->isThroughSymlink();
}

void InotifyTree::forgetFilterRejection(InotifyNode *parent, const std::string &name) {
  if (isFilterRejectedOnly(parent, name)) {
    setRejected(parent, name, Rejected::NO);
    eraseFromIndex(mFilteredLinks, parent, name);
  }
}

// Rejected by the filter alone, not by an excluded path.
bool InotifyTree::isFilterRejectedOnly(InotifyNode *parent, const std::string &name) const {
  auto filtered = mRejectedByFilter.find(parent);
  return filtered != mRejectedByFilter.end() && filtered->second.count(name) > 0;
}

bool InotifyTree::isRejected(InotifyNode *parent, const std::string &name) const {
  for (const auto *byParent : { &mRejectedByPath, &mRejectedByAlias, &mRejectedByFilter }) {
    auto names = byParent->find(parent);
    if (names != byParent->end() && names->second.count(name) > 0) {
      return true;
    }
  }
  return false;
}

// Records whether an excluded path names `name` in parent's directory: the name is in mRejectedByPath or
// mRejectedByAlias exactly while the last answer was yes. Once the answer is another, so may be where the ways through
// that directory lead.
void InotifyTree::setRejected(InotifyNode *parent, const std::string &name, Rejected rejected) {
  const bool was = isRejected(parent, name);
  if (rejected != Rejected::BY_PATH) {
    eraseFromIndex(mRejectedByPath, parent, name);
  }
  if (rejected != Rejected::BY_ALIAS) {
    eraseFromIndex(mRejectedByAlias, parent, name);
  }
  if (rejected != Rejected::BY_FILTER) {
    eraseFromIndex(mRejectedByFilter, parent, name);
  }
  if (rejected == Rejected::BY_PATH) {
    mRejectedByPath[parent].insert(name);
  } else if (rejected == Rejected::BY_ALIAS) {
    mRejectedByAlias[parent].insert(name);
  } else if (rejected == Rejected::BY_FILTER) {
    mRejectedByFilter[parent].insert(name);
  }
  if (was != (rejected != Rejected::NO)) {
    lookupChanged(parent, name);
  }
}

// Whether ancestor is node or one of its ancestors.
bool InotifyTree::isAncestorOrSelf(InotifyNode *ancestor, InotifyNode *node) {
  for (; node != NULL; node = node->getParent()) {
    if (node == ancestor) {
      return true;
    }
  }
  return false;
}

// The tree only holds what was excluded when each directory was added, by the names and the directories on disk then.
// Once those changed for node (it moved, or a directory on another path to it did), the names rejected at or below it
// that no excluded path names anymore are watched, and the directories below it that one names now are dropped.
void InotifyTree::applyExclusions(InotifyNode *node, EmitCreatedEvent emitCreatedEvent) {
  int watchDescriptor = node->getWatchDescriptor();
  if (mFilter->isActive()) {
    // What the filter ignores where it is now goes first, so a directory it ignores isn't watched for a moment because
    // one below it is included again.
    excludeNamed(node, mExcludedNames, emitCreatedEvent);
    node = findNodeByWatchDescriptor(watchDescriptor);
    if (node == NULL) {
      return;
    }
  }
  {
    // The directories it includes again share a pass, so one marker, whatever their number: a marker each would remove
    // another one's dropped watch each time, while this one event is handled. The discards below see no node left
    // unscanned.
    Creating creating(this);
    includeRejected(node, Rejections::ALL, emitCreatedEvent);
  }
  node = findNodeByWatchDescriptor(watchDescriptor);
  if (node != NULL) {
    // The filter was asked about every directory above already, and the ones included again asked it as created.
    excludeNamed(node, mExcludedNames, emitCreatedEvent, false);
  }
}

// Asks again about the names rejected at or below node, only those rejected the way which says, and watches the ones
// no excluded path names, and the filter doesn't ignore, anymore. With emitCreatedEvent, what they hold is reported as
// created: none of it was visible before, and a watch dropped while excluded has its events dropped too.
void InotifyTree::includeRejected(InotifyNode *node, Rejections which, EmitCreatedEvent emitCreatedEvent) {
  std::vector<std::pair<InotifyNode *, std::string>> rejected;
  for (const auto *byParent : { &mRejectedByAlias, &mRejectedByPath, &mRejectedByFilter }) {
    const bool asked = which == Rejections::ALL ||
      (which == Rejections::BY_ALIAS && byParent == &mRejectedByAlias) ||
      (which == Rejections::BY_FILTER && byParent == &mRejectedByFilter);
    for (const auto &names : *byParent) {
      if (asked && isAncestorOrSelf(node, names.first)) {
        for (const std::string &name : names.second) {
          rejected.push_back({ names.first, name });
        }
      }
    }
  }
  for (const auto &name : rejected) {
    // A node that went meanwhile took its names along.
    InotifyNode *parent = name.first;
    if (
      !isRejected(parent, name.second) || rejectsChild(parent, name.second) ||
      parent->findDescendant(name.second) != NULL
    ) {
      continue;
    }
    restoreRejectedChild(parent, name.second, emitCreatedEvent);
  }
}

// A parent whose path leads elsewhere, before or once the name is looked up, has a rename still queued: the rescan
// after it finds the name there, see rescanIncomplete(). A name that went away by itself has events of its own.
void InotifyTree::restoreRejectedChild(InotifyNode *parent, const std::string &name, EmitCreatedEvent emitCreatedEvent) {
  const std::string parentPath = parent->getFullPath();
  // Rules read below it before it was rejected may have changed while nothing watched it.
  mFilter->forget(parentPath, name);
  if (!parent->leadsToItself(parentPath) ||
    (parent->createChild(parentPath, name, emitCreatedEvent) && !parent->leadsToItself(parentPath))) {
    markScanIncomplete(parent);
  }
}

// Drops the directories below node that an excluded path names, and tells whether there was one. Only one named like
// the end of an excluded path can be, so only those with one of names are looked up, unless byFilter asks about every
// one, which the filter may ignore by any name.
bool InotifyTree::excludeNamed(InotifyNode *node, const ExcludedNames &names, EmitCreatedEvent emitCreatedEvent,
  bool byFilter) {
  std::vector<int> named;
  const bool everyName = byFilter && mFilter->isActive();
  if (!names.empty() || everyName) {
    node->forEachBelow([&names, &named, everyName](InotifyNode *below) {
      if (everyName || names.count(below->getName()) > 0) {
        named.push_back(below->getWatchDescriptor());
      }
    });
  }
  bool dropped = false;
  for (int watchDescriptor : named) {
    // Unless an earlier one took it where it isn't excluded.
    InotifyNode *excluded = findNodeByWatchDescriptor(watchDescriptor);
    if (excluded != NULL && excluded->getParent() != NULL &&
      rejectsChild(excluded->getParent(), excluded->getName(), excluded->isThroughSymlink() ? Link::YES : Link::NO)) {
      discard(excluded, emitCreatedEvent);
      dropped = true;
    }
  }
  return dropped;
}

// Once a way leads elsewhere: an excluded path that named a directory by another path than the tree's may not
// anymore, wherever the change was (a symlink on its way removed or repointed, a directory on its way renamed or
// excluded), so those names are all asked about again. The others only change with the tree's own paths.
void InotifyTree::revalidateRejected(EmitCreatedEvent emitCreatedEvent) {
  InotifyNode *root = mRoot.load();
  if (!mWaysChanged || root == NULL) {
    return;
  }
  mWaysChanged = false;
  if (mRejectedByAlias.empty()) {
    return;
  }
  Creating creating(this);
  includeRejected(root, Rejections::BY_ALIAS, emitCreatedEvent);
}

void InotifyTree::loadPhysicalExclusions() {
  if (mPhysicalExclusionsLoaded) {
    return;
  }
  mPhysicalExclusionsLoaded = true;
  mPhysicalExclusionsComplete = true;
  mPhysicalExclusions.clear();
  for (const std::string &path : mExcluded) {
    struct stat file;
    char physical[PATH_MAX];
    if (path == mWatchedPath) {
      continue;
    }
    if (lstat(path.c_str(), &file) != 0) {
      mPhysicalExclusionsComplete = mPhysicalExclusionsComplete && isLastingError(errno);
    } else if (S_ISDIR(file.st_mode) && Directory(file.st_dev, file.st_ino) != mWatchedDirectory) {
      if (realpath(path.c_str(), physical) == NULL) {
        mPhysicalExclusionsComplete = mPhysicalExclusionsComplete && isLastingError(errno);
      } else if (leadsTo(physical, false, file.st_dev, file.st_ino)) {
        mPhysicalExclusions.push_back({ path, physical, { file.st_dev, file.st_ino } });
      } else {
        mPhysicalExclusionsComplete = false;
      }
    }
  }
}

// Whether the symlink at path, which leads to directory, leads into a physically excluded one. target gets the
// physical path of directory when that could be resolved, and is left alone otherwise.
bool InotifyTree::excludesLink(const std::string &path, const Directory &directory, std::string *target) {
  if (!PHYSICAL_DIRECTORY_EXCLUSIONS || mExcluded.empty()) {
    return false;
  }
  loadPhysicalExclusions();
  for (const auto &excluded : mPhysicalExclusions) {
    if (excluded.directory == directory) {
      return true;
    }
  }
  char physical[PATH_MAX];
  if ((mPhysicalExclusions.empty() && target == nullptr) || realpath(path.c_str(), physical) == NULL ||
    !leadsTo(physical, false, directory.first, directory.second)) {
    return false;
  }
  if (target != nullptr) {
    *target = physical;
  }
  for (const auto &excluded : mPhysicalExclusions) {
    if (findNamesBelow(physical, excluded.physical) != 0) {
      return true;
    }
  }
  return false;
}

// Drops node, held at a symlink, if that leads into a physically excluded directory. Do this outside scans: discard()
// can move or delete other nodes while saving their unexcluded subtrees.
bool InotifyTree::excludeLink(InotifyNode *node, EmitCreatedEvent emitCreatedEvent) {
  auto link = mLinkNodes.find(node);
  if (mExcluded.empty() || link == mLinkNodes.end() || node->getParent() == NULL) {
    return false;
  }
  Creating creating(this);
  // A lookup that fails keeps the target it last resolved to.
  std::string target;
  if (excludesLink(node->getFullPath(), { node->getDevice(), node->getInodeNumber() }, &target)) {
    mRejectedLinks[node->getParent()].insert(node->getName());
    discard(node, emitCreatedEvent);
    return true;
  }
  if (!target.empty()) {
    link->second = { std::move(target), false };
  }
  return false;
}

// Every node held at a symlink, see excludeLink(). With reconcileStale, the ones whose symlinks dangle are looked for
// below the excluded directories too: by where they last led, see findStaleLinksByTarget(), then by reading those
// directories, see findStaleLinkTargets(). A node that wasn't in any of them, with all of them read, is only looked
// for again in the ones of changedRoots, the excluded paths something may have arrived at: reading every excluded
// directory for it at each directory that leaves would take as long as they are large, with the events waiting.
bool InotifyTree::excludeLinks(
  EmitCreatedEvent emitCreatedEvent,
  bool reconcileStale,
  const std::set<std::string> &changedRoots
) {
  if (mExcluded.empty() || mLinkNodes.empty()) {
    return false;
  }
  Creating creating(this);
  loadPhysicalExclusions();
  if (mPhysicalExclusions.empty()) {
    // Nothing to exclude by yet. A link whose target couldn't be resolved when it was watched is asked again, for
    // an excluded directory that arrives later.
    for (auto &link : mLinkNodes) {
      if (link.second.target.empty()) {
        excludesLink(link.first->getFullPath(), { link.first->getDevice(), link.first->getInodeNumber() },
          &link.second.target);
      }
    }
    return false;
  }
  std::vector<int> links;
  for (const auto &link : mLinkNodes) {
    links.push_back(link.first->getWatchDescriptor());
  }
  std::map<Directory, int> stale;
  std::map<Directory, int> searched;
  bool dropped = false;
  for (int wd : links) {
    InotifyNode *node = findNodeByWatchDescriptor(wd);
    if (node == NULL || node->getParent() == NULL || !node->isThroughSymlink()) {
      continue;
    }
    if (excludeLink(node, emitCreatedEvent)) {
      dropped = true;
      continue;
    }
    auto link = mLinkNodes.find(node);
    if (reconcileStale && link != mLinkNodes.end() && node->isAtStaleLink()) {
      (link->second.searched ? searched : stale).emplace(Directory(node->getDevice(), node->getInodeNumber()), wd);
    }
  }
  const size_t staleCount = stale.size() + searched.size();
  findStaleLinksByTarget(stale, emitCreatedEvent);
  findStaleLinksByTarget(searched, emitCreatedEvent);
  bool allRead = mPhysicalExclusionsComplete;
  for (const PhysicalExclusion &excluded : mPhysicalExclusions) {
    if (!stale.empty()) {
      allRead = findStaleLinkTargets(excluded, stale, emitCreatedEvent) && allRead;
    }
    if (!searched.empty() && changedRoots.count(excluded.path) > 0) {
      findStaleLinkTargets(excluded, searched, emitCreatedEvent);
    }
  }
  // After a read that failed, they are looked for again.
  for (const auto &link : allRead ? stale : std::map<Directory, int>()) {
    InotifyNode *node = findNodeByWatchDescriptor(link.second);
    auto known = node == NULL ? mLinkNodes.end() : mLinkNodes.find(node);
    if (known != mLinkNodes.end()) {
      known->second.searched = true;
    }
  }
  return dropped || stale.size() + searched.size() != staleCount;
}

// Drops the node with watchDescriptor, held at a symlink that dangles, if path is where its directory is now and is
// physically inside excluded. Every name may have moved since its lookup: the excluded spelling, the containment of
// path and the watch that still has the stale link are all checked again here, whatever led the caller to path.
bool InotifyTree::discardStaleLinkAt(
  const PhysicalExclusion &excluded,
  const std::string &path,
  const Directory &identity,
  int watchDescriptor,
  EmitCreatedEvent emitCreatedEvent
) {
  InotifyNode *holder = findNodeByWatchDescriptor(watchDescriptor);
  char physical[PATH_MAX];
  if (holder == NULL || holder->getParent() == NULL ||
    Directory(holder->getDevice(), holder->getInodeNumber()) != identity ||
    !leadsTo(path, false, identity.first, identity.second) || !holder->isAtStaleLink() ||
    !leadsTo(excluded.path, false, excluded.directory.first, excluded.directory.second) ||
    !leadsTo(excluded.physical, false, excluded.directory.first, excluded.directory.second) ||
    realpath(path.c_str(), physical) == NULL || path != physical) {
    return false;
  }
  mRejectedLinks[holder->getParent()].insert(holder->getName());
  discard(holder, emitCreatedEvent);
  return true;
}

// A directory that arrives at an excluded path, or below one, usually keeps the names it had below what moved: the
// tail of where a dangling link last led is tried below each excluded directory, from the last name up. That takes
// only the right to search those directories, where findStaleLinkTargets() has to read them, and no listing. A tail
// that names another directory, or none, costs one failed lookup.
void InotifyTree::findStaleLinksByTarget(std::map<Directory, int> &stale, EmitCreatedEvent emitCreatedEvent) {
  for (auto link = stale.begin(); link != stale.end();) {
    InotifyNode *holder = findNodeByWatchDescriptor(link->second);
    auto known = holder == NULL ? mLinkNodes.end() : mLinkNodes.find(holder);
    const std::string target = known == mLinkNodes.end() ? "" : known->second.target;
    bool dropped = false;
    for (size_t tail = target.find_last_of('/'); !dropped && tail != std::string::npos && tail + 1 < target.size();
      tail = tail == 0 ? std::string::npos : target.find_last_of('/', tail - 1)) {
      for (const PhysicalExclusion &excluded : mPhysicalExclusions) {
        const std::string path = (excluded.physical == "/" ? "" : excluded.physical) + target.substr(tail);
        if (discardStaleLinkAt(excluded, path, link->first, link->second, emitCreatedEvent)) {
          dropped = true;
          break;
        }
      }
    }
    link = dropped ? stale.erase(link) : std::next(link);
  }
}

// An arriving excluded subtree may contain the target of a link which the arrival itself left dangling.
// Look for those directories by identity without descending through symlinks or holding a descriptor per node.
// Whether every directory there was read, or can't be: one that went meanwhile holds nothing, and one that may not be
// read stays that way as far as events tell, with findStaleLinksByTarget() left to look below it. Not when the
// read failed for lack of a descriptor, say.
bool InotifyTree::findStaleLinkTargets(
  const PhysicalExclusion &excluded,
  std::map<Directory, int> &stale,
  EmitCreatedEvent emitCreatedEvent
) {
  std::vector<std::pair<std::string, Directory>> pending = { { excluded.physical, excluded.directory } };
  std::set<Directory> visited;
  bool allRead = true;
  while (!pending.empty() && !stale.empty()) {
    auto entry = std::move(pending.back());
    pending.pop_back();
    const auto &path = entry.first;
    const auto &identity = entry.second;
    if (visited.count(identity) > 0) {
      continue;
    }
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1) {
      allRead = allRead && isLastingError(errno);
      continue;
    }
    struct stat opened;
    if (fstat(fd, &opened) != 0 || Directory(opened.st_dev, opened.st_ino) != identity) {
      allRead = false;
      close(fd);
      continue;
    }
    visited.insert(identity);
    auto found = stale.find(identity);
    if (found != stale.end() && discardStaleLinkAt(excluded, path, identity, found->second, emitCreatedEvent)) {
      stale.erase(found);
    }
    if (stale.empty()) {
      close(fd);
      break;
    }
    DIR *children = fdopendir(fd);
    if (children == NULL) {
      allRead = false;
      close(fd);
      continue;
    }
    errno = 0;
    while (const dirent *child = readdir(children)) {
      if (child->d_type != DT_DIR && child->d_type != DT_UNKNOWN) continue;
      const std::string name = child->d_name;
      struct stat file;
      if (name == "." || name == "..") continue;
      if (fstatat(fd, child->d_name, &file, AT_SYMLINK_NOFOLLOW) != 0) {
        allRead = allRead && isLastingError(errno);
      } else if (S_ISDIR(file.st_mode)) {
        pending.push_back({ InotifyNode::createFullPath(path, name), { file.st_dev, file.st_ino } });
      }
      errno = 0;
    }
    allRead = allRead && errno == 0;
    closedir(children);
  }
  return allRead;
}

// Looks the skipped symlinks up again, each watched if it no longer leads into an excluded directory.
void InotifyTree::includeLinks(EmitCreatedEvent emitCreatedEvent) {
  if (mRejectedLinks.empty()) {
    return;
  }
  if (mDeferred || !mChangedEntries.empty()) {
    // Give any pending scans and entries a chance to install the directory at its own entry first: the symlinks are
    // looked up once they are done, see revalidateLinks().
    mLinksAwaitScans = true;
    if (mCurrentUpdate) {
      mLinkUpdate = mCurrentUpdate;
    }
    return;
  }
  const auto rejected = mRejectedLinks;
  Creating creating(this);
  for (const auto &names : rejected) {
    InotifyNode *parent = names.first;
    for (const auto &name : names.second) {
      auto current = mRejectedLinks.find(parent);
      if (current != mRejectedLinks.end() && current->second.count(name) > 0 && !parent->findDescendant(name)) {
        restoreRejectedChild(parent, name, emitCreatedEvent);
      }
    }
  }
}

void InotifyTree::revalidateLinks(bool unknownMoveDestination, EmitCreatedEvent emitCreatedEvent) {
  settleChangedLinks(emitCreatedEvent);
  const bool sweep = unknownMoveDestination || mLinksChanged;
  const bool scansDone = mLinksAwaitScans && !mDeferred && mChangedEntries.empty();
  if (!sweep && !scansDone) {
    return;
  }
  if (sweep) {
    // Paired moves only need this work when they change an excluded name, a lookup to it, or a link entry. An
    // unmatched departure could have taken a target into a subtree whose contents aren't watched.
    std::set<std::string> changedRoots;
    changedRoots.swap(mChangedLinkRoots);
    if (mAllLinkRootsChanged) {
      for (auto &link : mLinkNodes) {
        link.second.searched = false;
      }
    }
    bool reconcileStale = unknownMoveDestination || mAllLinkRootsChanged || !changedRoots.empty();
    mLinksChanged = false;
    mAllLinkRootsChanged = false;
    excludeLinks(emitCreatedEvent, reconcileStale, changedRoots);
    if (!mRejectedLinks.empty()) {
      revalidateRejected(emitCreatedEvent);
    }
  }
  if (scansDone) {
    // A removal of exclusions must wait for these watches just as it waits for the own-entry scans. Released here
    // also when no skipped symlink is left to look up.
    mLinksAwaitScans = false;
    mCurrentUpdate = std::move(mLinkUpdate);
    RestorationScope restoration(this, (bool)mCurrentUpdate);
    includeLinks(mCurrentUpdate ? nullptr : emitCreatedEvent);
    mCurrentUpdate.reset();
  } else {
    includeLinks(emitCreatedEvent);
  }
}

std::string InotifyTree::getParentPath(const std::string &filePath) {
  std::string directory;
  uint32_t location = filePath.find_last_of("/");
  directory = location == 0 ? "/" : filePath.substr(0, location);
  return directory;
}

uint64_t InotifyTree::adoptionOf(const InotifyNode *node) const {
  auto adoption = mAdoptions.find(node);
  return adoption == mAdoptions.end() ? 0 : adoption->second;
}

// An unscanned ancestor can still be responsible for installing this watch. It can also be
// attached through a symlink, so look for its inode as well as the spelling held in the tree.
void InotifyTree::collectPendingAncestors(std::string path, std::unordered_set<uint64_t> &ancestors) {
  while (path != mWatchedPath) {
    InotifyNode *node = findNodeAtTreePath(path);
    if (!node || !node->awaitsScan()) node = findNodeByPath(path);
    if (node && node->awaitsScan()) {
      ancestors.insert(adoptionOf(node));
      return;
    }
    if (path == "/") break;
    auto parentPath = getParentPath(path);
    if (!mChangedEntries.empty()) {
      auto parent = findNodeAtTreePath(parentPath);
      auto alias = findAttachedAlias(parentPath);
      auto name = path.substr(path.rfind('/') + 1);
      for (ChangedEntry &entry : mChangedEntries) {
        if ((entry.parent == parent || entry.parent == alias) && entry.name == name) {
          entry.update = mCurrentUpdate;
          mCurrentUpdate->applied = false;
        }
      }
    }
    path = parentPath;
  }
}

void InotifyTree::pruneExcludedRoot(InotifyNode *root) {
  mExcluding = true;
  root->removeChildren();
  mExcluding = false;
  mScanReports.erase(root->getWatchDescriptor());
  mIncompleteScans.erase(root);
  mUnscannedRestorations.erase(root);
  mRejectedByPath.erase(root);
  mRejectedByAlias.erase(root);
  mRejectedByFilter.erase(root);
  mFilteredLinks.erase(root);
  mRejectedLinks.erase(root);
  mRetries.clear();
  mSightedBehindMarker.clear();
  mLinksToSettle.clear();
  mPhysicalExclusions.clear();
  mFilter->forgetSeenKinds();
  cancelFound();
}

void InotifyTree::refreshRestoredRootRules() {
  mFilter->forgetUnwatchedDirectoryRules();
  const std::string directory = mFilter->infoExcludeDirectory();
  if (directory != mWatchedPath) {
    if (findNamesBelowWatchedPath(directory) == 0) return;
    for (std::string ancestor = directory; ancestor != mWatchedPath; ancestor = getParentPath(ancestor)) {
      if (isExcluded(ancestor)) return;
    }
    if (mFilter->isDirectoryIgnored(getParentPath(directory), directory.substr(directory.rfind('/') + 1), true)) {
      return;
    }
    struct stat status;
    if (stat(directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) ||
        excludesLink(directory, { status.st_dev, status.st_ino }, nullptr)) {
      return;
    }
  }
  mFilter->refreshUnwatchedInfoExclude();
}

std::future<bool> InotifyTree::updateExcludedPaths(
  const std::vector<std::string> &excludedPaths,
  EmitCreatedEvent emitCreatedEvent
) {
  mCurrentUpdate = std::make_shared<UpdateCompletion>();
  auto completion = mCurrentUpdate->done.get_future();
  std::vector<std::string> removedExcludedPaths;
  std::unordered_set<std::string> newExcludedPaths(excludedPaths.begin(), excludedPaths.end());
  const bool wasRootExcluded = mRootExcluded;
  const bool rootExcluded = newExcludedPaths.count(mWatchedPath) > 0;
  InotifyNode *root = mRoot.load();

  if (root == nullptr || rootExcluded) {
    setExcludedPaths(excludedPaths);
    if (root != nullptr && !wasRootExcluded) pruneExcludedRoot(root);
    mCurrentUpdate.reset();
    return completion;
  }

  for (auto excludedPath : mExcludedPaths) {
    if (newExcludedPaths.find(excludedPath) == newExcludedPaths.end()) {
      removedExcludedPaths.push_back(excludedPath);
    }
  }

  // Keep the old exclusions while a previous move scans its contents. Its visible entries still
  // need CREATED, while an explicit re-inclusion must install its own subtree silently.
  if ((!mFound.empty() || !mChangedEntries.empty()) && !removedExcludedPaths.empty()) {
    std::unordered_set<uint64_t> ancestors;
    for (const std::string &path : removedExcludedPaths) collectPendingAncestors(path, ancestors);
    for (Found &found : mFound) {
      if (ancestors.count(found.adoption)) {
        found.update = mCurrentUpdate;
        mCurrentUpdate->applied = false;
      }
    }
    if (!mCurrentUpdate->applied) {
      mCurrentUpdate.reset();
      return completion;
    }
  }

  if (wasRootExcluded) {
    // The scan replaces events queued while the root was excluded. Later events cover changes during the scan.
    mSuppressedRootThrough = queuedThrough();
    emitCreatedEvent = nullptr;
  }
  setExcludedPaths(excludedPaths);
  if (wasRootExcluded) refreshRestoredRootRules();

  {
    {
      // The directories found again share a pass, so one marker, whatever the number of paths: a marker per path would
      // remove another path's dropped watch each time, under the lock that keeps the event loop from reading them.
      Creating creating(this);
      RestorationScope restoration(this, true);
      if (wasRootExcluded) {
        const std::string fullPath = root->getFullPath();
        if (!root->leadsToItself(fullPath)) {
          setError(ROOT_CHANGED_ERROR);
        } else if (!root->scan(fullPath, nullptr)) {
          setError({"Could not scan watched directory: " + fullPath});
        }
      } else {
        includeRejected(root, Rejections::ALL);
      }
    }
    // Every excluded path is asked about, not only the new ones: one that stays may lead where it didn't, now that
    // the paths that are gone are watched again.
    mExcluding = true;
    // The filter's answers didn't change with the paths: excludeFiltered() follows them.
    bool dropped = excludeNamed(root, mExcludedNames, emitCreatedEvent, false);
    // Every excluded directory is read for the dangling links: setExcludedPaths() made all of them unsearched.
    dropped = excludeLinks(emitCreatedEvent, true, {}) || dropped;
    mExcluding = false;
    if (!removedExcludedPaths.empty()) {
      // What a directory included again holds may have changed while nothing watched it, on the way of a holder too.
      for (const auto &way : mLinkWays) {
        InotifyNode *holder = findNodeByWatchDescriptor(way.first);
        if (holder != NULL) {
          mLinksToSettle.insert({ holder->getDevice(), holder->getInodeNumber() });
        }
      }
      settleChangedLinks(emitCreatedEvent);
    }
    if (dropped || wasRootExcluded) {
      // What the directories just dropped no longer let an excluded path name, like the paths included again above.
      Creating creating(this);
      RestorationScope restoration(this, true);
      includeRejected(root, Rejections::ALL);
    }
    RestorationScope restoration(this, true);
    includeLinks(nullptr);
  }
  mCurrentUpdate.reset();
  return completion;
}

// The filter's answers changed (its patterns or an ignore file did) below directories, relative to the watched path,
// "" for all of it: what it ignores there now is dropped. And the directories held at symlinks anywhere, whose answer
// depends on where they lead. The excluded paths, and the symlinks they exclude, didn't change.
// holderSubtrees: also every directory below each holder, which can be judged by its physical path, below a directory
// whose rules changed; only the holders themselves when only a symlink changed.
void InotifyTree::excludeFiltered(const std::vector<std::string> &directories, EmitCreatedEvent emitCreatedEvent,
  bool holderSubtrees) {
  InotifyNode *root = mRoot.load();
  if (root == NULL) {
    return;
  }
  // By watch descriptor, since dropping one directory may take another along.
  std::vector<int> nodes;
  for (const std::string &directory : directories) {
    InotifyNode *node = directory.empty() ? root : root->findDescendant(directory);
    if (node != NULL) {
      nodes.push_back(node->getWatchDescriptor());
    }
  }
  std::vector<int> links;
  for (const auto &link : mLinkNodes) {
    links.push_back(link.first->getWatchDescriptor());
  }
  mExcluding = true;
  for (int watchDescriptor : nodes) {
    InotifyNode *node = findNodeByWatchDescriptor(watchDescriptor);
    if (node != NULL) {
      excludeNamed(node, mExcludedNames, emitCreatedEvent);
    }
  }
  for (int watchDescriptor : links) {
    InotifyNode *node = findNodeByWatchDescriptor(watchDescriptor);
    if (node != NULL && node->getParent() != NULL &&
      rejectsChild(node->getParent(), node->getName(), Link::YES)) {
      discard(node, emitCreatedEvent);
    } else if (node != NULL && holderSubtrees && leadsBelowAny(node, directories)) {
      excludeNamed(node, mExcludedNames, emitCreatedEvent);
    }
  }
  mExcluding = false;
}

// Every name the filter rejected is asked about again, and the ones it no longer ignores, by the rules it applied
// or the ones in force, are watched without reporting what they hold, like the paths an update includes again. As
// many as the filter rejected, wherever they moved meanwhile.
void InotifyTree::includeFiltered() {
  InotifyNode *root = mRoot.load();
  if (root == NULL) {
    return;
  }
  Creating creating(this);
  RestorationScope restoration(this, true);
  includeRejected(root, Rejections::BY_FILTER);
  const auto unscanned = mUnscannedRestorations;
  for (InotifyNode *node : unscanned) {
    if (mUnscannedRestorations.count(node) && node->leadsToItself()) {
      node->scan(node->getFullPath(), nullptr, true);
    }
  }
}

#ifdef NSFW_TEST_SLOW_1
static bool signalRegistration(const std::string &path) {
  int signal = open(path.c_str(), O_WRONLY | O_APPEND | O_NOFOLLOW | O_NONBLOCK);
  if (signal == -1) return false;
  ssize_t written = write(signal, "1", 1);
  close(signal);
  return written == 1;
}
#endif

// A node's directory, opened by its path once its watch is added: its identity is then checked, and it's listed, with
// one lookup of the path instead of two. Opened after the watch, for a filesystem that lists only the entries a directory
// held when it was opened (btrfs does). Closed once listed, or on any way out of InotifyNode::start().
struct InotifyTree::DirectoryDescriptor {
  int descriptor = -1;

  DirectoryDescriptor() = default;
  DirectoryDescriptor(const DirectoryDescriptor &) = delete;
  DirectoryDescriptor &operator=(const DirectoryDescriptor &) = delete;
  ~DirectoryDescriptor() { close(); }

  // follow: for a node known by where its path leads, the root or one held through a symlink. Otherwise O_NOFOLLOW: a
  // symlink found there is left to lstat(), as anything else that keeps it from being opened is.
  bool open(const std::string &path, struct stat &file, bool follow) {
    descriptor = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | (follow ? 0 : O_NOFOLLOW) | O_CLOEXEC);
    if (descriptor != -1 && fstat(descriptor, &file) != 0) {
      close();
    }
    return descriptor != -1;
  }
  void close() {
    if (descriptor != -1) {
      ::close(descriptor);
      descriptor = -1;
    }
  }
};

char *InotifyTree::listingBuffer() {
  if (!mListingBuffer) {
    mListingBuffer.reset(new char[LISTING_BUFFER_SIZE]);
  }
  return mListingBuffer.get();
}

/**
 * InotifyNode ---------------------------------------------------------------------------------------------------------
 */
InotifyTree::InotifyNode::InotifyNode(
  InotifyTree *tree,
  InotifyNode *parent,
  std::string name,
  Directory directory,
  bool throughSymlink
):
  mName(std::move(name)),
  mParent(parent),
  mTree(tree),
  mDevice(directory.first),
  mInodeNumber(directory.second),
  mWatchDescriptorInitialized(false),
  mAlive(false),
  mRegistrationChanged(false),
  mFoundAgain(false),
  mFoundByExclusionUpdate(false),
  mThroughSymlink(throughSymlink) {}

bool InotifyTree::InotifyNode::start(const std::string &fullPath, EmitCreatedEvent emitCreatedEvent) {
  mTree->mNodesByDirectory.insert(this);
  if (mParent == NULL) {
    mTree->mPathsOfTopNodes[this] = fullPath;
  }

  #ifdef NSFW_TEST_SLOW_1
    if (mName == "nsfw-test-changing-link") signalRegistration(mTree->mWatchedPath + ".acquiring");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  #endif

#ifdef __linux__
  DirectoryDescriptor opened;
  DirectoryDescriptor *listed = &opened;
#else
  // Listed by its path: reading a directory from a descriptor takes getdents64.
  DirectoryDescriptor *listed = nullptr;
#endif
  if (!inotifyInit(fullPath, listed)) {
    return false;
  }

  if (mFoundAgain) {
    mFoundByExclusionUpdate = mTree->mRestoringExclusions;
    uint64_t adoption = ++mTree->mLastAdoption;
    mTree->mAdoptions[this] = adoption;
    mTree->mFound.push_back({ adoption, mTree->mCurrentUpdate, mWatchDescriptor, emitCreatedEvent });
  } else if (!scan(fullPath, emitCreatedEvent, false, false, listed)) {
    return false;
  }
  mAlive = true;
  return true;
}

// Adds a child for each directory in this one, false if it can't be read. A rescan only adds the ones it has no child
// for: replacing the others is up to the events still queued for them. It reports what the directories it adds hold
// as created, since a creation still queued for one of them finds it watched already, but not the directories
// themselves, which the scan it completes or their own events report. That can report again what a directory that
// moved here holds, which beats losing what was created in it. A rescan reports its own entries too with reportEntries,
// for a directory found again whose first scan didn't run, see settleFound().
// fullPath: this node's. Creating a child moves no node, so it holds for the whole scan.
// opened: its directory, listed instead of its path when open, and closed before any child is created.
bool InotifyTree::InotifyNode::scan(const std::string &fullPath, EmitCreatedEvent emitCreatedEvent, bool rescan,
  bool reportEntries, DirectoryDescriptor *opened) {
  if (mTree->isRootExcluded()) return true;
  // The directories found again wait for the whole scan, see settleFound(), and the physical exclusions are resolved
  // once for its symlinks, see loadPhysicalExclusions().
  InotifyTree::Creating creating(mTree);
  // What it reports can't be told from its IN_CREATE where a rename may have put another directory at its path.
  const bool reportEntry = !rescan || reportEntries;
  // Only reporting or replacing a previously rejected symlink needs ordinary files. Filtering while listing keeps
  // those entries out of the listing's allocations and its locale-ordered sort.
  const bool listsFiles = (emitCreatedEvent && reportEntry) || mTree->mRejectedLinks.count(this) > 0;
  // To judge its children, the filter needn't open a .gitignore the listing doesn't name, where the listing can be
  // trusted: on the watched path's filesystem, when that is a local one.
  const bool notesIgnoreFile = mTree->mFilter->respectsGitignore() && mTree->mListsWhatLookupsFind &&
    mDevice == mTree->mWatchedDirectory.first;
  DirectoryListing listing;
  // Only a listing from the descriptor notes a .gitignore: without one, its judgments read it as ever.
  bool listedByDescriptor = false;
#ifdef __linux__
  if (opened != nullptr && opened->descriptor != -1) {
    listedByDescriptor = true;
    listing.countOrError = readDirectory(opened->descriptor, mTree->listingBuffer(), LISTING_BUFFER_SIZE, listsFiles,
      notesIgnoreFile, listing);
    const int error = errno;
    opened->close();
    errno = error;
  } else
#endif
  {
    listing.countOrError = scandir(fullPath.c_str(), &listing.entries, listsFiles ? isChildEntry : mayBeDirectory,
      alphasort);
  }
  if (listing.countOrError < 0) {
    if (mTree->recordFilterScanFailure(errno, fullPath)) mTree->mUnscannedRestorations.insert(this);
    return false;
  }
#ifdef NSFW_TEST_SLOW_1
  {
    const std::string hold = mTree->mWatchedPath +
      (mTree->mCheckingFilterReload ? ".nsfw-test-listed-" : ".nsfw-test-scan-listed-") + mName;
    if (signalTestHold(hold)) {
      for (int i = 0; i < 3000 && access(hold.c_str(), F_OK) == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
  }
#endif
  mTree->mUnscannedRestorations.erase(this);
  // Its watch came before the listing: a .gitignore created since queues an event that has it read.
  InotifyTree::ListingWithoutIgnoreFile listedWithoutIgnoreFile(mTree,
    notesIgnoreFile && listedByDescriptor && !listing.namesIgnoreFile ? this : nullptr);

  uint64_t reportedUntil = 0;
  if (emitCreatedEvent && reportEntry && listing.countOrError > 0 && mWatchDescriptorInitialized &&
    !mTree->isRootExcluded() && leadsToItself(fullPath)) {
    reportedUntil = mTree->queuedThrough();
  }

  for (int i = 0; i < listing.countOrError; ++i) {
    std::string fileName = listing.name(i);

    unsigned char type = listing.type(i);
    if (!mTree->mExcluded.empty() && mTree->isExcluded(createFullPath(fullPath, fileName))) {
      if (type == DT_DIR || type == DT_LNK || type == DT_UNKNOWN) {
        mTree->setRejected(this, fileName, Rejected::BY_PATH);
        mTree->excludedEntryFound(createFullPath(fullPath, fileName));
      }
      continue;
    }
    if (rescan && findChild(fileName) != NULL) {
      continue;
    }

    if (createChild(fullPath, fileName, emitCreatedEvent, reportEntry, reportedUntil, type) &&
      (type == DT_DIR || type == DT_LNK || type == DT_UNKNOWN)) {
      // It went away since it was listed, see InotifyTree::rescanIncomplete().
      mTree->markScanIncomplete(this);
    }
  }
  mChildren.shrink_to_fit();

  return true;
}

InotifyTree::InotifyNode::~InotifyNode() {
  // On shutdown the descriptor releases every watch and the indexes die with the tree.
  if (mTree->mStopping) {
    for (InotifyNode *child : mChildren) delete child;
    return;
  }
  if (mTree->needsEntryRetry()) {
    auto &entries = mTree->mChangedEntries;
    entries.erase(std::remove_if(entries.begin(), entries.end(), [this](const ChangedEntry &entry) {
      return entry.parent == this;
    }), entries.end());
  }
  mTree->mNodesByDirectory.erase(this);
  mTree->mIncompleteScans.erase(this);
  mTree->mUnscannedRestorations.erase(this);
  mTree->mRejectedByPath.erase(this);
  mTree->mRejectedByAlias.erase(this);
  mTree->mRejectedByFilter.erase(this);
  mTree->mFilteredLinks.erase(this);
  mTree->mRejectedLinks.erase(this);
  mTree->mLinkNodes.erase(this);
  mTree->mAdoptions.erase(this);
  mTree->mReplacementQueuedThrough.erase(this);

  if (mWatchDescriptorInitialized) {
    mTree->removeNodeReferenceByWD(mWatchDescriptor, this);
  }

  if (mParent == NULL) {
    mTree->mPathsOfTopNodes.erase(this);
  }

  removeChildren();
}

void InotifyTree::InotifyNode::removeChildren() {
  // Keep the remaining children in name order without moving them as each watch is dropped.
  for (InotifyNode *&child : mChildren) {
    delete child;
    child = nullptr;
  }
  mChildren.clearAndFree();
}

InotifyTree::InotifyNode::Children::iterator InotifyTree::InotifyNode::childPlace(std::string_view name) {
  return std::lower_bound(mChildren.begin(), mChildren.end(), name,
    [](const InotifyNode *child, std::string_view name) { return child == nullptr || child->mName < name; });
}

InotifyTree::InotifyNode *InotifyTree::InotifyNode::findChild(std::string_view name) {
  auto place = childPlace(name);
  return place != mChildren.end() && (*place)->mName == name ? *place : NULL;
}

// Every child node is made here: by the scan of a new node, for a directory created or moved in after start(), and for
// a path updateExcludedPaths() includes again. Excluded paths, files and directories already watched (through a
// symlink) are skipped.
// Returns whether name went away before a node could watch it.
// type: the entry's d_type as a scan listed it.
// One that is neither a directory nor a symlink isn't looked up: a directory that takes its name afterwards has its
// IN_CREATE or IN_MOVED_TO queued, since this node already watches. Two cases differ from looking it up: a symlink to a
// directory that replaces it after it was listed isn't watched, as one created after the scan isn't, and neither is a
// directory a filesystem lists as something else (a faulty FUSE daemon, a corrupted entry).
bool InotifyTree::InotifyNode::createChild(const std::string &fullPath, const std::string &name,
  EmitCreatedEvent emitCreatedEvent, bool reportEntry, uint64_t reportedUntil, unsigned char type) {
  if (mTree->isRootExcluded()) return false;
  if (mFoundAgain) {
    // Not scanned until the marker of its pass, see InotifyTree::settleFound(): that scan finds name. A child found
    // again before it would share its pass, and the events of this node's old watch that tell where the child went
    // (into an excluded directory, say) are dropped until that marker.
    mFoundByExclusionUpdate = mFoundByExclusionUpdate || mTree->mRestoringExclusions;
    return false;
  }
  InotifyTree::Creating creating(mTree);
  std::string path = createFullPath(fullPath, name);
  // Zeroed: an entry that isn't looked up is then neither a symlink nor a directory.
  struct stat file = {};
  const bool listedAsOther = type != DT_UNKNOWN && type != DT_DIR && type != DT_LNK;
  int lookupError = listedAsOther ? 0 : (lstat(path.c_str(), &file) < 0 ? errno : 0);
  bool throughSymlink = lookupError == 0 && S_ISLNK(file.st_mode);
  const int targetError = throughSymlink && stat(path.c_str(), &file) != 0 ? errno : 0;
  bool directory = lookupError == 0 && targetError == 0 && S_ISDIR(file.st_mode);
  if (mTree->recordFilterScanFailure(lookupError ? lookupError : targetError, path)) {
    mTree->setRejected(this, name, Rejected::BY_FILTER);
  }
  const bool reportSymlinkEntry = emitCreatedEvent && reportEntry && throughSymlink &&
    mTree->mFilter->respectsGitignore();
  bool physicalPatternExclusion = false;
  const Rejected rejected = directory ? mTree->rejectionOfChild(this, name,
    throughSymlink ? Link::YES : Link::NO, reportSymlinkEntry ? &physicalPatternExclusion : nullptr) : Rejected::NO;
  if (rejected != Rejected::NO) {
    eraseFromIndex(mTree->mRejectedLinks, this, name);
    // Only an excluded path can lead a symlink elsewhere into it, see excludesLink(): not a directory only ignored.
    if (rejected != Rejected::BY_FILTER) {
      mTree->excludedEntryFound(mTree->isExcluded(path) ? path : "");
    }
  }
  const bool reportRejectedLink = reportSymlinkEntry && rejected == Rejected::BY_FILTER && !physicalPatternExclusion;
  if (emitCreatedEvent && reportEntry && (rejected == Rejected::NO || reportRejectedLink)) {
    // A symlink entry can be reported even when its target is pruned. If it disappeared, use the scan's type.
    PathFilter::Kind kind = PathFilter::Kind::UNKNOWN;
    if (lookupError == 0) {
      kind = directory && !throughSymlink ? PathFilter::Kind::DIRECTORY : PathFilter::Kind::FILE;
    } else if (type != DT_UNKNOWN) {
      kind = type == DT_DIR ? PathFilter::Kind::DIRECTORY : PathFilter::Kind::FILE;
    }
    emitCreatedEvent(fullPath, name, kind);
    if (reportedUntil != 0) {
      ScanReports &reports = mTree->mScanReports[mWatchDescriptor];
      reports.names.insert(name);
      reports.untilBytes = std::max(reports.untilBytes, reportedUntil);
    }
  }
  if (rejected != Rejected::NO) return false;

  std::string linkTarget;
  if (directory && throughSymlink && mTree->excludesLink(path, { file.st_dev, file.st_ino }, &linkTarget)) {
    mTree->mRejectedLinks[this].insert(name);
    return false;
  }
  if (directory || !throughSymlink) {
    eraseFromIndex(mTree->mRejectedLinks, this, name);
  }
  // Before the directory one leads to is scanned: what that scan finds may be spelled through it.
  if (throughSymlink && mTree->mLinkFound) mTree->mLinkFound(fullPath, name);
  if (lookupError != 0) {
    return lookupError == ENOENT || lookupError == ENOTDIR;
  }
  if (!directory) {
    return false;
  }

  // The directory is reserved before the child scans its contents, so a symlink back to it is not watched again. A
  // directory another node holds may have moved here, see InotifyTree::sight().
  const Directory identity = { file.st_dev, file.st_ino };
  if (mTree->mNodesByDirectory.find(identity) != nullptr) {
    mTree->sight(this, fullPath, name, file, throughSymlink);
    return false;
  }

  // A directory renamed over an empty one replaces it. The replaced one's node would be left behind with its inode
  // indexed, and its IN_DELETE_SELF would remove the new child by name.
  uint64_t replacedAfterBytes = 0;
  if (removeChild(name)) {
    mTree->mFilter->forget(fullPath, name);
    replacedAfterBytes = mTree->queuedThrough();
  }

  auto child = std::make_unique<InotifyNode>(mTree, this, name, identity, throughSymlink);

  if (child->start(path, emitCreatedEvent)) {
    if (replacedAfterBytes != 0) mTree->mReplacementQueuedThrough.emplace(child.get(), replacedAfterBytes);
    adopt(child.get());
    InotifyNode *startedChild = child.release();
    if (PHYSICAL_DIRECTORY_EXCLUSIONS && throughSymlink) {
      // Also with no excluded path yet: once the symlink dangles, where it led can't be asked anymore, and a later
      // update may exclude where its directory went. One lookup for each directory held at a symlink. Allocated: a
      // PATH_MAX buffer would stay in this frame through the scan of every directory below, on a thread stack that
      // may be 128 KiB (musl).
      std::unique_ptr<char, decltype(&free)> physical(linkTarget.empty() ? realpath(path.c_str(), NULL) : NULL, &free);
      if (physical && leadsTo(physical.get(), false, file.st_dev, file.st_ino)) {
        linkTarget = physical.get();
      }
      mTree->mLinkNodes[startedChild] = { std::move(linkTarget), false };
    }
    mTree->directoryChanged(identity, this);
    return false;
  }

  if (child->mRegistrationChanged) {
    mTree->deferChangedEntry({ this, name, emitCreatedEvent, mTree->mRestoringExclusions, mTree->mCurrentUpdate,
      mTree->mLastRemoval, 0 });
  }
  if (mTree->mUnscannedRestorations.count(child.get())) {
    mTree->setRejected(this, name, Rejected::BY_FILTER);
  }
  child.reset();
  return lstat(path.c_str(), &file) < 0 && (errno == ENOENT || errno == ENOTDIR);
}

// The node at relativePath (names separated by '/') below this one, or NULL if one of them isn't watched.
InotifyTree::InotifyNode *InotifyTree::InotifyNode::findDescendant(const std::string &relativePath) {
  InotifyNode *node = this;
  size_t start = 0;
  while (node != NULL && start <= relativePath.size()) {
    size_t end = relativePath.find('/', start);
    if (end == std::string::npos) {
      end = relativePath.size();
    }
    node = node->findChild(std::string_view(relativePath).substr(start, end - start));
    start = end + 1;
  }
  return node;
}

dev_t InotifyTree::InotifyNode::getDevice() {
  return mDevice;
}

// The path of the node above it with no parent, and the names below that one. A node pulled from its parent keeps
// the path it had there, and so do the ones below it, until another parent takes it.
std::string InotifyTree::InotifyNode::getFullPath() {
  size_t namesLength = 0;
  const InotifyNode *top = this;
  for (; top->mParent != NULL; top = top->mParent) {
    namesLength += 1 + top->mName.size();
  }
  auto topPath = mTree->mPathsOfTopNodes.find(top);
  // Joined as createFullPath() joins a name: no separator added after "/".
  std::string path = topPath == mTree->mPathsOfTopNodes.end() ? "" : topPath->second;
  if (top == this) {
    return path;
  }
  if (path == "/") {
    path.clear();
  }
  // Filled from the end, each name after a '/'.
  size_t end = path.size() + namesLength;
  path.resize(end, '/');
  for (const InotifyNode *node = this; node != top; node = node->mParent) {
    end -= node->mName.size();
    path.replace(end, node->mName.size(), node->mName);
    --end;
  }
  return path;
}

const std::string &InotifyTree::InotifyNode::getName() const {
  return mName;
}

// Whether its path still leads to its directory, which a rename still queued may have changed.
bool InotifyTree::InotifyNode::leadsToItself() {
  return leadsToItself(getFullPath());
}

bool InotifyTree::InotifyNode::leadsToItself(const std::string &fullPath) {
  return leadsTo(fullPath, mThroughSymlink, mDevice, mInodeNumber);
}

bool InotifyTree::InotifyNode::isAtStaleLink() {
  return mThroughSymlink && !leadsToItself();
}

InotifyTree::InotifyNode *InotifyTree::InotifyNode::getParent() {
  return mParent;
}

ino_t InotifyTree::InotifyNode::getInodeNumber() {
  return mInodeNumber;
}

int InotifyTree::InotifyNode::getWatchDescriptor() {
  return mWatchDescriptorInitialized ? mWatchDescriptor : -1;
}

// Removes its watch, which makes the marker with that sequence number, and watches its path again: replaced is the old
// watch descriptor if its removal queued an IN_IGNORED. Whether it's still watched, which it isn't if its directory is
// gone, or a rename put another one with a watch at its path: their events handle it.
bool InotifyTree::InotifyNode::rewatch(uint64_t marker, int &replaced) {
  int old = mWatchDescriptor;
  auto &byWatchDescriptor = mTree->mInotifyNodeByWatchDescriptor;
  // Before its watch descriptor changes, which it is found by.
  byWatchDescriptor.erase(this);
  mWatchDescriptorInitialized = false;
  mTree->mQuarantined.erase(old);
  mTree->mScanReports.erase(old);
  replaced = 0;
  if (mTree->mSubscription.removeWatch(old) == 0) {
    mTree->mRemovedWatches[old] = { ++mTree->mLastRemoval, marker };
    replaced = old;
  }
  const std::string fullPath = getFullPath();
  #ifdef NSFW_TEST_SLOW_1
    struct stat testFailure;
    if (stat((mTree->mWatchedPath + "/nsfw-test-fail-rewatch").c_str(), &testFailure) == 0) {
      errno = ENOMEM;
      mWatchDescriptor = -1;
    } else
  #endif
  {
    mWatchDescriptor = addWatch(ATTRIBUTES, fullPath);
  }
  if (mWatchDescriptor == -1) {
    handleWatchFailure(errno, fullPath);
  }
  bool owned = mWatchDescriptor != -1 && mTree->mDroppedWatches.count(mWatchDescriptor) == 0 &&
    byWatchDescriptor.find(mWatchDescriptor) == NULL;
  if (!registrationMatchesPath(fullPath) || !owned) {
    if (owned) {
      // A rename put another directory here. Retire its watch with the other dropped watches.
      mTree->mDroppedWatches[mWatchDescriptor] = { false };
    }
    return false;
  }
  byWatchDescriptor.insert(this);
  mWatchDescriptorInitialized = true;
  return true;
}

// Whether it waits for the scan after its pass's marker, which the caller does now.
bool InotifyTree::InotifyNode::takeFoundAgain(bool &fromExclusionUpdate) {
  bool foundAgain = mFoundAgain;
  fromExclusionUpdate = mFoundByExclusionUpdate;
  mFoundAgain = false;
  mFoundByExclusionUpdate = false;
  if (foundAgain) mTree->mAdoptions.erase(this);
  return foundAgain;
}

bool InotifyTree::InotifyNode::foundByExclusionUpdate() const {
  return mFoundByExclusionUpdate;
}

// Adds this node's watch, removing dropped watches while the limit of watches is reached, see
// InotifyTree::freeDroppedWatch(). The watch descriptor, or -1 with errno set.
int InotifyTree::InotifyNode::addWatch(int attributes, const std::string &fullPath) {
  WatchError streamError;
  for (;;) {
    const int descriptor = mTree->mSubscription.addWatch(fullPath.c_str(), attributes, streamError);
    if (descriptor != -1) return descriptor;
    if (!streamError.message.empty()) {
      mTree->setError(streamError);
      errno = EIO;
      return -1;
    }
    if (errno != ENOSPC) return -1;
    if (!mTree->freeDroppedWatch()) break;
  }
  errno = ENOSPC;
  return -1;
}

void InotifyTree::InotifyNode::handleWatchFailure(int error, const std::string &fullPath) {
  if (error != ENOSPC && mTree->recordFilterScanFailure(error, fullPath)) {
    mTree->mUnscannedRestorations.insert(this);
  }
  if (error == ENOSPC && mParent != NULL && !mTree->mDroppedWatches.empty()) {
    mTree->mRetries.push_back({
      mParent->getWatchDescriptor(), mName, mDevice, mInodeNumber, mThroughSymlink, mTree->mRestoringExclusions
    });
  } else if (error == ENOSPC) {
    mTree->setError({"Inotify limit reached"});
  } else if (error == ENOMEM) {
    mTree->setError({"Kernel out of memory"});
  } else if (error == EBADF || error == EINVAL) {
    mTree->setError({"Invalid file descriptor"});
  }
}

// opened: to open the directory at fullPath, which is then looked up only if it can't be.
bool InotifyTree::InotifyNode::registrationMatchesPath(const std::string &fullPath, DirectoryDescriptor *opened) {
  if (mWatchDescriptor == -1) return false;
  struct stat file;
  bool link = false;
  // Opened through a symlink, the descriptor can't tell whether the path is one: only sight() needs to know, for an
  // alias of a watched directory.
  bool linkKnown = true;
  if (opened != nullptr && opened->open(fullPath, file, mThroughSymlink)) {
    linkKnown = !mThroughSymlink;
  } else {
    if (lstat(fullPath.c_str(), &file) != 0) return false;
    link = S_ISLNK(file.st_mode);
    if ((link && stat(fullPath.c_str(), &file) != 0) || !S_ISDIR(file.st_mode)) return false;
  }

  auto owner = mTree->findNodeByWatchDescriptor(mWatchDescriptor);
  if (owner && owner->mDevice == file.st_dev && owner->mInodeNumber == file.st_ino) {
    if (!linkKnown) {
      struct stat entry;
      if (lstat(fullPath.c_str(), &entry) != 0) return false;
      link = S_ISLNK(entry.st_mode);
    }
    if (mParent) mTree->sight(mParent, mParent->getFullPath(), mName, file, link);
    return false;
  }
  mRegistrationChanged = owner || (link && !mThroughSymlink) ||
    file.st_dev != mDevice || file.st_ino != mInodeNumber;
  return !mRegistrationChanged;
}

bool InotifyTree::InotifyNode::inotifyInit(const std::string &fullPath, DirectoryDescriptor *opened) {
  if (mTree->hasErroredSince()) {
    return false;
  }

  int attr = mParent != NULL
           ? ATTRIBUTES
           : ATTRIBUTES | IN_MOVE_SELF;

  mWatchDescriptor = addWatch(attr, fullPath);
#ifdef NSFW_TEST_SLOW_1
  if (mWatchDescriptor != -1 && mName == "nsfw-test-changing-link" &&
    signalRegistration(mTree->mWatchedPath + ".registered")) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
#endif
  // A directory dropped from the tree whose watch isn't removed yet gets that watch back, with the events it queued
  // meanwhile, maybe outside the watched path or in an excluded directory. The root's watch is never a dropped one.
  auto dropped = mTree->mDroppedWatches.find(mWatchDescriptor);
  if (mWatchDescriptor != -1 && !registrationMatchesPath(fullPath, opened)) {
    if (!mTree->findNodeByWatchDescriptor(mWatchDescriptor) && dropped == mTree->mDroppedWatches.end()) {
      mTree->mDroppedWatches[mWatchDescriptor] = { false };
    }
    if (!mRegistrationChanged && mParent) mTree->markScanIncomplete(mParent);
    return false;
  }
  if (mWatchDescriptor != -1 && mParent != NULL && dropped != mTree->mDroppedWatches.end()) {
    // Kept, with its events dropped until the marker the pass it's found in queues after every find of the pass,
    // and read after that marker, see InotifyTree::settleFound().
    mTree->mDroppedWatches.erase(dropped);
    mTree->mQuarantined[mWatchDescriptor] = InotifyTree::PASS_PENDING;
    mFoundAgain = true;
  }

  if (mWatchDescriptor == -1) {
    handleWatchFailure(errno, fullPath);
    return false;
  }

  mTree->mInotifyNodeByWatchDescriptor.insert(this);
  mWatchDescriptorInitialized = true;

  return true;
}

void InotifyTree::InotifyNode::eraseChild(Children::iterator place) {
  mChildren.erase(place);
  // Release the space of a once-wide directory without reallocating on each removal.
  if (mChildren.empty() || mChildren.size() < mChildren.capacity() / 4) {
    mChildren.shrink_to_fit();
  }
}

bool InotifyTree::InotifyNode::removeChild(std::string name) {
  auto place = childPlace(name);
  if (place == mChildren.end() || (*place)->mName != name) {
    return false;
  }
  // Watch removal updates the alias indexes without changing this list, so place remains valid.
  delete *place;
  eraseChild(place);
  return true;
}

// Takes child as the one with its name, in place of any other.
void InotifyTree::InotifyNode::adopt(InotifyNode *child) {
  auto place = childPlace(child->mName);
  if (place != mChildren.end() && (*place)->mName == child->mName) {
    *place = child;
  } else {
    mChildren.insert(place, child);
  }
}

void InotifyTree::InotifyNode::setParent(InotifyNode *newParent) {
  if (newParent == NULL) {
    mTree->mPathsOfTopNodes[this] = getFullPath();
  } else if (mParent == NULL) {
    mTree->mPathsOfTopNodes.erase(this);
  }
  mParent = newParent;
}

std::string InotifyTree::InotifyNode::createFullPath(const std::string &parentPath, const std::string &name) {
  if (name.empty()) {
    return parentPath;
  }
  std::string fullPath;
  fullPath.reserve(parentPath.size() + 1 + name.size());
  fullPath += parentPath;
  if (parentPath != "/") {
    fullPath += '/';
  }
  fullPath += name;
  return fullPath;
}

InotifyTree::InotifyNode *InotifyTree::InotifyNode::pullChild(std::string name) {
  auto place = childPlace(name);
  if (place == mChildren.end() || (*place)->mName != name) {
    return NULL;
  }

  InotifyNode *node = *place;
  node->setParent(NULL);
  eraseChild(place);
  return node;
}

void InotifyTree::InotifyNode::takeChildAsName(InotifyNode *child, std::string name) {
  // Pulled from its parent first: the name orders a child among its parent's, so it only changes out of them.
  child->mName = std::move(name);
  child->setParent(this);
  adopt(child);
}
