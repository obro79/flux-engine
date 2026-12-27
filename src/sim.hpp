// A pretend world for Nodes. One thread, one pretend clock, one seed.
//
// Every choice is a pure function of the seed, so a run can be repeated byte
// for byte. The things that go wrong are a list of Faults made from the seed
// before the run starts, so a failing run can be cut down by leaving faults out.
// Each message's luck depends only on the seed, the link and how many messages
// that link has carried. Removing one fault does not reroll the others. Neither
// does the answer to one question about a fault decide another: see Question.
//
// What is pretended:
//   program killed    Memory is gone, storage is kept. It can die between any
//                     two calls to the World, not only between messages, and
//                     also while it is starting.
//   machine lost      The same, but unflushed storage is gone, cut at any byte,
//                     or has holes, and the clock starts somewhere new. It can
//                     happen while the program is already down.
//   machine frozen    Time jumps between two calls to the World.
//   machine slow      Each message or wake takes longer. The rest queue up.
//   clock drift       A machine's clock runs fast or slow. No two agree on the
//                     time even without this. A drift that begins or ends while
//                     the machine is busy or frozen does so right after.
//   clock jumps       Forwards or back, with no time gone by. Also in the middle
//                     of its work.
//   message altered   Bits flipped, or cut short. The scenario says what the real
//                     connection makes of it: pack() and unpack().
//   disk lies         It says that a flush is done, and has kept nothing. The next
//                     honest flush keeps it all. A loss of the machine before that
//                     shows the lie. told() is what the program was promised.
//   disk goes bad     A piece of what was safely stored changes. A running program
//                     does not notice. The next start finds it.
//   disk is full      A write throws, perhaps after a part of it. A program that lets
//                     that through ends, and is started again every tenth of a second.
//   program runs wild What that means the node has to say. It asks wild().
// Not pretended: storage that keeps the end of a flush that was cut short, threads
// inside a node, and two nodes sharing one machine. An altered message is lost alone,
// and does not take the rest of its connection along. In one very long piece of work
// a fault never lands later than just before the 128th call to the World.
#pragma once
#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "sim_faults.hpp"

namespace flux::sim {
class Sim : World {
  struct Dead {};  // Thrown out of a World call to stop a program in the middle of its work.
  // Strike: a fault picks its moment. Overdue: it has waited for that long enough.
  enum What : u8 { Arrive, Ready, Restart, NewSpeed, Strike, Overdue, Spoil };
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
    std::deque<size_t> parts{0};       // Where each part of it begins.
    std::map<u64, std::string> apart;  // Snapshots. They are safe at once, and no fault spoils one.
    size_t flushed = 0, told = 0;  // Bytes that are safe, and that the program was told are safe.
    u32 liar = kNone;              // The fault that makes those two differ.
    u64 life = 0, lives = 0;
    i64 up_at = 0;       // Not before this.
    i64 busy = 0;        // Working until this.
    bool ready = false;  // A Ready event is on its way.
    std::deque<u32> inbox;
    u32 armed = kNone;   // A fault waiting for its moment.
    u32 calls_left = 0;  // How many World calls away that is.
    // Its alarm: in its own time, and when that really is. Kept out of the event
    // queue because it is set far more often than it rings.
    i64 wake = kNever, wake_true = kNever;
    i64 clock_true = 0, clock_local = 0, ppm = 0;
  };

 public:
  struct NoRoom : std::runtime_error {
    NoRoom() : std::runtime_error("no room on the disk") {}
  };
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
      m_[first].wake_true = kNever;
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
    note("FAILED", kNone, what);
    failure_ = what;
  }

  // The true time, which no node can see. A node at work can be ahead of the others.
  i64 time() const { return self_ == kNone ? t_ : cur_; }
  template <class T = Node>
  T* node(NodeId id) const { return static_cast<T*>(m_[id].node.get()); }
  std::string_view disk(NodeId id) const { return m_[id].disk; }
  std::map<u64, std::string>& snapshots(NodeId id) { return m_[id].apart; }  // A scenario may spoil one.
  u64 lives(NodeId id) const { return m_[id].lives; }  // Goes up each time it starts.
  // How many bytes the program was told are safe. At a start, `mend` can compare this with
  // what is there: if those are not all whole, the disk broke its word.
  size_t told(NodeId id) const { return m_[id].told; }
  // How many messages this node should send at a time, if its program runs wild now. Or 0.
  u32 wild(NodeId id) {
    const u32 i = suffers(Wild, id, time());
    if (i == kNone) return 0;
    hit_[i] = true;
    return u32(faults_[i].amount);
  }
  u64 deaths() const { return deaths_; }  // Programs killed and machines lost, so far.
  const std::string& failure() const { return failure_; }
  u64 digest() const { return digest_; }  // Two runs with one digest did the same things.
  u64 seed() const { return seed_; }
  Counts counts() const {
    Counts c = counts_;
    for (size_t i = 0; i < hit_.size(); i++) c.faults[faults_[i].what] += hit_[i];
    return c;
  }
  // How far clocks were set back so far, all together. An alarm can wait for that much longer.
  i64 set_back() const {
    i64 sum = 0;
    for (size_t i = 0; i < hit_.size(); i++) sum += hit_[i] && faults_[i].what == Jump ? std::max<i64>(0, -faults_[i].amount) : 0;
    return sum;
  }
  u64 most_events = 2'000'000;
  std::function<void(NodeId)> before_loss;  // A last look at the storage of a machine about to lose some.
  std::function<std::string(std::string_view)> describe;  // Turns a message into words for the trace.
  // What goes over the line for a message, and what the other end makes of it: false if
  // it notices and drops it. Without these an altered message arrives as it is.
  std::function<std::string(NodeId from, NodeId to, std::string_view)> pack;
  std::function<bool(NodeId from, NodeId to, std::string& bytes)> unpack;

 private:
  // --- What a node may do.
  i64 now() override { return local(m_[self_], cur_); }
  void send(NodeId to, std::string_view text) override {
    call();
    if (to >= m_.size()) return check(false, "sent to a node that does not exist");
    counts_.messages++;
    u64 nth = sent_[self_ * m_.size() + to]++;
    u64 luck = mix(seed_, u64(self_) << 32 | to, nth);
    bool lost = false, twice = false, odd = false;
    i64 extra = 0;
    std::string other;  // What arrives, if it was altered.
    for (size_t i = 0; i < faults_.size(); i++) {
      const Fault& f = faults_[i];
      if (f.what >= Kill || !f.touches(self_, to, cur_)) continue;
      u64 mine = mix(luck, f.luck);
      bool hit = f.what >= Delay || i64(mine % 1000) < f.amount;
      if (!hit) continue;
      hit_[i] = true;
      if (f.what == Delay)
        extra += i64(mix(mine) % u64(f.amount));
      else if (f.what == Repeat)
        twice = true;
      else if (f.what == Garble)
        odd = true, other = alter(other.empty() ? pack ? pack(self_, to, text) : std::string(text) : other, mine);
      else
        lost = true;
    }
    if (odd) counts_.altered++, digest_ = mix(digest_, crc32(other.data(), other.size()));
    const bool noticed = odd && unpack && !unpack(self_, to, other);
    digest_ = mix(digest_ ^ crc32(text.data(), text.size()), u64(cur_), to);
    note(lost ? "sends, lost," : noticed ? "sends, altered, so it is dropped," : odd ? "sends, altered," : "sends", self_, text, to);
    if (lost || (noticed && !twice)) return void(counts_.lost++);
    // With no fault, a link keeps its order.
    i64 at = cur_ + 50 * kUs + i64(luck % u64(50 * kUs));
    if (extra)
      at += extra, counts_.late++;
    else
      at = std::max(at, last_[self_ * m_.size() + to] + 1), last_[self_ * m_.size() + to] = at;
    if (!noticed) push(at, Arrive, to, put(odd ? other : text));
    if (twice) counts_.repeated++, push(at + i64(mix(luck) % u64(20 * kMs)), Arrive, to, put(text));
  }
  void wake_at(i64 time) override {
    m_[self_].wake = time;
    plan_wake(self_);
  }
  void append(std::string_view record) override {
    call();
    if (u32 i = suffers(Full, self_, cur_); i != kNone) {
      if (!record.empty()) m_[self_].disk += record.substr(0, mix(faults_[i].luck, WhereFull, m_[self_].disk.size()) % record.size());
      full(i);
    }
    m_[self_].disk += record;
    digest_ = mix(digest_, crc32(record.data(), record.size()));
  }
  void flush() override {
    call(true);
    cur_ += 50 * kUs;
    Machine& m = m_[self_];
    if (u32 i = suffers(Full, self_, cur_); i != kNone && m.flushed < m.disk.size()) full(i);
    m.told = m.disk.size();
    if (u32 i = suffers(Lie, self_, cur_); i != kNone) return void(m.liar = i);
    m.flushed = m.told;
  }
  void append_part(std::string_view first) override {
    m_[self_].parts.push_back(m_[self_].disk.size());
    append(first);
  }
  void keep_parts(size_t n) override {
    Machine& m = m_[self_];
    if (m.parts.size() <= n) return;
    call();
    const size_t gone = m.parts[m.parts.size() - n];
    if (gone > m.told) return check(false, "dropped storage before what takes its place was safe");
    m.disk.erase(0, gone), m.told -= gone, m.flushed -= std::min(gone, m.flushed);
    m.parts.erase(m.parts.begin(), m.parts.end() - i64(n));
    for (size_t& p : m.parts) p -= gone;
    digest_ = mix(digest_, gone);
  }
  void keep(u64 number, std::string_view whole) override {
    call(true);
    if (u32 i = suffers(Full, self_, cur_); i != kNone) full(i);
    cur_ += 100 * kUs;
    m_[self_].apart[number] = whole;
    digest_ = mix(digest_, number, crc32(whole.data(), whole.size()));
  }
  std::string kept(u64 number, size_t from, size_t most) override {
    auto& all = m_[self_].apart;
    const auto one = all.find(number);
    return one == all.end() || from >= one->second.size() ? "" : one->second.substr(from, most);
  }
  void keep_only(const std::vector<u64>& numbers) override {
    call();
    std::erase_if(m_[self_].apart, [&](auto& x) { return std::find(numbers.begin(), numbers.end(), x.first) == numbers.end(); });
  }
  [[noreturn]] void full(u32 fault) {
    hit_[fault] = true;
    note("finds the disk full", self_);
    throw NoRoom();
  }
  // The fault of this kind that this machine has at that moment.
  u32 suffers(Trouble what, NodeId id, i64 t) const {
    for (u32 i = 0; i < faults_.size(); i++)
      if (faults_[i].what == what && faults_[i].a == id && t >= faults_[i].at && t < faults_[i].until) return i;
    return kNone;
  }
  // Every call to the World is a chance to die, or for time to go wrong, just before it.
  void call(bool flushing = false) {
    Machine& m = m_[self_];
    if (++calls_ > most_events) check(false, "it never settles: too many calls in one piece of work"), throw Dead{};
    if (m.armed == kNone) return;
    const Fault& f = faults_[m.armed];
    if ((f.at_flush && !flushing) || m.calls_left-- > 0) return;
    if (f.what == Jump) return jump(self_, cur_);
    if (f.what != Freeze) throw Dead{};
    freeze(self_, cur_);
  }

  // --- How the world moves.
  static bool later(const Event& x, const Event& y) { return x.at != y.at ? x.at > y.at : x.order > y.order; }
  void push(i64 at, What what, u32 who, u32 index = 0, u64 life = 0) { plan({at, order_++, what, who, index, life}); }
  void plan(Event e) {
    heap_.push_back(e);
    std::push_heap(heap_.begin(), heap_.end(), later);
  }
  // Keeps its place in the line, so a machine that is always busy cannot dodge it for ever.
  void put_off(Event e, i64 until) { e.at = until, plan(e); }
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
    for (u32 i = 0; i < faults_.size(); i++) {
      const Fault& f = faults_[i];
      if (f.what >= Kill && f.what <= Jump) push(f.at, Strike, f.a, i);
      if (f.what == Rot) push(f.at, Spoil, f.a, i);
      if (f.what == Drift) push(f.at, NewSpeed, f.a), push(f.until, NewSpeed, f.a);
    }
  }
  void handle(const Event& e) {
    Machine& m = m_[e.who];
    switch (e.what) {
      case Restart:
        if (m.node || m.up_at == kNever) return;
        if (t_ < m.up_at) return push(m.up_at, Restart, e.who);
        if (m.mend) m.disk.resize(m.mend(m.disk)), m.flushed = std::min(m.flushed, m.disk.size());
        while (m.parts.size() > 1 && m.parts.back() >= m.disk.size()) m.parts.pop_back();
        if (m.disk.empty()) m.apart.clear();  // It is another disk.
        m.told = m.flushed;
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
      case NewSpeed: {  // A drift begins or ends. Another one may still be going on.
        i64 from = std::max(t_, m.busy);  // What it has read until then stays true.
        m.clock_local = local(m, from);
        m.clock_true = from;
        m.ppm = 0;
        for (size_t i = 0; i < faults_.size(); i++)
          if (faults_[i].what == Drift && faults_[i].touches(e.who, faults_[i].b, t_)) m.ppm = faults_[i].amount, hit_[i] = true;
        note(m.ppm ? "clock drifts" : "clock is right again", e.who);
        return plan_wake(e.who);
      }
      case Spoil: {  // What it does until `busy` is already decided, so not before that.
        if (m.busy > t_) return put_off(e, m.busy);
        if (!spoil(m.disk, m.flushed, faults_[e.index])) return;
        hit_[e.index] = true;
        digest_ = mix(digest_, crc32(m.disk.data(), m.disk.size()));
        return note("has a bad place on its disk now", e.who);
      }
      case Strike:
      case Overdue: return trouble(e);
    }
  }
  // A kill, a lost machine, a freeze or a jump. It is armed, and then strikes at its moment.
  void trouble(const Event& e) {
    Machine& m = m_[e.who];
    const Fault& f = faults_[e.index];
    if (e.what == Overdue && m.armed != e.index) return;  // It has struck.
    // A machine in the middle of something finishes it first. What it does until
    // `busy` is already decided, so taking that back would be wrong.
    if (m.busy > t_) return put_off(e, m.busy);
    if (e.what == Strike) {
      if (m.armed != kNone) strike(e.who);  // One at a time: the earlier one waits for its moment no longer.
      if (m.busy > t_) return put_off(e, m.busy);  // That was a freeze. It lasts until its end.
      m.armed = e.index;
      m.calls_left = f.calls_later;
      push(f.until == kNever ? t_ + 100 * kMs : std::max(t_, f.until), Overdue, e.who, e.index);
      if (f.at_flush || f.calls_later) return;
    }
    strike(e.who);
  }
  // The armed fault happens now, between two pieces of work.
  void strike(NodeId id) {
    Machine& m = m_[id];
    if (faults_[m.armed].what == Jump) return jump(id, t_);
    if (faults_[m.armed].what != Freeze) return die(id);
    freeze(id, m.node ? m.busy = t_ : m.up_at);  // If it is down, it starts when the freeze is over.
  }
  // Moves a machine's time to the end of the freeze, or not at all if that is past.
  void freeze(NodeId id, i64& clock) {
    Machine& m = m_[id];
    const Fault& f = faults_[m.armed];
    if (f.until > clock) note("freezes", id), clock = f.until, hit_[m.armed] = true;
    m.armed = kNone;
  }
  void jump(NodeId id, i64 from) {
    Machine& m = m_[id];
    m.clock_local = local(m, from) + faults_[m.armed].amount;
    m.clock_true = from;
    hit_[m.armed] = true;
    m.armed = kNone;
    note("clock jumps", id);
    plan_wake(id);
  }
  // Also for a program that is already down: its machine may be lost now, or stay down longer.
  void die(NodeId id) {
    Machine& m = m_[id];
    const Fault& f = faults_[m.armed];
    bool lost = f.what == Power, was_up = m.node != nullptr;
    hit_[m.armed] = was_up || lost || f.until > m.up_at;
    deaths_ += was_up || lost;
    m.armed = kNone;
    end(id);
    if (lost) {
      if (before_loss) before_loss(id);
      const std::string promised = m.told > m.flushed ? m.disk.substr(0, m.told) : "";
      lose_unflushed(m.disk, m.flushed, f);
      m.flushed = m.disk.size();
      if (!m.disk.starts_with(promised)) hit_[m.liar] = true, note("was lied to by its disk", id);
      digest_ = mix(digest_, crc32(m.disk.data(), m.disk.size()));
      new_clock(m, id, time());
    }
    note(lost ? "loses its machine" : was_up ? "is killed" : "stays down", id);
    start_again(id, f.until);
  }
  // The program is gone, and what it had in memory.
  void end(NodeId id) {
    Machine& m = m_[id];
    m.node.reset();
    m.life++;
    m.busy = time();
    m.ready = false;
    m.wake = m.wake_true = kNever;
    for (u32 i : m.inbox)
      if (i != kWakeUp) free_.push_back(i);
    m.inbox.clear();
  }
  void start_again(NodeId id, i64 when) {
    Machine& m = m_[id];
    m.up_at = std::max(m.up_at, when);
    if (m.up_at != kNever) push(std::max(time() + 1, m.up_at), Restart, id);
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
      Machine& m = m_[id];
      if (local(m, t_) < m.wake) return;  // It rang while the node was busy, and the node has since asked for a later time.
      m.wake = m.wake_true = kNever;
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
    self_ = id;
    cur_ = t_;
    calls_ = 0;
    digest_ = mix(digest_, u64(t_), id);
    try {
      f(*m_[id].node);
      i64 cost = kUs;
      for (size_t i = 0; i < faults_.size(); i++)
        if (faults_[i].what == Slow && faults_[i].touches(id, faults_[i].b, t_)) cost += faults_[i].amount, hit_[i] = true;
      m_[id].busy = cur_ + cost;
    } catch (const Dead&) {
      if (failure_.empty()) die(id);
    } catch (const NoRoom&) {
      deaths_++;
      end(id), note("ends, for want of room", id);
      start_again(id, time() + 100 * kMs);
    } catch (const StartAgain&) {
      end(id), note("starts again by itself", id);
      start_again(id, time() + kMs);
    } catch (const std::exception& e) {
      check(false, "a node threw: " + std::string(e.what()));
    }
    self_ = kNone;
  }

  // --- Clocks.
  static i64 local(const Machine& m, i64 t) { return m.clock_local + (t - m.clock_true) + (t - m.clock_true) * m.ppm / 1'000'000; }
  void new_clock(Machine& m, NodeId id, i64 when) {
    m.clock_true = when;
    m.clock_local = kSec + i64(mix(seed_, id, 0xC10C + m.life) % u64(1'000'000 * kSec));
  }
  void plan_wake(NodeId id) {
    Machine& m = m_[id];
    m.wake_true = kNever;
    i64 from = time(), wait = std::max<i64>(m.wake, 0) - local(m, from);
    if (wait > 3600 * kSec) return;  // An hour is for ever here.
    i64 at = from;
    if (wait > 0) {
      at += wait * 1'000'000 / (1'000'000 + m.ppm);
      while (local(m, at) < m.wake) at++;
    }
    m.wake_true = at + i64(mix(seed_ + id, u64(at)) % u64(100 * kUs));  // Timers are always a little late.
  }

  void note(const char* what, u32 who, std::string_view text = {}, u32 other = kNone) {
    if (!trace_ || !failure_.empty()) return;  // The story ends where it failed.
    char b[160];
    snprintf(b, sizeof b, "%11.6f s  %-9s %s", double(time()) / 1e9, who == kNone ? "" : m_[who].name.c_str(), what);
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
  u64 order_ = 0, digest_ = 0, deaths_ = 0, calls_ = 0;
  bool begun_ = false;
  Counts counts_;
  std::string failure_;
};
}  // namespace flux::sim
