// Two copies of one numbered log, and a third voter that keeps no records.
//
// Copies are nodes 0 and 1. The witness is node 2. It exists because a copy
// that hears nothing cannot tell a dead partner from a cut cable.
//
// A record is "released" once clients may see it. From then on it is final.
// Every node stores a small note: which copy may lead next, "either" or "only X".
// Elections are Raft's. The note replaces Raft's log comparison, because the
// witness has no log to compare.
//
// The rules
//  1. Store first, then speak. A node says nothing that rests on bytes it has not
//     synced. After a restart it syncs what it found before it says anything.
//  2. A node votes once per term, and a leader needs two votes of three. So a
//     term has one leader.
//  3. A voter refuses a copy its note rules out, unless the copy shows a newer
//     note that allows it.
//  4. A leader releases a record once both copies have stored it.
//  5. Or alone, while its note says "only me" and the witness has stored that note.
//  6. A leader writes "only me" when it wins, because it cannot know what the
//     other copy has, and whenever the other falls silent while the witness does not.
//     It writes "either" only when the other copy has stored everything that may have
//     been released.
//  7. A blank replacement disk has forgotten its votes and its records, perhaps even
//     that it led after the leader it now hears. So until the witness has confirmed
//     that leader's note, written since the disk was replaced, what it stores does
//     not count for rule 4 or 6. Until rule 6 lets it back in, it may not vote or lead.
//
// Why a new leader has every released record. Say L released record r, and later
// the other copy, O, wins.
//   Released under rule 4: O stored r itself.
//   Released under rule 5: L and the witness had both stored "only L", and O needed
//   one of their votes. So by rule 3 there was a newer note that allows O. If it
//   says "either", its writer first checked that O had r. If it says "only O", then O
//   had won once before, so ask the same question about that win. The first time O
//   won there was no "only O" yet, so it had r.
//   If L itself wins again, it has r on its own disk.
//   Could O have stored r and cut it again before it won? A copy cuts a record only
//   when a leader shows it another one in that place, and it no longer listens to
//   leaders before L. So take the leaders after L in order. The first has r, as shown
//   here, and never asks for r to be cut. So the second has it too, and so on.
//   Could O's disk have been replaced in between? Then O is blank, and may not vote or
//   lead until a leader has given it everything released again (rules 6 and 7).
// A copy may ask for votes against its own note. That is safe, because the vote
// that decides is somebody else's.
//
// No rule uses a clock. Timers only decide when to try something, so a slow clock
// or a frozen machine can cost time but never a record.
//
// What it cannot do. It goes on when any one of the three is gone. With two gone
// it stops, unless the witness stored "only me" for the last one before it went. It
// also stops if the only copy the newest note allows is gone, even for a moment too
// short to have released anything: the other copy refuses to lead rather than
// pretend. The program prints which of these it is.
//
// What it takes on trust: a disk that says "stored" has stored. If one disk lied and its
// machine then lost power, nothing is lost as long as the other copy and the witness
// remember. But if the copy that forgot decides an election before it was filled up again,
// what was released may be gone, and there may even be two leaders in one term. Nobody can
// prevent that. So each message of a leader carries a running checksum of its log. A copy
// whose log differs under the same number and term stops and says so.
//
// This file only decides. It has no sockets, files, threads or clocks.
#pragma once
#include "pair_log.hpp"

namespace flux::pair {
inline constexpr u64 kReaderWindow = 8192;  // Records sent to a reader that it has not yet acknowledged.

inline constexpr const char* kForgot = "two leaders in one term. A disk has forgotten a vote that it had confirmed, and the two logs may differ";

struct Config {
  i64 beat = 20'000'000;    // How often a leader says it is alive.
  i64 quiet = 200'000'000;  // Silence after which someone is treated as gone.
  size_t max_bytes = size_t(4) << 30;  // The log is held in memory. Refuse new records past this.
  u64 blank = 0;  // Not 0: storage is empty because the disk was replaced, not because the pair is new. A random name for it.
};

class Pair : public Node {
 public:
  enum Role : u8 { Follower, Candidate, Leader };
  Pair(NodeId me, Config config) : me_(me), other_(me == kWitness ? kNobody : 1 - me), config_(config) {}

  // For the program around it and for tests. Records up to released() are final.
  NodeId id() const { return me_; }
  Role role() const { return role_; }
  u64 term() const { return state_.term; }
  u64 last() const { return log_.last(); }
  u64 released() const { return released_; }
  const Entry& entry(u64 seq) const { return log_.at(seq); }
  const Note& note() const { return state_.note; }
  bool blank() const { return state_.blank != 0; }
  bool alone() const { return role_ == Leader && state_.note.only == me_; }  // Only one machine surely has the newest records.
  bool agreed() const { return agreed_; }  // The witness has stored the leader's note.
  i64 heard_leader() const { return heard_leader_; }
  i64 heard_witness() const { return heard_[kWitness]; }  // Leader only.
  // The last moment at which this copy surely was the only leader. Since then another
  // may have won. Alone it is sure until now: the witness lets no other copy win.
  // This is a time on our own clock, so that has to go on while the machine sleeps.
  i64 sure_at(i64 now) const { return alone() && agreed_ ? now : asked_at_; }
  u64 newest_from(NodeId client) const { return log_.newest_from(client); }  // Its last record here, released or not.
  std::string take_refusal() { return std::exchange(refused_, {}); }  // A client record it would not take, and why.

  // For a program that stores the released records too, right after start(). So it may know that more
  // were released than anybody has told this node yet. Those may never be replaced.
  void known_released(u64 seq) { released_ = std::max(released_, std::min(seq, last())); }
  // Puts record `n` of a client into the log. Only a leader takes one, and each
  // client's records in order, once. False if it was not taken. Clients get here by
  // message. A program in the same Node may call it, and after each call to the pair
  // it looks at released(), at role() and term() in case the lead was lost, and at
  // newest_from(), which goes back by itself when a new leader drops a record. It can
  // have a record taken `even_if_full`, for the few without which nothing goes on.
  bool put_forward(World& w, NodeId client, u64 n, std::string_view data, bool even_if_full = false) {
    if (role_ != Leader || n != newest_from(client) + 1) return false;
    const char* why = data.size() > kMaxRecord ? "is too big" : !even_if_full && log_.bytes() + data.size() > config_.max_bytes ? "does not fit in memory" : nullptr;
    if (why) refused_ = "record " + std::to_string(n) + " of client " + std::to_string(client) + ", " + std::to_string(data.size()) + " bytes, " + why;
    if (why) return false;
    put(w, {state_.term, n, client, u32(data.size())}, data);
    schedule(w);
    return true;
  }

  void start(World& w, std::string_view stored) override {
    size_t good = each_stored(stored, [&](u64 what, std::string_view body) {
      if (what == kState) {
        memcpy(&state_, body.data(), sizeof state_);
      } else if (what != kSynced) {
        EntryHead h;
        memcpy(&h, body.data(), sizeof h);
        log_.cut(what);
        if (what != last() + 1) throw std::runtime_error("stored records are not continuous");
        log_.add(h, body.substr(sizeof h));
      }
    });
    if (good != stored.size()) throw std::runtime_error("storage has a torn end, cut it to whole() first");
    if (stored.empty()) state_.whose = me_, state_.blank = config_.blank, save(w);
    if (state_.whose != me_) throw std::runtime_error("this is the journal of node " + std::to_string(state_.whose) + ", and notes name nodes by number");
    flush(w);  // Rule 1. A killed program leaves bytes it wrote but never synced.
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
      if (m.kind == Say::Follow) follow_me(from, m);
      // A repeat is not taken, nor one whose predecessor was lost. The client sends
      // whatever it has not seen released again, to whoever leads by then.
      if (m.kind == Say::Submit) each_entry(body, [&](const EntryHead& h, std::string_view data) { put_forward(w, from, h.n, data); });
    } else {
      if (m.term > state_.term && m.term - state_.term > u64(1) << 32) return;  // Nobody holds so many elections. The next term could wrap to 0.
      if (m.term > state_.term) follow(w, m.term);
      if (m.kind == Say::Poll) polled(w, from, m);
      if (m.kind == Say::Would) would(w, m);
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
      bool beat = w.now() >= next_beat_, waiting = in_flight();
      if (beat) next_beat_ = w.now() + config_.beat, append_to(w, kWitness, false);
      // Send first, then store, so both disks work at the same time. Everything
      // that arrived since the last round goes in one message and one store.
      if (can_stream(w)) {
        append_to(w, other_, true);
      } else if (beat) {
        append_to(w, other_, false);
      }
      if (!waiting && durable_ < last()) flush(w);
      lead(w);
    } else if (me_ != kWitness && w.now() >= patience_) {
      be_patient(w);
      role_ = Follower;
      if (!state_.blank) poll(w);
    }
    schedule(w);
  }

 private:
  struct Reader {
    u64 have = 0, sent = 0;
    bool greeted = false;  // Knows who leads. A new leader says so, even with nothing to release.
  };

  // ---- Elections. First ask without changing anything. Otherwise a copy that was
  // cut off would come back with a high term and throw out a healthy leader.
  void poll(World& w) {
    polling_ = true;
    ask_both(w, Say::Poll, state_.term + 1);
  }
  void polled(World& w, NodeId from, const Msg& m) {
    // Not while a leader is alive and heard. That is manners, not safety.
    bool idle = role_ != Leader && w.now() - heard_leader_ >= config_.quiet / 2;
    answer(w, from, Say::Would, m.seq, m.seq > state_.term && idle && may_lead(from, m.note));
  }
  void would(World& w, const Msg& m) {
    if (!m.yes || !polling_ || m.seq != state_.term + 1) return;
    polling_ = false;
    role_ = Candidate;
    state_.term++;
    state_.vote = me_;
    save(w);
    be_patient(w);
    ask_both(w, Say::Ask, state_.term);
  }
  void asked(World& w, NodeId from, const Msg& m) {
    bool yes = m.seq == state_.term && (state_.vote == kNobody || state_.vote == from) && may_lead(from, m.note);
    if (yes && state_.vote != from) state_.vote = from, save(w), be_patient(w);
    answer(w, from, Say::Vote, m.seq, yes);
  }
  void voted(World& w, NodeId from, const Msg& m) {
    if (!m.yes || role_ != Candidate || m.seq != state_.term) return;
    role_ = Leader;  // Two of three: this vote and our own.
    for (auto& h : heard_) h = w.now() - config_.quiet;
    heard_[from] = w.now();
    floor_ = last();
    blank_ = sent_ = 0;
    for (auto& [id, r] : readers_) r = {r.have, r.have, false};
    lose_place();
    write_note(w, me_);
  }
  // Rule 3. And a blank disk has no vote.
  bool may_lead(NodeId who, const Note& shown) const {
    return !state_.blank && (state_.note.allows(who) || (shown.newer_than(state_.note) && shown.allows(who)));
  }
  void ask_both(World& w, Say kind, u64 term) {
    Msg m{};
    m.kind = kind;
    m.seq = term;
    m.note = state_.note;
    say(w, other_, m);
    say(w, kWitness, m);
  }
  void answer(World& w, NodeId to, Say kind, u64 term, bool yes) {
    Msg m{};
    m.kind = kind;
    m.seq = term;
    m.yes = yes;
    say(w, to, m);
  }
  void follow(World& w, u64 term) {
    if (term > state_.term) state_.term = term, state_.vote = kNobody, save(w);
    role_ = Follower;
    must_store_ |= durable_ < last();  // Never say yes to a leader for records that are not stored yet.
    be_patient(w);
  }

  // ---- Leading
  void lead(World& w) {
    // Cut off from everyone and not allowed to act alone. Stop claiming to lead.
    if (!here(w) && !(alone() && agreed_) && w.now() - heard_[kWitness] > 2 * config_.quiet) return follow(w, state_.term);
    choose_note(w);
    release(w);
    serve_readers(w);
  }
  // Rule 6. Whoever falls silent must show again what it has. It may come back
  // with less, if its disk lied.
  void choose_note(World& w) {
    const bool either = state_.note.only == kNobody;
    if (!here(w)) {
      // If the witness is silent too, then it may be us who slept or are cut off. The
      // note would allow us nothing without the witness, but if we die now it bars the
      // other copy, which lacks nothing. So wait until somebody is heard, or lead() gives up.
      if (either && w.now() - heard_[kWitness] >= config_.quiet / 2) return;
      lose_place();
      if (either) write_note(w, me_);
    } else if (!either && partner_counts() && match_ >= std::max(released_, floor_)) {
      write_note(w, kNobody);
    }
  }
  // Rule 4, then rule 5. A returning partner that lacks only one more message is
  // waited for. Rule 5 does not ask for that. Without it the partner might never
  // catch up under load. Counted in bytes, because records can be large.
  void release(World& w) {
    const bool nearly = here(w) && log_.bytes(match_, last()) <= kBatch;
    if (partner_counts()) released_ = std::max(released_, std::min(durable_, match_));
    if (alone() && agreed_ && !nearly) released_ = std::max(released_, durable_);
  }
  bool partner_counts() const { return !blank_ || agreed_; }  // Rule 7.
  void serve_readers(World& w) {
    for (auto& [id, r] : readers_) {
      // One message for each at a time. The leader has to say that it is alive as well.
      if (!r.greeted || (r.sent < released_ && r.sent - r.have < kReaderWindow)) {
        r.greeted = true;
        Msg m{};
        m.kind = Say::Release;
        m.seq = r.sent + 1;
        m.released = released_;
        say(w, id, m, log_.batch(r.sent, released_));
      }
    }
  }
  void write_note(World& w, NodeId only) {
    state_.note = {state_.term, state_.note.turn + 1, only};
    save(w);
    agreed_ = false;
    next_beat_ = w.now();  // Tell both at once.
  }
  void lose_place() { match_ = 0, probe_ = last(); }
  bool here(World& w) const { return w.now() - heard_[other_] < config_.quiet; }
  // One batch at a time. What arrives meanwhile makes the next batch bigger. A batch
  // was lost if the partner answers something that was asked after it. However long
  // that takes: with a timer, a slow line would carry the same batch again and again.
  bool in_flight() const { return sent_ > probe_ && answered_ < batch_; }
  bool can_stream(World& w) const { return here(w) && match_ == probe_ && probe_ < last() && !in_flight(); }
  void append_to(World& w, NodeId to, bool records) {
    Msg m{};
    m.kind = Say::Append;
    m.note = state_.note;
    m.blank = blank_;
    m.released = released_;
    m.seq = probe_;
    m.seq_term = log_.term_at(probe_);
    m.sum = log_.sum_at(probe_);
    std::string body;
    m.asked = asked_ = std::max(asked_ + 1, u64(w.now()));
    if (records) batch_ = asked_, sent_ = probe_, body = log_.batch(sent_, last());
    say(w, to, m, body);
  }
  void confirmed(World& w, NodeId from, const Msg& m) {
    if (m.yes && m.seq > last()) return;  // It can not have more of our records than we do.
    // It was still in our term when it got this, so nobody led in a later one. A blank
    // disk can not know that. It may have led itself, and forgotten (rule 7).
    if (!m.blank) asked_at_ = std::max(asked_at_, i64(m.asked));
    if (from == kWitness) {
      // Silence counts against the other copy only while the witness speaks. If it was
      // well when the witness last spoke, the time since then was perhaps our own sleep
      // or cable, and it gets half the quiet time more. Not twice: it is not well then.
      // One look at the clock. Two give two times, and then it is "not twice" no more.
      const i64 now = w.now(), half = config_.quiet / 2, before = std::exchange(heard_[from], now);
      if (heard_[other_] > before - half) heard_[other_] = std::max(heard_[other_], now - half);
      agreed_ = m.note == state_.note;
      return;
    }
    if (m.blank != blank_) {
      // What the old disk confirmed is gone. And only a confirmation that the
      // witness gives from now on counts, so write the note again.
      // This may also be a late word from before the disk was replaced. We cannot tell,
      // so start again with that too: what the blank one had confirmed is not its own.
      blank_ = m.blank;
      lose_place();
      if (blank_) write_note(w, me_);
    }
    answered_ = std::max(answered_, m.asked);
    if (m.yes) {
      heard_[from] = w.now();
      match_ = probe_ = std::max(match_, m.seq);
    } else if (u64 seq = log_.last_at_most(m.seq, m.seq_term); seq >= match_) {
      // The logs differ here. Step back to where they could agree.
      probe_ = seq;
      append_to(w, other_, false);
    }
    // Otherwise this is an old message, or a disk that lost what it confirmed.
    // That one falls silent for us, and then choose_note() starts over with it.
  }

  // ---- Following
  void told(World& w, NodeId from, const Msg& m, std::string_view body) {
    Msg reply{};
    reply.kind = Say::Confirm;
    reply.asked = m.asked;
    if (m.term < state_.term) return say(w, from, reply);  // A stale leader learns the new term from this.
    if (role_ == Leader) throw std::logic_error(kForgot);  // Cannot happen: one leader per term.
    role_ = Follower;
    polling_ = false;
    heard_leader_ = w.now();
    be_patient(w);
    if (m.note.newer_than(state_.note)) state_.note = m.note, save(w);
    if (state_.blank && m.blank == state_.blank && m.note.only == kNobody) state_.blank = 0, save(w);  // Refilled.
    reply.note = state_.note;
    reply.blank = state_.blank;
    reply.yes = me_ == kWitness || (m.seq <= last() && log_.term_at(m.seq) == m.seq_term);
    if (me_ != kWitness && reply.yes) {
      if (log_.sum_at(m.seq) != m.sum) throw std::logic_error(kForgot);
      reply.seq = m.seq;
      each_entry(body, [&](const EntryHead& h, std::string_view data) {
        u64 seq = ++reply.seq;
        if (seq <= last() && log_.term_at(seq) == h.term) {  // Already have it.
          if (log_.at(seq).data != data) throw std::logic_error(kForgot);
          return;
        }
        // Ours differs, so it came from a dead leader and was never released.
        if (seq <= released_) throw std::logic_error("asked to replace a released record");
        log_.cut(seq);
        durable_ = std::min(durable_, last());
        put(w, h, data);
        must_store_ = true;
      });
      released_ = std::max(released_, std::min(m.released, reply.seq));
    } else if (!reply.yes) {
      reply.seq = log_.last_at_most(m.seq, m.seq_term);
      reply.seq_term = log_.term_at(reply.seq);
    }
    say(w, from, reply);
  }

  // ---- Clients
  void follow_me(NodeId from, const Msg& m) {
    Reader& r = readers_[from];
    r.have = std::min(m.seq, last());
    r.sent = m.yes ? r.have : std::max(r.sent, r.have);
    r.greeted &= !m.yes;
  }
  // ---- Storage
  void put(World& w, const EntryHead& h, std::string_view data) {
    log_.add(h, data);
    w.append(stored_form(last(), std::string(bytes_of(h)).append(data)));
  }
  void save(World& w) {
    w.append(stored_form(kState, bytes_of(state_)));
    must_store_ = true;
  }
  void flush(World& w) {
    w.flush();
    w.append(stored_form(kSynced, {}));  // Not synced itself. It is only a hint for whole() and damaged().
    must_store_ = false;
    durable_ = last();
  }

  // Rule 1. The only way out: a promise is never sent before it is stored.
  void say(World& w, NodeId to, Msg m, std::string_view body = {}) {
    if (must_store_) flush(w);
    m.term = state_.term;
    w.send(to, std::string(bytes_of(m)).append(body));
  }
  // Copy 0 loses patience first, so the two do not keep splitting the votes.
  void be_patient(World& w) { patience_ = w.now() + config_.quiet + (me_ ? config_.quiet / 4 : 0); }
  void schedule(World& w) {
    if (role_ == Leader) {
      bool work = !in_flight() && (durable_ < last() || can_stream(w));
      w.wake_at(work ? w.now() : next_beat_);
    } else if (me_ != kWitness) {
      w.wake_at(patience_);
    }
  }

  const NodeId me_, other_;
  const Config config_;
  State state_;
  MemoryLog log_;
  std::map<NodeId, Reader> readers_;
  std::string refused_;
  Role role_ = Follower;
  bool polling_ = false;     // Waiting to hear whether anybody would vote for us.
  bool must_store_ = false;  // Something was promised or copied that is not safely stored yet.
  i64 patience_ = 0, heard_leader_ = 0;

  // Places in the log. For a leader with a healthy partner:
  //
  //   1 ........ released_ ........ match_ ........ sent_ ........ last()
  //     final              both have         on its way     only here
  //
  u64 released_ = 0;
  u64 durable_ = 0;  // Synced on this disk. Usually past match_.
  // Only while leading:
  u64 match_ = 0;    // The other copy has stored everything up to here.
  u64 probe_ = 0;    // Where it is asked to compare its log with ours. Equal to match_ once they agree.
  u64 sent_ = 0;     // The last record on its way to it, in the batch below.
  u64 asked_ = 0;    // Numbers the messages that need an answer, by when they were sent.
  i64 asked_at_ = 0;  // The newest one that anybody who remembers his votes has answered in this term.
  u64 batch_ = 0;    // Which of them carried the last batch.
  u64 answered_ = 0;  // The newest one that the other copy has answered.
  u64 floor_ = 0;    // The end of our log when we won. Any of it may have been released.
  u64 blank_ = 0;    // The other copy's blank disk, if it has one.
  bool agreed_ = false;  // The witness has stored the current note.
  i64 next_beat_ = 0;
  i64 heard_[3] = {};
};
}  // namespace flux::pair
