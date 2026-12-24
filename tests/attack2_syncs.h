// Forced into a test build of venue.cpp (c++ -include tests/attack2_syncs.h).
// Writes down, in FILE.synced, which bytes of each log file were really asked to
// go to the disk ("from to" on each line). A test can then take away exactly what
// a power cut may take away.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <map>
#include <mutex>
#include <string>

struct Seen {
  std::mutex m;
  std::map<char*, std::pair<size_t, std::string>> maps;
  static Seen& all() {
    static Seen* s = new Seen;
    return *s;
  }
};
inline std::string path_of(int fd) {
  char path[1024] = "";
  fcntl(fd, F_GETPATH, path);
  return path;
}
inline void note(const std::string& path, size_t from, size_t to) {
  FILE* f = fopen((path + ".synced").c_str(), "a");
  fprintf(f, "%zu %zu\n", from, to);
  fclose(f);
}
inline void* watched_mmap(void* a, size_t n, int prot, int flags, int fd, off_t o) {
  void* p = mmap(a, n, prot, flags, fd, o);
  std::lock_guard g(Seen::all().m);
  Seen::all().maps[static_cast<char*>(p)] = {n, path_of(fd)};
  return p;
}
inline int watched_msync(void* p, size_t n, int flags) {
  int bad = msync(p, n, flags);
  std::lock_guard g(Seen::all().m);
  auto i = std::prev(Seen::all().maps.upper_bound(static_cast<char*>(p)));
  size_t from = size_t(static_cast<char*>(p) - i->first);
  note(i->second.second, from, from + n);
  return bad;
}
inline int watched_fsync(int fd) {
  int bad = fsync(fd);
  struct stat s;
  fstat(fd, &s);
  note(path_of(fd), 0, size_t(s.st_size));
  return bad;
}
#define mmap watched_mmap
#define msync watched_msync
#define fsync watched_fsync
