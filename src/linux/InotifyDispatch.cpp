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

InotifyDispatch::Member *InotifyDispatch::findMember(int kernelDescriptor, Subscriber subscriber) {
  return mMembers.find(kernelDescriptor, [subscriber](const Member &member) {
    return member.subscriber == subscriber;
  });
}

// The next descriptor of its own that the subscriber doesn't hold.
int InotifyDispatch::translate(State &state, int kernelDescriptor) {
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
  if (Member *member = findMember(kernelDescriptor, subscriber)) {
    member->events |= events;
    return member->descriptor;
  }
  State &state = *mStates[subscriber];
  // The kernel's descriptor is new to the subscriber only when the kernel's watch is: one that another subscriber
  // kept may be one this subscriber had before, with that descriptor.
  const bool added = mMembers.find(kernelDescriptor) == nullptr;
  const int descriptor = added && !isTranslated(kernelDescriptor) ? kernelDescriptor :
    translate(state, kernelDescriptor);
  mMembers.insert({ kernelDescriptor, descriptor, subscriber, events });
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
  }
  Member *member = findMember(kernelDescriptor, subscriber);
  if (member == nullptr || member->descriptor != descriptor) {
    return { -1, false };
  }
  mMembers.erase(member);
  --state.watches;
  return { kernelDescriptor, mMembers.find(kernelDescriptor) == nullptr };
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

  if (mask & IN_IGNORED) {
    // The kernel removed the watch: its directory is gone, or its filesystem unmounted.
    while (Member *member = mMembers.find(kernelDescriptor)) {
      const Member gone = *member;
      mMembers.erase(member);
      State &state = *mStates[gone.subscriber];
      if (state.leaving) {
        continue;
      }
      if (isTranslated(gone.descriptor)) {
        state.translations.erase(state.translations.find(gone.descriptor));
      }
      --state.watches;
      deliveries.push_back({ gone.subscriber, gone.descriptor });
    }
    return;
  }

  // The kernel's mask is the sum of what the subscribers asked for, so each one gets what its own mask asks for:
  // IN_MOVE_SELF only goes to the subscriber that watches the directory as its root. IN_UNMOUNT isn't asked for.
  const bool forAll = mask & IN_UNMOUNT;
  mMembers.forEach(kernelDescriptor, [&](const Member &member) {
    if ((forAll || (mask & member.events)) && !mStates[member.subscriber]->leaving) {
      deliveries.push_back({ member.subscriber, member.descriptor });
    }
  });
}

bool InotifyDispatch::leave(Subscriber subscriber, size_t limit, std::vector<int> &unwatched) {
  State &state = *mStates[subscriber];
  if (!state.leaving) {
    state.leaving = true;
    state.translations.clear();
    state.held.reserve(state.watches);
    mMembers.forEach([&state, subscriber](const Member &member) {
      if (member.subscriber == subscriber) {
        state.held.push_back(member.kernelDescriptor);
      }
    });
    state.watches = 0;
  }
  for (; limit > 0 && !state.held.empty(); --limit) {
    const int kernelDescriptor = state.held.back();
    state.held.pop_back();
    // None when the kernel removed the watch meanwhile, see route().
    Member *member = findMember(kernelDescriptor, subscriber);
    if (member == nullptr) {
      continue;
    }
    mMembers.erase(member);
    if (mMembers.find(kernelDescriptor) == nullptr) {
      unwatched.push_back(kernelDescriptor);
    }
  }
  return !state.held.empty();
}
