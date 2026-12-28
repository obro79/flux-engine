// What a gateway keeps on its disk, so that it needs the log only from some record on. The
// exchange forgets the start of its log, but a client may ask for message 1 all day.
//
//   the messages   One file with those of all streams, in blocks of 256 of one stream. A block
//                  goes to the end of the file when it is full, so the order of the log decides
//                  where it is. The file of the other machine has the same bytes.
//   two states     All that the gateway had in its memory after a certain record: the orders,
//                  the streams' last messages, and where in the file each block is, with a
//                  checksum. A state counts only if its record is still in the log. One with a right checksum
//                  that makes no sense is deleted, or it would stop every start.
//
// So a gateway begins in one of three ways, and after each it is the same as if it had read
// the log from the first record:
//   1  with its own newest good state, and reads the log from there,
//   2  with the first record, if the log still has that,
//   3  with a state of the gateway on the other machine. It copies that, and those blocks that
//      its own file lacks. Each block has to have the checksum that the state names.
// If something it needs is gone or damaged while it runs, it begins anew, and then tries 3 first.
//
// How long the log waits for a gateway is a number of bytes (--keep-mb of `safe` and `venue`).
// So one that died can not fill the disk. One that comes back too late needs the third way.
#pragma once
#include <map>
#include <optional>

#include "../venue_snapshot.hpp"
#include "edge.hpp"
#include "mold.hpp"

namespace flux::nasdaq {
class Disk {
 public:
  virtual ~Disk() = default;
  // ---- The messages. Less than asked for: the file ends there.
  virtual std::string read(u64 at, size_t most) = 0;
  virtual void write(u64 at, std::string_view bytes) = 0;
  // ---- The states, by the number of their record, oldest first.
  virtual std::vector<u64> states() = 0;
  virtual std::string state(u64 seq, u64 from, size_t most) = 0;  // A piece of one. Empty: it is not there.
  virtual u64 size_of(u64 seq) = 0;                               // Of a state.
  // First all messages are safe, then this under its name. A kill or a power cut leaves either all
  // or nothing of it. Then all states but the two newest go.
  virtual void keep(u64 seq, std::string_view whole) = 0;
  virtual void drop(u64 seq) = 0;
};

// The file with the messages, and which blocks it has.
struct Block {
  u64 at;
  u32 size, sum;
  bool right(std::string_view bytes) const { return bytes.size() == size && crc32(bytes.data(), bytes.size()) == sum; }
};
class Tape {
  Disk& disk_;
  const u64 each_;             // Messages in a block.
  std::vector<Block> blocks_;  // From the first byte to the last one, without holes.

  class Stream : public soup::Messages {
    struct Open {
      std::string bytes;    // Each message behind its length in two bytes.
      std::vector<u32> at;  // Where each one's length is.
      size_t size(size_t from) const { return size_t(u8(bytes[from])) << 8 | u8(bytes[from + 1]); }
      std::string_view get(size_t i) const { return std::string_view(bytes).substr(at.at(i) + 2, size(at[i])); }
      // False if this is anything else than whole messages of at most so many bytes.
      bool find(size_t most) {
        at.clear();
        size_t from = 0;
        for (; from + 2 <= bytes.size() && size(from) <= most; from += 2 + size(from)) at.push_back(u32(from));
        return from == bytes.size();
      }
    };
    Tape& tape_;
    const size_t most_;      // Bytes in a message. One that fits into no packet would stop whoever sends it.
    std::vector<u32> full_;  // Which blocks of the tape are its own.
    Open newest_;            // Of what is not in the file yet.
    mutable Open read_;
    mutable u64 which_ = ~u64(0);  // The one in read_.

    u64 count() const override { return full_.size() * tape_.each_ + newest_.at.size(); }
    void put(std::string_view m) override {
      newest_.at.push_back(u32(newest_.bytes.size()));
      newest_.bytes += char(m.size() >> 8), newest_.bytes += char(m.size());
      newest_.bytes += m;
      if (newest_.at.size() < tape_.each_) return;
      full_.push_back(tape_.add(newest_.bytes));
      newest_.bytes.clear(), newest_.at.clear();
    }

   public:
    Stream(std::string session, Tape& tape, size_t most) : Messages(std::move(session)), tape_(tape), most_(most) {}
    std::string_view at(u64 number) const override {
      if (!number || number >= next()) throw std::out_of_range("no such message");
      const u64 b = (number - 1) / tape_.each_;
      if (b < full_.size() && b != which_) {
        which_ = ~u64(0), read_.bytes = tape_.block(full_[b]);
        // The checksum only says that this is what somebody wrote.
        if (!read_.find(most_) || read_.at.size() != tape_.each_) throw StartAgain{"messages on the disk are damaged"};
        which_ = b;
      }
      return (b < full_.size() ? read_ : newest_).get((number - 1) % tape_.each_);
    }
    std::string state() const override {
      snapshot::Writer w;
      w.list(full_), w.text(newest_.bytes);
      return std::move(w.out);
    }
    void go_on(std::string_view state) override {
      snapshot::Reader r{state};
      r.list(full_), r.text(newest_.bytes);
      const bool known = std::all_of(full_.begin(), full_.end(), [&](u32 b) { return b < tape_.blocks_.size(); });
      if (!newest_.find(most_) || newest_.at.size() >= tape_.each_ || !known || !r.in.empty()) throw std::runtime_error("a state with messages that can not be");
    }
  };

  u32 add(std::string_view bytes) {
    disk_.write(end(), bytes);
    blocks_.push_back({end(), u32(bytes.size()), crc32(bytes.data(), bytes.size())});
    return u32(blocks_.size() - 1);
  }
  std::string block(u32 which) const {
    const Block& b = blocks_.at(which);
    std::string bytes = disk_.read(b.at, b.size);
    if (!b.right(bytes)) throw StartAgain{"messages on the disk are damaged"};
    return bytes;
  }

 public:
  explicit Tape(Disk& d, u64 each = 256) : disk_(d), each_(each) {}  // Tests want small blocks.
  u64 end() const { return blocks_.empty() ? 0 : blocks_.back().at + blocks_.back().size; }
  const std::vector<Block>& blocks() const { return blocks_; }
  Edge::Make make() {
    return [this](const std::string& session, u16 trader) { return std::make_unique<Stream>(session, *this, trader ? soup::kMaxMessage : mold::kPacket - sizeof(mold::Header) - 2); };
  }
  template <class Io>
  void carry(Io& io) {
    io.list(blocks_);
    if constexpr (Io::kReads) {
      u64 at = 0;
      for (const Block& b : blocks_) {
        if (b.at != at) throw std::runtime_error("a state with a hole in its messages");
        at += b.size;
      }
    }
  }
};

// ---- A state: a checksum of the rest, what it is, its record, the blocks, and what Edge::carry() says.
inline constexpr u64 kStateMagic = 0x32305441544e4600;  // Change it when anything in there changes, or what the gateway makes of a record.
constexpr size_t kStateHead = sizeof(u32) + sizeof(u64) + sizeof(Place);
inline std::string pack(const Place& at, Tape& tape, Edge& edge) {
  snapshot::Writer w;
  w(u32(0)), w(kStateMagic), w(at);
  tape.carry(w), edge.carry(w);
  const u32 sum = crc32(w.out.data() + sizeof sum, w.out.size() - sizeof sum);
  memcpy(w.out.data(), &sum, sizeof sum);
  return std::move(w.out);
}
struct Beginning {
  Place at;           // Of the last record that is in it.
  std::string whole;  // The state. Empty: begin with the first record.
};
// Makes the two what they were then. They have to be new. A checksum only says that the state is what somebody
// wrote. So this throws a runtime_error, and nothing else, if it makes no sense: it is too short or too long, or
// there is something in it that would stop the gateway later.
inline void put_into(Tape& tape, Edge& edge, const Beginning& b) {
  if (b.whole.empty()) return;
  try {
    snapshot::Reader r{std::string_view(b.whole).substr(kStateHead)};
    tape.carry(r), edge.carry(r);
    bool fine = r.in.empty() && (edge.begun() || !edge.opened()) && printable(edge.session());
    for (u16 stock = 1; stock < kStocks; stock++) fine &= edge.name_of(stock).size() <= 8;
    for (auto& [trader, a] : edge.accounts()) fine &= a.firm.size() <= sizeof(AccountText::firm);
    if (!fine) throw std::runtime_error("a state that can not be");
  } catch (const std::logic_error& e) {  // A name of a session that is none, for example.
    throw std::runtime_error(e.what());
  }
}
// The same when a gateway begins. If the state makes no sense it has to go, or the next start would take it again, and
// every one after that.
inline void begin_with(Disk& disk, Tape& tape, Edge& edge, const Beginning& b) {
  try {
    put_into(tape, edge, b);
  } catch (const std::runtime_error&) {
    disk.drop(b.at.seq);
    throw StartAgain{"its state has a right checksum and makes no sense"};
  }
}
inline std::optional<Place> place_of(std::string_view front) {
  if (front.size() < kStateHead) return {};
  Place at;
  memcpy(&at, front.data() + kStateHead - sizeof at, sizeof at);
  return at;
}
inline bool good_state(std::string_view whole) {
  snapshot::Reader r{whole};
  u32 sum;
  u64 magic;
  if (whole.size() < kStateHead) return false;
  r(sum);
  if (crc32(r.in.data(), r.in.size()) != sum) return false;
  return r(magic), magic == kStateMagic && place_of(whole)->seq;  // One of no record would say that the log is to be read from the first one.
}
inline std::vector<Block> blocks_of(std::string_view whole) {
  std::vector<Block> all;
  snapshot::Reader r{whole.substr(kStateHead)};
  return r.list(all), all;
}

// ---- What one gateway asks the other, and what it gets. The question comes back in front of
// the answer, so an old answer is known as one.
struct Question {
  u64 magic;
  u64 state;       // Which one. 0: the newest one. ~0: it is about the messages.
  u64 newer_than;  // Only for the newest one: this one was of no use.
  u64 from;        // The first byte wanted.
  bool operator==(const Question&) const = default;
};
struct AnswerHead {
  Question question;
  u64 state;  // Which one it is.
  u64 whole;  // Its size.
  u64 size;   // Bytes that follow. 0: ask again later.
};
inline constexpr u64 kGiveMagic = 0x31305649474e4600;
inline constexpr size_t kPiece = 1 << 20;
inline constexpr u64 kMostState = 1 << 30;  // With a full book it is 300 MB. The rest is enough for the blocks of 10 billion messages.

// The answer. `save` is set if a new state is needed for it: there is a newer record than in the newest one.
inline std::string give(Disk& disk, const Question& q, u64 followed, bool& save, size_t piece = kPiece) {
  AnswerHead h{q, q.state, 0, 0};
  std::string bytes_out;
  if (q.state == ~u64(0)) {
    bytes_out = disk.read(q.from, piece);
  } else {
    const auto all = disk.states();
    if (!h.state && !all.empty()) h.state = all.back();
    if (!q.state && h.state <= q.newer_than) save |= followed > h.state;
    else bytes_out = disk.state(h.state, q.from, piece), h.whole = disk.size_of(h.state);
  }
  h.size = bytes_out.size();
  return std::string(bytes(h)).append(bytes_out);
}

// The one who gives, for one connection.
struct Giving {
  std::string in, out;
  // Call this with "" too when `out` is sent. False: this is no gateway, or one that does not wait for its answers.
  bool hear(Disk& disk, u64 followed, bool& save, std::string_view bytes_in) {
    in += bytes_in;
    if (Question q; out.empty() && in.size() >= sizeof q) {
      memcpy(&q, in.data(), sizeof q), in.erase(0, sizeof q);
      if (q.magic != kGiveMagic) return false;
      out = give(disk, q, followed, save);
    }
    return in.size() <= sizeof(Question);
  }
};

// Finds a way to begin. It decides, and who runs it has the clock, the log and the connection.
class Finder {
 public:
  using InLog = std::function<bool(const Place&)>;  // Can the log be read from the record after this one? Place{}: from the first.
  static constexpr i64 kPatience = 1'000'000'000;   // Without news from the other gateway for this long, our own disk is looked at again.
  static constexpr i64 kPause = 20'000'000;         // Before the same question is asked again.

  // `again`: the last life ended because something was gone or damaged.
  Finder(Disk& disk, InLog in_log, bool other, bool again, u32 orders = kMaxOrders) : disk_(disk), in_log_(std::move(in_log)), other_(other), again_(again), orders_(orders), asks_(other && again) {}

  // Call this until there is one. It can take a while each time, because it reads much.
  std::optional<Beginning> find(i64 now) {
    if (!news_) news_ = now;
    if (!std::exchange(looked_, true) && !again_ && lacks_messages()) {
      // Whoever asks for one of them would tell us, but by then the other gateway may be gone. So now is the time.
      again_ = true, asks_ = other_, complaint = "messages that its state names are gone or damaged";
      if (asks_) return {};
    }
    if (blocks_) compare(now);
    else if (whole_ && got_.size() == whole_) look_at_state(now);
    if (copied_) return Beginning{*place_of(got_), std::move(got_)};
    if (asks_ && now - news_ < kPatience && useless_ < 3) return {};
    if (auto b = again_ ? first_record() : own()) return b;
    if (auto b = again_ ? own() : first_record()) return b;
    if (other_ && !asks_) complaint = "no way to begin on this machine. Asks the other gateway";
    if (!other_ && !said_) complaint = "the log has lost its start, and there is no state to go on from. It stays closed", said_ = true;
    // Nothing came since the last time. Perhaps we ask for what nobody has, because of nonsense that we were told. So begin with the newest one again.
    if (asks_ && !heard_) forget_state(0);
    asks_ = other_, news_ = now, useless_ = 0, heard_ = false;
    return {};
  }
  // What to ask now, if anything.
  std::optional<Question> ask(i64 now) {
    if (!asks_ || now < quiet_until_ || (!blocks_ && whole_ && got_.size() == whole_)) return {};
    quiet_until_ = now + kPause;
    return asked_ = blocks_ ? Question{kGiveMagic, ~u64(0), 0, next_ < blocks_->size() ? (*blocks_)[next_].at : 0} : Question{kGiveMagic, seq_, newer_than_, got_.size()};
  }
  void hear(i64 now, std::string_view answer) {
    AnswerHead h;
    if (answer.size() < sizeof h) return;
    memcpy(&h, answer.data(), sizeof h);
    answer.remove_prefix(sizeof h);
    if (h.question != asked_ || h.size != answer.size() || h.question.magic != kGiveMagic) return;
    asked_ = {};
    if (blocks_) return take(now, h.question.from, answer);
    if (!h.size) return forget_state(newer_than_);  // It does not have it any more, or not yet.
    // Whatever it says, what we keep of it has an end.
    if (!h.state || h.whole > kMostState || got_.size() + h.size > h.whole || (seq_ && (h.state != seq_ || h.whole != whole_))) return useless_++, forget_state(newer_than_);
    seq_ = h.state, whole_ = h.whole;
    got_ += answer, quiet_until_ = 0, news(now);
  }
  std::string complaint;  // For people. Whoever prints it clears it.
  u64 fetched = 0;        // Blocks that came from the other gateway.

 private:
  Disk& disk_;
  const InLog in_log_;
  const bool other_;
  bool again_;
  const u32 orders_;  // Room in the book.
  bool asks_, said_ = false, copied_ = false, looked_ = false;
  i64 news_ = 0, quiet_until_ = 0;
  bool heard_ = false;  // There was news since our own disk was looked at.
  int useless_ = 0;     // So many states were. Somebody who sends nonsense for ever must not keep us from what we have ourselves.
  Question asked_{};
  // The state that is on its way.
  u64 seq_ = 0, newer_than_ = 0, whole_ = 0;
  std::string got_;
  i64 full_at_ = 0;
  std::optional<std::vector<Block>> blocks_;  // When it is here and of use: what the file has to have.
  size_t next_ = 0;                           // The first that was not compared yet.

  // The newest state of our own that is of use.
  std::optional<Beginning> newest_of_use() {
    const auto all = disk_.states();
    for (size_t i = all.size(); i-- > 0;) {
      const auto at = place_of(disk_.state(all[i], 0, kStateHead));
      if (!at || at->seq != all[i] || !in_log_(*at)) continue;
      Beginning b{*at, disk_.state(all[i], 0, ~size_t(0))};
      if (good_state(b.whole)) return b;
    }
    return {};
  }
  std::optional<Beginning> own() {
    auto b = newest_of_use();
    // The newer ones would only stand in the way of those that we save.
    if (b)
      for (u64 seq : disk_.states())
        if (seq > b->at.seq) disk_.drop(seq);
    return b;
  }
  // Reads all of them. That takes a second or so for each GB, once in a life.
  bool lacks_messages() {
    const auto b = newest_of_use();
    if (b) try {
        for (const Block& x : blocks_of(b->whole))
          if (!x.right(disk_.read(x.at, x.size))) return true;
      } catch (const std::runtime_error&) {
      }  // It makes no sense. Whoever begins with it notices, and deletes it.
    return false;
  }
  std::optional<Beginning> first_record() {
    if (!in_log_({})) return {};
    for (u64 seq : disk_.states()) disk_.drop(seq);
    return Beginning{};
  }

  void news(i64 now) { news_ = now, heard_ = true; }
  void forget_state(u64 newer_than) { seq_ = whole_ = 0, full_at_ = 0, got_.clear(), blocks_.reset(), asked_ = {}, newer_than_ = newer_than; }
  bool makes_sense() {
    Tape tape(disk_);
    Edge edge(tape.make(), orders_);
    try {
      return put_into(tape, edge, {{}, got_}), true;
    } catch (const std::runtime_error&) {
      return false;
    }
  }
  void look_at_state(i64 now) {
    // Before anything on our disk goes because of it.
    if (!full_at_ && !(good_state(got_) && place_of(got_)->seq == seq_ && makes_sense())) return useless_++, forget_state(seq_);
    if (!full_at_) full_at_ = now;
    // The other gateway can be ahead of our log for a moment. Or our log begins after that record.
    if (in_log_(*place_of(got_))) return void((blocks_ = blocks_of(got_), next_ = 0));
    if (now - full_at_ > kPatience / 2) useless_++, forget_state(seq_), news_ = now;
  }
  // Goes on to the first block that our file does not have. If it has all, we are done.
  void compare(i64 now) {
    for (int n = 0; n < 4096 && next_ < blocks_->size(); n++, next_++) {
      const Block& b = (*blocks_)[next_];
      if (!b.right(disk_.read(b.at, b.size))) return;
      news(now);
    }
    if (next_ < blocks_->size()) return;
    // One of ours that is newer was of no use, or we would not be here.
    for (u64 seq : disk_.states())
      if (seq > place_of(got_)->seq) disk_.drop(seq);
    disk_.keep(place_of(got_)->seq, got_), copied_ = true;
  }
  void take(i64 now, u64 from, std::string_view bytes) {
    for (; next_ < blocks_->size(); next_++) {
      const Block& b = (*blocks_)[next_];
      if (b.at < from || b.at + b.size > from + bytes.size()) break;
      const auto part = bytes.substr(b.at - from, b.size);
      if (!b.right(part)) return void(complaint = "the other gateway has damaged messages");
      quiet_until_ = 0, news(now);
      if (!b.right(disk_.read(b.at, b.size))) disk_.write(b.at, part), fetched++;
    }
  }
};
}  // namespace flux::nasdaq
