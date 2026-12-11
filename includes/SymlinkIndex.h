#ifndef NSFW_SYMLINK_INDEX_H
#define NSFW_SYMLINK_INDEX_H

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// The symlinks below the watched path that lead to a file below it too, so a change of that file is also reported
// under each symlink: none of the watchers reports it there, since the symlink's own directory entry doesn't change.
//
// What it holds grows with the number of symlinks only. The watcher tells it about the ones it finds while it lists
// the tree, see linkFound(); the queue about every event, see eventHappened(), so the symlinks created, removed,
// retargeted or renamed afterwards are followed on every platform.
//
// A symlink is reported as what it leads to is: modified when its target is, deleted when its target is removed or
// renamed away (it dangles), created when its target appears. A chain of symlinks counts as a whole: each link in it
// changing counts as its target changing. A cycle, or a target that is a directory, outside the watched path or in
// an excluded path, is not followed.
//
// Paths are absolute and spelled as the native watchers spell them. Used from the watcher threads and the workers that
// update exclusions, so every call locks.
class SymlinkIndex {
public:
  // REPLACED is delivered as MODIFIED at the link, but starts a new group when modifications are coalesced.
  enum class Change { CREATED, DELETED, MODIFIED, REPLACED };

  // A change to report under a symlink, and the file it leads to, which an ignored target makes ignored too.
  struct Derived {
    Change change;
    std::string directory, name;
    std::string targetDirectory, targetName;
  };

  // Whether name in directory is a directory not to look into.
  using IgnoredDirectory = std::function<bool(const std::string &directory, const std::string &name)>;
  // Sets reported to the path the watcher reports the real directory `directory` under, as of the events it told so
  // far; false to keep `directory`.
  using ReportedDirectory = std::function<bool(const std::string &directory, std::string &reported)>;

  // throughDirectoryLinks: the watcher follows symlinks to directories, so it may report a path in the tree through
  // one of them (the Linux tree holds a directory where it saw it first).
  SymlinkIndex(const std::string &watchedPath, const std::vector<std::string> &excludedPaths, bool caseSensitive,
    bool throughDirectoryLinks);
  ~SymlinkIndex();

  // Lists the watched tree once, in the background, for the symlinks already there, for a watcher that doesn't list
  // it itself. Skips the excluded directories and the ones ignored says to, and doesn't go through symlinks.
  void walk(IgnoredDirectory ignored);
  void stopWalk();

  void setExcludedPaths(const std::vector<std::string> &excludedPaths);
  void clearLinks();

  // For a watcher that reports a directory through a symlink to it: the changes under a symlink in it are reported
  // where the watcher reports the symlink's own. Called from eventHappened() only, so it must be safe to call from
  // whatever thread tells events; nullptr to stop.
  void setReportedDirectory(ReportedDirectory reportedDirectory);

  // name in directory, which a watcher listing the tree found to be a symlink.
  void linkFound(const std::string &directory, const std::string &name);
  void refreshExcludedLink(const std::string &directory, const std::string &name);

  // Follows an event that happened at from (and to, for a rename) and appends what it means for the symlinks leading
  // there, in order. renamed: to is where from went, else to is empty.
  void eventHappened(Change change, bool renamed, const std::string &fromDirectory, const std::string &fromName,
    const std::string &toDirectory, const std::string &toName, std::vector<Derived> &derived);

private:
  // A string that is empty for most symlinks, in one pointer: null when empty, else its own NUL-terminated copy. Paths
  // hold no NUL.
  class CompactString {
  public:
    void assign(std::string_view value);
    bool empty() const { return !mChars; }
    std::string_view view() const { return mChars ? std::string_view(mChars.get()) : std::string_view(); }

  private:
    std::unique_ptr<char[]> mChars;
  };
  // The keys besides its target that a chain of symlinks goes through, owned by mThrough: one null-terminated array,
  // filled in order, so a partly filled one still lists what it holds. Null for a link that leads directly to its
  // target, as nearly all do.
  class Dependencies {
  public:
    // Room for count keys, all null; none for 0.
    void allocate(size_t count);
    void set(size_t index, const std::string *key) { mKeys[index] = key; }
    void clear() { mKeys.reset(); }
    const std::string *const *begin() const { return mKeys.get(); }
    const std::string *const *end() const;

  private:
    std::unique_ptr<const std::string *[]> mKeys;
  };
  // One per symlink, so what most of them leave empty takes a pointer only.
  struct Link {
    // As the native watchers spell it, unless its key spells it the same, see pathOf().
    CompactString path;
    // Owned by mThrough.
    const std::string *targetKey = nullptr;
    Dependencies dependencies;
    // The followed target's spelling is stored separately only when it differs from its key.
    CompactString target;
    // It leads to a path below the watched one that isn't a directory, which may not exist.
    bool followed = false;
    // Whether what it leads to was last reported there: what its events have told, which the disk may be ahead of.
    // Only reporting changes it, but where nothing was reported yet, from what is on disk.
    bool shown = false;
    // It leads to a directory below the watched path, which the watcher may report paths through.
    bool treeDirectory = false;
  };
  // By the keys of their paths: comparable, '/' separated. Ordered, so the symlinks below a directory are a range, and
  // looked up by a part of a key without copying it.
  using Links = std::map<std::string, Link, std::less<>>;
  // A symlink with its key. Its address tells it from the others for as long as mLinks holds it.
  using Entry = Links::value_type;
  struct Resolution {
    std::vector<std::string> dependencies;
    std::string targetKey;
    std::string target;
    bool followed = false;
    bool treeDirectory = false;
  };
  struct MovedLink {
    std::string suffix, targetKey;
    bool shown;
  };
  void walkTree(const IgnoredDirectory &ignored);
  std::string keyOf(const std::string &path) const;
  std::string physical(const std::string &path) const;
  std::string pathKey(const std::string &path) const;
  void reconcile(const std::string &key, const std::set<std::string> &exact, const std::set<std::string> &below,
    Change change, bool renamedTo, bool plainDirectory, const std::set<std::string> &skipped,
    std::vector<Derived> &derived);
  std::string spelled(const std::filesystem::path &real) const;
  std::string nativeJoin(const std::string &directory, const std::string &name) const;
  bool isExcludedKey(const std::string &key) const;
  bool isBelowKey(const std::string &key, const std::string &ancestor) const;
  static std::string_view pathOf(const std::string &key, const Link &link);
  bool reported(const Entry &entry) const;
  std::string addLink(const std::string &directory, const std::string &name);
  bool resolve(Links::iterator entry, bool &present);
  bool follow(const std::string &path, Resolution &resolution, bool &present) const;
  std::filesystem::path resolveTarget(const std::filesystem::path &written,
    std::vector<std::string> &dependencies) const;
  void index(Links::iterator entry, Resolution &&resolution);
  void unindex(Entry &entry);
  void linksThrough(const std::string &key, std::set<std::string> &exact, std::set<std::string> &below) const;
  void removeLinksAtOrBelow(const std::string &key, std::vector<MovedLink> *moved = nullptr);
  void emit(Change change, const Entry &entry, std::vector<Derived> &derived) const;

  const bool mCaseSensitive;
  const bool mThroughDirectoryLinks;
  // How many of the symlinks lead to a directory in the tree.
  size_t mTreeDirectoryLinks = 0;
  // The watched path as the watcher was given it, '/' separated, and its key. Symlinks lead to real paths, which
  // are mapped below it through the key of its real path.
  std::string mNativeWatchedPath;
  std::string mWatchedPath;
  std::string mWatchedKey;
  std::string mRealWatchedKey;
  // The real path was found, and mRealWatchedKey is its key; else it is mWatchedKey.
  bool mRealWatchedPathFound = false;
  std::vector<std::string> mExcludedKeys;
  ReportedDirectory mReportedDirectory;
  Links mLinks;
  // The symlinks each path in a chain is in, by that path's key, in the order of their addresses. Ordered, so the paths
  // below a directory are a range.
  std::map<std::string, std::vector<const Entry *>> mThrough;
  std::mutex mMutex;
  std::thread mWalk;
  std::atomic<bool> mStopWalk{false};
};

#endif
