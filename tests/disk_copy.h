// Forced into a test build of venue.cpp (c++ -include tests/disk_copy.h).
// Keeps a second copy of every file in DISK_COPY, named by inode, that gets only
// what the program really asked to put on the disk, once the disk has said yes.
// A test can then make the files what a power cut may leave of them.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

struct DiskCopy {
  std::mutex m;
  std::map<char*, ino_t> file_at;  // Where each file is mapped.
  static DiskCopy& all() {
    static DiskCopy* d = new DiskCopy;  // Never destroyed: other threads may still be saving at the end.
    return *d;
  }
  static ino_t inode(int fd) {
    struct stat s;
    return fstat(fd, &s) ? 0 : s.st_ino;
  }
  void put(ino_t file, const std::string& bytes, size_t at) {
    std::lock_guard g(m);
    int fd = open((std::string(getenv("DISK_COPY")) + "/" + std::to_string(file)).c_str(), O_WRONLY | O_CREAT, 0644);
    if (fd < 0 || pwrite(fd, bytes.data(), bytes.size(), off_t(at)) != ssize_t(bytes.size())) abort();
    close(fd);
  }
};
inline void* copied_mmap(void* a, size_t n, int prot, int flags, int fd, off_t o) {
  void* p = mmap(a, n, prot, flags, fd, o);
  auto& d = DiskCopy::all();
  std::lock_guard g(d.m);
  char* at = static_cast<char*>(p);
  d.file_at.erase(d.file_at.lower_bound(at), d.file_at.lower_bound(at + n));  // Smaller files that were mapped here before.
  d.file_at[at] = DiskCopy::inode(fd);
  return p;
}
inline int copied_msync(void* p, size_t n, int flags) {
  auto& d = DiskCopy::all();
  char* from = static_cast<char*>(p);
  std::string bytes(from, n);  // Before asking. What is written meanwhile may or may not be saved.
  if (int bad = msync(p, n, flags)) return bad;
  d.m.lock();
  auto [start, file] = *std::prev(d.file_at.upper_bound(from));
  d.m.unlock();
  d.put(file, bytes, size_t(from - start));
  return 0;
}
// All of a file, by whichever call.
template <class F>
int copied_whole(int fd, F&& sync) {
  struct stat s;
  if (fstat(fd, &s)) return -1;
  std::string bytes(size_t(s.st_size), 0);
  if (pread(fd, bytes.data(), bytes.size(), 0) < 0) bytes.clear();  // Not opened for reading. No log is.
  if (int bad = sync()) return bad;
  DiskCopy::all().put(s.st_ino, bytes, 0);
  return 0;
}
inline int copied_fsync(int fd) {
  return copied_whole(fd, [&] { return fsync(fd); });
}
template <class... Rest>
int copied_fcntl(int fd, int what, Rest... rest) {
#if defined(__APPLE__)
  if (what == F_FULLFSYNC) return copied_whole(fd, [&] { return fcntl(fd, F_FULLFSYNC); });
#endif
  return fcntl(fd, what, rest...);
}
#define mmap copied_mmap
#define msync copied_msync
#define fsync copied_fsync
#define fcntl copied_fcntl
