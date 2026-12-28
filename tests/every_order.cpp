// Every order of events, for small cases of the failover rules (src/pair.hpp).
//
//   make every-order                  the cases in main(). `build/every_order 3` runs only case 3
//   build/every_order 2 3 1 1 0 0 1   other limits: terms, notes, records of client A and of B, blank disks, alone, forgets
//
// It runs the real Pair. From each state it tries everything that can happen next, and does
// not go on from a state it has seen. sim_pair picks orders by chance and goes far. This tries
// them all, and stays near: within limits on terms, notes, records and blank disks. Crashes
// and messages have no limit.
//
// What can happen. A message arrives. Whatever was sent stays on its way for good, so it may
// come late, twice, in any order, or never, which is the same as lost. A copy's timer fires. A
// client's record arrives at a copy, perhaps not for the first time. A node is killed, between
// two pieces of work or before any write or sync inside one, and starts again with all it wrote.
// Or its power fails, and any end of what was not synced is gone. Or copy 1 comes back with a
// blank disk. To stay down needs no event: it is the same as a node to which nothing happens.
// The cases with only one copy up have room for more notes and records: both copies are up during the first
// term, until one goes down. From then on, when one goes down, it or the other one starts.
//
// Where copies forget: at any moment a copy has worked out a snapshot of any number of the
// records it applied, or finds that the part of its storage is full. It is killed before any
// step of storing that. A snapshot goes over in pieces of a byte, so it is always more than one,
// and the leader may hear at any moment that any number of them has arrived, true or not.
//
// Time. There is none. The rules claim that no promise rests on a clock, so here a clock may
// say anything: a timer fires at any moment or never, and a node may pause before any look at
// its clock, for so long that it misses the other copy or everybody. A leader may believe or
// not that a batch is still on its way. A copy that wants to lead may hear "I would vote for
// you" at any moment, and any node may hear of any term that exists, so nobody has to send a
// poll. This allows more than real clocks and networks do. So if something goes wrong here,
// ask whether it could there.
//
// Checked in every state: one leader for each term. Whoever releases a place that was released
// before releases the same record, and the leader of the newest term has all of them. A follower
// applies only what a leader released. Each client's records come once and in order.
//
// Not checked: that anything ever gets done (a pair that stops for good passes), sure_at(),
// messages to readers, damaged disks and snapshots, records so large that a batch has to be split, a second
// blank disk or one at the witness, and whatever needs more than the limits. A record that was
// released in the last term has no later leader who could lose it, so N terms try N - 1 of
// them. One thing that can happen is left out on purpose: a copy that asks for votes and gives
// up goes straight to its next term, because in between it could do less than before.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <queue>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common.hpp"
#define private public  // To compare two Pairs, and to answer for their clocks. The standard headers come before this.
#include "pair.hpp"
#undef private
using namespace flux;
using namespace flux::pair;

namespace {
constexpr i64 kNow = i64(1) << 50;
constexpr i64 kPause[]{0, Config{}.quiet, i64(1) << 40, i64(1) << 40};  // Long enough to miss the other copy, or to miss everybody.
constexpr u8 kAwake = 3;  // The last of them was no sleep: a leader looked at its clock all the time.
constexpr u32 kNone = ~0u;

struct Limits {
  const char* name;
  u32 terms, notes, records[2], blanks;
  bool alone;  // Both copies are up in the first term, until one goes down. Then never both again.
  u32 forgets;  // 0: never. Else a copy's storage has at most so many parts.
};

// ---- One machine: a real Pair and its disk.
struct Dead {};
template <class T>
T read(std::string_view bytes) {
  T t;
  memcpy(&t, bytes.data(), sizeof t);
  return t;
}
using Shelf = std::map<u64, std::string>;  // Snapshots, by their last record.
struct Disk {
  std::vector<std::string> pieces;  // The first `synced` of them for good.
  size_t synced = 0;
  std::vector<size_t> parts{0};  // The first piece of each part.
  Shelf shelf;
};
struct Outside : World, Disk {
  std::vector<std::pair<NodeId, std::string>> sent;
  int calls = 0, dies_at = 0;
  // Dying before a send is not tried. That is dying after it, and the message is lost.
  void call() {
    if (++calls == dies_at) throw Dead{};
  }
  i64 clock = kNow, pause = 0;
  int looks = 0, pause_at = 0;
  i64 now() override { return clock += ++looks == pause_at ? pause : 0; }
  void wake_at(i64) override {}
  void send(NodeId to, std::string_view text) override {
    Msg m = read<Msg>(text);
    if (m.kind == Say::Poll || m.kind == Say::Would || (m.kind == Say::Vote && !m.yes) || m.kind == Say::Got) return;  // See kTimer, kHear and kGot.
    m.asked = 0;  // Only tells which batch was lost, and sure_at().
    sent.push_back({to, std::string(bytes_of(m)).append(text.substr(sizeof m))});
  }
  void append(std::string_view piece) override {
    if (read<StoredHead>(piece).what != kSynced) call(), pieces.emplace_back(piece);
  }
  void flush() override {
    if (synced < pieces.size()) call(), synced = pieces.size();
  }
  void append_part(std::string_view first) override { call(), parts.push_back(pieces.size()), pieces.emplace_back(first); }
  void keep_parts(size_t n) override {
    if (parts.size() <= n) return;
    call();
    const size_t gone = parts[parts.size() - n];
    if (gone > synced) throw std::logic_error("a copy drops storage before what takes its place is safe");
    pieces.erase(pieces.begin(), pieces.begin() + i64(gone)), synced -= gone;
    parts.erase(parts.begin(), parts.end() - i64(n));
    for (auto& p : parts) p -= gone;
  }
  void keep(u64 n, std::string_view whole) override { call(), shelf[n] = whole; }
  std::string kept(u64 n, size_t from, size_t most) override { return shelf.count(n) && from < shelf[n].size() ? shelf[n].substr(from, most) : ""; }
  void keep_only(const std::vector<u64>& n) override {
    auto extra = [&](auto& x) { return std::find(n.begin(), n.end(), x.first) == n.end(); };
    if (std::any_of(shelf.begin(), shelf.end(), extra)) call(), std::erase_if(shelf, extra);
  }
};
struct Machine {
  Pair pair;
  Disk disk;
  std::string past;  // What the program around it did: brief() of every released record.
};

// ---- What can happen to a machine: a message arrives, by its number, or one of these.
enum Event : u32 { kTimer = 1 << 24, kSubmit, kCrash = kSubmit + 16, kOldAsk, kHear, kReplace = kHear + 16, kGot = kReplace + 16, kFull = kGot + 16, kSnapshot };
struct Outcome {
  u32 machine, sends;
  bool crash;
  u8 pause, term;
  const char* wrong;
  bool same(const Outcome& o) const { return machine == o.machine && sends == o.sends && crash == o.crash && wrong == o.wrong; }
};
struct Place {   // A state, but for the messages.
  u32 m[3];      // The three machines, by number.
  u32 released;  // What was ever released, one byte for each record: see brief().
  u16 leaders;   // Who won each term, two bits for each.
  u8 blanks, top;  // Blank disks so far, and the newest term.
  u32 up;          // The only copy that is up, or 2 for both.
  bool operator==(const Place&) const = default;
};
using Net = std::vector<u64>;  // A set of messages, one bit for each.
struct Visit {
  Place p;
  u32 net, parent, next;  // `next` is another visit to the same place.
  bool covered;           // Another one has all these messages and more, so it can do all that this one can.
};
bool within(const Net& a, const Net& b) {
  if (a.size() > b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (a[i] & ~b[i]) return false;
  return true;
}
void merge(Net& a, const Net& b) {
  a.resize(std::max(a.size(), b.size()));
  for (size_t i = 0; i < b.size(); i++) a[i] |= b[i];
}
// A quick table from K to a number. It compares whole keys, so it never takes one for another.
template <class K>
struct Table {
  std::vector<std::pair<K, u32>> slots = std::vector<std::pair<K, u32>>(1024, {K{}, kNone});
  size_t used = 0;
  std::pair<K, u32>& slot(const K& k) {
    u64 at = 0, x;
    static_assert(sizeof k % sizeof x == 0 && std::has_unique_object_representations_v<K>);
    for (size_t i = 0; i < sizeof k; i += 8) memcpy(&x, reinterpret_cast<const char*>(&k) + i, 8), at = (at ^ x) * 0x9E3779B97F4A7C15, at ^= at >> 32;
    while (slots[at &= slots.size() - 1].second != kNone && !(slots[at].first == k)) at++;
    return slots[at];
  }
  u32 get(const K& k) { return slot(k).second; }
  u32 set(const K& k, u32 v) {
    auto& s = slot(k);
    used += s.second == kNone;
    s = {k, v};
    if (used * 2 < slots.size()) return v;
    auto old = std::move(slots);
    slots.assign(old.size() * 2, {K{}, kNone});
    for (auto& o : old)
      if (o.second != kNone) slot(o.first) = o;
    return v;
  }
};
u64 two(u32 a, u32 b) { return u64(a) << 32 | b; }
// What f() says for these two numbers. Asked once.
template <class F>
u32 once(Table<u64>& t, u32 a, u32 b, F&& f) {
  const u32 v = t.get(two(a, b));
  return v != kNone ? v : t.set(two(a, b), f());
}

struct Checker {
  const Limits lim;
  std::deque<Machine> machines;
  std::vector<std::string> messages;  // To, from, and the bytes.
  std::vector<Net> nets{{}};
  std::unordered_map<std::string, u32> machine_ids, message_ids, net_ids{{"", 0}};
  Table<u64> joined, grown, known;
  std::deque<std::vector<Outcome>> happened;
  std::vector<Visit> visits;
  Table<Place> places;
  std::vector<u32> last_visit;  // To each place.
  bool by_level = false;        // To find the shortest story. Slow.
  size_t level = 0;             // Where in `visits` the next level begins.
  std::set<u64> only;           // If not empty, only these sorts of events.
  u64 steps = 0, runs = 0, given = 0;
  const char* bad = nullptr;
  explicit Checker(const Limits& l) : lim(l) {}

  u32 number(const Net& n) {
    auto [i, fresh] = net_ids.try_emplace(std::string(reinterpret_cast<const char*>(n.data()), n.size() * 8), u32(nets.size()));
    if (fresh) nets.push_back(n);
    return i->second;
  }
  u32 join(u32 a, u32 b) {
    if (!b || a == b) return a;
    return once(joined, a, b, [&] {
      Net v = nets[a];
      merge(v, nets[b]);
      return number(v);
    });
  }
  u32 sends(NodeId from, const Outside& w) {
    Net n;
    for (auto& [to, text] : w.sent) {
      auto [i, fresh] = message_ids.try_emplace(std::string{char(to), char(from)} + text, u32(messages.size()));
      if (fresh) messages.push_back(i->first);
      n.resize(std::max(n.size(), size_t(i->second / 64 + 1)));
      n[i->second / 64] |= u64(1) << i->second % 64;
    }
    return number(n);
  }
  Msg head(u32 message) const { return read<Msg>(std::string_view(messages[message]).substr(2)); }
  static Disk shortest(const Disk& w) {
    Disk out{{}, 0, {}, w.shelf};
    for (size_t i = 0; i < w.parts.size(); i++) {
      const size_t from = w.parts[i], to = i + 1 < w.parts.size() ? w.parts[i + 1] : w.pieces.size();
      const bool counts = i + 1 == w.parts.size() || w.parts[i + 1] >= w.synced;  // Or the next part says its votes and snapshots again.
      out.parts.push_back(out.pieces.size());
      if (from >= w.synced) {
        out.pieces.insert(out.pieces.end(), w.pieces.begin() + i64(from), w.pieces.begin() + i64(to));
        continue;
      }
      std::string first, state;
      std::vector<std::string> seals;
      std::map<u64, std::string> records;
      auto seal = [&](const Seal& s) {
        if (std::string piece = stored_form(kSeal, bytes_of(s)); std::find(seals.begin(), seals.end(), piece) == seals.end()) seals.push_back(piece);
      };
      for (size_t k = from; k < std::min(to, w.synced); k++) {
        each_stored(w.pieces[k], [&](u64 what, std::string_view body) {
          if (what == kState) {
            state = w.pieces[k];
          } else if (what == kSeal) {
            seal(read<Seal>(body));
          } else if (what != kPart) {
            records.erase(records.lower_bound(what), records.end()), records[what] = w.pieces[k];
          } else {
            Part p = take<Part>(body);
            const std::string_view lists = body.substr(0, p.clients * sizeof(Newest) + p.reigns * sizeof(Reign));
            body.remove_prefix(lists.size());
            for (; p.seals; p.seals--) seal(take<Seal>(body));
            state = stored_form(kState, bytes_of(p.state));
            p.state = State{};
            first = stored_form(kPart, std::string(bytes_of(p)).append(lists));
            u64 seq = p.seq;
            each_entry(body, [&](const EntryHead& h, std::string_view) { seq++, records[seq] = stored_form(seq, bytes_of(h)); });
          }
        });
      }
      if (!first.empty()) out.pieces.push_back(first);
      if (counts && !state.empty()) out.pieces.push_back(state);
      for (auto& [_, piece] : records) out.pieces.push_back(piece);
      if (counts) out.pieces.insert(out.pieces.end(), seals.begin(), seals.end());
      out.synced = out.pieces.size();
      for (size_t k = std::max(from, w.synced); k < to; k++) out.pieces.push_back(w.pieces[k]);
    }
    return out;
  }
  // Two machines get one number only if every member of Pair and the disk are equal.
  u32 number(Pair& p, const Outside& w, std::string past) {
    // First, times are forgotten: see outcomes(). All that stays is whether a leader still hears
    // the other copy. What only a leader uses is emptied in the others, because winning sets it again.
    const bool leads = p.role_ == Pair::Leader, hears = leads && w.clock - p.heard_[p.other_] < p.config_.quiet;
    for (auto& h : p.heard_) h = leads ? kNow : 0;
    if (leads && !hears) p.heard_[p.other_] = 0;
    p.patience_ = p.next_beat_ = p.heard_leader_ = p.asked_at_ = p.listen_ = 0, p.polling_ = false;
    p.looked_ = leads ? kNow : 0;
    p.asked_ = p.batch_ = p.answered_ = p.sent_ = 0;
    if (!leads) p.match_ = p.probe_ = p.floor_ = p.blank_ = 0, p.agreed_ = false, p.giving_ = {};
    p.giving_.asked = 0, p.part_size_ = 0;
    // Second, the synced part of the disk keeps only what a start would use.
    const Disk disk = shortest(w);
    // Third, the program around it does what was released.
    for (u64 k = past.size(); k < std::min(p.released(), p.last()); k++) past += char(brief(p.entry(k + 1)));
    // If this line does not compile, Pair has a new member. Name it here and add it to the key.
    auto& [me, partner, config, state, log, readers, refused, role, polling, must_store, patience, heard_leader, released, durable, seals, parts, part_size, coming, match, probe, sent, asked,
           asked_at, batch, answered, floor, blank, giving, agreed, next_beat, heard, looked, listen] = p;
    std::string key;
    auto add = [&](const auto&... x) { (key.append(bytes_of(x)), ...); };
    add(me, state, role, polling, must_store, patience, heard_leader, released, durable, match, probe, sent, asked, asked_at, batch, answered, floor, blank, agreed, next_beat,
        heard, looked, listen, log.last(), log.newest_from(kFirstClient), log.newest_from(kFirstClient + 1), log.begin_, log.begin_term_, log.begin_upto_, disk.synced, part_size);
    for (auto& e : log.log_) add(e.term, e.n, e.client);
    auto list = [&](const auto& all) {
      add(all.size());
      for (auto& x : all) add(x);
    };
    auto text = [&](const std::string& s) { add(s.size()), key += s; };
    for (u32 c = 0; c < 2; c++) add(log.begin_newest_.contains(kFirstClient + c) ? log.begin_newest_.at(kFirstClient + c) : 0);
    list(seals), list(parts), list(giving.clients), list(giving.reigns), list(log.reigns_), list(disk.parts), add(coming.seal, giving.seal, giving.from, giving.asked), text(coming.bytes), text(past);
    for (auto& [n, bytes] : disk.shelf) add(n), text(bytes);
    for (auto& piece : disk.pieces) text(piece);
    if (!readers.empty() || !refused.empty()) throw std::logic_error("nobody reads here, and no record is too big");
    auto [i, fresh] = machine_ids.try_emplace(key, u32(machines.size()));
    if (fresh) machines.push_back({p, disk, past});
    return i->second;
  }

  // ---- What an event can do to a machine. The same event always does the same to the same machine.
  // Never fails, however the disk was left. If it does, that is kNone.
  u32 start(NodeId me, const Disk& disk, u64 blank) {
    Config c;
    c.blank = blank;
    if (lim.forgets) c.keep_bytes = 0, c.piece = 1, c.part_bytes = kFullPart;
    Pair p(me, c);
    Outside w;
    static_cast<Disk&>(w) = disk;
    std::string stored;
    for (auto& s : w.pieces) stored += s;
    try {
      p.start(w, stored);
    } catch (const std::runtime_error&) {
      return kNone;
    }
    return number(p, w, w.kept(p.begin(), 1, 99));
  }
  static constexpr size_t kFullPart = size_t(1) << 40;
  void happen(Pair& p, Outside& w, const std::string& past, u32 event) {
    if (event == kFull) return p.part_size_ = kFullPart, p.tidy(w);
    if (event >= kSnapshot) {
      const u64 seq = event - kSnapshot + 1;
      const std::string all = "s" + past.substr(0, seq);
      w.keep(seq, all);
      return p.have_snapshot(w, seq, all.size(), crc32(all.data(), all.size()));
    }
    Msg m{};
    m.kind = event == kOldAsk ? Say::Ask : Say::Would;
    if (event == kCrash) throw Dead{};
    if (event < kTimer) {
      const std::string text = messages[event];
      p.receive(w, NodeId(text[1]), std::string_view(text).substr(2));
    } else if (event == kTimer) {
      p.wake(w);
      m.yes = 1, m.seq = p.term() + 1;
      if (p.polling_) p.receive(w, kWitness, bytes_of(m));
    } else if (event < kCrash) {
      const u32 client = (event - kSubmit) % 2, n = (event - kSubmit) / 2 + 1;
      m.kind = Say::Submit;
      std::string text(bytes_of(m));
      add_entry(text, {0, n, kFirstClient + client, 0}, "");
      p.receive(w, kFirstClient + client, text);
    } else if (event >= kGot) {
      m.kind = Say::Got, m.term = p.term(), m.seq = p.giving_.seal.seq, m.released = event - kGot;
      p.receive(w, p.id() == 0, bytes_of(m));
    } else {
      if (event > kHear) m.term = event - kHear;
      p.receive(w, p.id() == 0, bytes_of(m));
    }
  }
  const std::vector<Outcome>& outcomes(u32 id, u32 event) {
    if (u32 at = known.get(two(id, event)); at != kNone) return happened[at];
    std::vector<Outcome> r;
    const Machine& before = machines[id];
    const NodeId me = before.pair.me_;
    auto add = [&](u32 machine, u32 sent, bool crash, u8 pause, const char* wrong = nullptr) {
      if (machine == kNone) machine = id, wrong = "a copy cannot start from its own disk";
      const Pair& now = machines[machine].pair;
      const Outcome o{machine, sent, crash, pause, u8(now.term()), wrong};
      // Past the limits, or a log with even two records too many. Only a bug makes such a log, and could do so for ever.
      if (now.term() > lim.terms || now.note().turn > lim.notes || now.last() > lim.records[0] + lim.records[1] + 1) return;
      if (std::none_of(r.begin(), r.end(), [&](auto& x) { return x.same(o); })) r.push_back(o);
    };
    auto remember = [&]() -> auto& {
      known.set(two(id, event), u32(happened.size()));
      return happened.emplace_back(std::move(r));
    };
    if (event >= kReplace && event < kGot) {
      add(start(me, {}, event - kReplace + 1), 0, true, 0);
      return remember();
    }
    // The node may pause just before it looks at its clock for the n-th time. And if a leader
    // waits for a batch, that one may be lost, or still on its way. After a long pause it listens for a moment
    // more if it slept, and gives up at once if it was awake.
    for (int on_its_way = 0; on_its_way <= (before.pair.role_ == Pair::Leader); on_its_way++)
      for (u8 pause = 0; pause < (before.pair.role_ == Pair::Leader ? 4 : 3); pause++)
        for (int pause_at = pause > 0, looks = pause_at; pause_at <= looks; pause_at++)
          for (int dies_at = 0, calls = 1; dies_at <= calls; dies_at++) {
            Pair p = before.pair;
            if (on_its_way) p.batch_ = 1, p.sent_ = kNone, p.giving_.asked = 1;
            if (pause == kAwake) p.looked_ = kNow + kPause[pause];
            Outside w;
            static_cast<Disk&>(w) = before.disk, w.dies_at = dies_at, w.pause_at = pause_at, w.pause = kPause[pause];
            const char* wrong = nullptr;
            runs++;
            try {
              happen(p, w, before.past, event);
            } catch (const Dead&) {
              const u32 sent = sends(me, w);
              add(start(me, w, 0), sent, true, pause);  // Killed. What it wrote is there, but still not synced.
              for (size_t keep = w.synced; keep <= w.pieces.size(); keep++) {
                Disk left = w;
                left.pieces.resize(keep), left.synced = keep;
                while (left.parts.size() > 1 && left.parts.back() >= keep) left.parts.pop_back();
                add(start(me, left, 0), sent, true, pause);
              }
              continue;
            } catch (const StartAgain&) {
              given++;
              if (!dies_at) calls = w.calls, looks = pause ? std::max(looks, w.looks) : 0;
              const u32 sent = sends(me, w);
              add(start(me, w, 0), sent, false, pause);
              continue;
            } catch (const std::logic_error&) {
              wrong = "a copy was asked to replace a released record";
            }
            if (!dies_at) calls = w.calls, looks = pause ? std::max(looks, w.looks) : 0;
            const u32 sent = sends(me, w);
            add(number(p, w, before.past), sent, false, pause, wrong);
          }
    return remember();
  }

  // ---- The promises, looked at from outside. `i` is who just did something.
  static u32 brief(const Entry& e) { return u32(e.term << 4 | (e.client - kFirstClient) << 3 | e.n); }
  const char* judge(Place& s, NodeId i) {
    if (i == kWitness) return nullptr;
    const Pair& p = machines[s.m[i]].pair;
    const std::string& past = machines[s.m[i]].past;
    if (p.role() == Pair::Leader) {
      const u32 won = s.leaders >> 2 * p.term() & 3;
      if (won && won != i + 1) return "two leaders in one term";
      s.leaders |= u16((i + 1) << 2 * p.term());
    }
    if (p.released() > p.last()) return "a copy released more than it has";
    if (past.size() != p.released()) return "a copy began with a snapshot of other records";
    u64 n[2]{};
    for (u64 k = 0; k < p.released(); k++) {
      const u32 e = u8(past[k]), have = s.released >> 8 * k & 255;
      if (k >= p.begin() && e != brief(p.entry(k + 1))) return "a copy changed what it had released";
      if (have && have != e) return "a released record was replaced";
      if (!have && p.role() != Pair::Leader) return "a copy that does not lead was the first to release a record";
      if (++n[e >> 3 & 1] != (e & 7)) return "a client's records came out twice, not at all or out of order";
      s.released |= e << 8 * k;
    }
    u32 term = 7;
    while (term && !(s.leaders >> 2 * term & 3)) term--;
    if (!term) return nullptr;
    const Pair& newest = machines[s.m[(s.leaders >> 2 * term & 3) - 1]].pair;
    if (newest.role() != Pair::Leader || newest.term() != term) return nullptr;
    const std::string& known_to_it = machines[s.m[(s.leaders >> 2 * term & 3) - 1]].past;
    for (u64 k = 0; k < 4 && s.released >> 8 * k; k++)
      if (k >= newest.last() || (k < newest.begin() ? u8(known_to_it[k]) : brief(newest.entry(k + 1))) != (s.released >> 8 * k & 255)) return "the newest leader lacks a released record";
    return nullptr;
  }

  // ---- Every order.
  u64 sort(NodeId i, u32 event) const {
    if (event >= kTimer) return two(i, event);
    const Msg m = head(event);
    return two(i, u32(messages[event][1]) << 16 | u32(m.kind) << 8 | u32(m.term) << 4 | u32(m.blank));
  }
  template <class F>
  void each_event(NodeId i, u32 net, F&& f) {
    const Net n = nets[net];
    if (i != kWitness) f(kTimer);
    for (size_t k = 0; k < n.size(); k++)
      for (u64 left = n[k]; left; left &= left - 1)
        if (u32 id = u32(k * 64) + u32(__builtin_ctzll(left)); NodeId(messages[id][0]) == i) f(id);
    for (u32 c = 0; c < 2 && i != kWitness; c++)
      for (u32 k = 0; k < lim.records[c]; k++) f(kSubmit + k * 2 + c);
  }
  // Calls f(who, event, outcome, next place, its messages, what is wrong) for all that can happen next.
  // The copies are alike. So copy 0 is the first to do something, or it is copy 1 that loses its disk.
  template <class F>
  void each_next(const Place& s, u32 net, F&& f) {
    std::vector<u64> seen;  // Many events do the same to a machine. The first will do.
    for (NodeId i = 0; i < 3; i++) {
      if (s.up == 1 - i || (i && !s.top && !lim.blanks && s.up == 2)) continue;
      seen.clear();
      auto go = [&](u32 event) {
        if (!only.empty() && !only.count(sort(i, event))) return;
        for (const Outcome& o : outcomes(s.m[i], event)) {
          const bool swap = o.crash && lim.alone && i != kWitness;
          if (o.machine == s.m[i] && !o.wrong && !swap) continue;
          const u64 what = two(o.machine, o.sends * 2 + o.crash);
          if (!o.wrong && std::find(seen.begin(), seen.end(), what) != seen.end()) continue;
          seen.push_back(what);
          Place t = s;
          t.m[i] = o.machine;
          t.top = std::max(t.top, o.term);
          if (lim.alone && s.up == 2 && t.top > 1) continue;
          t.blanks = u8(t.blanks + (event >= kReplace && event < kGot));
          const u32 n = join(net, o.sends);
          const char* wrong = o.wrong ? o.wrong : judge(t, i);
          if (!swap || s.up == i) f(i, event, o, t, n, wrong);
          if (swap) t.up = 1 - i, f(i, event, o, t, n, wrong);
        }
      };
      each_event(i, net, go);
      go(kCrash), go(kOldAsk), go(kHear);
      if (i == 1 && s.blanks < lim.blanks) go(kReplace + s.blanks);
      if (const Pair& p = machines[s.m[i]].pair; lim.forgets && i != kWitness) {
        if (p.parts_.size() < lim.forgets) go(kFull);
        for (u64 k = 0; p.giving_.seal.seq && k <= p.giving_.seal.size; k++) go(kGot + u32(k));
        for (u64 k = p.seals_.empty() ? 1 : p.seals_.back().seq + 1; k <= p.released(); k++) go(kSnapshot + u32(k) - 1);
      }
      for (u32 t = u32(machines[s.m[i]].pair.term()) + 1; t <= s.top; t++) go(kHear + t);
    }
  }
  // Adds what the nodes can send without changing. One more message on its way only adds
  // to what can happen, so there is no need to look at the states without it.
  u32 grow(const Place& s, u32 net) {
    for (NodeId i = 0, same = 0; same < 3; i = (i + 1) % 3) {
      const u32 n = s.up == 1 - i ? net : once(grown, s.m[i], net, [&] {
        Net more = nets[net];
        each_event(i, net, [&](u32 event) {
          for (auto& o : outcomes(s.m[i], event))
            if (o.machine == s.m[i] && !o.crash && !o.wrong) merge(more, nets[o.sends]);
        });
        return number(more);
      });
      same = n == net ? same + 1 : 0, net = n;
    }
    return net;
  }
  void visit(const Place& s, u32 net, u32 parent) {
    u32 id = places.get(s);
    if (id == kNone) id = places.set(s, u32(last_visit.size())), last_visit.push_back(kNone);
    for (u32 v = last_visit[id]; v != kNone; v = visits[v].next)
      if (within(nets[net], nets[visits[v].net])) return;  // Nothing new, before or after grow().
    net = grow(s, net);
    u32 keep = kNone;
    for (u32 v = last_visit[id], next; v != kNone; v = next) {
      next = visits[v].next;
      visits[v].covered = (!by_level || v >= level) && within(nets[visits[v].net], nets[net]);
      if (!visits[v].covered) visits[v].next = keep, keep = v;
    }
    last_visit[id] = u32(visits.size());
    visits.push_back({s, net, parent, keep, false});
  }
  // Any order would do. This one is quick: first the states with the oldest terms and notes, and
  // among them the one with the most messages, because it covers the others.
  std::pair<i64, i64> turn_of(u32 v) const {
    if (by_level) return {0, -i64(v)};
    i64 age = 0, count = 0;
    for (u32 m : visits[v].p.m) age += i64(machines[m].pair.term() + machines[m].pair.note().turn);
    for (u64 x : nets[visits[v].net]) count += __builtin_popcountll(x);
    return {-age, count};
  }
  void search() {
    places = {}, last_visit.clear(), visits.clear(), level = 0, bad = nullptr;
    Place first{};
    first.up = 2;
    for (NodeId i = 0; i < 3; i++) first.m[i] = start(i, {}, 0);
    visit(first, 0, 0);
    std::priority_queue<std::pair<std::pair<i64, i64>, u32>> todo;
    todo.push({turn_of(0), 0});
    for (size_t listed = 1; !todo.empty() && !bad;) {
      const u32 i = todo.top().second;
      todo.pop();
      if (i >= level) level = visits.size();
      if (visits[i].covered) continue;
      const Visit v = visits[i];
      each_next(v.p, v.net, [&](NodeId, u32, const Outcome&, const Place& t, u32 n, const char* wrong) {
        if (bad) return;
        steps++, bad = wrong;
        if (!bad) visit(t, n, i);
        else visits.push_back({t, grow(t, n), i, kNone, false});  // Even if it was here before: story() begins at the last one.
      });
      for (; listed < visits.size(); listed++) todo.push({turn_of(u32(listed)), u32(listed)});
    }
  }

  // ---- In words.
  std::string words(NodeId i, u32 event, const Outcome& o) const {
    constexpr const char *who[]{"copy 0", "copy 1", "the witness"}, *kind[]{"", "", "", "ask", "vote", "append", "confirm", "", "", "", "a piece of a snapshot", "what it has of a snapshot"}, *role[]{"follows in", "asks for votes in", "LEADS"};
    constexpr const char* paused[]{"", " (has heard nothing from the other copy for a while)", " (has heard nothing from anybody for a long time)", " (has heard nothing from anybody for a long time, and was awake)"};
    auto n = [](const char* what, u64 x) { return what + std::to_string(x); };
    auto note = [&](const Note& x) { return (x.only == kNobody ? ", note either" : n(", note only-", x.only)) + n(" ", x.term) + n(".", x.turn); };
    std::string s = who[i];
    if (event < kTimer) {
      const Msg m = head(event);
      const size_t records = (messages[event].size() - 2 - sizeof m) / sizeof(EntryHead);
      s += std::string(" gets ") + kind[int(m.kind)] + (m.kind == Say::Confirm && !m.yes ? " NO" : "") + " from " + who[int(messages[event][1])] + n(", term ", m.term) + note(m.note);
      if (m.kind == Say::Append) s += n(", ", records) + n(" records after ", m.seq) + n(", released ", m.released);
      if (m.kind == Say::Confirm) s += n(", stored ", m.seq) + (m.blank ? ", its disk is blank" : "");
    } else {
      s += event == kTimer ? "'s timer" : event < kCrash ? " takes a record" : event == kCrash ? " starts again" : event < kReplace ? " hears of a term" : event < kGot ? " starts again with a BLANK DISK" : event < kFull ? " hears how much of a snapshot has arrived" : event == kFull ? " begins a new part" : " has a new snapshot";
    }
    const Pair& p = machines[o.machine].pair;
    s += (o.crash && event < kCrash ? ", dies during that and starts again" : "") + std::string(paused[o.pause]) + "\n        -> " + role[p.role()] + n(" term ", p.term()) + note(p.note());
    return s + (i == kWitness ? "" : n(", has ", p.last()) + n(", released ", p.released()) + n(", forgot ", p.begin()));
  }
  // The events that led to the last state. It keeps their sorts in `only`, for a second search.
  std::string story() {
    std::vector<u32> path{u32(visits.size() - 1)};
    while (path.back()) path.push_back(visits[path.back()].parent);
    std::set<u64> sorts;
    std::string all;
    for (size_t k = path.size() - 1; k; k--) {
      const Visit from = visits[path[k]], to = visits[path[k - 1]];
      bool found = false;
      each_next(from.p, from.net, [&](NodeId i, u32 event, const Outcome& o, const Place& t, u32 n, const char*) {
        if (found || !(t == to.p) || grow(t, n) != to.net) return;
        found = true, sorts.insert(sort(i, event));
        all += "  " + std::to_string(path.size() - k) + ". " + words(i, event, o) + "\n";
      });
    }
    only = sorts;
    return all;
  }
  bool run() {
    const auto from = std::chrono::steady_clock::now();
    search();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
    char b[600];
    snprintf(b, sizeof b, "%s: %s\n  limits: %u terms, %u notes, %u + %u records of two clients, %u blank disks. Any number of crashes and messages\n  %zu states, %zu without the messages, %llu steps, %llu runs of the real code, %.0f s\n",
             lim.name, bad ? bad : "every order tried, nothing wrong", lim.terms, lim.notes, lim.records[0], lim.records[1], lim.blanks, visits.size(), places.used, (unsigned long long)steps,
             (unsigned long long)runs, secs);
    std::string report = b;
    if (lim.forgets) report += "  a copy took a snapshot from the other one in " + std::to_string(given) + " of those runs\n";
    const char* const said = bad;
    if (said) {
      // Leave out one sort of event after the other for as long as something still goes wrong. Then
      // look for the shortest way with what is left.
      story();
      for (u64 sort : std::set<u64>(only)) {
        if (only.size() == 1) break;  // None would mean all.
        only.erase(sort);
        if (search(); bad != said) only.insert(sort);
      }
      by_level = true, search();
      report += "  The shortest way there with only the sorts of events it needs (what a node sends again without changing is left out):\n" + story();
    }
    fputs(report.c_str(), stdout);  // In one piece: other cases are running.
    return !said;
  }
};
}  // namespace

int main(int n, char** a) {
  auto arg = [&](int i) { return u32(atoi(a[i])); };
  std::vector<Limits> all{{"1. copy 1 may get a blank disk", 2, 3, {1, 0}, 1, false, 0},
                          {"2. three terms", 3, 3, {1, 0}, 0, false, 0},
                          {"3. only one copy up since the first crash", 3, 4, {1, 0}, 0, true, 0},
                          {"4. the same with two records", 2, 4, {2, 0}, 0, true, 0},
                          {"5. records of two clients", 2, 2, {1, 1}, 0, false, 0},
                          {"6. more notes", 2, 4, {1, 0}, 0, false, 0},
                          {"7. records are forgotten, copy 1 may get a blank disk", 2, 3, {1, 0}, 1, true, 1},
                          {"8. records are forgotten, storage in two parts", 2, 3, {1, 0}, 0, true, 2},
                          {"9. records are forgotten, both copies up", 2, 3, {1, 0}, 0, false, 1},
                          {"10. records are forgotten, three terms", 3, 3, {1, 0}, 0, true, 1},
                          {"11. two records are forgotten", 2, 2, {2, 0}, 0, true, 1},
                          {"12. records of two clients are forgotten", 2, 2, {1, 1}, 0, true, 1}};
  if (n == 8) all = {{"your limits", arg(1), arg(2), {arg(3), arg(4)}, arg(5), arg(6) != 0, arg(7)}};
  if (all[0].terms > 7 || all[0].records[0] + all[0].records[1] > 4) return puts("at most 7 terms and 4 records"), 2;
  if (n == 2) all = {all.at(arg(1) - 1)};
  std::atomic<u32> next = 0, broken = 0;
  std::vector<std::thread> threads;
  for (int k = 0; k < 4; k++)
    threads.emplace_back([&] {
      for (u32 i; (i = next++) < all.size();) {
        auto c = std::make_unique<Checker>(all[i]);
        broken += !c->run();
      }
    });
  for (auto& t : threads) t.join();
  return broken > 0;
}
