#ifndef NSFW_DESCRIPTOR_TABLE_H
#define NSFW_DESCRIPTOR_TABLE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>

// Entries found by the watch descriptor each of them holds, which Entry::key() tells. Open-addressed like NodeTable,
// but it stores the entries themselves, and several of them may hold the same descriptor. A descriptor is positive:
// an entry made of zeros, whose key is zero, is a free slot.
template <typename Entry>
class DescriptorTable {
  static_assert(std::is_trivially_copyable<Entry>::value, "DescriptorTable moves its entries as bytes");

public:
  size_t size() const { return mCount; }
  bool empty() const { return mCount == 0; }

  // An entry with this key that matches, null if there is none. It stays valid until the table changes.
  template <typename Matches>
  Entry *find(int key, const Matches &matches) {
    if (mCount == 0) {
      return nullptr;
    }
    const size_t mask = mCapacity - 1;
    for (size_t slot = home(key, mask); mSlots[slot].key() != 0; slot = (slot + 1) & mask) {
      if (mSlots[slot].key() == key && matches(mSlots[slot])) {
        return &mSlots[slot];
      }
    }
    return nullptr;
  }

  Entry *find(int key) {
    return find(key, [](const Entry &) { return true; });
  }

  // Calls visit with each entry with this key. It mustn't change the table.
  template <typename Visit>
  void forEach(int key, const Visit &visit) {
    if (mCount == 0) {
      return;
    }
    const size_t mask = mCapacity - 1;
    for (size_t slot = home(key, mask); mSlots[slot].key() != 0; slot = (slot + 1) & mask) {
      if (mSlots[slot].key() == key) {
        visit(mSlots[slot]);
      }
    }
  }

  // Calls visit with every entry. It mustn't change the table.
  template <typename Visit>
  void forEach(const Visit &visit) {
    for (size_t slot = 0; slot < mCapacity; ++slot) {
      if (mSlots[slot].key() != 0) {
        visit(mSlots[slot]);
      }
    }
  }

  void insert(const Entry &entry) {
    if (mCapacity == 0) {
      resize(std::make_unique<Entry[]>(MIN_SLOTS), MIN_SLOTS);
    } else if (mCount >= mCapacity - mCapacity / 4) {
      if (mCapacity > (PTRDIFF_MAX / sizeof(Entry)) / 2) {
        throw std::length_error("DescriptorTable");
      }
      const size_t capacity = mCapacity * 2;
      resize(std::make_unique<Entry[]>(capacity), capacity);
    }
    place(entry);
    ++mCount;
  }

  // entry: one of the table's, see find().
  void erase(Entry *entry) {
    // A lookup stops at the first free slot. Move back any entry that probes through the hole.
    const size_t mask = mCapacity - 1;
    size_t hole = entry - mSlots.get();
    for (size_t slot = (hole + 1) & mask; mSlots[slot].key() != 0; slot = (slot + 1) & mask) {
      const size_t fromHome = (slot - home(mSlots[slot].key(), mask)) & mask;
      const size_t fromHole = (slot - hole) & mask;
      if (fromHome >= fromHole) {
        mSlots[hole] = mSlots[slot];
        hole = slot;
      }
    }
    mSlots[hole] = Entry();
    --mCount;
    if (mCount == 0) {
      clear();
    } else if (mCapacity > MIN_SLOTS && mCount < mCapacity / 8) {
      const size_t capacity = mCapacity / 2;
      // Erasing runs where a failure can't be told, so keep the old storage if shrinking fails.
      std::unique_ptr<Entry[]> slots(new (std::nothrow) Entry[capacity]());
      if (slots) {
        resize(std::move(slots), capacity);
      }
    }
  }

  // Gives the storage back.
  void clear() {
    mSlots.reset();
    mCount = 0;
    mCapacity = 0;
  }

private:
  static constexpr size_t MIN_SLOTS = 16;

  // The MurmurHash3 finalizer spreads sequential watch descriptors.
  static size_t home(int key, size_t mask) {
    uint64_t hash = static_cast<uint32_t>(key);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xc4ceb9fe1a85ec53);
    hash ^= hash >> 33;
    return static_cast<size_t>(hash) & mask;
  }

  void place(const Entry &entry) {
    const size_t mask = mCapacity - 1;
    size_t slot = home(entry.key(), mask);
    while (mSlots[slot].key() != 0) {
      slot = (slot + 1) & mask;
    }
    mSlots[slot] = entry;
  }

  void resize(std::unique_ptr<Entry[]> slots, size_t capacity) {
    slots.swap(mSlots);
    const size_t previousCapacity = mCapacity;
    mCapacity = capacity;
    for (size_t i = 0; i < previousCapacity; ++i) {
      if (slots[i].key() != 0) {
        place(slots[i]);
      }
    }
  }

  std::unique_ptr<Entry[]> mSlots;
  size_t mCount = 0;
  size_t mCapacity = 0;
};

#endif
