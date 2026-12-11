#ifndef NSFW_INOTIFY_DISPATCH_H
#define NSFW_INOTIFY_DISPATCH_H

#include <sys/inotify.h>

#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "DescriptorTable.h"

// Which subscribers watch each directory that an inotify instance they share watches, and which of them each event
// read from it is for. The kernel keeps one watch per directory in an instance, whoever adds it, so a kernel watch
// descriptor stands for a directory here. A subscriber has watch descriptors of its own, as it would in an instance
// of its own: removing its watch of a directory and adding it again gives it another one, even while the watch of
// another subscriber keeps the kernel's.
//
// It makes no system call. InotifyHub makes them and tells it what they returned, so a spec can replay what the
// kernel can't be made to do, see js/spec/slow/inotify-dispatch-spec.js.
class InotifyDispatch {
public:
  using Subscriber = uint32_t;
  static constexpr Subscriber NO_SUBSCRIBER = UINT32_MAX;

  // Linux gives each watch of an instance the descriptor after the last one it gave, so a subscriber that adds the
  // kernel's watch of a directory never had a watch with that descriptor, and takes it as its own, which costs it
  // the least. Elsewhere the kernel's descriptors may come back at once, so none is taken.
#ifdef __linux__
  static constexpr int DEFAULT_FIRST_TRANSLATED = 1 << 30;
#else
  static constexpr int DEFAULT_FIRST_TRANSLATED = 1;
#endif

  // firstTranslated to lastDescriptor: the descriptors a subscriber gets for a kernel watch it didn't add, one after
  // the other and around, skipping the ones it holds. A kernel watch with a descriptor among them is never taken as
  // the subscriber's own, so the two kinds can't meet.
  explicit InotifyDispatch(int firstTranslated = DEFAULT_FIRST_TRANSLATED, int lastDescriptor = INT_MAX);

  // NO_SUBSCRIBER when there are too many.
  Subscriber subscribe();
  // Once leave() released its watches.
  void unsubscribe(Subscriber subscriber);
  size_t subscribers() const { return mSubscriberCount; }

  // inotify_add_watch() gave kernelDescriptor to subscriber, which asked for mask: its descriptor for that watch, the
  // one it has if it watches the directory already. The masks it asks for add up, as with IN_MASK_ADD.
  int add(Subscriber subscriber, int kernelDescriptor, uint32_t mask);

  bool isWatched(int kernelDescriptor);

  struct Removal {
    // -1: the subscriber has no watch with that descriptor.
    int kernelDescriptor;
    // No subscriber watches the directory anymore: the caller removes the kernel's watch.
    bool last;
  };
  Removal remove(Subscriber subscriber, int descriptor);
  // inotify_rm_watch() removed the kernel's watch, so its IN_IGNORED is queued: what the instance tells about that
  // descriptor up to it is about the watch removed, whoever watches a directory with that descriptor by then.
  void removalQueued(int kernelDescriptor);

  struct Delivery {
    Subscriber subscriber;
    // -1 for IN_Q_OVERFLOW, as the kernel's.
    int descriptor;
  };
  // Adds to deliveries who gets an event read from the instance, and the descriptor it gets it with. The event of a
  // watch goes to the subscribers that asked for it. IN_IGNORED goes to all of them, and their watches are gone.
  // IN_Q_OVERFLOW goes to every subscriber that holds a watch.
  void route(int kernelDescriptor, uint32_t mask, std::vector<Delivery> &deliveries);

  // Releases up to limit of the watches of a subscriber that goes away, which gets no event from the first call on.
  // Adds to unwatched the kernel descriptors left without a subscriber, for the caller to remove. Whether the
  // subscriber still holds watches.
  bool leave(Subscriber subscriber, size_t limit, std::vector<int> &unwatched);

private:
  // The watch of the subscriber that added the kernel's, under the kernel's descriptor.
  struct Owner {
    // The subscriber's number plus one, 0 where there is no watch.
    uint32_t member : 20;
    // The IN_ALL_EVENTS bits it asked for.
    uint32_t events : 12;

    bool is(Subscriber subscriber) const { return member == subscriber + 1; }
    Subscriber subscriber() const { return member - 1; }
  };
  // The owners by kernel descriptor, each at its place in a page of consecutive descriptors. The kernel gives the
  // watches of a tree scanned at once consecutive descriptors, which fill their pages: a watcher alone in its instance
  // keeps little more than 4 bytes per directory here, and nothing else. A page goes with its last owner, so at worst,
  // with one owner left per page, each takes what a page does.
  class Owners {
  public:
    // Null when the descriptor has none.
    Owner *find(int kernelDescriptor);
    void insert(int kernelDescriptor, Subscriber subscriber, uint32_t events);
    void erase(int kernelDescriptor);
    // visit(kernelDescriptor, owner) for each one.
    template <typename Visit>
    void forEach(Visit visit) const {
      for (const auto &page : mPages) {
        for (int index = 0; index < OWNERS_PER_PAGE; ++index) {
          if (page.second.owners[index].member != 0) {
            visit(page.first * OWNERS_PER_PAGE + index, page.second.owners[index]);
          }
        }
      }
    }

  private:
    static constexpr int OWNERS_PER_PAGE = 64;
    struct Page {
      Owner owners[OWNERS_PER_PAGE] = {};
      uint32_t used = 0;
    };

    // By the descriptor of their first place over OWNERS_PER_PAGE.
    std::unordered_map<int, Page> mPages;
  };
  // The watch of a subscriber that found the kernel's added, under a descriptor of its own.
  struct Joiner {
    int kernelDescriptor;
    int descriptor;
    uint32_t subscriber : 20;
    uint32_t events : 12;

    int key() const { return kernelDescriptor; }
  };
  // What Owner::member holds.
  static constexpr Subscriber MAX_SUBSCRIBERS = (1 << 20) - 1;
  static_assert(IN_ALL_EVENTS == 0xfff, "Owner::events and Joiner::events hold the IN_ALL_EVENTS bits");

  // The kernel descriptor of a joiner's watch, by its own.
  struct Translation {
    int descriptor;
    int kernelDescriptor;

    int key() const { return descriptor; }
  };

  struct State {
    size_t watches = 0;
    int lastTranslated;
    DescriptorTable<Translation> translations;
    bool leaving = false;
    // While leaving: the kernel descriptors of the watches not released yet.
    std::vector<int> held;
  };

  bool isTranslated(int descriptor) const { return descriptor >= mFirstTranslated; }
  int translate(State &state, int kernelDescriptor);
  Joiner *findJoiner(int kernelDescriptor, Subscriber subscriber);

  const int mFirstTranslated;
  const int mLastDescriptor;
  Owners mOwners;
  DescriptorTable<Joiner> mJoiners;
  // By subscriber, null where there is none.
  std::vector<std::unique_ptr<State>> mStates;
  size_t mSubscriberCount = 0;
  // How many IN_IGNORED each kernel descriptor still has to tell, see removalQueued().
  std::unordered_map<int, uint32_t> mPendingIgnored;
};

#endif
