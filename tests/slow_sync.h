// Forced into a test build of pair.cpp (c++ -include tests/slow_sync.h). Every
// disk sync first waits while FILE.hang exists, and afterwards writes down how
// many bytes really reached the disk, in FILE.synced. A test can then take away
// exactly what a power cut may take away, and no more.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

template <class... Rest>
int watched_fcntl(int fd, int what, Rest... rest) {
#if defined(__APPLE__)
  if (what == F_FULLFSYNC) {
    char path[1024];
    struct stat s;
    fcntl(fd, F_GETPATH, path);
    while (!access((std::string(path) + ".hang").c_str(), F_OK)) usleep(1000);
    fstat(fd, &s);
    int bad = fcntl(fd, F_FULLFSYNC);
    int out = open((std::string(path) + ".synced").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    std::string size = std::to_string(s.st_size);
    if (write(out, size.data(), size.size()) < 0) bad = 1;
    close(out);
    return bad;
  }
#endif
  return fcntl(fd, what, rest...);
}
#define fcntl watched_fcntl
