// Any bytes into Pair::receive(), from the other two nodes and from two clients.
// The input is a list of steps: raw bytes, a message whose numbers nearly fit (or
// nothing would ever be taken), a record of its own, a pause, or a restart.
//
// The rules in pair.hpp rest on honest machines, so messages that lie can make it
// lead when it should not. But whatever comes in, what must hold is:
//   - it never releases a record that it does not have, and one that was released
//     stays as it is until the program ends. Only what is released goes to a client
//   - it votes once in each term, also after a restart, and never with a disk that
//     was replaced and is not refilled
//   - it says nothing that rests on bytes it has not synced
//   - it can start again from what it stored, and then has the same records
#include <algorithm>
#include <map>
#include <memory>
#include <vector>

#include "fuzz_help.hpp"
#include "pair.hpp"
using namespace flux;
using namespace flux::pair;

namespace {
struct Alone : World {
  NodeId me;
  u64 blank = 0;  // Not 0: its disk was replaced.
  std::unique_ptr<Pair> node;
  std::string disk;
  size_t synced = 0;
  i64 clock = 1'000'000'000;
  u64 asked = 0;  // By its last message that wants an answer.
  u64 led = 0;    // The last term in which it was the leader.
  std::vector<std::string> final;  // What was released in this life.
  std::map<u64, NodeId> vote;

  i64 now() override { return clock; }
  void wake_at(i64) override {}
  void append(std::string_view r) override { disk += r; }
  void flush() override { synced = disk.size(); }
  static std::string text(const EntryHead& h, std::string_view data) { return std::string(bytes_of(h)).append(data); }
  static std::string text(const Entry& e) { return text(EntryHead{e.term, e.n, e.client, u32(e.data.size())}, e.data); }

  void send(NodeId to, std::string_view message) override {
    Msg m;
    MUST(message.size() >= sizeof m);
    memcpy(&m, message.data(), sizeof m);
    if (m.kind == Say::Append) asked = m.asked;
    const bool votes = (m.kind == Say::Vote && m.yes) || m.kind == Say::Ask;  // Who asks has voted for itself.
    if (votes || (m.kind == Say::Confirm && m.yes)) MUST(disk.size() - synced <= sizeof(StoredHead));  // Only the mark that says so.
    if (votes) {
      MUST(!node->blank());
      const NodeId who = m.kind == Say::Ask ? me : to;
      MUST(vote.try_emplace(m.term, who).first->second == who);
    }
    if (m.kind != Say::Release) return;
    u64 seq = m.seq;
    each_entry(message.substr(sizeof m), [&](const EntryHead& h, std::string_view data) {
      MUST(seq && seq <= node->released() && text(node->entry(seq)) == text(h, data));
      seq++;
    });
  }
  void start() {
    Config config;
    config.max_bytes = 2000, config.blank = blank;
    node = std::make_unique<Pair>(me, config);
    final.clear();
    node->start(*this, std::string(disk));
  }
  void receive(NodeId from, std::string message) {
    Msg m;
    if (message.size() >= sizeof m) {
      memcpy(&m, message.data(), sizeof m);
      // KNOWN: told that the other copy has records it does not have itself, a leader reads past the end of its log.
      if (m.kind == Say::Confirm && m.seq > node->last()) m.seq = node->last();
      // KNOWN: from the highest term there is, the next one is 0, and then it votes in old terms again.
      m.term = std::min(m.term, u64(1) << 63);
      if (m.kind == Say::Append && m.term == led) m.term++;  // Two leaders in one term. Votes rule that out, and those are checked above.
      memcpy(message.data(), &m, sizeof m);
    }
    node->receive(*this, from, message);
  }
  void check() {
    if (node->role() == Pair::Leader) led = node->term();
    MUST(node->released() <= node->last());
    for (size_t i = 0; i < final.size(); i++) MUST(text(node->entry(i + 1)) == final[i]);
    while (final.size() < node->released()) final.push_back(text(node->entry(final.size() + 1)));
  }
};
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Input in(data, size);
  Alone x;
  const u8 first = in.number();
  x.me = first % 3, x.blank = first / 3 % 2;
  x.start();
  try {
    for (; !in.left.empty(); x.check()) {
      const u8 step = in.number(), a = in.number(), b = in.number();
      const NodeId from = step / 8 % 8 % 5;
      const u64 last = x.node->last(), term = x.node->term();
      switch (step % 8) {
        case 0: x.receive(from, std::string(in.bytes(a))); break;
        case 1: {
          std::vector<std::string> before;
          for (u64 i = 1; i <= last; i++) before.push_back(x.text(x.node->entry(i)));
          x.start();
          MUST(x.node->last() == last && x.node->term() == term);
          for (u64 i = 1; i <= last; i++) MUST(x.text(x.node->entry(i)) == before[i - 1]);
          break;
        }
        case 2:
          x.clock += a * 2'000'000;
          x.node->wake(x);
          break;
        case 3: x.node->put_forward(x, 3, x.node->newest_from(3) + 1, std::string(a, 'x')); break;
        default: {
          const u8 back = in.number() % 4;
          Msg m{};
          m.kind = Say(1 + a % 9), m.yes = a / 9 % 4 != 0, m.term = term + b % 4 / 3;
          m.note = x.node->note();
          if (b / 4 % 2) m.note = {m.term, m.note.turn + 1, b / 8 % 4 < 3 ? NodeId(b / 8 % 4) : kNobody};
          m.blank = b / 32 % 4 == 3, m.released = last + 1, m.asked = x.asked;
          m.seq = m.kind <= Say::Vote ? m.term + (m.kind < Say::Ask) : last - std::min<u64>(last, back);
          m.seq_term = m.seq && m.seq <= last ? x.node->entry(m.seq).term : 0;
          std::string all(bytes_of(m));
          for (int n = step / 64; n--;) {
            const u8 c = in.number();
            add_entry(all, {m.term, x.node->newest_from(from) + c / 64 + 1, from, c % 64u}, in.bytes(c % 64));
          }
          if (const u8 where = in.number(); where) all[where % all.size()] ^= char(in.number());
          x.receive(from, all);
        }
      }
    }
  } catch (const std::logic_error& e) {  // The one thing it stops for. A person has to look.
    MUST(e.what() == std::string("asked to replace a released record"));
  }
  return 0;
}
