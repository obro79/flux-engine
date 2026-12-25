// The log and the checkpoints, for harnesses that need real files. None of them is
// about power cuts, so nobody waits for the disk: one try is then much quicker. And
// a recorder that says thousands of times what it had to cut is not printed.
// Include this instead of the engine's own headers.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fuzz {
inline int say_nothing(FILE*, const char*, ...) { return 0; }
}  // namespace fuzz
#if defined(__APPLE__)
#undef F_FULLFSYNC
#define F_FULLFSYNC F_GETFD
#endif
#define fsync(fd) ((fd) < 0)
#define msync(at, n, how) ((n) == ~size_t(0))
#define fprintf fuzz::say_nothing
#include "restart.hpp"
#undef fprintf

namespace fuzz {
// One folder for each fuzzer, emptied before each try.
struct Folder {
  std::string path;
  explicit Folder(const std::string& name) : path(std::filesystem::temp_directory_path() / ("flux-fuzz-" + name + std::to_string(getppid()))) {
    std::filesystem::create_directories(path);
  }
  ~Folder() { std::filesystem::remove_all(path); }
  void empty() {
    for (auto& e : std::filesystem::directory_iterator(path)) std::filesystem::remove_all(e);
  }
};
inline void spill(const std::string& path, std::string_view s) { std::ofstream(path, std::ios::binary).write(s.data(), long(s.size())); }
inline std::string slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}
}  // namespace fuzz
