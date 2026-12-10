#ifndef NSFW_COMPACT_VECTOR_H
#define NSFW_COMPACT_VECTOR_H

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <type_traits>

// A vector in two words, for a list that each of many objects holds: a 32-bit size and capacity are plenty for it.
// Items are moved as bytes, so they must be trivially copyable.
template <typename T>
class CompactVector {
  static_assert(std::is_trivially_copyable<T>::value, "CompactVector moves its items as bytes");

public:
  using iterator = T *;

  CompactVector() = default;
  CompactVector(const CompactVector &) = delete;
  CompactVector &operator=(const CompactVector &) = delete;
  ~CompactVector() { std::free(mItems); }

  iterator begin() { return mItems; }
  iterator end() { return mItems + mSize; }
  size_t size() const { return mSize; }
  size_t capacity() const { return mCapacity; }
  bool empty() const { return mSize == 0; }

  iterator insert(iterator place, const T &item) {
    const size_t at = place - mItems;
    // item may be one of the items, which growing moves.
    const T added = item;
    if (mSize == mCapacity) {
      const uint64_t capacity = mCapacity == 0 ? 1 : static_cast<uint64_t>(mCapacity) * 2;
      if (capacity > UINT32_MAX || capacity > PTRDIFF_MAX / sizeof(T)) {
        throw std::length_error("CompactVector");
      }
      T *items = static_cast<T *>(std::realloc(mItems, static_cast<size_t>(capacity) * sizeof(T)));
      if (items == nullptr) {
        throw std::bad_alloc();
      }
      mItems = items;
      mCapacity = static_cast<uint32_t>(capacity);
    }
    std::memmove(mItems + at + 1, mItems + at, (mSize - at) * sizeof(T));
    mItems[at] = added;
    ++mSize;
    return mItems + at;
  }

  void erase(iterator place) {
    std::memmove(place, place + 1, (end() - place - 1) * sizeof(T));
    --mSize;
  }

  // Like std::vector's, only a request: the storage stays as it is if a smaller one can't be had, so it never throws.
  void shrink_to_fit() {
    if (mSize == mCapacity) {
      return;
    }
    if (mSize == 0) {
      clearAndFree();
      return;
    }
    T *items = static_cast<T *>(std::realloc(mItems, mSize * sizeof(T)));
    if (items != nullptr) {
      mItems = items;
      mCapacity = mSize;
    }
  }

  // Unlike clearing a std::vector, gives the storage back.
  void clearAndFree() {
    std::free(mItems);
    mItems = nullptr;
    mSize = 0;
    mCapacity = 0;
  }

private:
  T *mItems = nullptr;
  uint32_t mSize = 0;
  uint32_t mCapacity = 0;
};

#endif
