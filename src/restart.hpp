// Coming back after a crash: saving the state, finding a saved one that belongs
// to these logs, and reading the rest of them on many cores.
#pragma once
#include <atomic>
#include <barrier>
#include <future>

#include "engine.hpp"

namespace flux {
// A checkpoint is a saved State and the place in each log it had reached, so a
// restart reads only what came after. Written beside the old one, then renamed.
namespace checkpoint {
inline constexpr u64 kMagic = 0x34304b4358554c46;  // FLUXCK04
inline void save(const std::string& path, const State& s, const std::array<Place, 2>& at) {
  std::vector<char> out;
  auto put = [&](const auto& v) { out.insert(out.end(), reinterpret_cast<const char*>(&v), reinterpret_cast<const char*>(&v + 1)); };
  put(kMagic);
  for (size_t i = 0; i < 2; i++) {
    const Side& x = s.side[i];
    put(at[i]);
    put(x.seq), put(x.bad), put(x.updates), put(x.last), put(x.boot), put(u64(x.ended));
    for (const Book& b : x.book) {
      put(u64(b.valid)), put(b.next), put(b.stamp), put(b.heard), put(b.channel), put(b.src), put(b.pdec), put(b.qdec);
      for (auto& v : b.side) {
        put(u64(v.size()));
        auto p = reinterpret_cast<const char*>(v.data());
        out.insert(out.end(), p, p + v.size() * sizeof(Level));
      }
    }
  }
  put(u64(crc32(out.data(), out.size())));
  std::string tmp = path + ".tmp";
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) fail("write checkpoint");
  try {
    for (size_t done = 0; done < out.size();) {
      ssize_t n = write(fd, out.data() + done, out.size() - done);
      if (n <= 0) fail("write checkpoint");
      done += size_t(n);
    }
    sync_disk(fd);
  } catch (...) {
    close(fd);
    throw;
  }
  if (close(fd) || rename(tmp.c_str(), path.c_str())) fail("save checkpoint");
}
// False if there is none or it is damaged. Then nothing was changed.
inline bool load(const std::string& path, State& s, std::array<Place, 2>& at) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<char> in;
  char chunk[1 << 16];
  for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) in.insert(in.end(), chunk, chunk + n);
  fclose(f);
  u64 sum;
  if (in.size() < 16) return false;
  memcpy(&sum, in.data() + in.size() - 8, 8);
  if (crc32(in.data(), in.size() - 8) != sum) return false;
  const char* p = in.data();
  auto get = [&](auto& v) { memcpy(&v, p, sizeof v), p += sizeof v; };
  u64 n;
  get(n);
  if (n != kMagic) return false;
  for (size_t i = 0; i < 2; i++) {
    Side& x = s.side[i];
    get(at[i]);
    get(x.seq), get(x.bad), get(x.updates), get(x.last), get(x.boot), get(n), x.ended = n;
    for (Book& b : x.book) {
      get(n), b.valid = n;
      get(b.next), get(b.stamp), get(b.heard), get(b.channel), get(b.src), get(b.pdec), get(b.qdec);
      for (auto& v : b.side) {
        get(n);
        v.resize(n);
        memcpy(static_cast<void*>(v.data()), p, n * sizeof(Level));
        p += n * sizeof(Level);
      }
    }
  }
  return true;
}
// Does this log still hold the last record the checkpoint used? After a power
// cut the log can be the shorter of the two, and new records take its place.
inline bool fits(const std::string& dir, size_t side, const Place& at) {
  try {
    return at.seq && LogReader(dir, char('A' + side), at).resume();
  } catch (const std::exception&) {
    return false;
  }
}
// The best start there is for each log by itself, since its books depend on
// nothing else: the checkpoint if it fits, or the base that was kept when old
// files were pruned, or nothing. True if a checkpoint was used.
inline bool restore(const std::string& dir, State& s, std::array<Place, 2>& at, bool newest = true) {
  bool used = false;
  for (const char* file : {"/checkpoint", "/base"}) {
    if (!newest && file[1] == 'c') continue;
    auto saved = std::make_unique<State>();
    std::array<Place, 2> place{};
    if (!load(dir + file, *saved, place)) continue;
    for (size_t i = 0; i < 2; i++) {
      if (at[i].seq || !place[i].seq) continue;
      if (fits(dir, i, place[i]))
        s.take(*saved, i, kEveryAsset), at[i] = place[i], used |= file[1] == 'c';
      else
        fprintf(stderr, "%s does not fit log %c, so it is not used\n", file + 1, char('A' + i));
    }
  }
  return used;
}
}  // namespace checkpoint

// Brings a state from a checkpoint, or from nothing, up to the end of both logs
// on many cores. A book depends on one market in one log and nothing else, so
// here the two logs are split up as well as the assets. The result is what one
// thread reading everything would have, and the live workers start from it. If a
// log is damaged its side is left empty, and what was wrong with it is returned.
inline std::array<std::string, 2> rebuild(const std::string& dir, State& state, std::array<Place, 2>& at, size_t per_log) {
  struct Part {
    size_t s;
    u32 mine;
    State state;
    Place at;
    std::future<void> done;
  };
  // The logs may still be growing, so parts stop at different records. They
  // wait for each other, then all go on to the furthest one anybody reached.
  struct Meeting {
    std::atomic<u64> end = 0;
    std::barrier<> all;
    explicit Meeting(size_t n) : all(ptrdiff_t(n)) {}
  };
  std::array<Meeting, 2> meeting{Meeting(per_log), Meeting(per_log)};
  std::vector<std::unique_ptr<Part>> parts;
  for (size_t s = 0; s < 2; s++)
    for (u32 mine : split(per_log)) {
      parts.push_back(std::make_unique<Part>());
      parts.back()->s = s, parts.back()->mine = mine, parts.back()->at = at[s];
      parts.back()->state.take(state, s, mine);
    }
  for (auto& part : parts)
    part->done = std::async(std::launch::async, [&dir, &p = *part, &m = meeting[part->s]] {
      LogReader log(dir, char('A' + p.s), p.at);
      Rec r;
      const char* payload;
      bool met = false;
      try {
        while (log.next(r, payload, p.mine)) p.state.apply(int(p.s), r, payload);
        for (u64 end = m.end; end < log.seq() && !m.end.compare_exchange_weak(end, log.seq());) {
        }
        met = true;
        m.all.arrive_and_wait();
        while (log.seq() < m.end && log.next(r, payload, p.mine)) p.state.apply(int(p.s), r, payload);
      } catch (...) {
        if (!met) m.all.arrive_and_drop();  // Damage. Do not leave the others waiting.
        throw;
      }
      p.at = log.place();
    });
  std::array<std::string, 2> wrong;
  for (auto& p : parts) {
    try {
      p->done.get();
      state.take(p->state, p->s, p->mine), at[p->s] = p->at;
    } catch (const std::exception& e) {
      wrong[p->s] = e.what();
    }
  }
  for (size_t s = 0; s < 2; s++)
    if (!wrong[s].empty()) state.side[s] = Side{}, at[s] = {};
  return wrong;
}
}  // namespace flux
