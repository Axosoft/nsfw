#ifndef NSFW_EVENT_FD_H
#define NSFW_EVENT_FD_H

#include <cerrno>
#include <cstdint>
#include <sys/eventfd.h>
#include <unistd.h>

#include "FileDescriptor.h"

// A counter that wakes a thread polling it: readable from a signal() until the next clear(). Non-blocking, so a
// clear() of one already read returns at once.
class EventFd {
public:
  EventFd(): mDescriptor(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

  int get() const { return mDescriptor.get(); }
  bool isOpen() const { return mDescriptor.isOpen(); }

  // False, with errno set, if it isn't readable afterwards. A counter too full to add to is readable already.
  bool signal() const {
    const uint64_t one = 1;
    ssize_t written;
    do {
      written = write(mDescriptor.get(), &one, sizeof(one));
    } while (written == -1 && errno == EINTR);
    return written != -1 || errno == EAGAIN;
  }

  void clear() const {
    uint64_t count;
    ssize_t taken;
    do {
      taken = read(mDescriptor.get(), &count, sizeof(count));
    } while (taken == -1 && errno == EINTR);
  }

private:
  FileDescriptor mDescriptor;
};

#endif
