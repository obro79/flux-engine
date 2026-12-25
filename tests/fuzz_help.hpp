// What every fuzz_*.cpp uses. Each of those files is one harness: a function that
// takes any bytes at all, hands them to one part of the engine, and stops the
// program if something is wrong afterwards. A fuzzer calls it many thousands of
// times with bytes it keeps changing, and prefers those that reach new code.
//
//     make fuzz                                       all of them, 20 seconds each
//     build/fuzz_log tests/fuzz_seeds/log/two_files   one input again
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "common.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

#define MUST(x) \
  do { \
    if (!(x)) fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), abort(); \
  } while (0)

// The input as a list of small decisions. Past its end everything is zero.
struct Input {
  std::string_view left;
  Input(const uint8_t* data, size_t size) : left(reinterpret_cast<const char*>(data), size) {}
  std::string_view bytes(size_t n) {
    std::string_view s = left.substr(0, n);
    left.remove_prefix(s.size());
    return s;
  }
  template <class T = uint8_t>
  T number() {
    T v{};
    std::string_view s = bytes(sizeof v);
    if (!s.empty()) memcpy(&v, s.data(), s.size());
    return v;
  }
};
