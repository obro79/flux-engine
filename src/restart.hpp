// Coming back after a crash: saving the state, finding a saved one that belongs
// to these logs, and reading the rest of them on many cores.
#pragma once
#include <future>

#include "engine.hpp"

namespace flux {
// A checkpoint is a saved State and the place in each log it had reached, so a
// restart reads only what came after. Written beside the old one, then renamed.
namespace checkpoint {
inline constexpr u64 kMagic = 0x35304b4358554c46;  // FLUXCK05
inline void save(const std::string& path, const State& s, const std::array<Place, 2>& at) {
  std::vector<char> out;
  auto put = [&](const auto& v) { out.insert(out.end(), reinterpret_cast<const char*>(&v), reinterpret_cast<const char*>(&v + 1)); };
  put(kMagic);
  for (size_t i = 0; i < 2; i++) {
    const Side& x = s.side[i];
    put(at[i]);
    put(x.seq), put(u64(x.head)), put(x.bad), put(x.updates), put(x.last), put(x.boot), put(u64(x.ended));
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
  File file(tmp, O_WRONLY | O_CREAT | O_TRUNC);
  for (size_t done = 0; done < out.size();) {
    ssize_t n = write(file.fd, out.data() + done, out.size() - done);
    if (n <= 0) fail("write " + tmp);
    done += size_t(n);
  }
  sync_disk(file.fd);
  put_in_place(tmp, path);
}
// False if there is none, or if this program could not have saved it. Then nothing
// was changed. The checksum only says that the bytes are the ones that were written.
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
  auto saved = std::make_unique<State>();
  std::array<Place, 2> place{};
  const char *p = in.data(), *end = p + in.size() - 8;
  bool good = true;  // Until something is missing or impossible. From then on everything reads as zero.
  auto get = [&](auto& v) {
    good = good && size_t(end - p) >= sizeof v;
    v = {};
    if (good) memcpy(&v, p, sizeof v), p += sizeof v;
  };
  auto small = [&](u64 most) {
    u64 n;
    get(n);
    good &= n <= most;
    return n;
  };
  u64 magic;
  get(magic);
  if (magic != kMagic) return false;
  for (size_t i = 0; i < 2; i++) {
    Side& x = saved->side[i];
    get(place[i]);
    get(x.seq), x.head = u32(small(UINT32_MAX)), get(x.bad), get(x.updates), get(x.last), get(x.boot), x.ended = small(1);
    for (Book& b : x.book) {
      b.valid = small(1);
      get(b.next), get(b.stamp), get(b.heard), get(b.channel), get(b.src), get(b.pdec), get(b.qdec);
      for (auto& v : b.side) {
        u64 n;
        get(n);
        if (!good || n > size_t(end - p) / sizeof(Level)) return false;  // Before memory is set aside for levels that are not there.
        v.resize(n);
        if (n) memcpy(static_cast<void*>(v.data()), p, n * sizeof(Level));
        p += n * sizeof(Level);
      }
      good &= (!b.valid || b.sane()) && b.pdec >= 0 && b.pdec <= kDecimals && b.qdec >= 0 && b.qdec <= kDecimals;
    }
  }
  if (!good || p != end) return false;
  s = std::move(*saved), at = place;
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

// A log that may be damaged. There are two so that one can fail: whoever reads
// them goes on with the other, exactly as if this one had never been read.
struct Checked {
  LogReader log;
  std::string wrong;  // Nothing more is read once this says something.
  Checked(const std::string& dir, size_t side, const Place& at) : log(dir, char('A' + side), at) {}
  bool next(Rec& r, const char*& payload, u32 mine = ~0u) {
    try {
      return wrong.empty() && log.next(r, payload, mine);
    } catch (const std::exception& e) {
      return wrong = e.what(), false;
    }
  }
  Place place() const { return wrong.empty() ? log.place() : Place{}; }
};

// Everything an engine has when it is about to go live.
struct Start {
  State state;
  std::array<Place, 2> at{};
  std::array<std::string, 2> wrong;  // Why a log cannot be read. Its side is then empty.
  bool checkpoint = false;           // Whether one was used.
  u64 records = 0;                   // How many were read after it.
};

// Brings the state from a checkpoint, or from nothing, up to the end of both logs
// on many cores. A book depends on one market in one log and nothing else, so
// here the two logs are split up as well as the assets. The result is what one
// thread reading everything would have, and the live workers start from it.
inline std::unique_ptr<Start> rebuild(const std::string& dir, bool newest, size_t per_log) {
  struct Part {
    size_t s;
    u32 mine;
    State state;
    Checked log;
    void read(u64 end) {
      Rec r;
      const char* payload;
      while (state.side[s].seq < end && log.next(r, payload, mine)) state.apply(int(s), r, payload);
    }
  };
  for (int tries = 0;; tries++) {
    auto out = std::make_unique<Start>();
    out->checkpoint = checkpoint::restore(dir, out->state, out->at, newest);
    std::vector<std::unique_ptr<Part>> parts;
    for (size_t s = 0; s < 2; s++)
      for (u32 mine : split(per_log)) {
        parts.push_back(std::unique_ptr<Part>(new Part{s, mine, {}, {dir, s, out->at[s]}}));
        parts.back()->state.take(out->state, s, mine);
      }
    auto all_read = [&](std::array<u64, 2> end) {
      std::vector<std::future<void>> running;
      for (auto& p : parts) running.push_back(std::async(std::launch::async, [&p = *p, end = end[p->s]] { p.read(end); }));
      for (auto& f : running) f.get();
    };
    // The logs may still be growing, so the parts stop at different records. Then
    // all of them go on to the furthest one that any of them reached.
    all_read({~u64(0), ~u64(0)});
    std::array<u64, 2> end{};
    for (auto& p : parts) end[p->s] = std::max(end[p->s], p->state.side[p->s].seq);
    all_read(end);
    // Every part must now have stopped at the very same record. If not, a recorder
    // repaired the log meanwhile and they have read two different ones. Start again.
    bool mixed = false;
    for (size_t s = 0; s < 2; s++) {
      std::string& wrong = out->wrong[s];
      const Place from = out->at[s], stop = parts[s * per_log]->log.place();
      bool differ = false;
      for (size_t i = s * per_log; i < (s + 1) * per_log; i++) {
        Part& p = *parts[i];
        if (!p.log.wrong.empty()) wrong = p.log.wrong;
        differ |= p.log.place() != stop;
        out->state.take(p.state, s, p.mine);
      }
      out->at[s] = stop;
      out->records += stop.seq - std::min(from.seq, stop.seq);
      if (!wrong.empty()) out->state.side[s] = Side{}, out->at[s] = {};
      mixed |= wrong.empty() && differ;
    }
    if (!mixed) return out;
    if (tries == 9) throw std::runtime_error("a log was replaced every time it was read");
  }
}
}  // namespace flux
