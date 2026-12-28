// The judge. After a run it says one word about it:
//
//   KEPT       every promise below was checked and held
//   STOPPED    all that was said is true, but not everything was answered, or it took longer than allowed
//   BROKEN     one of them did not hold. Which one, and where
//   NOT KNOWN  something is missing, so nobody can say. Never KEPT by default
//
// It includes nothing from src/ but the tape, and writes the formats of the log and of
// the messages down for itself. So a mistake in the exchange is not repeated here.
// From the log it takes only which commands came, and in which order. All else it
// works out again with its own books (plain_book.hpp), and compares with what was heard.
//
// The promises:
//   1  The orders in the log are the tape, each line once, in order. The player has to use one
//      connection for that. With many (--connections many), 2 is checked in its place.
//   2  Each trader's orders are there once, as sent, in their order. And if one was answered
//      before another was sent, it is before it in the log.
//   3  What a trader was told is what the log gives: every field, no number left out.
//   4  The trades are the ones the tape expects, and with --same-as the fingerprint is that of another run.
//      It follows from 1, because matching looks at no clock. So it is printed one line below it.
//      For a recorded day, and with many connections, trades that differ from the tape are only counted.
//   5  Prices that a follower got are the book's, and none was called good for over 110 ms after
//      somebody had heard of a newer one.
//   6  Both copies hold the same log.
//   7  Bought = sold, for the same money, and for each order: ordered = traded + canceled + waiting. Added up
//      from what the traders heard, without any matching rule. So this also checks the judge's own books.
//   8  Everything sent is answered. What was sent before the last fault was over, at most 10 s after that.
//      And trading never stopped for longer than --allow-ms. That is from one answer to the next, if an order
//      was due for over 50 ms meanwhile. When it was due follows from --speed, so both have to be given.
//
// The notes, all little-endian, times in nanoseconds of the player's monotonic clock:
//   --sent   for each line of the tape an i64: when it was first sent, noted before sending. 0 is never.
//   --ready  the same for when the player came to it. May be left out. From when a line was due until then,
//            the player itself was late. From then on it waited for the exchange, also if it could not send yet.
//   --heard  rows of 96 bytes: an i64, when it was heard, and the 88 bytes of the report. Repeats too.
//   --seen   one file for each price follower, rows as in `Seen` below. Or the word none.
//   --faults one line for each fault that was PLANNED, or the word none:
//              BEGIN END kill|freeze|cut|lose WHOM PROOF
//            The proof comes from outside the program that was hit: signal=9 for a kill, state=T for a
//            freeze, and for a cut or a loss how much was held back: bytes=N or packets=N.
//            A fault only counts if an order was due or on its way while it lasted. Each counts once.
// A notes file may end in rows of zeros, because it can be a mapped file that was made too large.
//
// If the player itself stood still, that looks like a stop of the exchange. With --ready a stop that is too
// long only because of that is NOT KNOWN. Without it, it is STOPPED.
//
// It needs the log from the first record on. A machine that deletes old files (--keep-mb) or began with
// the other one's snapshot does not have that, and then the word is NOT KNOWN.
//
// It does not know: whether a rule is wrong in both programs (only the tape's own trades can tell),
// and whether a follower was given a wrong time. In the head of a log record it looks at the length, the
// number and the checksums, and not at the rest, because the exchange does not use that either.
//
// What it needs. It reads each file once from front to back, and the system can drop what was
// read. For itself it keeps 4 bytes for each line of the tape (8 with many connections), some 400
// for each order that waits, and the last 4096 reports of each trader. Measured on a made-up day
// of 10 million lines with 600,000 orders waiting at the end: 295 MB, and 335 with many connections.
// For 300 million lines that makes 1.2 GB (2.4), and the orders that wait. The time grows with
// the lines. On the disk a line takes about 96 bytes of log in each copy, 107 of --heard and 48 of tape,
// --sent and --ready: 2.5 GB for those 10 million with one copy, some 70 GB for 300 million.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "plain_book.hpp"
#include "tape.hpp"

namespace flux::day {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;
using View = std::string_view;

// One record of the log: this head, `len` bytes, and zeros up to a multiple of 8. Eight zero
// bytes instead of a head: nothing more was finished. Eight times 255: go on in the next file.
struct RecordHead {
  u32 len, crc;  // `crc` is that of the bytes that follow, begun with kLogSeed.
  u64 seq;       // 1, 2, 3 and so on.
  i64 t, sent;
  u64 src;
  u16 stream;
  u8 kind, fmt;
  u32 head_crc;  // Of the 44 bytes above.
};
struct Logged {  // What each record holds: one command.
  i64 t;
  u64 id, target;
  i64 program;
  u32 price, qty;
  u16 trader;  // 0: the exchange wrote a mark, because it started or began to lead.
  u8 act, side;
  u16 stock, magic;
};
inline constexpr u32 kLogSeed = 0x58554C46;
inline constexpr u16 kLoggedMagic = 0x3243, kBeforeStocks = 0x3144;  // The second: from when there was only one stock.
struct Told {  // What the exchange says to a trader.
  u64 number;
  i64 t;
  u64 order, request;
  i64 program;
  u64 qty;
  i64 session, previous;
  u32 price, open;
  u16 trader, stock;
  u8 what, why, side, maker;
  u16 magic;
  std::array<u8, 6> zero{};
  bool operator==(const Told&) const = default;
};
inline constexpr u16 kToldMagic = 0x3252;
struct Heard {
  i64 when;
  Told told;
};
// What a price follower did. Good and NotGood: from now on it calls its prices good, or no
// longer. Picture: it starts from a whole book that includes all changes up to `number`. `orders` rows
// of the kind PictureLevel follow, one for each price.
enum Did : u8 { Change = 1, Good, NotGood, Picture, PictureLevel };
struct Seen {
  i64 when;
  u64 number;
  i64 t;
  u64 qty;
  u32 price, orders;
  u16 stock;
  u8 did, kind;  // Change: kind 0 is all that waits at a price now, 1 a trade.
  u8 side, last;
  u16 zero;
  bool operator==(const Seen&) const = default;
};
static_assert(sizeof(RecordHead) == 48 && sizeof(Logged) == 48 && sizeof(Told) == 88 && sizeof(Heard) == 96 && sizeof(Seen) == 48);
static_assert(std::has_unique_object_representations_v<Told> && std::has_unique_object_representations_v<Seen> && std::has_unique_object_representations_v<Logged>);

inline constexpr i64 kMs = 1'000'000;
inline constexpr i64 kOverdue = 50 * kMs;    // An order is late if its answer comes later than this.
inline constexpr i64 kTooOld = 110 * kMs;    // Followers give up after 100.
inline constexpr i64 kHealed = 10'000 * kMs;
inline constexpr i64 kNotices = 250 * kMs;   // So long the other copy may wait before it takes over. A fault is felt at least until then.
inline constexpr size_t kRepeats = 4096;     // Of each trader's reports, how many are kept after they were heard.

// The usual CRC-32, eight bytes at a time: table k is for a byte with k more behind it.
inline u32 crc(View data, u32 before = 0) {
  static const auto table = [] {
    std::array<std::array<u32, 256>, 8> t{};
    for (u32 i = 0; i < 256; i++) {
      u32 c = i;
      for (int bit = 0; bit < 8; bit++) c = c % 2 ? c / 2 ^ 0xEDB88320u : c / 2;
      t[0][i] = c;
    }
    for (size_t k = 1; k < 8; k++)
      for (u32 i = 0; i < 256; i++) t[k][i] = t[k - 1][i] / 256 ^ t[0][t[k - 1][i] % 256];
    return t;
  }();
  u32 c = ~before;
  while (data.size() >= 8) {
    u64 v;
    memcpy(&v, data.data(), 8);
    v ^= c, c = 0;
    for (size_t k = 0; k < 8; k++) c ^= table[7 - k][v >> 8 * k & 255];
    data.remove_prefix(8);
  }
  for (char x : data) c = c >> 8 ^ table[0][(c ^ u8(x)) & 255];
  return ~c;
}
template <class T>
T row(View file, u64 i) {
  T x;
  memcpy(&x, file.data() + i * sizeof x, sizeof x);
  return x;
}
inline bool all_zero(View v) { return v.empty() || (!v[0] && !memcmp(v.data(), v.data() + 1, v.size() - 1)); }
// None seen in `n` tries. How often could it still happen, at most? If it were more often than this, then
// 95 of 100 times at least one would have shown up.
inline double limit95(double n) { return n > 0 ? 1 - std::pow(0.05, 1 / n) : 1; }

struct Fault {
  i64 begin, end;
  std::string what, whom, proof;
  bool met = false;  // Was an order due or on its way meanwhile?
  // Did somebody else see that it happened? A cut that let everything through did not.
  bool proven() const {
    const auto is = proof.find('=');
    const std::string name = proof.substr(0, is), value = is == std::string::npos ? "" : proof.substr(is + 1);
    if (what == "kill") return proof == "signal=9";
    if (what == "freeze") return proof == "state=T";
    if (what != "cut" && what != "lose") return false;
    return (name == "bytes" || name == "packets") && value.size() < 19 && !value.empty() && value.find_first_not_of("0123456789") == std::string::npos && std::stoull(value) > 0;
  }
};

// All that the judge is given. What is missing is said by leaving it empty.
struct Notes {
  std::optional<View> tape, sent, ready, heard, faults;  // `faults`: the text, or "none".
  std::vector<std::vector<View>> logs;            // The files of each copy, from the first.
  bool of_a_pair = false;                         // The log says that there was a second copy.
  std::optional<std::vector<View>> seen;          // Nobody followed prices: an empty list.
  bool many = false;                              // The player had many connections.
  std::optional<double> speed;                    // To know when each line was due.
  std::optional<i64> allowed;                     // For how long trading may stop.
  std::optional<u64> same_as;
};

enum class Word { Kept, Stopped, Broken, NotKnown };
inline const char* name(Word w) { return std::array{"KEPT", "STOPPED", "BROKEN", "NOT KNOWN"}[size_t(w)]; }
struct Stop {
  i64 from, to;
};
struct Verdict {
  Word word = Word::NotKnown;
  int promise = 0;  // BROKEN, STOPPED: which.
  u64 line = 0;     // BROKEN: at which line of the tape, if it is about one.
  std::string why;  // BROKEN: what is wrong.
  std::vector<std::string> unknown, stopped;
  u64 fingerprint = 0;
  std::vector<std::pair<u16, u64>> stocks;  // The same for each stock.
  bool from_nasdaq = false, compared_fingerprint = false;
  bool finished = false, added_up = false;  // Read to the end, and promise 7 was checked there.
  u64 lines = 0, in_log = 0, sessions = 0, logins = 0;
  u64 reports = 0, repeats = 0, not_compared = 0, notices = 0, old_notices = 0, skipped = 0;
  u64 trades = 0, expected = 0, different = 0, first_different = 0;
  u64 with_trades = 0;  // Lines that traded, or should have. The others say little.
  u64 changes = 0, seen = 0, followers = 0, pictures = 0, good_checked = 0, copied = 0, ordered_pairs = 0;
  u64 unseen = 0;  // Changes at the end of the log that a price follower does not have.
  u64 waiting = 0, most_waiting = 0;
  u64 bought = 0;
  std::vector<Stop> stops;
  i64 longest = 0, stopped_for = 0, latest = 0;  // The longest stop, all of them together, and the longest wait for one answer.
  i64 surely = 0;                                // The longest stop, less what the player was late by itself.
  i64 player_late = 0;                           // How late it was by itself, at most.
  u64 late = 0;                                  // Lines answered over 50 ms after they were due.
  std::vector<Fault> faults;
};

struct Broken {
  int promise;
  u64 line;
  std::string why;
};
struct CannotJudge {
  std::string why;
};
inline std::string text(auto x) { return std::to_string(x); }

// Reads the log of one copy. Stops at the first thing that is wrong with it.
class LogOf {
  const std::vector<View>& files_;
  std::string who_;
  int promise_;
  size_t file_ = 0, at_ = 0;
  u64 seq_ = 0;
  bool over_ = false;

  [[noreturn]] void wrong(const std::string& what) const {
    throw Broken{promise_, 0, "the log of " + who_ + " " + what + ", after record " + text(seq_)};
  }
  u64 word(size_t file, size_t at) const {
    u64 w = 0;
    if (file < files_.size() && at + 8 <= files_[file].size()) memcpy(&w, files_[file].data() + at, 8);
    return w;
  }
  bool good_head(View f, size_t at, RecordHead& h) const {
    if (at + sizeof h > f.size()) return false;
    memcpy(&h, f.data() + at, sizeof h);
    return h.head_crc == crc(f.substr(at, 44)) && h.len <= f.size() - at - sizeof h;
  }
  // Nothing at the start, and then a number that is not the first. So it was made from a snapshot.
  void check_start() const {
    if (seq_ || files_.empty()) return;
    RecordHead h;
    for (size_t at = 0; at + sizeof h <= files_[0].size(); at += 8)
      if (word(0, at) && good_head(files_[0], at, h) && h.seq > 1) throw CannotJudge{"the log of " + who_ + " begins with record " + text(h.seq) + ", so nobody can compare what was before it"};
  }
  // The log ends here. Unless something finished comes after it: then a piece was lost.
  void check_end() const {
    if (file_ >= files_.size()) return;
    const View f = files_[file_];
    RecordHead h;
    for (size_t at = at_; at + sizeof h <= f.size(); at += 8)
      if (word(file_, at) && good_head(f, at, h) && h.seq > seq_) wrong("has an empty place and goes on behind it");
    for (size_t later = file_ + 1; later < files_.size(); later++)
      if (!all_zero(files_[later])) wrong("has an empty place and goes on in a later file");
  }

 public:
  LogOf(const std::vector<View>& files, std::string who, int promise) : files_(files), who_(std::move(who)), promise_(promise) {}
  u64 seq() const { return seq_; }
  // `more`: what follows the command in its record. Only orders in Nasdaq's formats have that (nasdaq_judge.cpp).
  bool next(Logged& c, View* more = nullptr) {
    if (over_) return false;
    while (word(file_, at_) == ~u64(0)) {
      file_++, at_ = 0;
      if (file_ >= files_.size() || files_[file_].empty()) wrong("goes on in a file that is missing");
    }
    if (!word(file_, at_)) return over_ = true, check_start(), check_end(), false;
    const View f = files_[file_];
    RecordHead h;
    if (!good_head(f, at_, h) || crc(f.substr(at_ + sizeof h, h.len), kLogSeed) != h.crc) wrong("is damaged");
    if (h.seq != seq_ + 1) wrong("jumps to record " + text(h.seq));
    if (more ? h.len < sizeof c : h.len != sizeof c) wrong("holds something that is not a command");
    memcpy(&c, f.data() + at_ + sizeof h, sizeof c);
    if (more) *more = f.substr(at_ + sizeof h + sizeof c, h.len - sizeof c);
    seq_++, at_ += sizeof h + ((h.len + 7) & ~7u);
    return true;
  }
};

// One run. The books are a template so that a test can hand in some with a wrong rule.
//
// The log is read once, from front to back. After each command, all notes are used that
// are now due: a report that was heard is compared as soon as the log has given it. So
// only what was worked out and not heard yet has to be kept, not the whole day.
template <class Books = PlainBook>
class Judge {
 protected:  // nasdaq_judge.cpp has the same notes of what was sent, and the same stops and faults.
  struct Expected {  // A report that the log gives.
    Told told;
    u32 line;        // The line it answers, or 0.
    u32 cause;       // The line that made it happen. It may be another trader's.
    u32 taken, open;  // The trader's last command, and orders waiting, after it.
    bool whole;      // The last one that this command gave this trader. Only then do those two count.
    i64 before;      // The latest moment at which anything before it in the log was sent.
    u64 shown;       // Which entry of public_, or 0 if this command changed no price.
  };
  struct Trader {
    u32 orders = 0;     // Commands in the log so far.
    u32 next_line = 0;  // Many connections: the next line of the tape that is theirs.
    i64 program = 0;
    std::set<i64> replaced;
    std::deque<Expected> kept;
    u64 made = 0, heard = 0;  // Reports the log gives, and those that were heard.
    u64 forgotten = 0;        // The exchange said that it no longer has the ones up to here.
  };
  struct Session {
    i64 name;
    std::vector<u64> made;  // How many reports each trader had when it began.
  };
  struct Public {  // A command that changed prices.
    u64 last;      // Its last change.
    i64 heard;     // When the first trader heard of it. 0: not yet.
  };
  struct Follower {
    View file;
    u64 rows = 0;
    // Twice through the same file: what it got can be compared at once, and
    // how old it was only when a trader has heard of the next change.
    u64 at = 0, used = 0;
    bool whole = true, begun = false;
    u64 age_at = 0, age_used = 0, next = 1;  // `next`: the first entry of public_ that it did not have.
    bool good = false;
  };
  struct Account {
    u64 open, filled;
  };

  const Notes& notes_;
  Verdict v_;
  TapeHead head_{};
  View lines_, expected_;
  Limits limits_;
  std::optional<Books> books_;
  std::vector<u32> id_;    // Of each line: the number the trader gave it.
  std::vector<u32> after_;  // Many connections: the same trader's next line.
  std::vector<Trader> traders_ = std::vector<Trader>(256);  // More if the tape has more. trader() makes room for whoever turns up.
  std::vector<Session> sessions_;
  std::vector<Said> said_;
  std::vector<Seen> changes_;  // Of this command.
  u64 changes_before_ = 0;
  std::deque<Public> public_;
  u64 public_from_ = 1;  // The number of the first one in there.
  std::vector<Follower> followers_;
  std::vector<u64> print_;
  std::unordered_map<u64, Account> accounts_;
  u64 sold_ = 0;
  unsigned __int128 paid_ = 0, got_ = 0;
  u64 heard_rows_ = 0, heard_at_ = 0;
  struct Pause : Stop {         // Over 50 ms without an answer. A stop only if somebody waited for one, which may turn out much later.
    i64 due = INT64_MAX, came = INT64_MAX;  // The first order that waited for over 50 ms: when it was due, and when the player came to it.
  };
  std::vector<Pause> pauses_;
  std::vector<Fault*> not_met_;   // The one that began last is first.
  i64 last_heard_ = 0, last_answer_ = 0, last_time_ = 0, latest_sent_ = 0, start_ = 0, healed_ = 0;
  u32 line_ = 0;  // The line of the last order in the log. One connection: all up to here are in it.

  void unknown(const std::string& why) {
    if (std::find(v_.unknown.begin(), v_.unknown.end(), why) == v_.unknown.end()) v_.unknown.push_back(why);
  }
  void stopped(int promise, const std::string& why) {
    if (v_.stopped.empty()) v_.promise = promise;
    v_.stopped.push_back(why);
  }
  Trader& trader(u16 n) {
    if (n >= traders_.size()) traders_.resize(n + 1u);
    return traders_[n];
  }
  TapeLine line(u32 n) const { return row<TapeLine>(lines_, n - 1); }
  i64 sent(u32 n) const { return row<i64>(*notes_.sent, n - 1); }
  i64 ready(u32 n) const { return notes_.ready ? row<i64>(*notes_.ready, n - 1) : 0; }

  // ---- Before the log: is all there, and does it make sense in itself?
  void read_tape() {
    if (!notes_.tape) throw CannotJudge{"the tape is missing"};
    const View all = *notes_.tape;
    if (all.size() < sizeof head_) throw CannotJudge{"the tape is too short"};
    head_ = row<TapeHead>(all, 0);
    const u64 room = all.size() - sizeof head_;
    if (head_.magic != kTapeMagic || head_.lines > room / 32 || head_.trades > room / 8 || head_.lines * 32 + head_.trades * 8 != room || head_.lines >= 1ull << 32)
      throw CannotJudge{"this is not a whole tape"};
    if (crc(all.substr(sizeof head_)) != head_.crc) throw CannotJudge{"the tape is damaged"};
    if (head_.zero || head_.from > From::Nasdaq || (head_.ticks != 100 && head_.ticks != 10000) || head_.standing > head_.lines) throw CannotJudge{"the head of the tape makes no sense"};
    lines_ = all.substr(sizeof head_, head_.lines * 32), expected_ = all.substr(sizeof head_ + lines_.size());
    v_.lines = head_.lines, v_.from_nasdaq = head_.from == From::Nasdaq;

    id_.resize(head_.lines + 1);
    if (notes_.many) after_.resize(head_.lines + 1);
    std::vector<u32> count(65536), last(65536);
    i64 due = 0, first = 0;
    for (u32 n = 1; n <= head_.lines; n++) {
      const TapeLine l = line(n);
      const auto bad = [&](const std::string& what) { throw CannotJudge{"line " + text(n) + " of the tape " + what}; };
      if (l.trader == 0 || l.act > Replace || l.side > 1) bad("is not an order");
      if (n <= head_.standing ? l.due != 0 : l.due < due) bad("is due at an impossible time");
      if (n == head_.standing + 1) first = l.due;
      due = l.due;
      if (u64(l.want) + l.wants > head_.trades) bad("expects trades that are not there");
      if (l.target >= n) bad("means an order that is not there");
      if (l.target && line(l.target).trader != l.trader) bad("means an order of another trader");
      id_[n] = ++count[l.trader];
      if (notes_.many) (last[l.trader] ? after_[last[l.trader]] : trader(l.trader).next_line) = n;
      last[l.trader] = n;
    }
    if (head_.standing < head_.lines && (first != head_.first || due != head_.last)) throw CannotJudge{"the head of the tape names other times than its lines"};
    if (!head_.lines) unknown("the tape is empty");
  }
  void read_faults() {
    if (!notes_.faults) return unknown("nobody said which faults were planned. Say none if there were none");
    std::istringstream in{std::string(*notes_.faults)};
    for (std::string l; std::getline(in, l);) {
      std::istringstream words(l);
      Fault f;
      std::string more;
      if (l.empty() || l[0] == '#' || l == "none") continue;
      if (!(words >> f.begin >> f.end >> f.what >> f.whom) || f.end < f.begin) {
        unknown("this line about a fault can not be read: " + l);
        continue;
      }
      words >> f.proof;
      if (!f.proven() || words >> more) unknown("nobody outside saw that this happened: " + l);
      const auto twice = [&](const Fault& x) { return x.begin == f.begin && x.what == f.what && x.whom == f.whom; };
      if (std::any_of(v_.faults.begin(), v_.faults.end(), twice)) unknown("this fault is in the list twice: " + l);
      healed_ = std::max(healed_, f.end);
      v_.faults.push_back(f);
    }
    for (Fault& f : v_.faults) not_met_.push_back(&f);
    std::stable_sort(not_met_.begin(), not_met_.end(), [](auto* a, auto* b) { return a->begin > b->begin; });
    if (v_.faults.empty() && notes_.faults->find("none") == View::npos) unknown("the list of faults is empty. Say none if there were none");
  }
  // An order was due at `from`, and nobody had an answer before `to`.
  void meet(i64 from, i64 to) {
    for (size_t i = not_met_.size(); i-- && not_met_[i]->begin <= to;) {
      Fault& f = *not_met_[i];
      if (from > std::max(f.end, f.begin + kNotices)) continue;
      f.met = true, not_met_.erase(not_met_.begin() + i64(i));
    }
  }
  // Lines of one row had to be sent in the tape's order. row(n) is below 65536.
  void read_sent(auto&& row) {
    if (!notes_.sent || !notes_.heard) throw CannotJudge{"the player's notes are missing"};
    if (notes_.sent->size() != head_.lines * 8) throw CannotJudge{"the notes of what was sent are not for this tape"};
    if (notes_.ready && notes_.ready->size() != head_.lines * 8) throw CannotJudge{"the notes of when the player came to each line are not for this tape"};
    std::vector<u32> last(65536);
    for (u32 n = 1; n <= head_.lines; n++) {
      if (!sent(n)) continue;
      u32& before = last[row(n)];
      if (notes_.ready && (ready(n) <= 0 || ready(n) > sent(n))) throw CannotJudge{"line " + text(n) + " was sent before the player came to it"};
      if (sent(n) < 0) throw CannotJudge{"line " + text(n) + " was sent before time began"};
      if (!notes_.many && before && sent(n) < sent(before)) throw CannotJudge{"the notes say that line " + text(n) + " was sent before line " + text(before)};
      before = n;
      if (!last_answer_ || sent(n) < last_answer_) last_answer_ = sent(n);  // A stop can begin with the day.
    }
    // The player is never early. So the line that it came to, or sent, soonest after it was due tells when all
    // the others were due. This errs in favour of the exchange, by the least lateness of the player.
    if (notes_.speed && !(*notes_.speed >= 0)) throw CannotJudge{"the speed can not be less than 0"};
    bool any = false;
    for (u32 n = u32(head_.standing) + 1; notes_.speed && n <= head_.lines; n++)
      if (const i64 s = notes_.ready ? ready(n) : sent(n); s && (!any || s - since_first(n) < start_)) start_ = s - since_first(n), any = true;
    if (any) last_answer_ = std::min(last_answer_, start_);
    if (!notes_.speed) unknown("nobody said the speed. So a stop in which the player could not send either would not be seen");
    if (!notes_.allowed) unknown("nobody said for how long trading may stop");
    if (notes_.logs.size() == 1 && notes_.of_a_pair) unknown("this is the log of one of two copies, and the other one is missing");
  }
  void read_notes() {
    read_sent([](u32) { return 0; });
    const View h = *notes_.heard;
    heard_rows_ = h.size() / sizeof(Heard);
    if (h.size() % sizeof(Heard) && !all_zero(h.substr(heard_rows_ * sizeof(Heard)))) throw CannotJudge{"the notes of what was heard end in the middle of a row"};
    if (!notes_.seen) return unknown("the notes of the price followers are missing. Say none if there were none");
    for (View f : *notes_.seen) {
      followers_.push_back({f, f.size() / sizeof(Seen)});
      if (f.size() % sizeof(Seen) && !all_zero(f.substr(followers_.back().rows * sizeof(Seen)))) throw CannotJudge{"the notes of a price follower end in the middle of a row"};
    }
  }
  i64 since_first(u32 n) const { return *notes_.speed > 0 ? i64(double(line(n).due - head_.first) / *notes_.speed) : 0; }  // Speed 0: everything at once.
  i64 due(u32 n) const { return notes_.speed && n > head_.standing ? start_ + since_first(n) : sent(n); }

  // ---- The log, one command after another.
  void take(const Logged& c) {
    if (c.t <= last_time_) throw Broken{1, 0, "the times in the log do not go up at record " + text(v_.in_log + v_.sessions + v_.logins + 1)};
    last_time_ = c.t;
    if (!books_ && c.magic == kBeforeStocks) throw CannotJudge{"this log is from before there were stocks"};
    if (c.magic != kLoggedMagic) throw Broken{1, 0, "the log holds something that is not a command"};
    if (!books_) books_.emplace(limits_), print_.resize(limits_.stocks);
    said_.clear(), changes_.clear();
    if (c.trader == 0) {
      if (c.act != Begin || c.id || c.target || c.program || c.price || c.qty || c.side || c.stock) throw Broken{1, 0, "the log has an order from nobody"};
      v_.sessions++;
      sessions_.push_back({c.t, {}});
      for (auto& t : traders_) sessions_.back().made.push_back(t.made);
    } else if (c.act == Login) {
      log_in(c);
    } else {
      order(c);
    }
  }
  // A new program takes the place of the one before, for good. It names the last report it has.
  void log_in(const Logged& c) {
    v_.logins++;
    Trader& t = trader(c.trader);
    if (c.id > t.made || i64(c.target) != session_of(c.trader, c.id)) throw Broken{3, 0, "trader " + text(c.trader) + " was let in with a report that the log does not give"};
    if (c.program == t.program || t.replaced.contains(c.program)) return;
    t.replaced.insert(t.program);
    t.program = c.program;
  }
  // The session in which this report was first said. Report 0 has none.
  i64 session_of(u16 who, u64 number) const {
    if (!number) return 0;
    auto s = std::partition_point(sessions_.begin(), sessions_.end(), [&](const Session& x) { return who >= x.made.size() || x.made[who] < number; });
    return s == sessions_.begin() ? 0 : std::prev(s)->name;
  }
  // Which line of the tape has to be this order? Says what is wrong if it is another one.
  u32 which(const Logged& c) {
    Trader& t = trader(c.trader);
    const int promise = notes_.many ? 2 : 1;
    const u32 n = notes_.many ? t.next_line : line_ + 1;
    if (n == 0 || n > head_.lines) throw Broken{promise, 0, "the log has an order that is not on the tape, from trader " + text(c.trader) + ", their number " + text(c.id)};
    const TapeLine l = line(n);
    const auto differs = [&](const char* what, u64 there, u64 here) {
      if (there == here) return;
      std::string why = "the log has another order where line " + text(n) + " belongs: " + what + " is " + text(there) + " and not " + text(here);
      for (u32 m = 1; m <= head_.lines; m++)
        if (m != n && line(m).trader == c.trader && id_[m] == c.id) why += ". It looks like line " + text(m) + (m < n ? ", which was there before" : ", which is too early");
      throw Broken{promise, n, why};
    };
    differs("the trader", c.trader, l.trader);
    differs("the trader's number", c.id, id_[n]);
    differs("the act", c.act, l.act);
    differs("the side", c.side, l.side);
    differs("the price", c.price, l.price);
    differs("the quantity", c.qty, l.qty);
    differs("the stock", c.stock, l.stock);
    differs("the order it means", c.target, l.target ? id_[l.target] : 0);
    if (c.program != t.program) throw Broken{promise, n, "line " + text(n) + " is from a program that was not the newest of trader " + text(c.trader)};
    if (notes_.many) t.next_line = after_[n];
    return n;
  }
  void order(const Logged& c) {
    v_.in_log++;
    const u32 n = line_ = which(c);
    // The exchange never saw the tape. So it can not have made this order up, and the note must be missing.
    if (!sent(n)) unknown("line " + text(n) + " is in the log, and there is no note that it was sent");
    Trader& t = traders_[c.trader];
    t.orders++;
    books_->apply({c.id, c.target, c.price, c.qty, c.trader, c.stock, c.act, c.side, n}, said_);
    v_.waiting = books_->waiting(), v_.most_waiting = std::max(v_.most_waiting, v_.waiting);
    expect(c, n);
    trades(n);
    latest_sent_ = std::max(latest_sent_, sent(n));
  }
  // The reports and the price changes that this command gives.
  void expect(const Logged& c, u32 n) {
    const bool shows = std::any_of(said_.begin(), said_.end(), [](const Said& s) { return s.what == Level || s.what == Traded; });
    const u64 entry = shows && !followers_.empty() ? public_from_ + public_.size() : 0;
    for (const Said& s : said_) {
      if (s.what == Level || (s.what == Traded && !s.maker)) changes_.push_back({0, 0, c.t, s.qty, s.price, s.what == Level ? s.open : 0, s.stock, Change, s.what == Traded, s.side, 0, 0});
      if (s.what == Level) continue;
      Trader& to = traders_[s.trader];
      const Told r{to.made + 1, c.t, s.order, s.request, s.request ? c.program : 0, s.qty, sessions_.empty() ? 0 : sessions_.back().name, session_of(s.trader, to.made),
                   s.price, s.open, s.trader, s.stock, s.what, s.why, s.side, s.maker, kToldMagic};
      to.made++;
      to.kept.push_back({r, s.request ? n : 0, n, traders_[s.trader].orders, books_->waiting(s.trader), true, latest_sent_, entry});
      if (to.kept.size() > 1 && to.kept[to.kept.size() - 2].told.t == c.t) to.kept[to.kept.size() - 2].whole = false;
    }
    for (Seen& x : changes_) x.number = ++v_.changes;
    if (!changes_.empty()) changes_.back().last = 1;
    changes_before_ = v_.changes - changes_.size();
    if (entry) public_.push_back({v_.changes, 0});
  }
  static u64 mix(u64 h, u64 x) {
    h = (h ^ x) * 0x9E3779B97F4A7C15u;
    return h ^ h >> 29;
  }
  void trades(u32 n) {
    const TapeLine l = line(n);
    u32 count = 0;
    bool same = true;
    for (const Said& s : said_) {
      if (s.what != Traded || !s.maker) continue;
      v_.trades++;
      u64& h = print_[s.stock];
      for (u64 x : {u64(s.line), u64(n), s.qty, u64(s.price)}) h = mix(h, x);
      if (count < l.wants) {
        const TapeTrade want = row<TapeTrade>(expected_, l.want + count);
        same &= want.line == s.line && want.qty == s.qty;
      }
      count++;
    }
    if (!head_.trades) return;
    v_.expected++, v_.with_trades += count || l.wants;
    if (same && count == l.wants) return;
    if (!v_.different++) v_.first_different = n;
    // Somebody who made up a day knows its trades. With recorded ones a difference can have a reason
    // that has nothing to do with this run. And with many connections the order was another one.
    if (head_.from == From::MadeUp && !notes_.many) throw Broken{4, n, "line " + text(n) + " did not trade as the tape says it should"};
  }

  // ---- What the traders heard.
  void hear() {
    for (; heard_at_ < heard_rows_; heard_at_++) {
      const Heard x = row<Heard>(*notes_.heard, heard_at_);
      // The time is written last. So this row was never finished, and all after it must be empty.
      if (!x.when && all_zero(notes_.heard->substr((heard_at_ + 1) * sizeof x))) return void(heard_rows_ = heard_at_);
      if (x.when <= 0 || x.when < last_heard_) throw CannotJudge{"the times in the notes of what was heard go back at row " + text(heard_at_ + 1)};
      if (!(x.told.what >= Welcome ? notice(x) : report(x))) return;
      last_heard_ = x.when;
    }
  }
  [[noreturn]] void untrue(const Told& r, const std::string& what, u64 n = 0) const {
    throw Broken{3, n, "trader " + text(r.trader) + " was told something that the log does not give: report " + text(r.number) + ", " + what + ". Row " + text(heard_at_ + 1)};
  }
  // False if the log has not come to it yet.
  bool report(const Heard& x) {
    const Told& r = x.told;
    Trader& t = trader(r.trader);
    if (!r.number) untrue(r, "which has no number");
    if (r.number > t.made) return false;
    if (r.number > t.heard + 1) {
      if (r.number != t.forgotten + 1) untrue(r, "and never number " + text(t.heard + 1));
      // The exchange had said that it no longer has those. That is honest, but nobody can check them now.
      v_.skipped += r.number - t.heard - 1;
      unknown("the exchange had forgotten reports before they were heard");
      while (t.kept.front().told.number < r.number) t.kept.pop_front();
      t.heard = r.number - 1;
    }
    const bool again = r.number <= t.heard;
    if (r.number < t.kept.front().told.number) {
      v_.not_compared++, unknown("a report was repeated so late that it can not be compared any more");
      return true;
    }
    const Expected& e = t.kept[r.number - t.kept.front().told.number];
    same(r, e.told, e.line);
    if (again) return v_.repeats++, true;
    v_.reports++, t.heard++;
    if (notes_.many && e.before) {
      v_.ordered_pairs++;
      if (x.when < e.before) throw Broken{2, e.line, "an order was answered before another one was sent, and stands behind it in the log: trader " + text(r.trader) + ", their number " + text(r.request ? r.request : r.order)};
    }
    if (e.shown >= public_from_ && !public_[e.shown - public_from_].heard) public_[e.shown - public_from_].heard = x.when;  // Those before are heard and gone.
    if (x.when < sent(e.cause)) unknown("the notes say that line " + text(e.cause) + " was answered before it was sent");
    else if (e.line) answered(e.line, x.when);
    if (!v_.skipped) add_up(r);
    while (t.kept.size() > kRepeats && t.kept.front().told.number < t.heard) t.kept.pop_front();
    return true;
  }
  void same(const Told& r, const Told& want, u32 n) const {
    if (r == want) return;
    const auto field = [&](const char* what, auto is, auto should) {
      if (is != should) untrue(r, std::string(what) + " is " + text(is) + " and not " + text(should), n);
    };
    field("the trader", r.trader, want.trader), field("the stock", r.stock, want.stock), field("what it is about", r.what, want.what), field("the reason", r.why, want.why);
    field("the order", r.order, want.order), field("the request", r.request, want.request), field("the quantity", r.qty, want.qty);
    field("the price", r.price, want.price), field("what is left", r.open, want.open), field("the side", r.side, want.side);
    field("who waited", r.maker, want.maker), field("the time", r.t, want.t), field("the program", r.program, want.program);
    field("the session", r.session, want.session), field("the session before", r.previous, want.previous), field("the mark", r.magic, want.magic);
    untrue(r, "something in it is wrong", n);  // No field may be forgotten above.
  }
  // A welcome or a refusal. It says how far the exchange, or a copy that is behind, had come.
  bool notice(const Heard& x) {
    const Told& r = x.told;
    Trader& t = trader(r.trader);
    if (r.what > Refused) untrue(r, "which is of no known kind");
    if (r.request > t.made || (!sessions_.empty() && r.session > sessions_.back().name)) return false;  // The log has not come to it yet.
    const bool welcome = r.what == Welcome;
    const bool reason = welcome ? r.why == None : r.why == AlreadyDone || r.why == NumberGap || r.why == NotLoggedIn || r.why == UnknownReport || r.why == TakenOver;
    if (r.number || r.program || r.price || r.stock || r.side || r.maker || r.magic != kToldMagic || r.zero != Told{}.zero || !reason) untrue(r, "a welcome or a refusal that no exchange says");
    if (welcome && r.request < t.heard) untrue(r, "a welcome that has forgotten reports");
    const bool named = std::any_of(sessions_.begin(), sessions_.end(), [&](const Session& s) { return s.name == r.session; });
    if (!named && (welcome || r.session)) untrue(r, "a session that is not in the log");  // A copy that never had a leader has none.
    if (r.session < session_of(r.trader, r.request)) untrue(r, "an older session than the reports it counts");
    if (r.qty > r.request || r.previous != session_of(r.trader, r.qty)) untrue(r, "a wrong session for report " + text(r.qty));
    v_.notices++;
    if (r.what == Refused && r.why == UnknownReport) t.forgotten = r.qty;
    if (r.request && (t.kept.empty() || r.request < t.kept.front().told.number)) return v_.old_notices++, true;
    const Expected none{{}, 0, 0, 0, 0, true, 0, 0};
    const Expected& e = r.request ? t.kept[r.request - t.kept.front().told.number] : none;
    if (!e.whole || r.order != e.taken || r.open != e.open)
      untrue(r, "a wrong count: " + text(r.order) + " commands and " + text(r.open) + " orders waiting, with " + text(r.request) + " reports");
    return true;
  }
  void answered(u32 n, i64 when) {
    const i64 should = due(n) ? due(n) : when, wait = when - should, came = std::max(ready(n), should);
    v_.latest = std::max(v_.latest, wait), v_.player_late = std::max(v_.player_late, came - should);
    meet(came, when);
    if (when - last_answer_ > kOverdue) pauses_.push_back({{last_answer_, when}});
    // With many connections the first answer after a stop may be to an order that is new. Then
    // it takes an older one, answered later, to show that somebody had waited.
    if (wait > kOverdue) {
      v_.late++;
      for (size_t i = pauses_.size(); i-- && pauses_[i].to - should > kOverdue;) {
        pauses_[i].due = std::min(pauses_[i].due, should);
        if (pauses_[i].to - came > kOverdue) pauses_[i].came = std::min(pauses_[i].came, came);
      }
    }
    last_answer_ = when;
    if (healed_ && sent(n) <= healed_ && when > healed_ + kHealed && too_late_++ == 0)
      stopped(8, "line " + text(n) + " was answered " + text((when - healed_) / kMs) + " ms after the last fault was over");
  }
  u64 too_late_ = 0;
  void count_stops() {
    for (const Pause& p : pauses_) {
      if (p.due == INT64_MAX) continue;
      const i64 lasted = p.to - p.from;
      if (p.came != INT64_MAX) v_.surely = std::max(v_.surely, lasted - (p.came - p.due));
      v_.stops.push_back(p), v_.longest = std::max(v_.longest, lasted), v_.stopped_for += lasted;
    }
  }

  // ---- The sums, from what was heard and nothing else.
  [[noreturn]] void wrong_sum(const Told& r, const std::string& what) const {
    throw Broken{7, 0, "trader " + text(r.trader) + ", order " + text(r.order) + ": " + what};
  }
  static u64 key(u16 who, u64 id) { return u64(who) << 48 | id; }
  void add_up(const Told& r) {
    if (r.what == Rejected) return;
    if (r.what == Accepted) {
      if (r.open != r.qty || !accounts_.insert({key(r.trader, r.order), {r.qty, 0}}).second) wrong_sum(r, "it did not begin whole and once");
      return;
    }
    const auto at = accounts_.find(key(r.trader, r.order));
    if (at == accounts_.end()) wrong_sum(r, "something happened to an order that is not open");
    Account& a = at->second;
    if (r.what == Traded) {
      if (r.qty > a.open || a.open - r.qty != r.open) wrong_sum(r, "it traded " + text(r.qty) + " of " + text(a.open) + " and " + text(r.open) + " were left");
      a.open -= r.qty, a.filled += r.qty;
      (r.side ? sold_ : v_.bought) += r.qty;
      (r.side ? got_ : paid_) += static_cast<unsigned __int128>(r.qty) * r.price;
    } else if (r.what == Canceled) {
      if (r.qty != a.open || r.open) wrong_sum(r, "it was canceled with " + text(r.qty) + ", and " + text(a.open) + " were open");
      a.open = 0;
    } else {
      if (r.open + a.filled != r.qty) wrong_sum(r, "it was replaced by one for " + text(r.qty) + ", and " + text(a.filled) + " had traded and " + text(r.open) + " are left");
      const Account now{r.open, a.filled};
      accounts_.erase(at);
      if (!accounts_.insert({key(r.trader, r.request), now}).second) wrong_sum(r, "two orders have the same name");
      return;
    }
    if (!a.open) accounts_.erase(at);
  }
  void close_accounts() {
    if (v_.bought != sold_ || paid_ != got_) throw Broken{7, 0, "bought " + text(v_.bought) + ", sold " + text(sold_) + ", or not for the same money"};
    for (auto& [name, a] : accounts_)
      if (books_->open(u16(name >> 48), name << 16 >> 16) != a.open) throw Broken{7, 0, "trader " + text(name >> 48) + ", order " + text(name << 16 >> 16) + ": the reports leave it open with " + text(a.open) + ", the book does not"};
    if (accounts_.size() != books_->waiting()) throw Broken{7, 0, "the book has " + text(books_->waiting()) + " orders waiting, and the reports leave " + text(accounts_.size())};
    v_.added_up = true;
  }

  // ---- What the price followers saw.
  void look(Follower& f) {
    const auto wrong = [&](const std::string& what) { throw Broken{5, line_, "a price follower: " + what + ". Row " + text(f.at + 1)}; };
    for (; f.at < f.rows; f.at++) {
      Seen x = row<Seen>(f.file, f.at);
      if (!x.when && all_zero(f.file.substr(f.at * sizeof x))) return void(f.rows = f.at);
      if (x.when <= 0 || (f.at && x.when < row<Seen>(f.file, f.at - 1).when)) throw CannotJudge{"the times in the notes of a price follower go back at row " + text(f.at + 1)};
      if (x.did == Change || x.did == Picture) {
        if (x.number > v_.changes) return;  // The log has not come to it yet.
        f.begun = true;
      }
      if (x.did == Change) {
        if (x.number != f.used + 1) wrong("change " + text(x.number) + " came after change " + text(f.used));
        Seen want = changes_[x.number - changes_before_ - 1];
        want.when = x.when;
        if (x != want) wrong("change " + text(x.number) + " is not what the log gives");
        f.used++, f.whole = x.last;
        v_.seen++;
      } else if (x.did == Picture) {
        if (x.number < f.used) wrong("it went back to change " + text(x.number));
        if (x.number != v_.changes) wrong("it began with a book in the middle of a command");
        picture(f, x, wrong);
        f.used = x.number, f.whole = true;
      } else if (x.did == Good || x.did == NotGood) {
        if (x.number != f.used) wrong("it called its prices good or not at change " + text(x.number) + ", and it had " + text(f.used));
        if (x.did == Good && !f.whole) wrong("it called a book good that was half way through a command");
      } else {
        wrong("a row of no known kind");
      }
    }
  }
  void picture(Follower& f, const Seen& x, const auto& wrong) {
    std::set<std::array<u64, 3>> prices;
    if (x.orders > f.rows - f.at - 1) wrong("its book ends too early");
    for (u32 i = 0; i < x.orders; i++) {
      const Seen l = row<Seen>(f.file, ++f.at);
      const auto there = books_ ? books_->level(l.stock, l.side, l.price) : std::pair<u64, u32>{};
      if (l.did != PictureLevel || l.number != x.number || !there.second || there != std::pair{l.qty, l.orders} || !prices.insert({l.stock, l.side, l.price}).second)
        wrong("its first book has a wrong price");
    }
    size_t levels = 0;
    if (books_) books_->each_level([&](auto&&...) { levels++; });
    if (levels != x.orders) wrong("its first book has " + text(x.orders) + " prices, and there were " + text(levels));
    v_.pictures++;
  }
  // Was anything called good that was old? Somebody had heard of a newer price at a moment
  // that we know. From 110 ms after that, until it had that price too, it may call nothing good.
  void age(Follower& f, bool over) {
    for (; f.age_at < f.at; f.age_at++) {
      const Seen x = row<Seen>(f.file, f.age_at);
      if (f.good || x.did == Good) {  // Also in the moment when it says so again.
        while (f.next < public_from_ + public_.size() && public_[f.next - public_from_].last <= f.age_used) f.next++;
        const bool there = f.next < public_from_ + public_.size();
        const i64 heard = there ? public_[f.next - public_from_].heard : 0;
        if (!heard && !over) return;  // Wait until somebody has heard of it.
        if (heard && x.when > heard + kTooOld)
          throw Broken{5, 0, "a price follower called old prices good: change " + text(f.age_used + 1) + " had been known for " + text((x.when - heard) / kMs) + " ms. Row " + text(f.age_at + 1)};
        v_.good_checked += f.good && heard;
      }
      if (x.did == Change || x.did == Picture) f.age_used = x.number;
      if (x.did == Good || x.did == NotGood) f.good = x.did == Good;
    }
  }
  void follow(bool over = false) {
    for (auto& f : followers_) look(f), age(f, over);
    u64 needed = public_from_ + public_.size();
    for (auto& f : followers_) {
      f.next = std::max(f.next, public_from_);  // Nothing waits for one whose notes are at their end.
      while (f.next < public_from_ + public_.size() && public_[f.next - public_from_].last <= f.age_used) f.next++;
      if (f.age_at < f.rows) needed = std::min(needed, f.next);
    }
    // Only from the front, and only those that somebody has heard of: a report still points at the others.
    while (public_from_ < needed && public_.front().heard) public_.pop_front(), public_from_++;
  }

  // ---- After the log.
  void finish() {
    if (heard_at_ < heard_rows_) {
      const Told r = row<Heard>(*notes_.heard, heard_at_).told;
      untrue(r, r.what >= Welcome ? "a welcome or a refusal from a time that is not in the log" : "and the log gives this trader only " + text(trader(r.trader).made));
    }
    follow(true);
    v_.followers = followers_.size();
    for (auto& f : followers_) {
      if (f.at < f.rows) throw Broken{5, 0, "a price follower: change " + text(row<Seen>(f.file, f.at).number) + ", and the log gives only " + text(v_.changes)};
      v_.unseen = std::max(v_.unseen, v_.changes - f.used);
      if (f.used < v_.changes) stopped(5, "a price follower never got the last " + text(v_.changes - f.used) + " changes");
      if (!f.begun) unknown("a price follower saw nothing");
    }
    if (!followers_.empty() && !v_.good_checked) unknown("no follower ever called its prices good, or not for long enough to check");

    u64 silent = 0, unheard = 0, not_sent = 0, first = 0;
    for (auto& t : traders_) unheard += t.made - t.heard;
    // Which lines are not in the log? One connection: all behind the last one that is.
    const auto missing = [&](u32 n) { return sent(n) ? (silent++, first = first ? first : n) : not_sent++; };
    if (!notes_.many)
      for (u32 n = line_ + 1; n <= head_.lines; n++) missing(n);
    else
      for (auto& t : traders_)
        for (u32 n = t.next_line; n; n = after_[n]) missing(n);
    if (not_sent) unknown("the tape was not played to its end: " + text(not_sent) + " lines were never sent");
    if (silent) stopped(8, text(silent) + " lines were sent and are not in the log, and nobody was told that they are. The first is line " + text(first));
    if (unheard) stopped(8, text(unheard) + " reports were never heard");
    else if (!v_.skipped) close_accounts();
    print_books(!silent && !not_sent && !unheard);
    if (notes_.many && !v_.ordered_pairs) unknown("no order was sent after another, so their order was not checked");
    end_of_day();
  }
  // `whole`: every line was sent, is in the log and was answered.
  void print_books(bool whole) {
    books_->each_level([&](u16 stock, u8 side, u32 price, u64, const std::list<Order>& orders) {
      for (const Order& o : orders)
        for (u64 x : {u64(side), u64(price), u64(o.line), u64(o.open)}) print_[stock] = mix(print_[stock], x);
    });
    for (u32 s = 0; s < print_.size(); s++)
      if (print_[s]) v_.stocks.push_back({u16(s), print_[s]}), v_.fingerprint += mix(print_[s], s);
    // Half a run has other books than a whole one. That is no broken promise, and it is said above.
    if (notes_.same_as && !notes_.many && whole) {
      v_.compared_fingerprint = true;
      if (*notes_.same_as != v_.fingerprint) throw Broken{4, 0, "the trades and books are not those of the other run"};
    }
    if (notes_.same_as && notes_.many) unknown("with many connections the order differs from run to run, so two fingerprints can not be compared");
  }
  void end_of_day() {
    count_stops();
    if (notes_.allowed && v_.longest > *notes_.allowed && v_.surely <= *notes_.allowed)
      unknown("no answer came for " + text(v_.longest / kMs) + " ms, and " + text(*notes_.allowed / kMs) + " are allowed. But the player itself came late to its orders then, so only " + text(v_.surely / kMs) + " ms are surely the exchange's");
    else if (notes_.allowed && v_.longest > *notes_.allowed)
      stopped(8, "trading stopped for " + text(v_.longest / kMs) + " ms, and " + text(*notes_.allowed / kMs) + " are allowed");

    // A check that looked at nothing says nothing.
    if (!v_.in_log) unknown("there is no order in the log");
    if (!v_.reports) unknown("no trader heard anything");
    if (!v_.trades) unknown("nothing was traded");
    // Packets are also lost while nobody trades. Then it is enough that the day had begun, and was not over.
    if (v_.stopped.empty())
      for (const Fault* f : not_met_)
        if (f->what != "lose" || f->end < sent(1) || f->begin > last_heard_) unknown("no order was due or on its way during this fault: " + text(f->begin) + " " + text(f->end) + " " + f->what + " " + f->whom);
    v_.finished = true;
  }

 public:
  explicit Judge(const Notes& notes) : notes_(notes) {}
  Verdict run() {
    try {
      read_tape();
      read_faults();
      read_notes();
      if (notes_.logs.empty()) throw CannotJudge{"the log is missing"};
      for (auto& files : notes_.logs)
        if (files.empty() || files[0].empty()) throw CannotJudge{"the first file of a log is missing, so nobody knows how it began"};
      follow();
      if (notes_.logs.size() > 2) throw CannotJudge{"there are more than two copies"};
      LogOf a(notes_.logs[0], notes_.logs.size() > 1 ? "copy 1" : "the exchange", 1);
      std::optional<LogOf> b;
      if (notes_.logs.size() > 1) b.emplace(notes_.logs[1], "copy 2", 6);
      for (Logged c, d;;) {
        const bool one = a.next(c), two = b && b->next(d);
        if (!one && !two) break;
        if (one && two) {
          v_.copied++;
          if (memcmp(&c, &d, sizeof c)) throw Broken{6, 0, "the two copies differ at record " + text(a.seq())};
        }
        take(one ? c : d);
        hear();
        follow();
      }
      if (!books_) books_.emplace(limits_);
      finish();
      if (b && a.seq() != b->seq()) stopped(6, std::string(a.seq() < b->seq() ? "copy 1" : "copy 2") + " did not get the last " + text(std::max(a.seq(), b->seq()) - std::min(a.seq(), b->seq())) + " records");
      if (b && !v_.copied) unknown("no record of the two copies was compared");
      v_.word = !v_.unknown.empty() ? Word::NotKnown : !v_.stopped.empty() ? Word::Stopped : Word::Kept;
      if (v_.word != Word::Stopped) v_.promise = 0;
    } catch (const Broken& e) {
      v_.word = Word::Broken, v_.promise = e.promise, v_.line = e.line, v_.why = e.why;
    } catch (const CannotJudge& e) {
      v_.word = Word::NotKnown, v_.unknown.push_back(e.why);
    }
    return std::move(v_);
  }
};

// ---- What it says.
inline std::string percent(double part) {
  char b[32];
  snprintf(b, sizeof b, "%.2g%%", part * 100);
  return b;
}
inline std::string hex(u64 x) {
  char b[24];
  snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(x));
  return b;
}
inline std::string ms(i64 ns) {
  char b[32];
  snprintf(b, sizeof b, "%.1f ms", double(ns) / 1e6);
  return b;
}
inline std::string in_words(const Verdict& v, const Notes& notes) {
  std::string out = name(v.word);
  const auto add = [&](const std::string& s) { out += "\n" + s; };
  if (v.word == Word::Broken) {
    out += ": promise " + text(v.promise) + (v.line ? ", line " + text(v.line) + " of the tape" : "");
    add("  " + v.why);
    add("  What comes after it was not looked at.");
  }
  for (auto& s : v.unknown) add("  not known: " + s);
  for (auto& s : v.stopped) add("  stopped: " + s);
  if (!v.finished || !v.in_log) return out + "\n";
  add(std::string(notes.many ? "  2  each trader's orders once, in their order" : "  1  log = tape, each line once, in order") + ": " + text(v.in_log) + " of " + text(v.lines) + " lines, in " + text(v.sessions) + " sessions");
  add("  4  fingerprint " + hex(v.fingerprint) + (v.compared_fingerprint ? ", the same as in the other run" : notes.same_as ? ", not compared with the other run, because this one is not whole" : ", compared with nothing") + ". " + text(v.trades) + " trades");
  add(v.expected ? "     lines with trades, and they are as the tape expects: " + text(v.with_trades - v.different) + " of " + text(v.with_trades) + (v.different ? ". The first that did not is line " + text(v.first_different) : "")
                 : std::string("     the tape has no expected trades, so nobody outside says that the rules are right"));
  add("  3  reports heard and right: " + text(v.reports) + ", repeats " + text(v.repeats) + ", welcomes and refusals " + text(v.notices) + (v.old_notices ? ", " + text(v.old_notices) + " of them too old to count again" : ""));
  add(notes.seen && !notes.seen->empty() ? "  5  price changes in the log: " + text(v.changes) + ". Seen and right: " + text(v.seen) + ", by " + text(v.followers) + (v.followers > 1 ? " followers together" : " follower") + ", whole books " + text(v.pictures) + ", moments called good " + text(v.good_checked) : std::string("  5  prices: not judged, nobody followed them"));
  add(notes.logs.size() > 1 ? "  6  records the same in both copies: " + text(v.copied) : std::string("  6  one log was given, so there was nothing to compare it with"));
  if (!v.added_up) add("  7  not added up, because not every report was heard");
  else add("  7  bought = sold = " + text(v.bought) + ", and nothing appeared or vanished. Waiting at the end: " + text(v.waiting));
  add("  8  longest stop " + ms(v.longest) + ", " + text(v.stops.size()) + " stops, " + ms(v.stopped_for) + " in all. Longest wait for one answer " + ms(v.latest) + ", " + text(v.late) + " lines over 50 ms, counted from when they were " + (notes.speed ? "due" : "sent"));
  if (notes.ready) add("     the player itself was at most " + ms(v.player_late) + " late. Without that the longest stop is " + ms(v.surely));
  if (!v.faults.empty() && v.word != Word::Kept) add("     " + text(v.faults.size()) + " faults");
  if (!v.faults.empty() && v.word == Word::Kept) add("     " + text(v.faults.size()) + " faults, 0 broke a promise. That still allows " + percent(limit95(double(v.faults.size()))) + " for each fault (95% limit)");
  if (v.faults.empty()) add("     no fault was planned, so this says nothing about faults");
  if (v.from_nasdaq) add("  Recorded from Nasdaq: do not publish this, or pictures of it.");
  return out + "\n";
}
inline std::string quoted(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    out += u8(c) < 32 ? ' ' : c;
  }
  return out + "\"";
}
inline std::string as_json(const Verdict& v) {
  std::string out = "{\"word\":" + quoted(name(v.word)) + ",\"promise\":" + text(v.promise) + ",\"line\":" + text(v.line) + ",\"why\":" + quoted(v.why);
  const auto list = [&](const char* what, const auto& all, const auto& one) {
    out += std::string(",\"") + what + "\":[";
    for (size_t i = 0; i < all.size(); i++) out += (i ? "," : "") + one(all[i]);
    out += "]";
  };
  list("unknown", v.unknown, quoted), list("stopped", v.stopped, quoted);
  out += ",\"fingerprint\":" + quoted(hex(v.fingerprint));
  const auto put = [&](const char* what, auto x) { out += std::string(",\"") + what + "\":" + text(x); };
  put("lines", v.lines), put("in_log", v.in_log), put("sessions", v.sessions), put("reports", v.reports), put("repeats", v.repeats), put("trades", v.trades);
  put("expected", v.expected), put("with_trades", v.with_trades), put("different", v.different), put("changes", v.changes), put("seen", v.seen), put("unseen", v.unseen), put("copied", v.copied), put("waiting", v.waiting), put("most_waiting", v.most_waiting);
  put("longest_stop_ns", v.longest), put("stopped_ns", v.stopped_for), put("longest_surely_ns", v.surely), put("player_late_ns", v.player_late), put("longest_wait_ns", v.latest), put("late", v.late), put("faults", v.faults.size());
  list("stops", v.stops, [](const Stop& s) { return "[" + text(s.from) + "," + text(s.to) + "]"; });
  list("stocks", v.stocks, [](const std::pair<u16, u64>& s) { return "[" + text(s.first) + "," + quoted(hex(s.second)) + "]"; });
  return out + "}\n";
}

// A file, mapped and only read. Pages that were read can go again, so a file may be larger than the memory.
inline std::optional<View> open_file(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  struct stat s;
  if (fd < 0 || fstat(fd, &s)) return {};
  void* p = s.st_size ? mmap(nullptr, size_t(s.st_size), PROT_READ, MAP_PRIVATE, fd, 0) : nullptr;
  close(fd);
  if (p == MAP_FAILED) throw std::runtime_error("can not map " + path);
  return View(static_cast<const char*>(p), size_t(s.st_size));
}
// The files of one copy: R of a pair, or V of one exchange. A missing one is an empty view.
inline std::vector<View> open_log(const std::string& dir, bool& of_a_pair) {
  std::vector<View> files;
  for (const char* letter : {"R", "V"}) {
    if (!files.empty()) break;
    for (auto& e : std::filesystem::directory_iterator(dir)) {
      unsigned n = 0;
      char want[32];
      const std::string file = e.path().filename().string();
      if (file[0] != letter[0] || sscanf(file.c_str() + 1, "-%8u.log", &n) != 1 || n == 0) continue;
      snprintf(want, sizeof want, "%s-%08u.log", letter, n);
      if (file != want) continue;
      of_a_pair |= letter[0] == 'R';
      if (files.size() < n) files.resize(n);
      files[n - 1] = open_file(e.path().string()).value_or(View{});
    }
  }
  return files;
}
}  // namespace flux::day

namespace flux::day {
struct Options {
  Notes notes;
  std::string json;
};
inline Options read_options(int argc, char** argv) {
  Options o;
  Notes& notes = o.notes;
  std::vector<View> seen;
  bool no_seen = false;
  std::vector<std::string> dirs;
  const std::vector<std::string> args(argv + 1, argv + argc);
  for (size_t i = 0; i < args.size(); i += 2) {
    const std::string& what = args[i];
    if (i + 1 == args.size()) throw std::runtime_error(what + " needs a value");
    const std::string& x = args[i + 1];
    if (what == "--tape") notes.tape = open_file(x);
    else if (what == "--sent") notes.sent = open_file(x);
    else if (what == "--ready") {
      if (!(notes.ready = open_file(x))) throw std::runtime_error("can not read " + x);
    } else if (what == "--heard") notes.heard = open_file(x);
    else if (what == "--log") {
      for (auto& d : dirs)
        if (std::filesystem::equivalent(d, x)) throw std::runtime_error("the same log twice: " + x);  // They would always agree.
      dirs.push_back(x), notes.logs.push_back(open_log(x, notes.of_a_pair));
    }
    else if (what == "--faults") notes.faults = x == "none" ? View("none") : open_file(x);
    else if (what == "--seen" && x == "none") no_seen = true;
    else if (what == "--seen") {
      if (auto f = open_file(x)) seen.push_back(*f);
      else throw std::runtime_error("can not read " + x);
    } else if (what == "--connections" && (x == "one" || x == "many")) notes.many = x == "many";
    else if (what == "--speed") notes.speed = std::stod(x);
    else if (what == "--allow-ms") notes.allowed = std::stoll(x) * kMs;
    else if (what == "--same-as") notes.same_as = std::stoull(x, nullptr, 16);
    else if (what == "--json") o.json = x;
    else throw std::runtime_error("unknown: " + what + " " + x);
  }
  if (no_seen || !seen.empty()) notes.seen = seen;
  return o;
}
inline int say(const Verdict& v, const std::string& words, const std::string& json) {
  fputs(words.c_str(), stdout);
  if (!json.empty()) {
    FILE* f = fopen(json.c_str(), "wb");
    if (!f || fputs(as_json(v).c_str(), f) < 0 || fclose(f)) throw std::runtime_error("can not write " + json);
  }
  return int(std::array{0, 2, 1, 3}[size_t(v.word)]);
}
}  // namespace flux::day

#ifndef JUDGE_WITHOUT_MAIN
int main(int argc, char** argv) try {
  using namespace flux::day;
  const Options o = read_options(argc, argv);
  const Verdict v = Judge(o.notes).run();
  return say(v, in_words(v, o.notes), o.json);
} catch (const std::exception& e) {
  fprintf(stderr, "judge: %s\n", e.what());
  return 4;
}
#endif
