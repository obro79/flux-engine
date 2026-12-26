// What the exchange program (venue.cpp) and the one on two machines (safe.cpp)
// have in common: cutting a stream into messages, and the repair service. And the
// thread that takes snapshots, which only the first of them has.
#pragma once
#include <atomic>
#include <thread>

#include "venue.hpp"
#include "venue_net.hpp"
#include "venue_snapshot.hpp"

namespace flux {
inline size_t command_size(const char* p, size_t have) {
  if (have < sizeof(Command)) return 0;
  Command c;
  memcpy(&c, p, sizeof c);
  if (c.magic != kCommandMagic) {
    static std::atomic<bool> said{false};  // Once is enough. It will come back again and again.
    if (from_version_1(c) && !said.exchange(true)) fprintf(stderr, "turned away a client from before there were stocks. It has to be built again\n");
    throw std::invalid_argument("not a command");
  }
  return sizeof c;
}
inline size_t ask_size(const char* p, size_t have) {
  Packet h;
  std::string_view body;
  // Looked at first: an older question is shorter, and would wait for ever.
  if (have >= sizeof h.magic && (memcpy(&h.magic, p, sizeof h.magic), h.magic != kPacketMagic)) throw std::invalid_argument("not a request");
  if (have < sizeof h) return 0;
  if (!read_packet({p, sizeof h}, h, body)) throw std::invalid_argument("not a request");
  return sizeof h;
}
// Refuses a log that another version wrote, by its first good record. A LogWriter would first
// repair it and delete its spare files, so this has to come before one. It changes nothing.
inline void refuse_old_log(const std::string& dir, char name) {
  for (u64 file : log_files(dir, name)) {
    const Map m = map_log(log_path(dir, name, file));
    Rec r;
    for (size_t at = 0; at + sizeof r <= m.size(); at += 8)
      if (m.word(at) && good_head(m, at, r) && crc32(m.data() + at + sizeof r, r.len, kSeed) == r.crc) return void(command_in(r, m.data() + at + sizeof r));
  }
}
inline int until(i64 wake) { return int(std::clamp<i64>((wake - now_ns()) / 1'000'000, 0, 1000)); }

struct RepairWorld : World {
  Door door;
  explicit RepairWorld(int port) : door(port, ask_size, true) {}
  i64 now() override { return now_ns(); }
  void wake_at(i64) override {}
  void flush() override {}
  void append(std::string_view) override {}
  void send(NodeId to, std::string_view m) override { door.send(to, m); }
};

// A thread that follows a log and answers for missing changes, until this object
// goes. `ours` says whether a session mark was written since this program started.
// It begins at a snapshot if it gets one, and holds on to that many changes.
class Repair {
  using Ours = std::function<bool(const Rec&, const Command&)>;
  using From = std::shared_ptr<const snapshot::Saved>;
  RepairWorld world_;
  std::atomic<bool> done_{false};
  std::atomic<u64> file_;  // The log file it reads now.
  std::thread thread_;

  void run(const std::string& dir, char name, const Ours& ours, From from, size_t changes) {
    RepairNode node(changes);
    if (from) snapshot::put_into(node, from->repair);
    LogReader log(dir, name, from ? from->at : Place{});
    from.reset();
    Rec r;
    const char* p;
    while (!done_) {
      int n = 0;
      while (n < 10'000 && log.next(r, p)) {
        const Command c = command_in(r, p);
        node.follow(c, !ours(r, c)), n++;
      }
      file_ = log.place().file;
      world_.door.serve(n ? 0 : 1, [&](NodeId from_whom, std::string_view m) { node.receive(world_, from_whom, m); });
      world_.door.flush();
    }
  }

 public:
  Repair(int port, const std::string& dir, char name, const Ours& ours, From from = nullptr, size_t changes = 1 << 20)
      : world_(port), file_(from ? from->at.file : 1) {
    thread_ = std::thread([this, dir, name, ours, from, changes]() mutable {
      try {
        run(dir, name, ours, std::move(from), changes);  // Not kept: it can be large.
      } catch (const std::exception& e) {
        fprintf(stderr, "repair: %s\n", e.what());
        _exit(1);  // Never run on without a repair service.
      }
    });
  }
  ~Repair() {
    done_ = true;
    thread_.join();
  }
  u64 file() const { return file_; }
};

// The thread that takes snapshots. It never deletes a file that `repair` still reads.
class Snapshots {
  std::atomic<bool> done_{false};
  std::thread thread_;

 public:
  Snapshots(const std::string& dir, char name, std::shared_ptr<const snapshot::Saved> from, const snapshot::Choice& choice, const Repair& repair, const snapshot::Step& step) {
    thread_ = std::thread([this, dir, name, from, choice, &repair, step]() mutable {
      try {
        snapshot::Taker taker(dir, name, std::move(from), choice, step);
        while (!done_)
          if (!taker.next(repair.file())) usleep(10'000);
      } catch (const std::exception& e) {
        fprintf(stderr, "snapshot: %s\n", e.what());
        _exit(1);  // The log can not be read. A restart could not read it either.
      }
    });
  }
  ~Snapshots() {
    done_ = true;
    thread_.join();
  }
};
}  // namespace flux
