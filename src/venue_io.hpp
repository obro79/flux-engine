// What the exchange program (venue.cpp) and the one on two machines (safe.cpp)
// have in common: cutting a stream into messages, and the repair service.
#pragma once
#include <atomic>
#include <thread>

#include "venue.hpp"
#include "venue_net.hpp"

namespace flux {
inline size_t command_size(const char* p, size_t have) {
  if (have < sizeof(Command)) return 0;
  Command c;
  memcpy(&c, p, sizeof c);
  if (c.magic != kCommandMagic) throw std::invalid_argument("not a command");
  return sizeof c;
}
inline size_t ask_size(const char* p, size_t have) {
  Packet h;
  std::string_view body;
  if (have < sizeof h) return 0;
  if (!read_packet({p, sizeof h}, h, body)) throw std::invalid_argument("not a request");
  return sizeof h;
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

inline Command command_in(const Rec& r, const char* payload) {
  Command c;
  if (r.len != sizeof c) throw std::runtime_error("this log does not hold exchange commands");
  memcpy(&c, payload, sizeof c);
  return c;
}
// A thread that follows a log and answers for missing changes, until this object
// goes. `ours` says whether a session mark was written since this program started.
class Repair {
  using Ours = std::function<bool(const Rec&, const Command&)>;
  RepairWorld world_;
  std::atomic<bool> done_{false};
  std::thread thread_;

  void run(const std::string& dir, char name, const Ours& ours) {
    RepairNode node;
    LogReader log(dir, name);
    Rec r;
    const char* p;
    while (!done_) {
      int n = 0;
      while (n < 10'000 && log.next(r, p)) {
        const Command c = command_in(r, p);
        node.follow(c, !ours(r, c)), n++;
      }
      world_.door.serve(n ? 0 : 1, [&](NodeId from, std::string_view m) { node.receive(world_, from, m); });
      world_.door.flush();
    }
  }

 public:
  Repair(int port, const std::string& dir, char name, const Ours& ours) : world_(port) {
    thread_ = std::thread([this, dir, name, ours] {
      try {
        run(dir, name, ours);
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
};
}  // namespace flux
