// The disk of a gateway, pretended. A kill takes nothing from it. When the machine loses its
// power, what was written since the last keep() may be gone, piece by piece.
#pragma once
#include <map>

#include "nasdaq/saved.hpp"

namespace flux {
struct PretendDisk : nasdaq::Disk {
  std::string messages, safe;  // As the programs see them, and what is really on the disk.
  std::vector<std::pair<u64, u64>> unsafe;  // Pieces that were written since: where, and how many bytes.
  std::map<u64, std::string> kept;
  std::function<void()> dies = [] {};  // Called between any two steps. It may throw.

  std::string read(u64 at, size_t most) override { return at < messages.size() ? messages.substr(at, most) : ""; }
  void write(u64 at, std::string_view all) override {
    dies();
    messages.resize(std::max<size_t>(messages.size(), at + all.size()));
    messages.replace(at, all.size(), all), unsafe.push_back({at, all.size()});
  }
  std::vector<u64> states() override {
    std::vector<u64> all;
    for (auto& [seq, s] : kept) all.push_back(seq);
    return all;
  }
  std::string state(u64 seq, u64 from, size_t most) override { return kept.contains(seq) && from < kept[seq].size() ? kept[seq].substr(from, most) : ""; }
  u64 size_of(u64 seq) override { return kept.contains(seq) ? kept[seq].size() : 0; }
  void keep(u64 seq, std::string_view whole) override {
    dies(), safe = messages, unsafe.clear();
    dies(), kept[seq] = whole;
    while (dies(), kept.size() > 2) kept.erase(kept.begin());
  }
  void drop(u64 seq) override { dies(), kept.erase(seq); }
  template <class Luck>
  void lose_power(Luck luck) {
    for (auto [at, size] : unsafe)
      if (luck() % 2) safe.resize(std::max<size_t>(safe.size(), at + size)), safe.replace(at, size, messages, at, size);
    messages = safe, unsafe.clear();
  }
};
}  // namespace flux
