#include "../../includes/linux/InotifyDispatch.h"

InotifyDispatch::InotifyDispatch(int firstTranslated, int lastDescriptor):
  mFirstTranslated(firstTranslated),
  mLastDescriptor(lastDescriptor) {}

InotifyDispatch::Subscriber InotifyDispatch::subscribe() {
  Subscriber subscriber = 0;
  while (subscriber < mStates.size() && mStates[subscriber]) {
    ++subscriber;
  }
  if (subscriber == MAX_SUBSCRIBERS) {
    return NO_SUBSCRIBER;
  }
  auto state = std::make_unique<State>();
  state->lastTranslated = mLastDescriptor;
  if (subscriber == mStates.size()) {
    mStates.push_back(std::move(state));
  } else {
    mStates[subscriber] = std::move(state);
  }
  ++mSubscriberCount;
  return subscriber;
}

void InotifyDispatch::unsubscribe(Subscriber subscriber) {
  // A watch it still held would tell its events to whoever gets its number next.
  std::vector<int> unwatched;
  leave(subscriber, SIZE_MAX, unwatched);
  mStates[subscriber].reset();
  --mSubscriberCount;
}

InotifyDispatch::Owner *InotifyDispatch::Owners::find(int kernelDescriptor) {
  auto page = mPages.find(kernelDescriptor / OWNERS_PER_PAGE);
  if (page == mPages.end()) {
    return nullptr;
  }
  Owner &owner = page->second.owners[kernelDescriptor % OWNERS_PER_PAGE];
  return owner.member != 0 ? &owner : nullptr;
}

void InotifyDispatch::Owners::insert(int kernelDescriptor, Subscriber subscriber, uint32_t events) {
  Page &page = mPages[kernelDescriptor / OWNERS_PER_PAGE];
  page.owners[kernelDescriptor % OWNERS_PER_PAGE] = { subscriber + 1, events };
  ++page.used;
}

void InotifyDispatch::Owners::erase(int kernelDescriptor) {
  auto page = mPages.find(kernelDescriptor / OWNERS_PER_PAGE);
  page->second.owners[kernelDescriptor % OWNERS_PER_PAGE] = {};
  if (--page->second.used == 0) {
    mPages.erase(page);
  }
}

InotifyDispatch::Joiner *InotifyDispatch::findJoiner(int kernelDescriptor, Subscriber subscriber) {
  return mJoiners.find(kernelDescriptor, [subscriber](const Joiner &joiner) {
    return joiner.subscriber == subscriber;
  });
}

bool InotifyDispatch::isWatched(int kernelDescriptor) {
  return mOwners.find(kernelDescriptor) != nullptr || mJoiners.find(kernelDescriptor) != nullptr;
}

// The next descriptor of its own that the subscriber doesn't hold.
int InotifyDispatch::translate(State &state, int kernelDescriptor) {
  if (state.translations.size() >= static_cast<size_t>(mLastDescriptor - mFirstTranslated) + 1) return -1;
  int descriptor = state.lastTranslated;
  do {
    descriptor = descriptor == mLastDescriptor ? mFirstTranslated : descriptor + 1;
  } while (state.translations.find(descriptor) != nullptr);
  state.lastTranslated = descriptor;
  state.translations.insert({ descriptor, kernelDescriptor });
  return descriptor;
}

int InotifyDispatch::add(Subscriber subscriber, int kernelDescriptor, uint32_t mask) {
  const uint32_t events = mask & IN_ALL_EVENTS;
  Owner *owner = mOwners.find(kernelDescriptor);
  if (owner != nullptr && owner->is(subscriber)) {
    owner->events |= events;
    return kernelDescriptor;
  }
  if (Joiner *joiner = findJoiner(kernelDescriptor, subscriber)) {
    joiner->events |= events;
    return joiner->descriptor;
  }
  State &state = *mStates[subscriber];
  // The kernel's descriptor is new to the subscriber only when the kernel's watch is: one that another subscriber
  // kept may be one this subscriber had before, with that descriptor.
  const bool added = owner == nullptr && mJoiners.find(kernelDescriptor) == nullptr;
  int descriptor = kernelDescriptor;
  if (added && !isTranslated(kernelDescriptor)) {
    mOwners.insert(kernelDescriptor, subscriber, events);
  } else {
    descriptor = translate(state, kernelDescriptor);
    if (descriptor == -1) return -1;
    mJoiners.insert({ kernelDescriptor, descriptor, subscriber, events });
  }
  ++state.watches;
  return descriptor;
}

InotifyDispatch::Removal InotifyDispatch::remove(Subscriber subscriber, int descriptor) {
  State &state = *mStates[subscriber];
  int kernelDescriptor = descriptor;
  if (isTranslated(descriptor)) {
    Translation *translation = state.translations.find(descriptor);
    if (translation == nullptr) {
      return { -1, false };
    }
    kernelDescriptor = translation->kernelDescriptor;
    state.translations.erase(translation);
    mJoiners.erase(findJoiner(kernelDescriptor, subscriber));
  } else {
    const Owner *owner = mOwners.find(descriptor);
    if (owner == nullptr || !owner->is(subscriber)) {
      return { -1, false };
    }
    mOwners.erase(descriptor);
  }
  --state.watches;
  return { kernelDescriptor, !isWatched(kernelDescriptor) };
}

void InotifyDispatch::removalQueued(int kernelDescriptor) {
  ++mPendingIgnored[kernelDescriptor];
}

void InotifyDispatch::route(int kernelDescriptor, uint32_t mask, std::vector<Delivery> &deliveries) {
  if (mask & IN_Q_OVERFLOW) {
    // The kernel dropped what came once its queue was full, the IN_IGNORED of the watches removed then too: none
    // still expected comes after this.
    mPendingIgnored.clear();
    for (Subscriber subscriber = 0; subscriber < mStates.size(); ++subscriber) {
      const State *state = mStates[subscriber].get();
      if (state != nullptr && !state->leaving && state->watches > 0) {
        deliveries.push_back({ subscriber, -1 });
      }
    }
    return;
  }

  auto pending = mPendingIgnored.find(kernelDescriptor);
  if (pending != mPendingIgnored.end()) {
    // About a watch that was removed, also when a new one has its descriptor by now: this instance queued its
    // events before the IN_IGNORED of the one removed.
    if ((mask & IN_IGNORED) && --pending->second == 0) {
      mPendingIgnored.erase(pending);
    }
    return;
  }

  Owner *owner = mOwners.find(kernelDescriptor);
  if (mask & IN_IGNORED) {
    // The kernel removed the watch: its directory is gone, or its filesystem unmounted.
    if (owner != nullptr) {
      State &state = *mStates[owner->subscriber()];
      if (!state.leaving) {
        --state.watches;
        deliveries.push_back({ owner->subscriber(), kernelDescriptor });
      }
      mOwners.erase(kernelDescriptor);
    }
    while (Joiner *joiner = mJoiners.find(kernelDescriptor)) {
      State &state = *mStates[joiner->subscriber];
      if (!state.leaving) {
        state.translations.erase(state.translations.find(joiner->descriptor));
        --state.watches;
        deliveries.push_back({ joiner->subscriber, joiner->descriptor });
      }
      mJoiners.erase(joiner);
    }
    return;
  }

  // The kernel's mask is the sum of what the subscribers asked for, so each one gets what its own mask asks for:
  // IN_MOVE_SELF only goes to the subscriber that watches the directory as its root. IN_UNMOUNT isn't asked for.
  const bool forAll = mask & IN_UNMOUNT;
  if (owner != nullptr && (forAll || (mask & owner->events)) && !mStates[owner->subscriber()]->leaving) {
    deliveries.push_back({ owner->subscriber(), kernelDescriptor });
  }
  mJoiners.forEach(kernelDescriptor, [&](const Joiner &joiner) {
    if ((forAll || (mask & joiner.events)) && !mStates[joiner.subscriber]->leaving) {
      deliveries.push_back({ joiner.subscriber, joiner.descriptor });
    }
  });
}

bool InotifyDispatch::leave(Subscriber subscriber, size_t limit, std::vector<int> &unwatched) {
  State &state = *mStates[subscriber];
  if (!state.leaving) {
    state.leaving = true;
    state.translations.clear();
    state.held.reserve(state.watches);
    mOwners.forEach([&state, subscriber](int kernelDescriptor, const Owner &owner) {
      if (owner.is(subscriber)) {
        state.held.push_back(kernelDescriptor);
      }
    });
    mJoiners.forEach([&state, subscriber](const Joiner &joiner) {
      if (joiner.subscriber == subscriber) {
        state.held.push_back(joiner.kernelDescriptor);
      }
    });
    state.watches = 0;
  }
  for (; limit > 0 && !state.held.empty(); --limit) {
    const int kernelDescriptor = state.held.back();
    state.held.pop_back();
    // Neither when the kernel removed the watch meanwhile, see route().
    const Owner *owner = mOwners.find(kernelDescriptor);
    if (owner != nullptr && owner->is(subscriber)) {
      mOwners.erase(kernelDescriptor);
    } else if (Joiner *joiner = findJoiner(kernelDescriptor, subscriber)) {
      mJoiners.erase(joiner);
    } else {
      continue;
    }
    if (!isWatched(kernelDescriptor)) {
      unwatched.push_back(kernelDescriptor);
    }
  }
  return !state.held.empty();
}
