// A pretend world for Nodes. One thread, one pretend clock, one seed.
//
// Every choice is a pure function of the seed, so a run can be repeated byte
// for byte. The things that go wrong are a list of Faults made from the seed
// before the run starts, so a failing run can be cut down by leaving faults out.
// Each message's luck depends only on the seed, the link and how many messages
// that link has carried. Removing one fault does not reroll the others.
//
// What is pretended:
//   program killed    Memory is gone, storage is kept. It can die between any
//                     two calls to the World, not only between messages.
//   machine lost      The same, but unflushed storage is gone, cut at any byte,
//                     or has holes, and the clock starts somewhere new.
//   machine frozen    Time jumps between two calls to the World.
//   machine slow      Each message or wake takes longer. The rest queue up.
//   clock drift       A node's clock runs fast or slow. No two nodes agree on
//                     what time it is even without this.
// Not pretended: altered messages, storage that forgets what was flushed, full
// disks, threads inside a node, and two nodes sharing one machine.
#pragma once
#include <algorithm>
#include <climits>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include "node.hpp"

namespace flux::sim {
inline constexpr i64 kUs = 1'000, kMs = 1'000'000, kSec = 1'000'000'000, kNever = LLONG_MAX;

inline u64 mix(u64 x) {  // splitmix64: every input bit changes every output bit.
  x += 0x9E3779B97F4A7C15;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EB;
  return x ^ (x >> 31);
}
inline u64 mix(u64 a, u64 b, u64 c = 0) { return mix(mix(mix(a) ^ b) ^ c); }

enum Trouble : u8 { Lose, Repeat, Delay, Cut, Split, Kill, Power, Freeze, Slow, Drift, kTroubles };
inline constexpr std::array<const char*, kTroubles> kTroubleName{"lose messages", "repeat messages", "delay messages", "cut one way",  "cut both ways",
                                                                 "kill program",  "lose machine",    "freeze machine", "slow machine", "drift clock"};
inline constexpr NodeId kAnyone = ~NodeId(0);
struct Fault {
  Trouble what;
  NodeId a, b;    // The node, or the link from a to b. b may be kAnyone: the machine's own cable.
  i64 at, until;  // kNever: it stays that way.
  i64 amount;     // Chance per thousand, nanoseconds, or parts per million.
  u64 luck;       // This fault's own randomness.
  bool touches(NodeId from, NodeId to, i64 t) const {
    auto link = [&](NodeId x, NodeId y) { return a == x && (b == y || b == kAnyone); };
    return t >= at && t < until && (link(from, to) || (what == Split && link(to, from)));
  }
};

// What may go wrong, and how badly. A protocol's assumptions are stated here.
struct Plan {
  i64 active = 10 * kSec;  // Faults start and end inside this.
  i64 calm = 5 * kSec;     // Then everything heals, so "it finishes" can be checked too.
  int most = 10;           // Faults per run.
  u32 kinds = (1u << kTroubles) - 1;
  u32 mortal = ~0u;        // Bit per node: may it be killed, frozen, slowed or drift?
  i64 longest = 3 * kSec;  // One fault.
  i64 max_drift = 1000;    // Parts per million, either way.
  int stays_dead = 0;      // Chance per thousand that a killed node never returns.
};

inline std::vector<Fault> make_faults(u64 seed, const Plan& plan, NodeId nodes) {
  u64 n = 0;
  auto below = [&](u64 k) { return mix(seed, 0xFA17, n++) % k; };
  // Each run uses only some kinds. Otherwise the loud ones hide the quiet ones.
  u32 kinds = plan.kinds & u32(below(1u << kTroubles));
  if (!kinds) kinds = plan.kinds;
  std::vector<Fault> out;
  bool lost_one = false;
  for (u64 left = below(u64(plan.most) + 1); left; left--) {
    Fault f{};
    do f.what = Trouble(below(kTroubles));
    while (!(kinds >> f.what & 1));
    if (f.what >= Kill && !(plan.mortal & ((1ull << nodes) - 1))) continue;
    do f.a = NodeId(below(nodes));
    while (f.what >= Kill && !(plan.mortal >> f.a & 1));
    f.b = NodeId((f.a + 1 + below(std::max<u64>(nodes, 2) - 1)) % nodes);
    bool cable = f.what < Kill && below(3) == 0;
    // Lengths from a tenth of a millisecond up, short ones as likely as long ones.
    i64 most = plan.longest >> below(15);
    f.at = i64(below(u64(plan.active)));
    // The worst failures come together. One in four hits the machine that was
    // just hit, as it gets back on its feet. One in eight comes at the same
    // moment as the last one, wherever it falls: a shared power supply.
    u64 pair = out.empty() || out.back().until >= plan.active ? 7 : below(8);
    if (pair < 3) f.at = std::min(plan.active - 1, (pair < 2 ? out.back().until : out.back().at) + i64(below(u64(kMs) << below(7))));
    if (pair < 2 && (f.what < Kill || plan.mortal >> out.back().a & 1)) f.a = out.back().a;
    if (f.a == f.b) f.b = (f.a + 1) % nodes;
    if (cable) f.b = kAnyone;
    f.until = std::min(plan.active, f.at + 100 * kUs + i64(below(u64(most))));
    f.luck = mix(seed, 0x10C4, n++);
    switch (f.what) {
      case Lose:
      case Repeat: f.amount = 20 + i64(below(980)); break;
      case Delay: f.amount = kMs + i64(below(500)) * kMs; break;
      case Slow: f.amount = 100 * kUs + i64(below(20'000)) * kUs; break;
      case Drift: f.amount = i64(below(2 * u64(plan.max_drift) + 1)) - plan.max_drift; break;
      default: break;
    }
    if ((f.what == Kill || f.what == Power) && !lost_one && i64(below(1000)) < plan.stays_dead) f.until = kNever, lost_one = true;
    out.push_back(f);
  }
  std::sort(out.begin(), out.end(), [](auto& x, auto& y) { return x.at < y.at; });
  return out;
}

struct Counts {
  std::array<u64, kTroubles> faults{};  // Faults that really changed something.
  u64 messages = 0, lost = 0, repeated = 0, late = 0, events = 0;
  void operator+=(const Counts& o) {
    for (size_t i = 0; i < kTroubles; i++) faults[i] += o.faults[i];
    messages += o.messages, lost += o.lost, repeated += o.repeated, late += o.late, events += o.events;
  }
};

class Sim : World {
  struct Dead {};  // Thrown out of a World call to stop a program in the middle of its work.
  enum What : u8 { Arrive, Ready, Begin, End, Restart };
  struct Event {
    i64 at;
    u64 order;  // Ties go to whichever was planned first.
    What what;
    u32 who, index;  // Message or fault.
    u64 life;
  };
  struct Message {
    std::string text;
    NodeId from;
  };
  static constexpr u32 kWakeUp = ~0u, kNone = ~0u;
  struct Machine {
    std::function<std::unique_ptr<Node>()> make;
    std::function<size_t(std::string_view)> mend;
    std::string name;
    std::unique_ptr<Node> node;  // Empty while it is down.
    std::string disk;
    size_t flushed = 0;
    u64 life = 0, lives = 0;
    i64 up_at = 0;       // Not before this.
    i64 busy = 0;        // Working until this.
    bool ready = false;  // A Ready event is on its way.
    std::deque<u32> inbox;
    u32 armed = kNone;  // A fault waiting for its moment, `fuse` World calls from now.
    u64 fuse = 0;
    bool at_flush = false;  // Count only calls to flush(): the moment just before one is where most storage bugs hide.
    // Its alarm: in its own time, and when that really is. Kept out of the event
    // queue because it is set far more often than it rings.
    i64 wake = kNever, wake_true = kNever;
    i64 clock_true = 0, clock_local = 0, ppm = 0;
  };

 public:
  Sim(u64 seed, std::vector<Fault> faults, std::string* trace = nullptr) : seed_(seed), faults_(std::move(faults)), trace_(trace), hit_(faults_.size()) {}

  // A machine and how to start its program. Call before the first step(). If the
  // real program cuts a damaged end off its file before the Node sees it, `mend`
  // does that here: it is given the bytes and says how many to keep.
  NodeId add(std::string name, std::function<std::unique_ptr<Node>()> make, std::function<size_t(std::string_view)> mend = {}) {
    NodeId id = NodeId(m_.size());
    Machine& m = m_.emplace_back();
    m.make = std::move(make);
    m.mend = std::move(mend);
    m.name = std::move(name);
    new_clock(m, id, 0);
    push(i64(mix(seed_, id, 0x57A7) % u64(kMs)), Restart, id);
    return id;
  }
  // Does the next thing. False once the pretend time reaches `end` or a check failed.
  bool step(i64 end) {
    if (!begun_) begin();
    if (!failure_.empty()) return false;
    NodeId first = 0;
    for (NodeId i = 1; i < m_.size(); i++)
      if (m_[i].wake_true < m_[first].wake_true) first = i;
    i64 alarm = m_.empty() ? kNever : m_[first].wake_true, next = heap_.empty() ? kNever : heap_.front().at;
    if (std::min(alarm, next) > end) return t_ = std::max(t_, end), false;
    if (++counts_.events > most_events) return check(false, "it never settles: too many events"), false;
    if (alarm < next) {
      t_ = alarm;
      m_[first].wake = m_[first].wake_true = kNever;
      offer(first, kWakeUp);
    } else {
      std::pop_heap(heap_.begin(), heap_.end(), later);
      Event e = heap_.back();
      heap_.pop_back();
      t_ = e.at;
      handle(e);
    }
    return failure_.empty();
  }
  void check(bool ok, std::string_view what) {
    if (ok || !failure_.empty()) return;
    failure_ = what;
    note("FAILED", kNone, failure_);
  }

  i64 time() const { return t_; }  // The true time, which no node can see.
  template <class T = Node>
  T* node(NodeId id) const { return static_cast<T*>(m_[id].node.get()); }
  std::string_view disk(NodeId id) const { return m_[id].disk; }
  u64 lives(NodeId id) const { return m_[id].lives; }  // Goes up each time it starts.
  u64 deaths() const { return deaths_; }
  const std::string& failure() const { return failure_; }
  u64 digest() const { return digest_; }  // Two runs with one digest did the same things.
  u64 seed() const { return seed_; }
  Counts counts() const {
    Counts c = counts_;
    for (size_t i = 0; i < hit_.size(); i++) c.faults[faults_[i].what] += hit_[i];
    return c;
  }
  u64 most_events = 2'000'000;
  std::function<std::string(std::string_view)> describe;  // Turns a message into words for the trace.

 private:
  // --- What a node may do.
  i64 now() override { return local(m_[self_], cur_); }
  void send(NodeId to, std::string_view text) override {
    call();
    if (to >= m_.size()) return check(false, "sent to a node that does not exist");
    counts_.messages++;
    u64 nth = sent_[self_ * m_.size() + to]++;
    u64 luck = mix(seed_, u64(self_) << 32 | to, nth);
    bool lost = false, twice = false;
    i64 extra = 0;
    for (size_t i = 0; i < faults_.size(); i++) {
      const Fault& f = faults_[i];
      if (f.what > Split || !f.touches(self_, to, cur_)) continue;
      u64 mine = mix(luck, f.luck);
      bool hit = f.what >= Delay || i64(mine % 1000) < f.amount;
      if (!hit) continue;
      hit_[i] = true;
      if (f.what == Delay)
        extra += i64(mix(mine) % u64(f.amount));
      else if (f.what == Repeat)
        twice = true;
      else
        lost = true;
    }
    digest_ = mix(digest_ ^ crc32(text.data(), text.size()), u64(cur_), to);
    note(lost ? "sends, lost," : "sends", self_, text, to);
    if (lost) return void(counts_.lost++);
    // With no fault, a link keeps its order.
    i64 at = cur_ + 50 * kUs + i64(luck % u64(50 * kUs));
    if (extra)
      at += extra, counts_.late++;
    else
      at = std::max(at, last_[self_ * m_.size() + to] + 1), last_[self_ * m_.size() + to] = at;
    push(at, Arrive, to, put(text));
    if (twice) counts_.repeated++, push(at + i64(mix(luck) % u64(20 * kMs)), Arrive, to, put(text));
  }
  void wake_at(i64 time) override {
    m_[self_].wake = time;
    plan_wake(self_);
  }
  void append(std::string_view record) override {
    call();
    m_[self_].disk += record;
    digest_ = mix(digest_, crc32(record.data(), record.size()));
  }
  void flush() override {
    call(true);
    cur_ += 50 * kUs;
    m_[self_].flushed = m_[self_].disk.size();
  }
  // Every call to the World is a chance to die or freeze just before it.
  void call(bool flushing = false) {
    Machine& m = m_[self_];
    if (m.armed == kNone || (m.at_flush && !flushing) || m.fuse-- > 0) return;
    const Fault& f = faults_[m.armed];
    if (f.what != Freeze) throw Dead{};
    hit_[m.armed] = true;
    m.armed = kNone;
    cur_ = std::max(cur_, f.until);
    note("was frozen until now", self_);
  }

  // --- How the world moves.
  static bool later(const Event& x, const Event& y) { return x.at != y.at ? x.at > y.at : x.order > y.order; }
  void push(i64 at, What what, u32 who, u32 index = 0, u64 life = 0) {
    heap_.push_back({at, order_++, what, who, index, life});
    std::push_heap(heap_.begin(), heap_.end(), later);
  }
  u32 put(std::string_view text) {
    if (free_.empty()) free_.push_back(u32(pool_.size())), pool_.emplace_back();
    u32 i = free_.back();
    free_.pop_back();
    pool_[i].text = text;
    pool_[i].from = self_;
    return i;
  }
  void begin() {
    begun_ = true;
    for (auto& f : faults_)
      if (f.a >= m_.size() || (f.b >= m_.size() && f.b != kAnyone)) throw std::logic_error("a fault names a node that was never added");
    sent_.resize(m_.size() * m_.size());
    last_.resize(m_.size() * m_.size());
    for (u32 i = 0; i < faults_.size(); i++)
      if (faults_[i].what == Kill || faults_[i].what == Power || faults_[i].what == Freeze || faults_[i].what == Drift) push(faults_[i].at, Begin, faults_[i].a, i);
  }
  void handle(const Event& e) {
    Machine& m = m_[e.who];
    switch (e.what) {
      case Restart:
        if (m.node || m.up_at == kNever) return;
        if (t_ < m.up_at) return push(m.up_at, Restart, e.who);
        if (m.mend) m.disk.resize(m.mend(m.disk)), m.flushed = std::min(m.flushed, m.disk.size());
        m.node = m.make();
        m.life++, m.lives++;
        m.busy = t_;
        note("starts", e.who);
        return work(e.who, [&, image = m.disk](Node& n) { n.start(*this, image); });  // A copy: appending may move the original.
      case Arrive:
        if (!m.node || m.inbox.size() >= kInbox) return free_.push_back(e.index);
        return offer(e.who, e.index);
      case Ready: {
        if (!m.node || e.life != m.life) return;
        m.ready = false;
        if (m.busy > t_) return settle(e.who);
        u32 next = m.inbox.front();
        m.inbox.pop_front();
        take(e.who, next);
        return settle(e.who);
      }
      case Begin:
      case End: return trouble(e);
    }
  }
  void trouble(const Event& e) {
    Machine& m = m_[e.who];
    const Fault& f = faults_[e.index];
    // A machine in the middle of something finishes it first. What it does until
    // `busy` is already decided, so taking that back would be wrong.
    i64 from = std::max(t_, m.busy);
    if (f.what == Drift) {
      m.clock_local = local(m, from);
      m.clock_true = from;
      m.ppm = e.what == Begin ? f.amount : 0;
      hit_[e.index] = true;
      note(m.ppm ? "clock drifts" : "clock is right again", e.who);
      if (e.what == Begin) push(f.until, End, e.who, e.index);
      if (m.node && m.wake != kNever) plan_wake(e.who);
    } else if (e.what == Begin) {
      if (!m.node || m.armed != kNone) return;
      m.armed = e.index;
      m.at_flush = f.luck / 16 % 4 == 0;
      m.fuse = m.at_flush ? 0 : f.luck % 8;
      if (f.until != kNever) push(f.until, End, e.who, e.index);
      if (!m.fuse && !m.at_flush && from == t_) strike(e.who);
    } else if (m.armed == e.index) {
      if (from > t_) return push(from, End, e.who, e.index);
      if (f.what == Freeze) return void(m.armed = kNone);
      strike(e.who);  // It never did enough to reach the chosen moment.
    }
  }
  // The armed fault happens now, between two pieces of work.
  void strike(NodeId id) {
    Machine& m = m_[id];
    const Fault& f = faults_[m.armed];
    if (f.what != Freeze) return die(id, t_);
    hit_[m.armed] = true;
    m.armed = kNone;
    m.busy = f.until;
    note("freezes", id);
  }
  void die(NodeId id, i64 when) {
    Machine& m = m_[id];
    const Fault& f = faults_[m.armed];
    hit_[m.armed] = true;
    m.armed = kNone;
    m.node.reset();
    m.life++, deaths_++;
    m.ready = false;
    m.wake = m.wake_true = kNever;
    for (u32 i : m.inbox)
      if (i != kWakeUp) free_.push_back(i);
    m.inbox.clear();
    if (f.what == Power) lose_machine(m, id, f.luck, when);
    note(f.what == Power ? "loses its machine" : "is killed", id);
    m.up_at = f.until;
    if (f.until != kNever) push(std::max(when + 1, f.until), Restart, id);
  }
  // Flushed bytes stay. Each later 512-byte sector may or may not have made it.
  void lose_machine(Machine& m, NodeId id, u64 luck, i64 when) {
    size_t loose = m.disk.size() - m.flushed;
    if (loose) switch (mix(luck) % 4) {
        case 0: m.disk.resize(m.flushed); break;
        case 1: break;
        case 2: m.disk.resize(m.flushed + mix(luck, 2) % loose); break;
        case 3:
          for (size_t i = m.flushed; i < m.disk.size(); i++)
            if (mix(luck, 3, i / 512) & 1) m.disk[i] = 0;
      }
    m.flushed = m.disk.size();
    digest_ = mix(digest_, crc32(m.disk.data(), m.disk.size()));
    new_clock(m, id, when);
  }
  void offer(NodeId id, u32 thing) {
    Machine& m = m_[id];
    if (m.busy > t_ || !m.inbox.empty()) return m.inbox.push_back(thing), settle(id);
    take(id, thing);
  }
  void settle(NodeId id) {
    Machine& m = m_[id];
    if (!m.node || m.ready || m.inbox.empty()) return;
    m.ready = true;
    push(std::max(t_, m.busy), Ready, id, 0, m.life);
  }
  void take(NodeId id, u32 thing) {
    if (thing == kWakeUp) {
      note("wakes", id);
      return work(id, [&](Node& n) { n.wake(*this); });
    }
    Message msg = std::move(pool_[thing]);
    note("gets", id, msg.text, msg.from);
    work(id, [&](Node& n) { n.receive(*this, msg.from, msg.text); });
    pool_[thing].text.swap(msg.text);  // Give the memory back, so a run settles into no allocation.
    free_.push_back(thing);
  }
  template <class F>
  void work(NodeId id, F&& f) {
    Machine& m = m_[id];
    self_ = id;
    cur_ = t_;
    digest_ = mix(digest_, u64(t_), id);
    try {
      f(*m.node);
    } catch (const Dead&) {
      return die(id, cur_);
    } catch (const std::exception& e) {
      return check(false, "a node threw: " + std::string(e.what()));
    }
    i64 cost = kUs;
    for (size_t i = 0; i < faults_.size(); i++)
      if (faults_[i].what == Slow && faults_[i].touches(id, faults_[i].b, t_)) cost += faults_[i].amount, hit_[i] = true;
    m.busy = cur_ + cost;
  }

  // --- Clocks.
  static i64 local(const Machine& m, i64 t) { return m.clock_local + (t - m.clock_true) + (t - m.clock_true) * m.ppm / 1'000'000; }
  void new_clock(Machine& m, NodeId id, i64 when) {
    m.clock_true = when;
    m.clock_local = kSec + i64(mix(seed_, id, 0xC10C + m.life) % u64(1'000'000 * kSec));
    m.ppm = 0;
  }
  void plan_wake(NodeId id) {
    Machine& m = m_[id];
    m.wake_true = kNever;
    i64 from = self_ == id ? std::max(t_, cur_) : t_, wait = std::max<i64>(m.wake, 0) - local(m, from);
    if (wait > 3600 * kSec) return;  // An hour is for ever here.
    i64 at = from;
    if (wait > 0) {
      at += wait * 1'000'000 / (1'000'000 + m.ppm);
      while (local(m, at) < m.wake) at++;
    }
    m.wake_true = at + i64(mix(seed_ + id, u64(at)) % u64(100 * kUs));  // Timers are always a little late.
  }

  void note(const char* what, u32 who, std::string_view text = {}, u32 other = kNone) {
    if (!trace_) return;
    char b[160];
    bool live = who != kNone && who == self_ && cur_ > t_;
    snprintf(b, sizeof b, "%11.6f s  %-9s %s", double(live ? cur_ : t_) / 1e9, who == kNone ? "" : m_[who].name.c_str(), what);
    *trace_ += b;
    if (other != kNone) *trace_ += (*what == 'g' ? " from " : " to ") + m_[other].name + ": " + (describe ? describe(text) : std::to_string(text.size()) + " bytes");
    else if (!text.empty()) *trace_ += ": " + std::string(text);
    *trace_ += '\n';
  }

  static constexpr size_t kInbox = 4096;  // Like a socket buffer. After this, arrivals are dropped.
  u64 seed_;
  std::vector<Fault> faults_;
  std::string* trace_;
  std::vector<char> hit_;
  std::deque<Machine> m_;
  std::vector<Event> heap_;
  std::vector<Message> pool_;
  std::vector<u32> free_;
  std::vector<u64> sent_;
  std::vector<i64> last_;
  NodeId self_ = kNone;
  i64 t_ = 0, cur_ = 0;
  u64 order_ = 0, digest_ = 0, deaths_ = 0;
  bool begun_ = false;
  Counts counts_;
  std::string failure_;
};
}  // namespace flux::sim
