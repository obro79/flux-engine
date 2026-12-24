// Forced into a build with ThreadSanitizer (c++ -fsanitize=thread -include tests/one_map.h).
// A reader and a writer of a log each map the file for themselves. So one byte of it has
// two addresses, and ThreadSanitizer, which goes by address, cannot see that they meet.
// Here every mapping of a file in this program is the same one, and it is never let go.
//
// A new file is filled with zeros, synced, and only then given its name. Whoever opens it by
// that name comes after all of that. This order comes from the system, and ThreadSanitizer
// cannot see it either. So the lock in here says it: a sync, and a later mapping, both take it.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <utility>

struct OneMap {
  std::mutex m;
  std::map<std::pair<dev_t, ino_t>, void*> at;  // Its mapping keeps a file alive, so no other can get its number.
  static OneMap& all() {
    static OneMap* one = new OneMap;  // Never destroyed: other threads may still be reading at the end.
    return *one;
  }
};
// A reader may be the first to map a file that a writer wants later, so all of them can be
// written to. That takes a descriptor of its own, which Linux gives out under this name.
inline void* one_mmap(void* where, size_t n, int prot, int flags, int fd, off_t from) {
  struct stat s;
  if (fd < 0 || fstat(fd, &s)) return mmap(where, n, prot, flags, fd, from);
  std::lock_guard hold(OneMap::all().m);
  void*& p = OneMap::all().at[{s.st_dev, s.st_ino}];
  if (p) return p;
  const int both = open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDWR | O_CLOEXEC);
  p = both < 0 ? mmap(where, n, prot, flags, fd, from) : mmap(where, n, PROT_READ | PROT_WRITE, flags, both, from);
  close(both);
  return p;
}
inline int one_munmap(void*, size_t) { return 0; }
inline int one_fsync(int fd) {
  int bad = fsync(fd);
  std::lock_guard hold(OneMap::all().m);
  return bad;
}
#define mmap one_mmap
#define munmap one_munmap
#define fsync one_fsync
