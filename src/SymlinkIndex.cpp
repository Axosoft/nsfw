#include "../includes/SymlinkIndex.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <string_view>
#include <system_error>

#include "../includes/FilterPaths.h"

#if defined(_WIN32)
#include <Windows.h>
#endif
#if defined(__linux__)
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#endif

#pragma unmanaged

namespace fs = std::filesystem;
using namespace filterpaths;

namespace {

// As the kernels' own limit on the symlinks one lookup follows: a chain longer than that is a cycle.
const int MAX_HOPS = 40;

#if defined(__linux__) && defined(__NR_openat2)
bool directoryHasNoSymlinks(const std::string &path) {
#ifndef RESOLVE_NO_SYMLINKS
  // musl provides the syscall number even when the Linux UAPI headers are not installed.
  struct open_how { std::uint64_t flags, mode, resolve; };
  constexpr std::uint64_t RESOLVE_NO_SYMLINKS = 0x04;
#endif
  constexpr open_how how = {O_PATH | O_DIRECTORY | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
  static thread_local bool available = true;
  if (!available) return false;
  const int fd = static_cast<int>(syscall(__NR_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how)));
  if (fd < 0) {
    if (errno == ENOSYS) available = false;
    return false;
  }
  close(fd);
  return true;
}
#endif

#if defined(_WIN32)
const char SEPARATOR = '\\';

fs::path toPath(const std::string &path) {
  return fs::path(toWide(path));
}

std::string fromPath(const fs::path &path) {
  return fromWide(path.native());
}
#else
const char SEPARATOR = '/';

fs::path toPath(const std::string &path) {
  return fs::path(path);
}

std::string fromPath(const fs::path &path) {
  return path.native();
}
#endif

// Listing a directory a cloud provider keeps online only would have it fetched: the Windows watcher doesn't either.
bool isRecalledOnAccess(const fs::path &directory) {
#if defined(_WIN32)
  const DWORD attributes = GetFileAttributesW(directory.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
    (attributes & (FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) != 0;
#else
  (void)directory;
  return false;
#endif
}

// Whether the entry at path is there under a name spelled otherwise, which a case-insensitive filesystem matches.
bool isNamedOtherwise(const std::string &path) {
#if defined(_WIN32)
  WIN32_FIND_DATAW data;
  const std::wstring wide = toWide(path);
  HANDLE find = FindFirstFileW(wide.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) return false;
  FindClose(find);
  const size_t separator = wide.find_last_of(L"\\/");
  return wide.compare(separator == std::wstring::npos ? 0 : separator + 1, std::wstring::npos, data.cFileName) != 0;
#else
  (void)path;
  return false;
#endif
}

// What path is once the directory it is in is resolved; the name it ends with is kept, since it may be a symlink to
// follow, or not exist yet.
fs::path realParent(const fs::path &path) {
  std::error_code error;
  const fs::path name = path.filename();
  if (name.empty() || name == "." || name == "..") {
    fs::path resolved = fs::weakly_canonical(path, error);
    return error ? path : resolved;
  }
  fs::path parent = fs::weakly_canonical(path.parent_path(), error);
  return error ? path : parent / name;
}

}

SymlinkIndex::SymlinkIndex(const std::string &watchedPath, const std::vector<std::string> &excludedPaths,
  bool caseSensitive, bool throughDirectoryLinks):
  mCaseSensitive(caseSensitive),
  mThroughDirectoryLinks(throughDirectoryLinks) {
  mNativeWatchedPath = watchedPath;
  mWatchedPath = withoutTrailingSeparators(toGeneric(watchedPath));
  std::error_code error;
  const fs::path real = fs::weakly_canonical(toPath(watchedPath), error);
  mWatchedKey = comparable(mWatchedPath, mCaseSensitive);
  mRealWatchedKey = error ? mWatchedKey :
    comparable(withoutTrailingSeparators(toGeneric(fromPath(real))), mCaseSensitive);
  mRealWatchedPathFound = !error;
  setExcludedPaths(excludedPaths);
}

SymlinkIndex::~SymlinkIndex() {
  stopWalk();
}

void SymlinkIndex::walk(IgnoredDirectory ignored) {
  mWalk = std::thread([this, ignored = std::move(ignored)]() {
    // Best effort: a failure only leaves the symlinks it didn't reach to be found by their events, and an exception
    // escaping the thread would end the process.
    try {
      walkTree(ignored);
    } catch (...) {
    }
  });
}

void SymlinkIndex::stopWalk() {
  mStopWalk = true;
  if (mWalk.joinable()) mWalk.join();
}

// One directory at a time, so one that can't be listed, or goes away meanwhile, only skips what is below it.
void SymlinkIndex::walkTree(const IgnoredDirectory &ignored) {
  std::vector<fs::path> pending = { toPath(mNativeWatchedPath) };
  while (!pending.empty() && !mStopWalk) {
    const fs::path directory = pending.back();
    pending.pop_back();
    const std::string nativeDirectory = fromPath(directory);
    std::error_code error;
    fs::directory_iterator entries(directory, fs::directory_options::skip_permission_denied, error);
    for (; !error && entries != fs::directory_iterator() && !mStopWalk; entries.increment(error)) {
      const fs::directory_entry &entry = *entries;
      const std::string name = fromPath(entry.path().filename());
      // Not followed: a symlink to a directory, or a junction, can lead out of the tree or back into it, endlessly.
      std::error_code entryError;
      const fs::file_status status = entry.symlink_status(entryError);
      if (entryError) continue;
      if (fs::is_symlink(status)) {
        linkFound(nativeDirectory, name);
      } else if (status.type() == fs::file_type::directory && !isRecalledOnAccess(entry.path())) {
        bool excluded;
        {
          std::lock_guard<std::mutex> lock(mMutex);
          excluded = isExcludedKey(keyOf(nativeJoin(nativeDirectory, name)));
        }
        if (!excluded && !(ignored && ignored(nativeDirectory, name))) pending.push_back(entry.path());
      }
    }
  }
}

void SymlinkIndex::setExcludedPaths(const std::vector<std::string> &excludedPaths) {
  std::vector<std::string> keys;
  for (const std::string &path : excludedPaths) {
    keys.push_back(keyOf(path));
  }
  std::lock_guard<std::mutex> lock(mMutex);
  mExcludedKeys.swap(keys);
}

void SymlinkIndex::clearLinks() {
  std::lock_guard<std::mutex> lock(mMutex);
  mThrough.clear();
  mLinks.clear();
  mTreeDirectoryLinks = 0;
}

void SymlinkIndex::setReportedDirectory(ReportedDirectory reportedDirectory) {
  std::lock_guard<std::mutex> lock(mMutex);
  mReportedDirectory = std::move(reportedDirectory);
}

void SymlinkIndex::linkFound(const std::string &directory, const std::string &name) {
  std::lock_guard<std::mutex> lock(mMutex);
  addLink(directory, name);
}

void SymlinkIndex::refreshExcludedLink(const std::string &directory, const std::string &name) {
  std::lock_guard<std::mutex> lock(mMutex);
  // An excluded entry can become visible without another event at its own path.
  if (!isExcludedKey(keyOf(directory))) addLink(directory, name);
}

void SymlinkIndex::eventHappened(Change change, bool renamed, const std::string &fromDirectory,
  const std::string &fromName, const std::string &toDirectory, const std::string &toName,
  std::vector<Derived> &derived) {
  std::lock_guard<std::mutex> lock(mMutex);
  // FSEvents can report an entry that appeared as modified, a symlink renamed there among them: it tells a
  // modification by the times of what the symlink leads to.
#if defined(__APPLE__)
  const bool mayBeNew = true;
#else
  const bool mayBeNew = change == Change::CREATED;
#endif
  // Only a new entry can be a symlink not known yet: with none known, nothing else needs a look.
  if (mLinks.empty() && !mayBeNew && !renamed) {
    return;
  }

  const std::string fromEntry = nativeJoin(fromDirectory, fromName);
  const std::string fromKey = pathKey(fromEntry);
  std::set<std::string> moved;
  std::set<std::string> fromExact, fromBelow, toExact, toBelow;
  // A rename that only changes case, where names don't: nothing leads elsewhere.
  bool sameEntry = false;

  // Windows can report a rename that only changes case as the new name created before the old one removed, which
  // has the same key as what is there then: nothing went away.
  if (change == Change::DELETED && !renamed && !mCaseSensitive && isNamedOtherwise(fromEntry)) return;

  const std::string toEntry = renamed ? nativeJoin(toDirectory, toName) : std::string();
  const std::string toKey = renamed ? pathKey(toEntry) : std::string();

  if (renamed) {
    sameEntry = toKey == fromKey;
    // Taken first, since the keys can be the same.
    std::vector<MovedLink> movedLinks;
    removeLinksAtOrBelow(fromKey, &movedLinks);
    removeLinksAtOrBelow(toKey);
    for (const MovedLink &link : movedLinks) {
      const std::string newPath = toEntry + link.suffix;
      const size_t separator = newPath.rfind(SEPARATOR);
      const std::string key = addLink(newPath.substr(0, separator), newPath.substr(separator + 1));
      if (!key.empty()) moved.insert(key);
      // Where it still leads, what was reported still holds.
      auto added = mLinks.find(key);
      if (added != mLinks.end() && *added->second.targetKey == link.targetKey) added->second.shown = link.shown;
    }
    if (mLinks.count(toKey) == 0) {
      if (std::string key = addLink(toDirectory, toName); !key.empty()) moved.insert(std::move(key));
    }
    if (!sameEntry) linksThrough(toKey, toExact, toBelow);
  } else if (change == Change::DELETED) {
    removeLinksAtOrBelow(fromKey);
#if defined(__APPLE__)
    // FSEvents tells what is still there by following symlinks: a dangling one can be reported as deleted.
    if (std::string key = addLink(fromDirectory, fromName); !key.empty()) moved.insert(std::move(key));
#endif
  } else if (mayBeNew) {
    // Nothing is below a new entry yet: what was there went away unseen, while excluded say.
    if (change == Change::CREATED) removeLinksAtOrBelow(fromKey);
    if (std::string key = addLink(fromDirectory, fromName); !key.empty()) moved.insert(std::move(key));
  }
  if (!sameEntry) linksThrough(fromKey, fromExact, fromBelow);

  if (change == Change::MODIFIED && !renamed) {
    // A directory reported as modified (Windows does whenever an entry in it changes) changes nothing below it.
    fromBelow.clear();
    reconcile(fromKey, fromExact, fromBelow, Change::MODIFIED, false, false, moved, derived);
    return;
  }
  // What a directory created holds is reported after it, by every watcher, but not what is below a symlink to one.
  bool plainDirectory = false;
  if (change == Change::CREATED && !renamed && !fromBelow.empty()) {
    std::error_code error;
    plainDirectory = fs::symlink_status(toPath(fromEntry), error).type() == fs::file_type::directory;
  }
  reconcile(fromKey, fromExact, fromBelow, renamed || change == Change::DELETED ? Change::DELETED : Change::CREATED,
    false, plainDirectory, moved, derived);
  if (renamed) {
    const size_t fromSide = derived.size();
    reconcile(toKey, toExact, toBelow, Change::CREATED, true, false, moved, derived);
    // A symlink that lost what it led to and found it again within one rename (another file renamed over a symlink in
    // its chain) only had what it leads to replaced.
    for (size_t created = fromSide; created < derived.size(); ++created) {
      if (derived[created].change != Change::CREATED) continue;
      for (size_t deleted = 0; deleted < fromSide; ++deleted) {
        if (derived[deleted].change != Change::DELETED || derived[deleted].directory != derived[created].directory ||
          derived[deleted].name != derived[created].name) continue;
        derived[deleted].change = Change::REPLACED;
        derived[deleted].targetDirectory = derived[created].targetDirectory;
        derived[deleted].targetName = derived[created].targetName;
        derived.erase(derived.begin() + created--);
        break;
      }
    }
  }
}

// Brings the symlinks leading through the path an event was about up to date, and reports what it means for them, by
// what the event says happened there: whatever is on disk by now, its opposite may already be queued. Each one is
// looked up again first, so one gone unseen is dropped instead of reported. Where the event can't tell what it means
// (a symlink in the middle of a chain replaced, a directory above the target moved in), what is on disk tells,
// against what was last reported. renamedTo: the event is the arrival side of a rename, which replaces what was there.
// plainDirectory: the event created a directory, whose contents are reported next.
void SymlinkIndex::reconcile(const std::string &key, const std::set<std::string> &exact,
  const std::set<std::string> &below, Change change, bool renamedTo, bool plainDirectory,
  const std::set<std::string> &skipped, std::vector<Derived> &derived) {
  std::set<std::string> keys(exact);
  keys.insert(below.begin(), below.end());
  for (const std::string &linkKey : keys) {
    if (skipped.count(linkKey) > 0) continue;
    auto found = mLinks.find(linkKey);
    if (found == mLinks.end()) continue;
    Entry &entry = *found;
    Link &link = entry.second;
    const std::string oldTarget = *link.targetKey;
    const bool wasReported = reported(entry);
    bool present = false;
    if (!resolve(found, present)) continue;
    const bool isReported = reported(entry);
    // A removal is of what it led to before, a creation of what it leads to now.
    const bool atTarget = exact.count(linkKey) > 0 &&
      (change == Change::DELETED ? oldTarget : *link.targetKey) == key;
    const bool above = exact.count(linkKey) == 0;
    auto show = [&](Change shown) {
      if (shown == Change::MODIFIED && oldTarget != *link.targetKey) shown = Change::REPLACED;
      link.shown = shown != Change::DELETED;
      if (shown == Change::DELETED ? wasReported : isReported) emit(shown, entry, derived);
    };

    if (change == Change::DELETED) {
      if (link.shown) show(Change::DELETED);
    } else if (atTarget && change == Change::MODIFIED) {
      // FSEvents can report a file that appeared as modified.
      if (link.shown || present) show(link.shown ? Change::MODIFIED : Change::CREATED);
    } else if (atTarget && change == Change::CREATED) {
      if (!link.shown) {
        show(Change::CREATED);
      } else if (renamedTo) {
        // Saved by renaming another file over it.
        show(Change::REPLACED);
      }
    } else if (above && change == Change::CREATED && plainDirectory) {
      // The creation of the target comes with what the directory holds.
    } else if (link.shown && !present) {
      show(Change::DELETED);
    } else if (!link.shown && present) {
      show(Change::CREATED);
    } else if (link.shown && *link.targetKey != oldTarget) {
      show(Change::REPLACED);
    }
  }
}

std::string SymlinkIndex::keyOf(const std::string &path) const {
  return comparable(withoutTrailingSeparators(toGeneric(path)), mCaseSensitive);
}

// A path as a watcher reports it, through its real directory when it is below a symlink to a directory in the tree,
// which the watcher may report that directory's paths through: symlinks lead to real paths, and the path stays the
// same whichever way the watcher reports it. Looked up only below such a symlink.
std::string SymlinkIndex::physical(const std::string &path) const {
  if (!mThroughDirectoryLinks || mTreeDirectoryLinks == 0) return path;
  const std::string key = keyOf(path);
  bool aliased = false;
  for (size_t slash = key.find('/', 1); slash != std::string::npos && !aliased; slash = key.find('/', slash + 1)) {
    const auto link = mLinks.find(std::string_view(key).substr(0, slash));
    aliased = link != mLinks.end() && link->second.treeDirectory;
  }
  return aliased ? fromGeneric(spelled(realParent(toPath(path)))) : path;
}

std::string SymlinkIndex::pathKey(const std::string &path) const {
  return keyOf(physical(path));
}

// A real path as the watchers spell it: below the watched path, through the watched path as it was given.
std::string SymlinkIndex::spelled(const fs::path &real) const {
  const std::string generic = toGeneric(fromPath(real));
  const std::string key = comparable(generic, mCaseSensitive);
  if (key == mRealWatchedKey || isBelowKey(key, mRealWatchedKey)) {
    std::string rest = generic.substr(generic.size() - (key.size() - mRealWatchedKey.size()));
    if (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
    return rest.empty() ? mWatchedPath : join(mWatchedPath, rest);
  }
  return generic;
}

std::string SymlinkIndex::nativeJoin(const std::string &directory, const std::string &name) const {
  if (directory.empty() || directory.back() == SEPARATOR) return directory + name;
  return directory + SEPARATOR + name;
}

bool SymlinkIndex::isBelowKey(const std::string &key, const std::string &ancestor) const {
  if (ancestor.empty()) return false;
  if (key.size() <= ancestor.size() || key.compare(0, ancestor.size(), ancestor) != 0) return false;
  return ancestor.back() == '/' || key[ancestor.size()] == '/';
}

bool SymlinkIndex::isExcludedKey(const std::string &key) const {
  for (const std::string &excluded : mExcludedKeys) {
    if (key == excluded || isBelowKey(key, excluded)) return true;
  }
  return false;
}

void SymlinkIndex::CompactString::assign(std::string_view value) {
  if (value.empty()) {
    mChars.reset();
    return;
  }
  // Zeroed, so the copy is terminated.
  auto chars = std::make_unique<char[]>(value.size() + 1);
  value.copy(chars.get(), value.size());
  mChars = std::move(chars);
}

void SymlinkIndex::Dependencies::allocate(size_t count) {
  mKeys = count == 0 ? nullptr : std::make_unique<const std::string *[]>(count + 1);
}

const std::string *const *SymlinkIndex::Dependencies::end() const {
  const std::string *const *key = begin();
  if (key) {
    while (*key) ++key;
  }
  return key;
}

// One string for the two where they are the same, as on a case-sensitive filesystem with '/' for a separator.
std::string_view SymlinkIndex::pathOf(const std::string &key, const Link &link) {
  return link.path.empty() ? std::string_view(key) : link.path.view();
}

bool SymlinkIndex::reported(const Entry &entry) const {
  return entry.second.followed && !isExcludedKey(entry.first) && !isExcludedKey(*entry.second.targetKey);
}

// Returns its key, empty if it isn't a symlink.
std::string SymlinkIndex::addLink(const std::string &directory, const std::string &name) {
  const std::string path = physical(nativeJoin(directory, name));
  const std::string key = keyOf(path);
  auto found = mLinks.find(key);
  bool present = false;
  if (found == mLinks.end()) {
    Resolution resolution;
    if (!follow(path, resolution, present)) return std::string();
    Link link;
    link.path.assign(path == key ? std::string_view() : std::string_view(path));
    link.shown = present;
    index(mLinks.emplace(key, std::move(link)).first, std::move(resolution));
  } else {
    // Preserve what the events reported if the link still leads to the same target.
    Link &link = found->second;
    const std::string target = *link.targetKey;
    link.path.assign(path == key ? std::string_view() : std::string_view(path));
    if (!resolve(found, present)) return std::string();
    if (*link.targetKey != target) link.shown = present;
  }
  return key;
}

// Follows the symlink of entry again from what is on disk now. False if it isn't a symlink anymore, which leaves it
// out of the index. present: what it leads to exists.
bool SymlinkIndex::resolve(Links::iterator entry, bool &present) {
  Resolution resolution;
  const bool isLink = follow(std::string(pathOf(entry->first, entry->second)), resolution, present);
  unindex(*entry);
  if (!isLink) {
    mLinks.erase(entry);
    return false;
  }
  index(entry, std::move(resolution));
  return true;
}

bool SymlinkIndex::follow(const std::string &path, Resolution &resolution, bool &present) const {
  fs::path current = toPath(path);
  bool ended = false;
  bool isDirectory = false;
  std::string target;
  present = false;
  int hop = 0;
  for (; hop <= MAX_HOPS; ++hop) {
    std::error_code error;
    const fs::file_status status = fs::symlink_status(current, error);
    const bool isLink = !error && fs::is_symlink(status);
    if (hop > 0) {
      if (hop > 1) resolution.dependencies.push_back(std::move(resolution.targetKey));
      target = spelled(current);
      resolution.targetKey = comparable(target, mCaseSensitive);
    } else if (!isLink) {
      return false;
    }
    if (!isLink) {
      present = !error && fs::exists(status);
#if defined(__linux__)
      isDirectory = present && fs::is_directory(status);
#else
      // A Windows junction isn't a symlink, but still leads to a directory.
      isDirectory = present && fs::is_directory(current, error);
#endif
      ended = true;
      break;
    }
    const fs::path next = fs::read_symlink(current, error);
    if (error) break;
    const fs::path written = next.is_absolute() ? next : current.parent_path() / next;
    current = resolveTarget(written, resolution.dependencies);
  }
  if (hop == 0) return false;
  if (ended && isBelowKey(resolution.targetKey, mWatchedKey)) {
    resolution.treeDirectory = isDirectory;
    resolution.followed = !isDirectory;
    if (resolution.followed && target != resolution.targetKey) resolution.target = std::move(target);
  }
  auto &dependencies = resolution.dependencies;
  std::sort(dependencies.begin(), dependencies.end());
  dependencies.erase(std::unique(dependencies.begin(), dependencies.end()), dependencies.end());
  const auto terminal = std::lower_bound(dependencies.begin(), dependencies.end(), resolution.targetKey);
  if (terminal != dependencies.end() && *terminal == resolution.targetKey) dependencies.erase(terminal);
  return true;
}

// The real path a symlink leads to hides the symlinks to directories written in it, which retargeting or removing
// changes where it leads too. Below the path as written, which events through it are spelled like; and each symlink in
// it by its own real path, for one written through another.
fs::path SymlinkIndex::resolveTarget(const fs::path &written, std::vector<std::string> &dependencies) const {
  const fs::path normal = written.lexically_normal();
  const std::string lexical = comparable(spelled(normal), mCaseSensitive);
  if (isBelowKey(lexical, mWatchedKey)) dependencies.push_back(lexical);
  auto addDependency = [&](const fs::path &prefix) {
    // Looked up at its real path: Windows doesn't always identify a symlink through another symlink.
    const fs::path real = realParent(prefix);
    std::error_code error;
    if (!fs::is_symlink(fs::symlink_status(real, error))) return;
    const std::string key = comparable(spelled(real), mCaseSensitive);
    if (isBelowKey(key, mWatchedKey) && key != lexical) dependencies.push_back(key);
  };

#if defined(__linux__)
  const std::string &path = written.native();
  if (mCaseSensitive && mWatchedPath == mWatchedKey && written.is_absolute() &&
      path.find("//") == std::string::npos) {
    // Probe the written prefixes in place. Usually there is no symlink to resolve for a dependency.
    const size_t lastSlash = path.rfind('/');
    std::string prefix = path.substr(0, lastSlash);
    const std::string_view leaf = std::string_view(path).substr(lastSlash + 1);
    bool plain = !leaf.empty() && leaf != "." && leaf != "..";
#if defined(__NR_openat2)
    if (plain && !prefix.empty() && mRealWatchedPathFound && mRealWatchedKey == mWatchedKey &&
        directoryHasNoSymlinks(prefix)) return normal;
#endif
    bool checkedDirectory = false;
    while (!prefix.empty()) {
      const size_t slash = prefix.rfind('/');
      const std::string_view name = std::string_view(prefix).substr(slash + 1);
      if (name == "." || name == "..") {
        // A probe of a directory alone does not establish permission to traverse a trailing dot component.
        if (prefix.size() == lastSlash) plain = false;
      } else {
        if (prefix == mRealWatchedKey ||
            !(isBelowKey(prefix, mRealWatchedKey) || isBelowKey(prefix, mWatchedKey))) break;
        struct stat status;
        const bool found = lstat(prefix.c_str(), &status) == 0;
        if (found && S_ISDIR(status.st_mode)) {
          checkedDirectory = true;
        } else {
          plain = false;
        }
        // A failed lookup may still resolve through a missing component followed by "..".
        if (!found || S_ISLNK(status.st_mode)) addDependency(prefix);
      }
      prefix.resize(slash);
    }

    if (plain && checkedDirectory && !prefix.empty()) {
      // Past the prefixes below a key, the loop stops at the real watched path or, unless its last name is a dot one,
      // at the watched path. Their real path is the one the constructor found, which spelled() relies on already:
      // looking it up again would take a realpath() for each symlink in the tree.
      std::error_code error;
      const fs::path base = mRealWatchedPathFound && (prefix == mRealWatchedKey || prefix == mWatchedKey) ?
        fs::path(mRealWatchedKey) : fs::canonical(prefix, error);
      if (!error) {
        // The remaining path was already checked for symlinks.
        if (base.native() == prefix) return normal;
        return (base / path.substr(prefix.size() + 1)).lexically_normal();
      }
    }
    return realParent(written);
  }
#endif

  const fs::path current = realParent(written);
  for (fs::path prefix = written.parent_path(); !prefix.empty(); prefix = prefix.parent_path()) {
    const fs::path name = prefix.filename();
    if (name.empty() || prefix == prefix.parent_path()) break;
    if (name == "." || name == "..") continue;
    if (!isBelowKey(comparable(spelled(prefix), mCaseSensitive), mWatchedKey)) break;
    addDependency(prefix);
  }
  return current;
}

void SymlinkIndex::index(Links::iterator entry, Resolution &&resolution) {
  Link &link = entry->second;
  auto add = [&](std::string &key) {
    auto [bucket, inserted] = mThrough.try_emplace(std::move(key));
    auto &links = bucket->second;
    const auto place = std::lower_bound(links.begin(), links.end(), &*entry, std::less<const Entry *>());
    try {
      links.insert(place, &*entry);
    } catch (...) {
      if (inserted) mThrough.erase(bucket);
      throw;
    }
    return &bucket->first;
  };
  try {
    link.dependencies.allocate(resolution.dependencies.size());
    link.targetKey = add(resolution.targetKey);
    for (size_t i = 0; i < resolution.dependencies.size(); ++i) {
      link.dependencies.set(i, add(resolution.dependencies[i]));
    }
    link.target.assign(resolution.target);
  } catch (...) {
    unindex(*entry);
    mLinks.erase(entry);
    throw;
  }
  link.followed = resolution.followed;
  link.treeDirectory = resolution.treeDirectory;
  if (link.treeDirectory) ++mTreeDirectoryLinks;
}

// It no longer leads to a directory in the tree as far as physical() is told, until it is resolved again.
void SymlinkIndex::unindex(Entry &entry) {
  Link &link = entry.second;
  if (link.treeDirectory) --mTreeDirectoryLinks;
  link.treeDirectory = false;
  auto drop = [&](const std::string &key) {
    const auto found = mThrough.find(key);
    auto &links = found->second;
    const auto place = std::lower_bound(links.begin(), links.end(), &entry, std::less<const Entry *>());
    links.erase(place);
    if (links.empty()) mThrough.erase(found);
  };
  if (link.targetKey) {
    drop(*link.targetKey);
    link.targetKey = nullptr;
  }
  for (const std::string *path : link.dependencies) drop(*path);
  link.dependencies.clear();
}

void SymlinkIndex::linksThrough(const std::string &key, std::set<std::string> &exact,
  std::set<std::string> &below) const {
  auto found = mThrough.find(key);
  if (found != mThrough.end()) {
    for (const Entry *entry : found->second) exact.insert(entry->first);
  }
  const std::string prefix = key.back() == '/' ? key : key + "/";
  for (auto i = mThrough.lower_bound(prefix); i != mThrough.end() && i->first.compare(0, prefix.size(), prefix) == 0;
    ++i) {
    for (const Entry *entry : i->second) below.insert(entry->first);
  }
}

void SymlinkIndex::removeLinksAtOrBelow(const std::string &key, std::vector<MovedLink> *moved) {
  auto remove = [&](Links::iterator entry) {
    if (moved) {
      const Link &link = entry->second;
      const std::string_view path = pathOf(entry->first, link);
      // The key and the path can use different spellings.
      const size_t suffix = (std::min)(entry->first.size() - key.size(), path.size());
      moved->push_back({std::string(path.substr(path.size() - suffix)), *link.targetKey, link.shown});
    }
    unindex(*entry);
    mLinks.erase(entry);
  };
  auto found = mLinks.find(key);
  if (found != mLinks.end()) remove(found);
  const std::string prefix = key.back() == '/' ? key : key + "/";
  for (auto i = mLinks.lower_bound(prefix); i != mLinks.end() && i->first.compare(0, prefix.size(), prefix) == 0;) {
    remove(i++);
  }
}

// Under the path the watcher reports the symlink's own events under, which can be through a symlink to its directory,
// and change when that symlink does: looked up now, at the event's place in the stream.
void SymlinkIndex::emit(Change change, const Entry &entry, std::vector<Derived> &derived) const {
  const Link &link = entry.second;
  const std::string_view path = pathOf(entry.first, link);
  const size_t separator = path.rfind(SEPARATOR);
  const std::string linkDirectory(path.substr(0, separator));
  const std::string name(path.substr(separator + 1));
  std::string directory;
  if (!mReportedDirectory || !mReportedDirectory(linkDirectory, directory)) directory = linkDirectory;
  if (directory != linkDirectory && isExcludedKey(keyOf(nativeJoin(directory, name)))) return;
  if (link.followed) {
    const std::string_view target = link.target.empty() ? std::string_view(*link.targetKey) : link.target.view();
    const size_t slash = target.rfind('/');
    derived.push_back({ change, directory, name, fromGeneric(std::string(target.substr(0, slash))),
      std::string(target.substr(slash + 1)) });
  } else {
    derived.push_back({ change, directory, name, std::string(), std::string() });
  }
}
