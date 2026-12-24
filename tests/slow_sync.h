// Forced into a test build of a program (c++ -include tests/slow_sync.h). Every
// disk sync first waits while FILE.hang exists, and afterwards writes down how
// many bytes really reached the disk, in FILE.synced. A test can then take away
// exactly what a power cut may take away, and no more. Saving a mapped file writes
// down how many bytes that were: in FILE.whole if it was all of it, else in FILE.part.
// A sync of a folder leaves FILE.named for every log file that has its name by then.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif

#include <filesystem>
#include <string>
#include <vector>

inline int note(const std::string& path, size_t bytes) {
  int out = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  std::string size = std::to_string(bytes);
  int bad = write(out, size.data(), size.size()) < 0;
  close(out);
  return bad;
}
template <class... Rest>
int watched_fcntl(int fd, int what, Rest... rest) {
#if defined(__APPLE__)
  if (what == F_FULLFSYNC) {
    char path[1024];
    struct stat s;
    fcntl(fd, F_GETPATH, path);
    while (!access((std::string(path) + ".hang").c_str(), F_OK)) usleep(1000);
    fstat(fd, &s);
    if (!S_ISDIR(s.st_mode)) return fcntl(fd, F_FULLFSYNC) | note(std::string(path) + ".synced", size_t(s.st_size));
    std::vector<std::string> names;
    for (auto& e : std::filesystem::directory_iterator(path))
      if (e.path().extension() == ".log") names.push_back(e.path().string());
    int bad = fcntl(fd, F_FULLFSYNC);
    for (auto& name : names) bad |= note(name + ".named", 0);
    return bad;
  }
#endif
  return fcntl(fd, what, rest...);
}
#define fcntl watched_fcntl

inline int watched_msync(void* at, size_t size, int how) {
  int bad = msync(at, size, how);
#if defined(__APPLE__)
  char path[1024]{};
  struct stat s;
  proc_regionfilename(getpid(), uint64_t(at), path, sizeof path);
  if (!bad && !stat(path, &s) && size_t(s.st_size) >= size) bad = note(path + std::string(size_t(s.st_size) > size ? ".part" : ".whole"), size);
#endif
  return bad;
}
#define msync watched_msync
