// Bytes that can be many, for a moment, and another number of them each time: a whole snapshot. The room
// for them comes straight from the system, and goes back to it when they are let go of.
//
// malloc on macOS keeps a large block that was freed, and uses it again only for one that fits. A machine that
// took one snapshot after another from the other one, each a little larger, went from 0.5 to 2.4 GB that way.
// The books are not in here. They ask for the same sizes each time, so what was freed fits.
#pragma once
#include <sys/mman.h>

#include <memory>
#include <new>
#include <string>

namespace flux {
template <class T>
struct Mapped {
  using value_type = T;
  static constexpr size_t kLeast = size_t(1) << 20;  // Bytes. What is smaller comes from malloc, as always.
  Mapped() = default;
  template <class U>
  Mapped(const Mapped<U>&) {}
  T* allocate(size_t n) {
    if (n < kLeast / sizeof(T)) return std::allocator<T>().allocate(n);
    if (n > ~size_t(0) / sizeof(T)) throw std::bad_array_new_length();
    void* p = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    return static_cast<T*>(p);
  }
  void deallocate(T* p, size_t n) {
    if (n < kLeast / sizeof(T)) std::allocator<T>().deallocate(p, n);
    else munmap(p, n * sizeof(T));
  }
  template <class U>
  bool operator==(const Mapped<U>&) const { return true; }
};
using Bytes = std::basic_string<char, std::char_traits<char>, Mapped<char>>;
}  // namespace flux
