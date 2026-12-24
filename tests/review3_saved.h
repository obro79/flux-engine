// Forced into a test build of tool.cpp (c++ -include tests/review3_saved.h). Saving a
// part of a mapped file writes down how far that went, in FILE.saved. macOS only.
#pragma once
#include <fcntl.h>
#include <libproc.h>
#include <sys/mman.h>
#include <unistd.h>

#include <string>

inline int noted_msync(void* at, size_t size, int how) {
  char path[1024]{};
  proc_regionfilename(getpid(), uint64_t(at), path, sizeof path);
  int out = open((std::string(path) + ".saved").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  std::string text = std::to_string(size);
  if (write(out, text.data(), text.size()) < 0) return -1;
  close(out);
  return msync(at, size, how);
}
#define msync noted_msync
