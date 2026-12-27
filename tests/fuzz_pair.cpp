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
//   - it can start again from what it stored, and then has the same records, but for those it
//     may forget. What takes the place of its old storage is synced before that goes
#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <vector>

#include "fuzz_help.hpp"
#include "log.hpp"
#define private public  // To know who led in its log. The standard headers come before this.
#include "pair.hpp"
#undef private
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
  std::map<u64, std::string> final;  // What was released in this life.
  std::deque<size_t> parts{0};
  std::map<u64, std::string> apart;
  std::map<u64, NodeId> vote;
  std::vector<Reign> led_before;  // Who led while its records were numbered, the forgotten ones too.

  i64 now() override { return clock; }
  void wake_at(i64) override {}
  void append(std::string_view r) override { disk += r; }
  void flush() override { synced = disk.size(); }
  void append_part(std::string_view r) override { parts.push_back(disk.size()), disk += r; }
  void keep_parts(size_t n) override {
    for (; parts.size() > n; parts.pop_front()) {
      const size_t gone = parts[1];
      MUST(gone < synced);
      disk.erase(0, gone), synced -= gone;
      for (size_t& p : parts) p -= std::min(p, gone);
    }
  }
  void keep(u64 n, std::string_view all) override { apart[n] = all; }
  std::string kept(u64 n, size_t from, size_t most) override { return apart.count(n) && from < apart[n].size() ? apart[n].substr(from, most) : ""; }
  void keep_only(const std::vector<u64>& n) override {
    std::erase_if(apart, [&](auto& x) { return std::find(n.begin(), n.end(), x.first) == n.end(); });
  }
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
    config.max_bytes = 2000, config.blank = blank, config.keep_bytes = 300, config.part_bytes = 700, config.piece = 20;
    node = std::make_unique<Pair>(me, config);
    final.clear();
    node->start(*this, std::string(disk));
  }
  void receive(NodeId from, std::string message) {
    Msg m;
    if (message.size() >= sizeof m) {
      memcpy(&m, message.data(), sizeof m);
      if (m.kind == Say::Append && m.term == led) m.term++;  // Two leaders in one term. Votes rule that out, and those are checked above.
      memcpy(message.data(), &m, sizeof m);
    }
    try {
      node->receive(*this, from, message);
    } catch (const StartAgain&) {
      start();
    }
  }
  void take_snapshot() {
    const u64 seq = node->released();
    if (seq <= node->begin()) return;
    const std::string all(5 + seq % 50, 's');
    keep(seq, all);
    node->have_snapshot(*this, seq, all.size(), crc32(all.data(), all.size()));
  }
  // As the pair does it, but from what it shows. Or a snapshot would never have the right list.
  void see_who_led() {
    while (!led_before.empty() && led_before.back().first > node->begin()) led_before.pop_back();
    for (u64 i = node->begin() + 1; i <= node->last(); i++)
      if (const Entry& e = node->entry(i); led_before.empty() || led_before.back().term != e.term) led_before.push_back({e.term, i, e.sum, 0});
  }
  void check() {
    see_who_led();
    if (node->role() == Pair::Leader) led = node->term();
    MUST(node->released() <= node->last());
    MUST(node->begin() <= node->released());
    for (u64 i = node->begin() + 1; i <= node->released(); i++) MUST(final.try_emplace(i, text(node->entry(i))).first->second == text(node->entry(i)));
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
          std::map<u64, std::string> before;
          for (u64 i = x.node->begin() + 1; i <= last; i++) before[i] = x.text(x.node->entry(i));
          x.start();
          MUST(x.node->last() == last && x.node->term() == term);
          for (u64 i = x.node->begin() + 1; i <= last; i++) MUST(!before.count(i) || x.text(x.node->entry(i)) == before[i]);
          break;
        }
        case 2:
          x.clock += a * 2'000'000;
          x.node->wake(x);
          break;
        case 3: x.node->put_forward(x, 3, x.node->newest_from(3) + 1, std::string(a, 'x')); break;
        case 4: x.take_snapshot(); break;
        default: {
          const u8 back = in.number() % 4;
          Msg m{};
          m.kind = Say(1 + a % 11), m.yes = a / 11 % 4 != 0, m.term = term + b % 4 / 3;
          m.note = x.node->note();
          if (b / 4 % 2) m.note = {m.term, m.note.turn + 1, b / 8 % 4 < 3 ? NodeId(b / 8 % 4) : kNobody};
          m.blank = b / 32 % 4 == 3, m.released = last + 1, m.asked = x.asked;
          m.seq = m.kind <= Say::Vote ? m.term + (m.kind < Say::Ask) : last - std::min<u64>(last, back);
          if (m.kind == Say::Snapshot) m.seq = last + back;
          const bool there = m.seq > x.node->begin() && m.seq <= last;
          m.seq_term = there ? x.node->entry(m.seq).term : m.seq > last ? m.term : 0;
          m.sum = there && b % 32 ? x.node->entry(m.seq).sum : 0;
          std::string all(bytes_of(m));
          std::vector<Reign> reigns;
          if (m.kind == Say::Snapshot) {
            if (a / 22) reigns = x.led_before;  // Else none, which would replace what is released.
            while (!reigns.empty() && reigns.back().first > m.seq) reigns.pop_back();
            if (m.seq > last && (reigns.empty() || reigns.back().term != m.seq_term)) reigns.push_back({m.seq_term, last + 1, b, 0});
            const std::string whole(10 + b % 30, 'o');
            const Piece p{{m.seq, m.seq_term, whole.size(), crc32(whole.data(), whole.size()), m.sum, 1, u32(reigns.size())}, a % 2 * 10u};
            all.append(bytes_of(p)).append(bytes_of(Newest{m.seq, from, 0}));
            for (auto& r : reigns) all.append(bytes_of(r));
            all.append(whole.substr(p.from, 10 + b % 3 * 10));
          }
          for (int n = step / 64; n--;) {
            const u8 c = in.number();
            add_entry(all, {m.term, x.node->newest_from(from) + c / 64 + 1, from, c % 64u}, in.bytes(c % 64));
          }
          if (const u8 where = in.number(); where) all[where % all.size()] ^= char(in.number());
          const u64 began = x.node->begin();
          x.receive(from, all);
          if (m.kind == Say::Snapshot && x.node->begin() != began && x.node->begin() == m.seq) x.led_before = reigns;
        }
      }
    }
  } catch (const std::logic_error& e) {  // The three things it stops for. A person has to look.
    MUST(e.what() == std::string(kReplaced) || e.what() == std::string(kForgot) || e.what() == std::string("a leader lacks a released record"));
  }
  return 0;
}
