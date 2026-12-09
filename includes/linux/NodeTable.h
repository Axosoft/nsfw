#ifndef NSFW_NODE_TABLE_H
#define NSFW_NODE_TABLE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>

// An open-addressed index need only store a pointer when each live node already owns its key.
// Callers take the node out before changing its key or ending its lifetime.
template <typename Node, typename Traits>
class NodeTable {
public:
  using Key = decltype(Traits::keyOf(static_cast<const Node *>(nullptr)));

  Node *find(const Key &key) const {
    return mCount == 0 ? nullptr : mSlots[locate(key)];
  }

  void insert(Node *node) {
    const Key key = Traits::keyOf(node);
    if (mCapacity == 0) {
      resize(std::make_unique<Node *[]>(MIN_SLOTS), MIN_SLOTS);
    }

    size_t slot = locate(key);
    if (mSlots[slot] != nullptr) {
      mSlots[slot] = node;
      return;
    }
    if (mCount >= mCapacity - mCapacity / 4) {
      if (mCapacity > (PTRDIFF_MAX / sizeof(Node *)) / 2) {
        throw std::length_error("NodeTable");
      }
      const size_t capacity = mCapacity * 2;
      resize(std::make_unique<Node *[]>(capacity), capacity);
      slot = locate(key);
    }
    mSlots[slot] = node;
    ++mCount;
  }

  bool erase(const Node *node) {
    if (mCount == 0) {
      return false;
    }
    size_t hole = locate(Traits::keyOf(node));
    if (mSlots[hole] != node) {
      return false;
    }

    // A lookup stops at the first empty slot. Move back any node that probes through the hole.
    const size_t mask = mCapacity - 1;
    for (size_t slot = (hole + 1) & mask; mSlots[slot] != nullptr; slot = (slot + 1) & mask) {
      const size_t fromHome = (slot - home(Traits::keyOf(mSlots[slot]), mask)) & mask;
      const size_t fromHole = (slot - hole) & mask;
      if (fromHome >= fromHole) {
        mSlots[hole] = mSlots[slot];
        hole = slot;
      }
    }
    mSlots[hole] = nullptr;
    --mCount;
    if (mCount == 0) {
      mSlots.reset();
      mCapacity = 0;
    } else if (mCapacity > MIN_SLOTS && mCount < mCapacity / 8) {
      const size_t capacity = mCapacity / 2;
      // Erase runs during node destruction, so keep the old storage if shrinking fails.
      std::unique_ptr<Node *[]> slots(new (std::nothrow) Node *[capacity]());
      if (slots) {
        resize(std::move(slots), capacity);
      }
    }
    return true;
  }

private:
  static constexpr size_t MIN_SLOTS = 16;

  // The MurmurHash3 finalizer spreads sequential watch descriptors and regularly spaced inode numbers.
  static size_t home(const Key &key, size_t mask) {
    uint64_t hash = Traits::hash(key);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xc4ceb9fe1a85ec53);
    hash ^= hash >> 33;
    return static_cast<size_t>(hash) & mask;
  }

  size_t locate(const Key &key) const {
    const size_t mask = mCapacity - 1;
    size_t slot = home(key, mask);
    while (mSlots[slot] != nullptr && Traits::keyOf(mSlots[slot]) != key) {
      slot = (slot + 1) & mask;
    }
    return slot;
  }

  void resize(std::unique_ptr<Node *[]> slots, size_t capacity) {
    slots.swap(mSlots);
    const size_t previousCapacity = mCapacity;
    mCapacity = capacity;
    for (size_t i = 0; i < previousCapacity; ++i) {
      Node *node = slots[i];
      if (node != nullptr) {
        mSlots[locate(Traits::keyOf(node))] = node;
      }
    }
  }

  std::unique_ptr<Node *[]> mSlots;
  size_t mCount = 0;
  size_t mCapacity = 0;
};

#endif
