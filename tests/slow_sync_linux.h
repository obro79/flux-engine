// What slow_sync.h does, for a Linux build (c++ -include tests/slow_sync_linux.h): every disk sync
// first waits while FILE.hang exists, and afterwards writes down in FILE.synced how many bytes the
// file had when the sync began. More may have been added meanwhile, and nobody promised those.
// Only for files that are written with write(), as the journal of the two copies is. Not for mapped ones.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

inline int watched_sync(int fd, int (*sync)(int)) {
  char path[1024]{};
  struct stat s;
  if (readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), path, sizeof path - 1) < 0 || fstat(fd, &s)) return -1;
  while (!access((std::string(path) + ".hang").c_str(), F_OK)) usleep(1000);
  if (const int bad = sync(fd); bad || !S_ISREG(s.st_mode)) return bad;
  const int out = open((std::string(path) + ".synced").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  const std::string size = std::to_string(s.st_size);
  const bool good = write(out, size.data(), size.size()) == ssize_t(size.size());
  close(out);
  return good ? 0 : -1;
}
inline int watched_fsync(int fd) { return watched_sync(fd, fsync); }
inline int watched_fdatasync(int fd) { return watched_sync(fd, fdatasync); }
#define fsync watched_fsync
#define fdatasync watched_fdatasync
