// Forced into a test build of a program (c++ -include tests/stuck_disk.h). While a file `stuck` stands in the folder
// above a machine's own, every call that changes a file or a folder there waits, as on a disk that is far too busy.
// What waits is only that thread, and a kill still ends it. Mapped memory is not held up: the system has it.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <string>
#include <thread>
#include <vector>

inline void while_stuck(const std::string& path) {
  const std::string flag = (std::filesystem::path(path).parent_path().parent_path() / "stuck").string();
  while (!access(flag.c_str(), F_OK)) usleep(1000);
}
inline void while_stuck(int fd) {
  char path[1024]{};
#if defined(__APPLE__)
  if (fcntl(fd, F_GETPATH, path)) return;
#else
  if (readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), path, sizeof path - 1) < 0) return;
#endif
  while_stuck(std::string(path));
}
inline ssize_t stuck_write(int fd, const void* p, size_t n) { return while_stuck(fd), write(fd, p, n); }
inline ssize_t stuck_pwrite(int fd, const void* p, size_t n, off_t at) { return while_stuck(fd), pwrite(fd, p, n, at); }
inline int stuck_fsync(int fd) { return while_stuck(fd), fsync(fd); }
inline int stuck_ftruncate(int fd, off_t n) { return while_stuck(fd), ftruncate(fd, n); }
inline int stuck_rename(const char* from, const char* to) { return while_stuck(std::string(from)), rename(from, to); }
inline int stuck_unlink(const char* path) { return while_stuck(std::string(path)), unlink(path); }
// The library has a function of that name too.
namespace std::filesystem {
inline void stuck_rename(const path& from, const path& to) { ::stuck_rename(from.c_str(), to.c_str()); }
}  // namespace std::filesystem
#define write stuck_write
#define pwrite stuck_pwrite
#define fsync stuck_fsync
#define ftruncate stuck_ftruncate
#define rename stuck_rename
#define unlink stuck_unlink
