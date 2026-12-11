#include "../includes/Queue.h"
#include <iostream>

#pragma unmanaged

class Event::Rename final : public Event {
public:
  Rename(const std::string &fromDirectory, const std::string &fromFile, const std::string &toDirectory,
    const std::string &toFile, PathFilter::Kind kind)
    : Event(RENAMED, fromDirectory, fromFile, kind), mDestination{toDirectory, toFile} {}

  const Destination *destination() const override { return &mDestination; }

private:
  Destination mDestination;
};

std::unique_ptr<Event> Event::create(EventType type, const std::string &fromDirectory, const std::string &fromFile,
  const std::string &toDirectory, const std::string &toFile, PathFilter::Kind kind) {
  if (type == RENAMED) {
    return std::make_unique<Rename>(fromDirectory, fromFile, toDirectory, toFile, kind);
  }
  return std::unique_ptr<Event>(new Event(type, fromDirectory, fromFile, kind));
}

void EventQueue::clear() {
  Dropped dropped;
  std::lock_guard<std::mutex> lock(mutex);
  dropLocked(dropped);
  ++mEpoch;
}

// Also the batches JavaScript hasn't taken yet: a stop, a pause or an overflow drops them, and a new run doesn't
// inherit them. A batch JavaScript has taken counts until it is done with it.
void EventQueue::dropLocked(Dropped &dropped) {
  dropped.queued.swap(queue);
  dropped.coalescible.swap(mCoalescible);
  mHeldFrom = 0;
  for (auto &weakBatch : mBatches) {
    auto batch = weakBatch.lock();
    if (!batch || batch->state != EventBatch::WAITING) continue;
    mInFlight -= batch->count;
    batch->state = EventBatch::DONE;
    dropped.batches.push_back(std::move(batch->events));
  }
  mBatches.clear();
}

void EventQueue::holdEvents() {
  std::lock_guard<std::mutex> lock(mutex);
  if (mHolding) return;
  mHolding = true;
  mHeldFrom = queue.size();
}

bool EventQueue::releaseEvents(bool keepTrailingRemoval) {
  bool keptRemoval;
  bool released;
  bool flush;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!mHolding) return false;
    keptRemoval = keepTrailingRemoval && queue.size() > mHeldFrom && queue.back()->type == DELETED;
    const std::size_t deliverable = queue.size() - (keptRemoval ? 1 : 0);
    released = deliverable > mHeldFrom;
    mHolding = keptRemoval;
    mHeldFrom = keptRemoval ? deliverable : 0;
    flush = flushDueLocked();
  }
  if (released) wake(flush ? WAKE_EVENTS | WAKE_FLUSH : WAKE_EVENTS);
  return keptRemoval;
}

std::size_t EventQueue::count() {
  std::lock_guard<std::mutex> lock(mutex);
  return queue.size();
}

std::unique_ptr<Event> EventQueue::dequeue() {
  std::lock_guard<std::mutex> lock(mutex);
  if (queue.empty() || (mHolding && mHeldFrom == 0)) {
    return nullptr;
  }
  if (mHolding) --mHeldFrom;
  mCoalescible.clear();

  auto &front = queue.front();
  auto retVal = std::move(front);
  queue.pop_front();

  return retVal;
}

std::shared_ptr<EventBatch> EventQueue::dequeueAll() {
  // Freed once the lock is released: as many paths as events queued.
  decltype(mCoalescible) coalescible;
  std::lock_guard<std::mutex> lock(mutex);
  const auto queueSize = deliverableLocked();
  if (queueSize == 0) {
    return nullptr;
  }
  // The modifications that follow go out in a later batch. Also forgets the events still held, which is only
  // conservative.
  coalescible.swap(mCoalescible);

  auto batch = std::make_shared<EventBatch>();
  for (size_t i = 0; i < queueSize; ++i) {
    auto &front = queue.front();
    batch->events.emplace_back(std::move(front));
    queue.pop_front();
  }
  batch->count = queueSize;
  mHeldFrom = 0;
  mInFlight += queueSize;
  mBatches.push_back(batch);

  return batch;
}

std::vector<std::unique_ptr<Event>> EventQueue::takeBatch(EventBatch &batch) {
  std::lock_guard<std::mutex> lock(mutex);
  if (batch.state != EventBatch::WAITING) return {};
  batch.state = EventBatch::TAKEN;
  // JavaScript takes them in order: the ones before it are gone too, or never were sent.
  while (!mBatches.empty()) {
    auto front = mBatches.front().lock();
    if (front && front->state == EventBatch::WAITING) break;
    mBatches.pop_front();
  }
  return std::move(batch.events);
}

void EventQueue::releaseBatch(EventBatch &batch) {
  // Freed once the lock is released, if JavaScript never took them.
  std::vector<std::unique_ptr<Event>> events;
  std::lock_guard<std::mutex> lock(mutex);
  if (batch.state == EventBatch::DONE) return;
  mInFlight -= batch.count;
  batch.state = EventBatch::DONE;
  events.swap(batch.events);
}

void EventQueue::setMaxQueuedEvents(std::size_t maxQueuedEvents) {
  std::lock_guard<std::mutex> lock(mutex);
  mMaxQueuedEvents = maxQueuedEvents;
}

bool EventQueue::flushDue() {
  std::lock_guard<std::mutex> lock(mutex);
  return flushDueLocked();
}

// Half of the room the batches leave: while JavaScript works through one, the next has as much room again. Not what
// waits in batches: delivering early doesn't free those.
bool EventQueue::flushDueLocked() const {
  const std::size_t room = mMaxQueuedEvents - mInFlight;
  return deliverableLocked() >= room - room / 2;
}

bool EventQueue::overflowed() {
  return mOverflowed;
}

void EventQueue::resetOverflow() {
  std::lock_guard<std::mutex> lock(mutex);
  mOverflowed = false;
}

void EventQueue::setCoalescing(bool coalescing) {
  std::lock_guard<std::mutex> lock(mutex);
  mCoalescing = coalescing;
}

#if defined(_WIN32)
static constexpr char SEPARATOR = '\\';
#else
static constexpr char SEPARATOR = '/';
#endif

// Joined as the watchers join a name to its directory, so that the paths below an entry start with its path and a
// separator.
static void joinPath(std::string &path, const std::string &directory, const std::string &file) {
  path.assign(directory);
  if (file.empty()) return;
  if (!path.empty() && path.back() != SEPARATOR) path += SEPARATOR;
  path += file;
}

// Paths are compared as reported. Whatever kind the event tells, the entry at the path may now be another one, and the
// paths below it lead elsewhere: a symlink to a directory is a FILE.
void EventQueue::forgetCoalescibleLocked(std::string &path, bool includingPath) {
  if (includingPath) mCoalescible.erase(path);
  const std::size_t length = path.size();
  if (path.empty() || path.back() != SEPARATOR) path += SEPARATOR;
  // The paths that start with path and a separator: up to the character that follows the separator.
  const auto below = mCoalescible.lower_bound(path);
  ++path.back();
  mCoalescible.erase(below, mCoalescible.lower_bound(path));
  --path.back();
  path.resize(length);
}

// A structural event can end a pending match even when the filter hides it from the callback.
void EventQueue::forgetCoalescible(const std::string &directory, const std::string &name) {
  if (!mCoalescing) return;
  std::lock_guard<std::mutex> lock(mutex);
  joinPath(mCoalescingPath, directory, name);
  forgetCoalescibleLocked(mCoalescingPath);
}

// Whether the event adds nothing to one still queued. Otherwise notes what it changes.
bool EventQueue::coalescedLocked(
  const EventContext &context,
  const EventType type,
  const std::string &fromDirectory,
  const std::string &fromFile,
  const std::string &toDirectory,
  const std::string &toFile,
  PathFilter::Kind kind,
  bool replaced
) {
  const uint64_t visibility = context.filter ? context.filter->visibilityRevision() : 0;
  if (visibility != mCoalescingVisibility || visibility != context.visibility) {
    // Events queued under the old rules are still owed. A replacement could have been hidden since then.
    mCoalescible.clear();
    mCoalescingVisibility = visibility;
  }
  if (visibility != context.visibility || (visibility & 1)) return false;
  std::string &path = mCoalescingPath;
  joinPath(path, fromDirectory, fromFile);
  switch (type) {
    case MODIFIED: {
      const auto [entry, added] = mCoalescible.try_emplace(path, kind);
      if (added) return false;
      // Held events keep every one: releaseEvents() pairs the last one queued, a removal, with its replacement.
      if (entry->second == kind && !mHolding && !replaced) return true;
      entry->second = kind;
      return false;
    }
    case CREATED:
      forgetCoalescibleLocked(path, false);
      mCoalescible.insert_or_assign(path, kind);
      return false;
    case DELETED:
      forgetCoalescibleLocked(path);
      return false;
    case RENAMED:
      forgetCoalescibleLocked(path);
      joinPath(path, toDirectory, toFile);
      forgetCoalescibleLocked(path);
      return false;
  }
  return false;
}

void EventQueue::enqueue(
  const EventType type,
  const std::string &fromDirectory,
  const std::string &fromFile,
  const std::string &toDirectory,
  const std::string &toFile,
  PathFilter::Kind filterKind,
  PathFilter::Kind kind,
  PathFilter::EntryKindHint entryKind
) {
  // The run ends with the error: the filter and the symlinks it would keep up to date go with it.
  if (mOverflowed) return;
  EventContext context{};
  context.epoch = epoch();
  std::shared_ptr<SymlinkIndex> symlinks;
  {
    std::lock_guard<std::mutex> lock(mFilterMutex);
    symlinks = mSymlinks;
    context.filter = mFilter;
    context.watcherNotesEntries = mWatcherNotesEntries;
    if (mCoalescing && context.filter) context.visibility = context.filter->visibilityRevision();
  }
  // Also while paused, so what the symlinks lead to stays known.
  std::vector<SymlinkIndex::Derived> derived;
  if (symlinks) {
    const SymlinkIndex::Change change = type == CREATED ? SymlinkIndex::Change::CREATED :
      type == MODIFIED ? SymlinkIndex::Change::MODIFIED : SymlinkIndex::Change::DELETED;
    symlinks->eventHappened(change, type == RENAMED, fromDirectory, fromFile, toDirectory, toFile, derived);
  }
  judge(context, type, fromDirectory, fromFile, toDirectory, toFile, filterKind, kind, entryKind);
  for (const SymlinkIndex::Derived &event : derived) {
    judgeDerived(context, event);
  }
}

void EventQueue::judge(
  const EventContext &context,
  const EventType type,
  const std::string &fromDirectory,
  const std::string &fromFile,
  const std::string &toDirectory,
  const std::string &toFile,
  PathFilter::Kind filterKind,
  PathFilter::Kind kind,
  PathFilter::EntryKindHint entryKind
) {
  const auto &filter = context.filter;
  if (!filter || !filter->isActive()) {
    push(context, type, fromDirectory, fromFile, toDirectory, toFile, kind);
    return;
  }

  // Also while paused: the rules have to follow their files whether or not their changes are reported. On macOS a
  // modification counts as a replacement too: FSEvents merges the changes of a path into one event, and the watcher
  // can't always tell an entry that took the place of another from one modified. Elsewhere it doesn't, so Windows
  // reporting a directory as modified whenever an entry changes in it doesn't have its rules read again each time.
  if (!context.watcherNotesEntries) {
#if defined(__APPLE__)
    const bool replaced = true;
#else
    const bool replaced = type != MODIFIED;
#endif
    if (type == RENAMED) {
      filter->entryMoved(fromDirectory, fromFile, toDirectory, toFile);
    } else {
      filter->entryChanged(fromDirectory, fromFile, replaced);
    }
  }
  if (mPaused) {
    return;
  }

  if (type == DELETED) {
    if (!filter->isRemovalIgnored(fromDirectory, fromFile, filterKind, entryKind)) {
      push(context, type, fromDirectory, fromFile, "", "", kind);
    } else {
      forgetCoalescible(fromDirectory, fromFile);
    }
    return;
  }
  if (type != RENAMED) {
    bool replacedReported = false;
    if (!filter->isReplacementIgnored(fromDirectory, fromFile, filterKind, entryKind, replacedReported)) {
      push(context, type, fromDirectory, fromFile, "", "", kind);
    } else if (replacedReported) {
      // An entry of another kind the filter saw there, which the watcher didn't tell about.
      push(context, DELETED, fromDirectory, fromFile, "", "", PathFilter::Kind::UNKNOWN);
    } else if (type == CREATED) {
      forgetCoalescible(fromDirectory, fromFile);
    }
    return;
  }
  // What left is what arrived, which can still be looked up.
  if (filterKind == PathFilter::Kind::UNKNOWN) {
    filterKind = PathFilter::kindOf(toDirectory, toFile);
  }
  const bool fromIgnored = filter->isRemovalIgnored(fromDirectory, fromFile, filterKind, entryKind);
  bool replacedReported = false;
  const bool toIgnored = filter->isReplacementIgnored(toDirectory, toFile, filterKind, entryKind, replacedReported);
  if (fromIgnored) forgetCoalescible(fromDirectory, fromFile);
  if (toIgnored && !replacedReported) forgetCoalescible(toDirectory, toFile);
  if (toIgnored && replacedReported) {
    push(context, DELETED, toDirectory, toFile, "", "", PathFilter::Kind::UNKNOWN);
  }
  if (!fromIgnored && !toIgnored) {
    push(context, RENAMED, fromDirectory, fromFile, toDirectory, toFile, kind);
  } else if (!toIgnored) {
    push(context, CREATED, toDirectory, toFile, "", "", kind);
  } else if (!fromIgnored) {
    push(context, DELETED, fromDirectory, fromFile, "", "", kind);
  }
}

// The symlink's own entry didn't change, so the filter has nothing to take into account; a symlink ignored, or one
// leading to an ignored file, isn't reported.
void EventQueue::judgeDerived(const EventContext &context, const SymlinkIndex::Derived &derived) {
  if (mPaused) {
    return;
  }
  const auto &filter = context.filter;
  ExcludesEntry excludesEntry;
  {
    std::lock_guard<std::mutex> lock(mFilterMutex);
    excludesEntry = mSymlinkExclusions;
  }
  const bool excluded = excludesEntry && (excludesEntry(derived.directory, derived.name) ||
    excludesEntry(derived.targetDirectory, derived.targetName));
  if (excluded || (filter && filter->isActive() && (
    filter->isIgnored(derived.directory, derived.name, PathFilter::Kind::FILE) ||
    filter->isIgnored(derived.targetDirectory, derived.targetName, PathFilter::Kind::FILE)))) {
    if (derived.change != SymlinkIndex::Change::MODIFIED) forgetCoalescible(derived.directory, derived.name);
    return;
  }
  const EventType type = derived.change == SymlinkIndex::Change::CREATED ? CREATED :
    derived.change == SymlinkIndex::Change::DELETED ? DELETED : MODIFIED;
  // The symlink itself, which is no directory.
  push(context, type, derived.directory, derived.name, "", "", PathFilter::Kind::FILE,
    derived.change == SymlinkIndex::Change::REPLACED);
}

void EventQueue::push(
  const EventContext &context,
  const EventType type,
  const std::string &fromDirectory,
  const std::string &fromFile,
  const std::string &toDirectory,
  const std::string &toFile,
  PathFilter::Kind kind,
  bool replaced
) {
  bool held = false;
  bool flush = false;
  bool overflowed = false;
  Dropped dropped;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (mPaused || context.epoch != mEpoch || mOverflowed) return;
    // Neither counts towards maxQueuedEvents nor wakes the delivery thread: the event it goes out with did.
    if (mCoalescing && coalescedLocked(context, type, fromDirectory, fromFile, toDirectory, toFile, kind, replaced)) return;
    if (queue.size() + mInFlight >= mMaxQueuedEvents) {
      // The run ends with an error: what waits for JavaScript only goes to be dropped.
      mOverflowed = overflowed = true;
      dropLocked(dropped);
    } else {
      queue.emplace_back(Event::create(type, fromDirectory, fromFile, toDirectory, toFile, kind));
      held = mHolding;
      flush = !held && flushDueLocked();
    }
  }
  if (overflowed) {
    wake(WAKE_ERROR);
  } else if (!held) {
    // Held events can't flush: releaseEvents() tells instead.
    wake(flush ? WAKE_EVENTS | WAKE_FLUSH : WAKE_EVENTS);
  }
}

void EventQueue::wake(unsigned reasons) {
  bool waiting;
  {
    std::lock_guard<std::mutex> lock(mWakeMutex);
    const unsigned added = reasons & ~mWakes;
    mWakes |= reasons;
    // A burst of events notifies once, and none while the delivery thread waits out the debounce for other reasons.
    waiting = (added & mWaitingFor) != 0;
  }
  if (waiting) mWakeCondition.notify_one();
}

unsigned EventQueue::waitForWake(unsigned reasons, std::chrono::steady_clock::time_point deadline) {
  std::unique_lock<std::mutex> lock(mWakeMutex);
  mWaitingFor = reasons;
  auto woken = [this, reasons]() { return (mWakes & reasons) != 0; };
  if (deadline == std::chrono::steady_clock::time_point::max()) {
    mWakeCondition.wait(lock, woken);
  } else {
    mWakeCondition.wait_until(lock, deadline, woken);
  }
  mWaitingFor = 0;
  const unsigned taken = mWakes & reasons;
  mWakes &= ~taken;
  return taken;
}

void EventQueue::resetWakes() {
  std::lock_guard<std::mutex> lock(mWakeMutex);
  mWakes = 0;
}

void EventQueue::setFilter(std::shared_ptr<PathFilter> filter, bool watcherNotesEntries) {
  std::lock_guard<std::mutex> lock(mFilterMutex);
  mFilter = std::move(filter);
  mWatcherNotesEntries = watcherNotesEntries;
}

void EventQueue::setSymlinks(std::shared_ptr<SymlinkIndex> symlinks) {
  std::lock_guard<std::mutex> lock(mFilterMutex);
  mSymlinks = std::move(symlinks);
}

void EventQueue::setSymlinkExclusions(ExcludesEntry excludesEntry) {
  std::lock_guard<std::mutex> lock(mFilterMutex);
  mSymlinkExclusions = std::move(excludesEntry);
}

void EventQueue::refreshExcludedLink(const std::string &directory, const std::string &name) {
  if (mOverflowed) return;
  std::shared_ptr<SymlinkIndex> symlinks;
  ExcludesEntry excludesEntry;
  {
    std::lock_guard<std::mutex> lock(mFilterMutex);
    symlinks = mSymlinks;
    excludesEntry = mSymlinkExclusions;
  }
  if (symlinks && (!excludesEntry || !excludesEntry(directory, ""))) {
    symlinks->refreshExcludedLink(directory, name);
  }
}

void EventQueue::pause() {
  mPaused = true;
  clear();
}

void EventQueue::resume() {
  {
    // What entries were when last seen went stale while their events weren't judged.
    std::lock_guard<std::mutex> lock(mFilterMutex);
    if (mFilter) mFilter->forgetSeenKinds();
  }
  mPaused = false;
}

EventQueue::EventQueue():
  mPaused(false)
{}
