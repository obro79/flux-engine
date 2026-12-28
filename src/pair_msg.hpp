// What the pair says and what it stores: plain structs copied as bytes.
#pragma once
#include <string>
#include <vector>

#include "node.hpp"

namespace flux::pair {
inline constexpr NodeId kWitness = 2, kFirstClient = 3, kNobody = ~NodeId(0);
inline constexpr size_t kMaxRecord = (64u << 20) + 64;  // A log record of the largest size log.hpp allows, and its header.
inline constexpr size_t kBatch = 1 << 20;               // A message stops growing here. One big record may pass it.
inline constexpr size_t kMaxMessage = kBatch + kMaxRecord + 1024;

// Which copy may lead next: one of them, or kNobody for "either". Only a leader
// writes notes, in its own term, counting up. So of two notes one is newer.
struct Note {
  u64 term = 0, turn = 0;
  NodeId only = kNobody;
  u32 pad = 0;
  bool allows(NodeId who) const { return only == kNobody || only == who; }
  bool newer_than(const Note& o) const { return term != o.term ? term > o.term : turn > o.turn; }
  bool operator==(const Note&) const = default;
};

// ---- Messages
enum class Say : u8 {
  Poll = 1,  // "Would you vote for me in term `seq`?" Changes nothing.
  Would,     // The answer.
  Ask,       // "Vote for me in term `seq`."
  Vote,      // The answer.
  Append,    // Leader to the others: I am alive, the note, and some records.
  Confirm,   // The answer, after storing all of it.
  Submit,    // Client to both copies: records.
  Follow,    // Client to both copies: send me what is released after `seq`.
  Release,   // Copy to client: released records.
  Snapshot,  // Leader to a copy that lacks what the leader has forgotten: a piece of a snapshot.
  Got,       // The answer: how much of it is here.
};
struct Msg {
  Say kind;
  u8 yes;  // Would, Vote, Confirm: agreed. Follow: forget what you sent me, start again after `seq`.
  u8 pad[2];
  u32 sum;       // Append: the running checksum of the leader's log up to `seq`.
  u64 term;      // The sender's term.
  Note note;     // Poll, Ask: the asker's own. Append: the leader's. Confirm: the one now stored.
  u64 blank;     // Confirm: the sender's disk was replaced and is not refilled. Append: the blank disk this note lets back in.
  u64 seq;       // Poll to Vote: a term. Append: the record just before these. Confirm: the same as the leader up to here.
                 // Follow: the last record it has. Release: the first record here. Snapshot, Got: the last record in it.
  u64 seq_term;  // Append, Confirm, Snapshot: the term of record `seq`.
  u64 released;  // Append, Release: everything up to here is final. Got: this many bytes are here.
  u64 asked;     // Append, Snapshot: counts up. Confirm, Got: the number of the one it answers.
};
static_assert(sizeof(Msg) == 80);

// Append, Submit and Release end with records: a head and its bytes, repeated.
struct EntryHead {
  u64 term;  // The term of the leader that numbered it. Same number and term means same record.
  u64 n;     // The client's own number. Lets a client send again without making a second record.
  NodeId client;
  u32 len;
};
static_assert(sizeof(EntryHead) == 24);
template <class T>
std::string_view bytes_of(const T& t) {
  return {reinterpret_cast<const char*>(&t), sizeof t};
}
// Takes one T off the front, or throws: these bytes had a good checksum.
template <class T>
T take(std::string_view& from) {
  T t;
  if (from.size() < sizeof t) throw std::runtime_error("a piece is shorter than it says");
  memcpy(&t, from.data(), sizeof t);
  from.remove_prefix(sizeof t);
  return t;
}
template <class T>
std::vector<T> take_list(std::string_view& from, u32 n) {
  std::vector<T> all;
  while (n--) all.push_back(take<T>(from));
  return all;
}
inline void add_entry(std::string& out, const EntryHead& h, std::string_view data) { out.append(bytes_of(h)).append(data); }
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

// ---- Snapshots. What is in one is for the program around the pair. The pair knows where it
// ends, and what the start of the log said about each client.
struct Seal {      // Says which snapshot is meant. Any other one, or a damaged one, has another sum.
  u64 seq, term;   // The last record it includes. All up to there were released.
  u64 size;        // Bytes.
  u32 sum;         // CRC of them.
  u32 log;         // The running checksum of the log up to there.
  u32 clients, reigns;  // How many Newest and Reign follow, wherever that is so.
  bool operator==(const Seal&) const = default;
};
struct Newest {
  u64 n;  // The client's last record up to there.
  NodeId client;
  u32 pad;
};
// Who led while a record was numbered: from record `first` on, the leader of this term. Two logs
// that part do so where one of them has a new leader. If a disk has lied there can be two in one
// term, and then `sum`, the running checksum with `first` in it, differs. So the short list of these
// tells if two logs are the same up to some record, also when the records are forgotten. (Not if two
// leaders of one term begin with the same record. In the exchange that is a mark with the time.)
struct Reign {
  u64 term, first;
  u32 sum, pad;
  bool operator==(const Reign&) const = default;
};
// A Snapshot message ends with a Seal, the Newest of each client, the Reigns, and bytes from this place on.
struct Piece {
  Seal seal;
  u64 from;
};

// ---- On the line, each message has a head. TCP has a checksum of its own, but one of 16
// bits, and it does not cover what a machine on the way does to a message.
struct Frame32 {
  u32 len, crc;  // Of the message.
  u32 head;      // CRC of those two. A wrong length has to be caught before it is waited for: the
                 // other end would look alive for hours, and nothing it says would be heard.
};
inline void add_frame(std::string& out, std::string_view m) {
  Frame32 f{u32(m.size()), crc32(m.data(), m.size()), 0};
  f.head = crc32(&f, 8);
  out.append(bytes_of(f)).append(m);
}
// The message at the front of what has arrived. If there is none, wait for more of it, or
// say what is `wrong` and hang up: nobody can tell where the next one begins.
inline bool take_frame(std::string_view in, std::string_view& m, std::string& wrong) {
  Frame32 f;
  if (in.size() < sizeof f) return false;
  memcpy(&f, in.data(), sizeof f);
  if (crc32(&f, 8) != f.head) return wrong = "wrong checksum", false;
  if (f.len > kMaxMessage) return wrong = std::to_string(f.len) + " bytes is too big", false;
  if (in.size() - sizeof f < f.len) return false;
  m = in.substr(sizeof f, f.len);
  if (crc32(m.data(), m.size()) != f.crc) return wrong = "wrong checksum", false;
  return true;
}

// The first message on each connection. A machine that reads a message differently, or works out other
// results from the same records, must not be let in: the two copies would differ, and nobody would see
// it. So the version goes up with every change to what is in this file, to what a record means, to what
// is in a snapshot (one machine reads what the other has written), or to the rules of matching. Whoever
// says no version, or another one, is refused. Version 2 had no snapshots, and version 3 no `life`.
// Version 4 was two versions: with and without orders from outside (Wish in match.hpp), which are in the records, the
// snapshots and the rules. Two branches had each taken the next number. After a merge of such branches it goes up once more.
inline constexpr u32 kVersion = 5;
struct Hello {
  u32 version;
  NodeId id;
  u64 life = 0;  // Another one after each start of a machine. A connection to the one before leads nowhere.
};

// ---- Storage: only ever added to, except that old parts of it are dropped. Each piece has a head, and is one of these:
//   record N     An EntryHead and the bytes. Replaces an earlier record N and all after it.
//   State        Everything else a node must remember. The last one counts.
//   synced mark  Everything before it was on the disk when it was written.
//   seal         A Seal. That snapshot is on this disk too, and a start may begin with it.
//   part         The first piece of a new part. It says all that the parts before it say, but
//                for records up to number `seq`: a Part, a Newest for each client, the Reigns, the
//                Seals, and then all records after `seq`. In one piece, so that half of it never counts.
struct State {
  u64 term = 0;
  Note note;
  NodeId vote = kNobody;  // Who got this node's vote in `term`.
  NodeId whose = 0;       // The node that wrote this. In the folder of another one it would vote and lead by the wrong notes.
  u64 blank = 0;  // Not 0: this disk replaced a lost one and is not refilled yet. A name no disk had before.
};
struct StoredHead {
  u32 size, crc;  // Of everything after this head, and `what`.
  u64 what;       // A record's number, kState or kSynced.
};
inline constexpr u64 kState = 0, kSynced = ~u64(0), kPart = kSynced - 1, kSeal = kSynced - 2;
struct Part {
  State state;
  u64 seq, term;
  u32 log, clients, seals, reigns;
};

inline void stored_form(std::string& out, u64 what, std::string_view first, std::string_view rest) {  // The two are one body.
  const StoredHead h{u32(first.size() + rest.size()), crc32(rest.data(), rest.size(), crc32(first.data(), first.size(), crc32(&what, 8))), what};
  out.assign(bytes_of(h)).append(first).append(rest);
}
inline std::string stored_form(u64 what, std::string_view body) {
  std::string out;
  stored_form(out, what, body, {});
  return out;
}
// Calls f(what, body) for each whole piece, and says how many bytes those were.
// Pieces after the first bad place are not looked at.
template <class F>
size_t each_stored(std::string_view stored, F&& f) {
  size_t at = 0;
  while (stored.size() - at >= sizeof(StoredHead)) {
    StoredHead h;
    memcpy(&h, stored.data() + at, sizeof h);
    size_t least = h.what == kState ? sizeof(State) : h.what == kSynced ? 0 : h.what == kPart ? sizeof(Part) : h.what == kSeal ? sizeof(Seal) : sizeof(EntryHead);
    if (h.size < least || h.size > stored.size() - at - sizeof h) break;
    std::string_view body = stored.substr(at + sizeof h, h.size);
    if (crc32(body.data(), body.size(), crc32(&h.what, 8)) != h.crc) break;
    f(h.what, body);
    at += sizeof h + h.size;
  }
  return at;
}
// A crash can leave a bad place in what was not synced yet, and a power cut can
// even keep the bytes behind it. Nothing there was promised, so whoever owns the
// file cuts it at whole(). But if a synced mark comes after the bad place, bytes
// the disk had confirmed have changed. That is damage, and needs a person.
//
// One kind of damage cannot be told from a crash. A mark is written after a sync,
// so it is not synced itself. If the last synced bytes go bad together with the
// mark behind them, they look as if they had never been confirmed, and are cut. So
// the pair trusts a disk not to spoil what it stored last.
// (A client could send a record with a mark inside it. At worst that is a false alarm.)
inline size_t whole(std::string_view stored) {
  return each_stored(stored, [](u64, std::string_view) {});
}
inline bool damaged(std::string_view stored) { return stored.find(stored_form(kSynced, {}), whole(stored)) != std::string_view::npos; }
}  // namespace flux::pair
