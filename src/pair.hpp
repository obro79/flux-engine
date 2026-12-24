// Two copies of one numbered log, and a third voter that keeps no records.
//
// Copies are nodes 0 and 1. The witness is node 2. It exists because a copy
// that hears nothing cannot tell a dead partner from a cut cable. Whoever
// reaches the witness first may lead. The other may not.
//
// The rules (elections are Raft's, the note replaces Raft's log comparison):
//  1. A leader needs two of three votes in a term, and a node votes once per
//     term. So a term has at most one leader.
//  2. Every node stores a small note: which copy may lead, "either" or "only X".
//     No vote is ever given against the note.
//  3. While the note says "either", a record is released once both copies have
//     stored it.
//  4. A leader may release alone only after it and the witness have both stored
//     "only me". The other copy then cannot win: it needs one of those votes.
//  5. The note goes back to "either" only after the other copy has stored
//     everything that may have been released, and releasing alone has stopped.
//  6. A new leader starts at "only me", because it cannot know what the other has.
// So every leader holds every released record, and a record both hold is never
// replaced. No rule uses a clock. Timers only decide when to try something, so a
// slow clock or a frozen machine can cost time but never a record.
//
// If both copies are down, nothing released is lost, but the service stops until
// the witness and a copy the note allows are back. If the disks are gone too, what
// they alone held is gone: while the note said "only X", the newest records were
// on X's disk only. The other copy will refuse to lead rather than pretend.
//
// This file only decides. It has no sockets, files, threads or clocks.
#pragma once
#include <deque>
#include <map>
#include <string>

#include "node.hpp"

namespace flux::pair {
inline constexpr NodeId kWitness = 2, kFirstClient = 3, kNobody = ~NodeId(0);
inline constexpr size_t kBatch = 1 << 20;     // Bytes of records in one message.
inline constexpr size_t kMaxRecord = 1 << 20;  // One client record.
inline constexpr u64 kClose = 4096;            // This near the end, the leader waits for a returning partner.
inline constexpr u64 kReaderWindow = 8192;     // Records sent to a reader that it has not yet acknowledged.

struct Config {
  i64 beat = 20'000'000;    // How often a leader says it is alive.
  i64 quiet = 200'000'000;  // Silence after which someone is treated as gone.
  size_t max_bytes = size_t(4) << 30;  // The log is held in memory. Refuse new records past this.
  bool rejoin = false;      // Empty storage because the disk was replaced, not because the pair is new.
};

enum class Say : u8 { Ask = 1, Vote, Append, Confirm, Submit, Follow, Release };
struct Msg {
  Say kind;
  u8 yes;    // Vote, Confirm: agreed. Follow: start again from `seq`.
  u8 trial;  // Ask, Vote: "would you?" Changes nothing.
  u8 pad;
  NodeId only;   // Append: the note.
  u64 term;      // The sender's term.
  u64 turn;      // Append, Confirm: which version of the note.
  u64 seq;       // Ask, Vote: the term asked for. Append: the record just before these. Confirm: matching up to here.
                 // Follow: the last record it has. Release: the first record here.
  u64 seq_term;  // Append, Confirm: the term of record `seq`.
  u64 released;  // Append, Release: everything up to here is final.
};
static_assert(sizeof(Msg) == 48);
struct EntryHead {
  u64 term;  // The term of the leader that numbered it. Same number and term means same record.
  u64 n;     // The client's own number. Lets a client send again without making a second record.
  NodeId client;
  u32 len;
};
static_assert(sizeof(EntryHead) == 24);
// Append, Submit and Release end with records: a head and its bytes, repeated.
inline void add_entry(std::string& out, const EntryHead& h, std::string_view data) {
  out.append(reinterpret_cast<const char*>(&h), sizeof h).append(data);
}
template <class F>
void each_entry(std::string_view body, F&& f) {
  while (body.size() >= sizeof(EntryHead)) {
    EntryHead h;
    memcpy(&h, body.data(), sizeof h);
    if (body.size() - sizeof h < h.len) return;
    f(h, body.substr(sizeof h, h.len));
    body.remove_prefix(sizeof h + h.len);
  }
}
struct Entry {
  u64 term, n;
  NodeId client;
  std::string data;
};

class Pair : public Node {
 public:
  enum Role : u8 { Follower, Candidate, Leader };
  Pair(NodeId me, Config config) : me_(me), other_(me ^ 1), config_(config) {}

  // For the program around it and for tests. Records up to released() are final.
  Role role() const { return role_; }
  u64 term() const { return state_.term; }
  u64 last() const { return log_.size(); }
  u64 released() const { return released_; }
  const Entry& entry(u64 seq) const { return log_[seq - 1]; }
  bool alone() const { return role_ == Leader && state_.only == me_; }  // Only one machine surely has the newest records.

  // How much of the stored bytes is whole records. A program killed while
  // writing leaves a torn end. Whoever owns the file must cut it here first.
  static size_t whole(std::string_view stored) {
    return each(stored, [](u64, std::string_view) {});
  }

  void start(World& w, std::string_view stored) override {
    size_t good = each(stored, [&](u64 seq, std::string_view body) {
      if (seq) {
        EntryHead h;
        memcpy(&h, body.data(), sizeof h);
        cut(seq);  // A later copy of a number replaces the earlier one and all after it.
        if (seq != last() + 1) throw std::runtime_error("stored records are not continuous");
        keep(h, body.substr(sizeof h));
      } else {
        memcpy(&state_, body.data(), sizeof state_);
      }
    });
    if (good != stored.size()) throw std::runtime_error("storage has a torn end, cut it to whole() first");
    durable_ = last();
    if (stored.empty()) {
      state_.member = !config_.rejoin;
      save(w);
      flush(w);
    }
    heard_leader_ = w.now();
    be_patient(w);
    schedule(w);
  }

  void receive(World& w, NodeId from, std::string_view message) override {
    Msg m;
    if (message.size() < sizeof m || from == me_) return;
    memcpy(&m, message.data(), sizeof m);
    std::string_view body = message.substr(sizeof m);
    if (from >= kFirstClient) {
      from_client(w, from, m, body);
    } else {
      if (m.term > state_.term) follow(w, m.term);
      if (m.kind == Say::Ask) asked(w, from, m);
      if (m.kind == Say::Vote) voted(w, from, m);
      if (m.kind == Say::Append) told(w, from, m, body);
      if (m.kind == Say::Confirm && role_ == Leader && m.term == state_.term) confirmed(w, from, m);
    }
    if (role_ == Leader) lead(w);
    schedule(w);
  }

  void wake(World& w) override {
    if (role_ == Leader) {
      bool beat = w.now() >= next_beat_, round = !in_flight(w);
      if (beat) next_beat_ = w.now() + config_.beat, append_to(w, kWitness, false);
      // Send first, then store, so both disks work at the same time. Everything
      // that arrived since the last round goes in one message and one store.
      if (can_stream(w)) {
        append_to(w, other_, true);
      } else if (beat) {
        append_to(w, other_, false);
      }
      if (round && durable_ < last()) flush(w);
      lead(w);
    } else if (me_ != kWitness && w.now() >= patience_) {
      be_patient(w);
      role_ = Follower;
      // First ask without changing anything. Otherwise a copy that was cut off
      // would come back with a high term and throw out a healthy leader.
      if (state_.member) ask(w, true);
    }
    schedule(w);
  }

 private:
  // What must be remembered besides the records. All zero means nothing yet.
  struct State {
    u64 term = 0;
    u64 note_term = 0, turn = 0;  // The note's version. A higher pair wins.
    NodeId vote = kNobody;        // Who got this node's vote in `term`.
    NodeId only = kNobody;        // The note: the one copy that may lead, or nobody in particular.
    u64 member = 1;               // 0 on a replaced disk: no voting or leading until a leader has filled it.
  };
  struct StoredHead {
    u32 size, crc;  // Of everything after this head, and the number.
    u64 seq;        // 0 for a State.
  };
  struct Reader {
    u64 have = 0, sent = 0;
    bool greeted = false;  // Knows who leads. A new leader says so, even with nothing to release.
  };

  // ---- Votes
  bool may_lead(NodeId who) const { return state_.only == kNobody || state_.only == who; }

  void ask(World& w, bool trial) {
    trial_ = trial;
    Msg m{};
    m.kind = Say::Ask;
    m.trial = trial;
    m.seq = state_.term + trial;
    say(w, other_, m);
    say(w, kWitness, m);
  }
  void asked(World& w, NodeId from, const Msg& m) {
    Msg reply{};
    reply.kind = Say::Vote;
    reply.trial = m.trial;
    reply.seq = m.seq;
    bool able = state_.member && may_lead(from);
    if (m.trial) {
      // Not while a leader is alive and heard. This is manners, not safety.
      reply.yes = able && m.seq > state_.term && role_ != Leader && w.now() - heard_leader_ >= config_.quiet / 2;
    } else {
      reply.yes = able && m.seq == state_.term && (state_.vote == kNobody || state_.vote == from);
      if (reply.yes && state_.vote != from) state_.vote = from, save(w), be_patient(w);
    }
    say(w, from, reply);
  }
  void voted(World& w, NodeId from, const Msg& m) {
    if (role_ == Leader && m.term == state_.term) heard_[from] = w.now();
    if (!m.yes || m.trial != trial_ || m.seq != state_.term + trial_ || role_ != (trial_ ? Follower : Candidate)) return;
    if (trial_) {
      state_.term++;
      state_.vote = me_;
      save(w);
      role_ = Candidate;
      be_patient(w);
      return ask(w, false);
    }
    // Two of three: this vote and our own.
    role_ = Leader;
    for (auto& h : heard_) h = w.now() - config_.quiet;
    heard_[from] = w.now();
    floor_ = last();  // Any of these may already have been released.
    lose_place();
    for (auto& [id, r] : readers_) r = {r.have, r.have, false};
    set_note(w, me_);  // It cannot know what the other copy has.
  }
  void follow(World& w, u64 term) {
    if (term > state_.term) state_.term = term, state_.vote = kNobody, save(w);
    role_ = Follower;
    be_patient(w);
  }

  // ---- Leading
  void lose_place() { match_ = 0, next_ = last() + 1, sent_ = 0; }
  bool up(World& w, NodeId who) const { return w.now() - heard_[who] < config_.quiet; }
  void set_note(World& w, NodeId only) {
    state_.note_term = state_.term;
    state_.turn++;
    state_.only = only;
    save(w);
    agreed_ = false;
    next_beat_ = w.now();  // Tell both at once.
  }

  // Decides who may lead next, then what may be released.
  void lead(World& w) {
    bool here = up(w, other_), close = here && last() - match_ <= kClose;
    // Cut off from everyone and not allowed to act alone. Stop claiming to lead.
    if (!here && w.now() - heard_[kWitness] > 2 * config_.quiet && !(state_.only == me_ && agreed_)) return follow(w, state_.term);
    if (state_.only == me_) {
      if (here && match_ >= std::max(released_, floor_)) set_note(w, kNobody);
    } else if (!here) {
      set_note(w, me_);
      lose_place();
    }
    // Alone: our copy is enough, because the witness will let nobody else lead.
    // While a returning partner is close, wait for it instead, so it can catch up.
    bool free = state_.only == me_ && agreed_ && !close;
    released_ = std::max(released_, free ? durable_ : std::min(durable_, match_));
    for (auto& [id, r] : readers_) {
      while (!r.greeted || (r.sent < released_ && r.sent - r.have < kReaderWindow)) {
        r.greeted = true;
        Msg m{};
        m.kind = Say::Release;
        m.seq = r.sent + 1;
        m.released = released_;
        say(w, id, m, batch(r.sent, released_));
      }
    }
  }
  // One batch at a time. What arrives meanwhile makes the next batch bigger.
  bool in_flight(World& w) const { return up(w, other_) && sent_ >= next_ && w.now() - sent_at_ < config_.quiet / 2; }
  bool can_stream(World& w) const { return up(w, other_) && match_ + 1 == next_ && next_ <= last() && !in_flight(w); }
  void append_to(World& w, NodeId to, bool records) {
    Msg m{};
    m.kind = Say::Append;
    m.only = state_.only;
    m.turn = state_.turn;
    m.released = released_;
    m.seq = next_ - 1;
    m.seq_term = term_at(m.seq);
    std::string body;
    if (records) sent_ = m.seq, body = batch(sent_, last()), sent_at_ = w.now();
    say(w, to, m, body);
  }
  void confirmed(World& w, NodeId from, const Msg& m) {
    if (from == kWitness) {
      heard_[from] = w.now();
      agreed_ = m.turn == state_.turn;
    } else if (m.yes) {
      heard_[from] = w.now();
      match_ = std::max(match_, m.seq);
      next_ = match_ + 1;
    } else if (u64 seq = last_at_most(m.seq, m.seq_term); seq >= match_) {
      // The logs differ here. Step back to where they could agree.
      next_ = seq + 1;
      sent_ = 0;
      append_to(w, other_, false);
    }
    // Otherwise this is an old message, or a disk that lost what it confirmed.
    // In that case it falls silent for us, we go on alone, and then refill it.
  }

  // ---- Following
  void told(World& w, NodeId from, const Msg& m, std::string_view body) {
    Msg reply{};
    reply.kind = Say::Confirm;
    if (m.term < state_.term) return say(w, from, reply);  // A stale leader learns the new term from this.
    if (role_ == Leader) return;                           // Cannot happen: one leader per term.
    role_ = Follower;
    trial_ = false;
    heard_leader_ = w.now();
    be_patient(w);
    if (state_.note_term < m.term || state_.turn < m.turn) {
      state_.note_term = m.term;
      state_.turn = m.turn;
      state_.only = m.only;
      if (m.only == kNobody) state_.member = 1;
      save(w);
    }
    reply.turn = state_.turn;
    reply.yes = 1;
    if (me_ != kWitness) {
      reply.yes = m.seq <= last() && term_at(m.seq) == m.seq_term;
      if (reply.yes) {
        reply.seq = m.seq;
        each_entry(body, [&](const EntryHead& h, std::string_view data) {
          u64 seq = ++reply.seq;
          if (seq <= last() && term_at(seq) == h.term) return;  // Already have it.
          cut(seq);
          put(w, h, data);
          must_store_ = true;
        });
        released_ = std::max(released_, std::min(m.released, reply.seq));
      } else {
        reply.seq = last_at_most(std::min(m.seq, last()), m.seq_term);
        reply.seq_term = term_at(reply.seq);
      }
    }
    say(w, from, reply);
  }

  // ---- Clients
  void from_client(World& w, NodeId from, const Msg& m, std::string_view body) {
    if (m.kind == Say::Follow) {
      Reader& r = readers_[from];
      r.have = std::min(m.seq, last());
      r.sent = m.yes ? r.have : std::max(r.sent, r.have);
      r.greeted &= !m.yes;
    }
    if (m.kind != Say::Submit || role_ != Leader) return;
    // Take each client's records in its own order, once. It sends again whatever
    // it has not seen released, to whoever leads by then.
    each_entry(body, [&](const EntryHead& h, std::string_view data) {
      if (h.n != taken_[from] + 1 || data.size() > kMaxRecord || bytes_ + data.size() > config_.max_bytes) return;
      put(w, {state_.term, h.n, from, h.len}, data);
    });
  }

  // ---- The log and storage
  u64 term_at(u64 seq) const { return seq ? log_[seq - 1].term : 0; }
  // Terms never go down along a log, so the last record not newer than `term` can be searched for.
  u64 last_at_most(u64 seq, u64 term) const {
    auto end = log_.begin() + i64(std::min(seq, last()));
    return u64(std::partition_point(log_.begin(), end, [&](const Entry& e) { return e.term <= term; }) - log_.begin());
  }
  void keep(const EntryHead& h, std::string_view data) {
    log_.push_back({h.term, h.n, h.client, std::string(data)});
    bytes_ += sizeof(Entry) + data.size();
    taken_[h.client] = h.n;
  }
  void put(World& w, const EntryHead& h, std::string_view data) {
    keep(h, data);
    std::string body(reinterpret_cast<const char*>(&h), sizeof h);
    append(w, last(), body.append(data));
  }
  // Drops record `seq` and everything after it. Only ever unreleased records of a dead leader.
  void cut(u64 seq) {
    if (seq <= released_) throw std::logic_error("asked to replace a released record");
    for (; last() >= seq; log_.pop_back()) {
      taken_[log_.back().client] = log_.back().n - 1;
      bytes_ -= sizeof(Entry) + log_.back().data.size();
    }
    durable_ = std::min(durable_, last());
  }
  // Records after `at`, as many as fit in one message. Moves `at` past them.
  std::string batch(u64& at, u64 end) const {
    std::string out;
    while (at < end && out.size() < kBatch) {
      const Entry& e = log_[at++];
      add_entry(out, {e.term, e.n, e.client, u32(e.data.size())}, e.data);
    }
    return out;
  }
  void save(World& w) {
    append(w, 0, {reinterpret_cast<const char*>(&state_), sizeof state_});
    must_store_ = true;
  }
  static void append(World& w, u64 seq, std::string_view body) {
    StoredHead h{u32(body.size()), crc32(body.data(), body.size(), crc32(&seq, 8)), seq};
    std::string all(reinterpret_cast<const char*>(&h), sizeof h);
    w.append(all.append(body));
  }
  template <class F>
  static size_t each(std::string_view stored, F&& f) {
    size_t at = 0;
    while (stored.size() - at >= sizeof(StoredHead)) {
      StoredHead h;
      memcpy(&h, stored.data() + at, sizeof h);
      if (h.size > stored.size() - at - sizeof h || h.size < (h.seq ? sizeof(EntryHead) : sizeof(State))) break;
      std::string_view body = stored.substr(at + sizeof h, h.size);
      if (crc32(body.data(), body.size(), crc32(&h.seq, 8)) != h.crc) break;
      f(h.seq, body);
      at += sizeof h + h.size;
    }
    return at;
  }
  void flush(World& w) {
    w.flush();
    must_store_ = false;
    durable_ = last();
  }

  // The only way out. A promise is never sent before it is stored.
  void say(World& w, NodeId to, Msg m, std::string_view body = {}) {
    if (must_store_) flush(w);
    m.term = state_.term;
    std::string all(reinterpret_cast<const char*>(&m), sizeof m);
    w.send(to, all.append(body));
  }
  // Copy 0 loses patience first, so the two do not keep splitting the votes.
  void be_patient(World& w) { patience_ = w.now() + config_.quiet + (me_ ? config_.quiet / 4 : 0); }
  void schedule(World& w) {
    if (role_ == Leader) {
      bool work = !in_flight(w) && (durable_ < last() || can_stream(w));
      w.wake_at(work ? w.now() : next_beat_);
    } else if (me_ != kWitness) {
      w.wake_at(patience_);
    }
  }

  const NodeId me_, other_;
  const Config config_;
  State state_;
  std::deque<Entry> log_;
  std::map<NodeId, u64> taken_;  // The newest number in the log from each client.
  std::map<NodeId, Reader> readers_;
  size_t bytes_ = 0;
  Role role_ = Follower;
  bool must_store_ = false;    // Something was promised or copied that is not safely stored yet.
  bool trial_ = false;
  u64 durable_ = 0, released_ = 0;
  i64 patience_ = 0, heard_leader_ = 0;
  // Only while leading:
  bool agreed_ = false;        // The witness has stored the current note.
  u64 floor_ = 0;              // The end of the log when this node won.
  u64 match_ = 0;              // The other copy surely has everything up to here.
  u64 next_ = 1, sent_ = 0;    // First record it may lack, and the last one sent.
  i64 sent_at_ = 0, next_beat_ = 0;
  i64 heard_[3] = {};
};
}  // namespace flux::pair
