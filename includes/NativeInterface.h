#ifndef NSFW_NATIVE_INTERFACE_H
#define NSFW_NATIVE_INTERFACE_H

#if defined(_WIN32)
#include "../includes/win32/Controller.h"
using NativeImplementation = Controller;
#elif defined(__APPLE_CC__)
#include "../includes/osx/FSEventsService.h"
using NativeImplementation = FSEventsService;
#elif defined(__linux__) || defined(__FreeBSD__)
#include "../includes/linux/InotifyService.h"
using NativeImplementation = InotifyService;
#endif

#include "PathFilter.h"
#include "Queue.h"
#include "WatchError.h"
#include <vector>
#include <future>

class NativeInterface {
public:
  // recursive: false only reports the entries of path itself, and follows no symlink.
  NativeInterface(const std::string &path, const std::vector<std::string> &excludedPaths,
    const FilterOptions &filterOptions, bool recursive, bool followFileSymlinks,
    std::shared_ptr<EventQueue> queue, bool sharedInotify = true);
  ~NativeInterface();

  WatchError getError();
  bool hasErrored();
  bool isWatching();
  std::future<bool> updateExcludedPaths(const std::vector<std::string> &excludedPaths);
  void updateExcludedPatterns(const std::vector<std::string> &excludedPatterns);
  std::future<WatchError> reloadGitignore();

private:
  std::shared_ptr<EventQueue> mQueue;
  std::shared_ptr<PathFilter> mFilter;
  std::shared_ptr<SymlinkIndex> mSymlinks;
  std::unique_ptr<NativeImplementation> mNativeInterface;
};

#endif
