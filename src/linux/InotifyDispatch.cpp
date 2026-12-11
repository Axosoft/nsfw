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
  if (kernelDescriptor < 1) return nullptr;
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

InotifyDispatch::Joiners::iterator InotifyDispatch::findJoiner(int kernelDescriptor, Subscriber subscriber) {
  const auto range = mJoiners.equal_range(kernelDescriptor);
  for (auto it = range.first; it != range.second; ++it) {
    if (it->second.subscriber == subscriber) return it;
  }
  return mJoiners.end();
}

bool InotifyDispatch::isWatched(int kernelDescriptor) {
  return mOwners.find(kernelDescriptor) != nullptr || mJoiners.find(kernelDescriptor) != mJoiners.end();
}

void InotifyDispatch::eraseOwner(int kernelDescriptor, State &state) {
  auto page = state.ownedPages.find(kernelDescriptor / Owners::OWNERS_PER_PAGE);
  page->second &= ~(UINT64_C(1) << (kernelDescriptor % Owners::OWNERS_PER_PAGE));
  if (page->second == 0) state.ownedPages.erase(page);
  mOwners.erase(kernelDescriptor);
}

// The next descriptor of its own that the subscriber doesn't hold.
int InotifyDispatch::translate(State &state, int kernelDescriptor) {
  if (state.translations.size() >= static_cast<size_t>(mLastDescriptor - mFirstTranslated) + 1) return -1;
  int descriptor = state.lastTranslated;
  do {
    descriptor = descriptor == mLastDescriptor ? mFirstTranslated : descriptor + 1;
  } while (state.translations.count(descriptor) != 0);
  state.lastTranslated = descriptor;
  state.translations.emplace(descriptor, kernelDescriptor);
  return descriptor;
}

int InotifyDispatch::add(Subscriber subscriber, int kernelDescriptor, uint32_t mask) {
  const uint32_t events = mask & IN_ALL_EVENTS;
  Owner *owner = mOwners.find(kernelDescriptor);
  if (owner != nullptr && owner->is(subscriber)) {
    owner->events |= events;
    return kernelDescriptor;
  }
  auto joiner = findJoiner(kernelDescriptor, subscriber);
  if (joiner != mJoiners.end()) {
    joiner->second.events |= events;
    return joiner->second.descriptor;
  }
  State &state = *mStates[subscriber];
  // The kernel's descriptor is new to the subscriber only when the kernel's watch is: one that another subscriber
  // kept may be one this subscriber had before, with that descriptor.
  const bool added = owner == nullptr && mJoiners.find(kernelDescriptor) == mJoiners.end();
  int descriptor = kernelDescriptor;
  if (added && kernelDescriptor > 0 && !isTranslated(kernelDescriptor)) {
    auto &bits = state.ownedPages[kernelDescriptor / Owners::OWNERS_PER_PAGE];
    bits |= UINT64_C(1) << (kernelDescriptor % Owners::OWNERS_PER_PAGE);
    mOwners.insert(kernelDescriptor, subscriber, events);
  } else {
    descriptor = translate(state, kernelDescriptor);
    if (descriptor == -1) return -1;
    mJoiners.emplace(kernelDescriptor, Joiner{descriptor, subscriber, events});
  }
  return descriptor;
}

InotifyDispatch::Removal InotifyDispatch::remove(Subscriber subscriber, int descriptor) {
  State &state = *mStates[subscriber];
  int kernelDescriptor = descriptor;
  if (isTranslated(descriptor)) {
    auto translation = state.translations.find(descriptor);
    if (translation == state.translations.end()) {
      return { -1, false };
    }
    kernelDescriptor = translation->second;
    state.translations.erase(translation);
    mJoiners.erase(findJoiner(kernelDescriptor, subscriber));
  } else {
    const Owner *owner = mOwners.find(descriptor);
    if (owner == nullptr || !owner->is(subscriber)) {
      return { -1, false };
    }
    eraseOwner(descriptor, state);
  }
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
      if (state != nullptr && !state->leaving && !state->empty()) {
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
      if (!state.leaving) deliveries.push_back({ owner->subscriber(), kernelDescriptor });
      eraseOwner(kernelDescriptor, state);
    }
    const auto range = mJoiners.equal_range(kernelDescriptor);
    for (auto it = range.first; it != range.second; ++it) {
      const auto &joiner = it->second;
      State &state = *mStates[joiner.subscriber];
      state.translations.erase(joiner.descriptor);
      if (!state.leaving) deliveries.push_back({ joiner.subscriber, joiner.descriptor });
    }
    mJoiners.erase(range.first, range.second);
    return;
  }

  // The kernel's mask is the sum of what the subscribers asked for, so each one gets what its own mask asks for:
  // IN_MOVE_SELF only goes to the subscriber that watches the directory as its root. IN_UNMOUNT isn't asked for.
  const bool forAll = mask & IN_UNMOUNT;
  if (owner != nullptr && (forAll || (mask & owner->events)) && !mStates[owner->subscriber()]->leaving) {
    deliveries.push_back({ owner->subscriber(), kernelDescriptor });
  }
  const auto range = mJoiners.equal_range(kernelDescriptor);
  for (auto it = range.first; it != range.second; ++it) {
    const auto &joiner = it->second;
    if ((forAll || (mask & joiner.events)) && !mStates[joiner.subscriber]->leaving) {
      deliveries.push_back({ joiner.subscriber, joiner.descriptor });
    }
  }
}

bool InotifyDispatch::leave(Subscriber subscriber, size_t limit, std::vector<int> &unwatched) {
  State &state = *mStates[subscriber];
  state.leaving = true;
  while (limit-- && !state.empty()) {
    int descriptor;
    if (!state.translations.empty()) {
      descriptor = state.translations.begin()->first;
    } else {
      auto page = state.ownedPages.begin();
      descriptor = page->first * Owners::OWNERS_PER_PAGE + __builtin_ctzll(page->second);
    }
    const Removal removal = remove(subscriber, descriptor);
    if (removal.last) unwatched.push_back(removal.kernelDescriptor);
  }
  return !state.empty();
}
