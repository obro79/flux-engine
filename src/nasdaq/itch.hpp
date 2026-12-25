// Nasdaq's price messages, TotalView-ITCH 5.0, all 23 types. Each struct is one message
// exactly as it is sent, and its size is the message's length.
// The document (the edition of April 28, 2023):
// https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf
//
// Where the document contradicts itself or says nothing, this is what is done here:
//   - Lengths: it gives none. They are the last field's offset plus its size.
//   - IPO Quoting Period Update, price: called a 4-byte Price (4), and then described as
//     ten digits of text. Ten digits do not fit in 4 bytes. It is a number here.
//   - The same message, stock locate: "always 0", though it names a stock and only
//     messages about no stock have a 0 elsewhere. It is meant: the revision log of August 2, 2013
//     says that the symbol took the locate's place. 0 is written, and itch_day.hpp calls another number odd.
//   - Times: "since midnight", and no highest one. A time of 24 hours or more is read and called odd.
//   - Direct Listing, near execution time: 8 bytes and no unit. Taken for
//     nanoseconds since midnight, like the 6-byte times. Only the number is kept.
//   - Stock Trading Action, reserved byte: no value is given. A space is written, any byte is read.
//   - Retail Interest is printed in grey, as the program ended in 2014. It is kept.
//   - Time messages are mentioned once. They belong to older versions: there are none.
#pragma once
#include <type_traits>

#include "fields.hpp"

namespace flux::itch {
using nasdaq::Alpha, nasdaq::Big, nasdaq::Price4, nasdaq::Price8;

struct Head {
  char type;
  Big<2> locate;    // The stock's number for today, from the directory. 0: about no stock.
  Big<2> tracking;  // Nasdaq's own. It means nothing to us.
  Big<6> time;      // Nanoseconds since midnight in New York.
};
struct SystemEvent {
  static constexpr char kType = 'S';
  Head head;
  char event;  // O S Q M E C, in that order: messages, system hours and market hours begin, then market hours, system hours and messages end.
};
struct StockDirectory {
  static constexpr char kType = 'R';
  Head head;
  Alpha<8> stock;
  char category;   // Where it is listed. Q G S: Nasdaq. N A P Z V: elsewhere.
  char financial;  // N: normal. A space if not listed on Nasdaq.
  Big<4> round_lot;
  char round_lots_only;
  char classification;
  Alpha<2> sub_type;
  char authenticity;  // P: real. T: a test.
  char short_sale_threshold;
  char ipo;
  char luld_tier;
  char etp;
  Big<4> etp_leverage;  // Rounded down.
  char inverse;
};
struct TradingAction {
  static constexpr char kType = 'H';
  Head head;
  Alpha<8> stock;
  char state;  // H: halted. P: paused. Q: quotes only. T: trading.
  char reserved;
  Alpha<4> reason;
};
struct ShortSaleRestriction {
  static constexpr char kType = 'Y';
  Head head;
  Alpha<8> stock;
  char action;
};
struct ParticipantPosition {
  static constexpr char kType = 'L';
  Head head;
  Alpha<4> mpid;
  Alpha<8> stock;
  char primary;
  char mode;
  char state;
};
struct BreakerLevels {
  static constexpr char kType = 'V';
  Head head;
  Price8 level1, level2, level3;
};
struct BreakerStatus {
  static constexpr char kType = 'W';
  Head head;
  char level;
};
struct IpoQuotingPeriod {
  static constexpr char kType = 'K';
  Head head;
  Alpha<8> stock;
  Big<4> release;  // Seconds since midnight, not nanoseconds. 0 if cancelled, and the price too.
  char qualifier;
  Price4 price;
};
struct AuctionCollar {
  static constexpr char kType = 'J';
  Head head;
  Alpha<8> stock;
  Price4 reference, upper, lower;
  Big<4> extension;
};
struct OperationalHalt {
  static constexpr char kType = 'h';
  Head head;
  Alpha<8> stock;
  char market;
  char action;
};
struct AddOrder {
  static constexpr char kType = 'A';
  Head head;
  Big<8> order;
  char side;
  Big<4> shares;
  Alpha<8> stock;
  Price4 price;
};
struct AddOrderNamed {
  static constexpr char kType = 'F';
  Head head;
  Big<8> order;
  char side;
  Big<4> shares;
  Alpha<8> stock;
  Price4 price;
  Alpha<4> mpid;
};
struct Executed {  // At the order's own price.
  static constexpr char kType = 'E';
  Head head;
  Big<8> order;
  Big<4> shares;
  Big<8> match;
};
struct ExecutedAtPrice {
  static constexpr char kType = 'C';
  Head head;
  Big<8> order;
  Big<4> shares;
  Big<8> match;
  char printable;  // N: these shares are told again in a cross. Do not count them twice.
  Price4 price;
};
struct Cancelled {  // A part of the order.
  static constexpr char kType = 'X';
  Head head;
  Big<8> order;
  Big<4> shares;
};
struct Deleted {
  static constexpr char kType = 'D';
  Head head;
  Big<8> order;
};
struct Replaced {  // Side, stock and name stay as they were.
  static constexpr char kType = 'U';
  Head head;
  Big<8> order, new_order;
  Big<4> shares;
  Price4 price;
};
struct HiddenTrade {  // With an order that was never shown, so no order in the book changes.
  static constexpr char kType = 'P';
  Head head;
  Big<8> order;  // Always 0 since 2010.
  char side;     // Always B since 2014.
  Big<4> shares;
  Alpha<8> stock;
  Price4 price;
  Big<8> match;
};
struct CrossTrade {
  static constexpr char kType = 'Q';
  Head head;
  Big<8> shares;  // Eight bytes here, four everywhere else.
  Alpha<8> stock;
  Price4 price;
  Big<8> match;
  char cross;
};
struct BrokenTrade {
  static constexpr char kType = 'B';
  Head head;
  Big<8> match;
};
struct Imbalance {
  static constexpr char kType = 'I';
  Head head;
  Big<8> paired, imbalance;
  char direction;
  Alpha<8> stock;
  Price4 far, near, reference;
  char cross;
  char variation;
};
struct RetailInterest {
  static constexpr char kType = 'N';
  Head head;
  Alpha<8> stock;
  char interest;
};
struct DirectListing {
  static constexpr char kType = 'O';
  Head head;
  Alpha<8> stock;
  char eligible;
  Price4 lowest, highest, near;
  Big<8> near_time;
  Price4 lower_collar, upper_collar;
};
static_assert(sizeof(Head) == 11);
static_assert(sizeof(SystemEvent) == 12 && sizeof(StockDirectory) == 39 && sizeof(TradingAction) == 25);
static_assert(sizeof(ShortSaleRestriction) == 20 && sizeof(ParticipantPosition) == 26);
static_assert(sizeof(BreakerLevels) == 35 && sizeof(BreakerStatus) == 12 && sizeof(IpoQuotingPeriod) == 28);
static_assert(sizeof(AuctionCollar) == 35 && sizeof(OperationalHalt) == 21);
static_assert(sizeof(AddOrder) == 36 && sizeof(AddOrderNamed) == 40 && sizeof(Executed) == 31);
static_assert(sizeof(ExecutedAtPrice) == 36 && sizeof(Cancelled) == 23 && sizeof(Deleted) == 19 && sizeof(Replaced) == 35);
static_assert(sizeof(HiddenTrade) == 44 && sizeof(CrossTrade) == 40 && sizeof(BrokenTrade) == 19);
static_assert(sizeof(Imbalance) == 50 && sizeof(RetailInterest) == 20 && sizeof(DirectListing) == 48);

// The one list of types. Calls f with the type's struct. False if there is no such type.
template <class F>
bool with_type(char type, F f) {
  auto go = [&](auto t) { return f(t), true; };
  switch (type) {
    case 'S': return go(std::type_identity<SystemEvent>{});
    case 'R': return go(std::type_identity<StockDirectory>{});
    case 'H': return go(std::type_identity<TradingAction>{});
    case 'Y': return go(std::type_identity<ShortSaleRestriction>{});
    case 'L': return go(std::type_identity<ParticipantPosition>{});
    case 'V': return go(std::type_identity<BreakerLevels>{});
    case 'W': return go(std::type_identity<BreakerStatus>{});
    case 'K': return go(std::type_identity<IpoQuotingPeriod>{});
    case 'J': return go(std::type_identity<AuctionCollar>{});
    case 'h': return go(std::type_identity<OperationalHalt>{});
    case 'A': return go(std::type_identity<AddOrder>{});
    case 'F': return go(std::type_identity<AddOrderNamed>{});
    case 'E': return go(std::type_identity<Executed>{});
    case 'C': return go(std::type_identity<ExecutedAtPrice>{});
    case 'X': return go(std::type_identity<Cancelled>{});
    case 'D': return go(std::type_identity<Deleted>{});
    case 'U': return go(std::type_identity<Replaced>{});
    case 'P': return go(std::type_identity<HiddenTrade>{});
    case 'Q': return go(std::type_identity<CrossTrade>{});
    case 'B': return go(std::type_identity<BrokenTrade>{});
    case 'I': return go(std::type_identity<Imbalance>{});
    case 'N': return go(std::type_identity<RetailInterest>{});
    case 'O': return go(std::type_identity<DirectListing>{});
  }
  return false;
}
// 0 for a type that does not exist.
inline size_t length_of(char type) {
  size_t n = 0;
  with_type(type, [&](auto t) { n = sizeof(typename decltype(t)::type); });
  return n;
}

// Calls f with the message as its struct. False if the type does not exist or the
// length is not exactly right. Then f is not called.
template <class F>
bool read(std::string_view m, F f) {
  if (m.empty() || m.size() != length_of(m[0])) return false;
  return with_type(m[0], [&](auto t) {
    typename decltype(t)::type x;
    memcpy(&x, m.data(), sizeof x);
    f(x);
  });
}
// An empty message of one type, to be filled in. Write it with nasdaq::raw.
template <class T>
T make(u64 locate, u64 time, u64 tracking = 0) {
  T m{};
  m.head = {T::kType, locate, tracking, time};
  return m;
}

// The first field with a value that the document does not list, or nullptr. Such a
// message is still read: Nasdaq has added codes again and again without a new version
// number. Missing codes are for whoever uses the field to deal with.
inline constexpr u32 kMaxPrice = 2'000'000'000;  // 200,000 dollars.
inline bool one_of(char c, std::string_view all) { return all.find(c) != all.npos; }
inline bool one_of(std::string_view word, std::string_view all) {  // `all` has a space around each word.
  return !word.empty() && all.find(" " + std::string(word) + " ") != all.npos;
}
inline bool fine(Price4 p) { return p <= kMaxPrice; }

inline const char* unlisted(const SystemEvent& m) { return one_of(m.event, "OSQMEC") ? nullptr : "event code"; }
inline const char* unlisted(const StockDirectory& m) {
  if (!m.stock.tidy()) return "stock";
  if (!one_of(m.category, "QGSNAPZV ")) return "market category";
  if (!one_of(m.financial, "DEQSGHJKCN ")) return "financial status";
  if (!one_of(m.round_lots_only, "YN")) return "round lots only";
  if (!one_of(m.classification, "ABCFILNOPQRSTUVW")) return "issue classification";
  if (!one_of(m.sub_type.text(), " A AI B C CB CF CL CM CO CT CU CW D E EG EI EM EN EU F FI FL G I IR IW IX J L LL M MF ML MT"
                                 " N O P PP PU Q R RC RF RT RU S SC SI T TC TU U V W WC X Y Z ")) return "issue sub-type";
  if (!one_of(m.authenticity, "PT")) return "authenticity";
  if (!one_of(m.short_sale_threshold, "YN ")) return "short sale threshold";
  if (!one_of(m.ipo, "YN ")) return "IPO flag";
  if (!one_of(m.luld_tier, "12 ")) return "LULD tier";
  if (!one_of(m.etp, "YN ")) return "ETP flag";
  return one_of(m.inverse, "YN") ? nullptr : "inverse indicator";
}
inline const char* unlisted(const TradingAction& m) {
  if (!m.stock.tidy()) return "stock";
  if (!one_of(m.state, "HPQT")) return "trading state";
  return m.reason.text().empty() || one_of(m.reason.text(), " T1 T2 T5 T6 T8 T12 H4 H9 H10 H11 O1 LUDP LUDS MWC1 MWC2 MWC3 MWC0 IPO1 M1 M2"
                                 " T3 T7 R4 R9 C3 C4 C9 C11 MWCQ R1 R2 IPOQ IPOE ") ? nullptr : "reason";
}
inline const char* unlisted(const ShortSaleRestriction& m) {
  return !m.stock.tidy() ? "stock" : one_of(m.action, "012") ? nullptr : "restriction";
}
inline const char* unlisted(const ParticipantPosition& m) {
  if (!m.mpid.tidy()) return "participant";
  if (!m.stock.tidy()) return "stock";
  if (!one_of(m.primary, "YN")) return "primary market maker";
  if (!one_of(m.mode, "NPSRL")) return "market maker mode";
  return one_of(m.state, "AEWSD") ? nullptr : "participant state";
}
inline const char* unlisted(const BreakerLevels&) { return nullptr; }
inline const char* unlisted(const BreakerStatus& m) { return one_of(m.level, "123") ? nullptr : "breached level"; }
inline const char* unlisted(const IpoQuotingPeriod& m) {
  if (!m.stock.tidy()) return "stock";
  if (!one_of(m.qualifier, "AC")) return "release qualifier";
  return fine(m.price) ? nullptr : "price";
}
inline const char* unlisted(const AuctionCollar& m) {
  return !m.stock.tidy() ? "stock" : fine(m.reference) && fine(m.upper) && fine(m.lower) ? nullptr : "price";
}
inline const char* unlisted(const OperationalHalt& m) {
  return !m.stock.tidy() ? "stock" : !one_of(m.market, "QBX") ? "market" : one_of(m.action, "HT") ? nullptr : "halt action";
}
inline const char* unlisted(const AddOrder& m) {
  return !m.stock.tidy() ? "stock" : !one_of(m.side, "BS") ? "side" : fine(m.price) ? nullptr : "price";
}
inline const char* unlisted(const AddOrderNamed& m) {
  if (!m.stock.tidy()) return "stock";
  if (!one_of(m.side, "BS")) return "side";
  return !fine(m.price) ? "price" : m.mpid.tidy() ? nullptr : "participant";
}
inline const char* unlisted(const Executed&) { return nullptr; }
inline const char* unlisted(const ExecutedAtPrice& m) {
  return !one_of(m.printable, "YN") ? "printable" : fine(m.price) ? nullptr : "price";
}
inline const char* unlisted(const Cancelled&) { return nullptr; }
inline const char* unlisted(const Deleted&) { return nullptr; }
inline const char* unlisted(const Replaced& m) { return fine(m.price) ? nullptr : "price"; }
inline const char* unlisted(const HiddenTrade& m) {
  return !m.stock.tidy() ? "stock" : !one_of(m.side, "BS") ? "side" : fine(m.price) ? nullptr : "price";
}
inline const char* unlisted(const CrossTrade& m) {
  return !m.stock.tidy() ? "stock" : !one_of(m.cross, "OCH") ? "cross type" : fine(m.price) ? nullptr : "price";
}
inline const char* unlisted(const BrokenTrade&) { return nullptr; }
inline const char* unlisted(const Imbalance& m) {
  if (!one_of(m.direction, "BSNOP")) return "imbalance direction";
  if (!m.stock.tidy()) return "stock";
  if (!fine(m.far) || !fine(m.near) || !fine(m.reference)) return "price";
  if (!one_of(m.cross, "OCHA")) return "cross type";
  return one_of(m.variation, "L123456789ABC ") ? nullptr : "price variation";
}
inline const char* unlisted(const RetailInterest& m) {
  return !m.stock.tidy() ? "stock" : one_of(m.interest, "BSAN") ? nullptr : "interest";
}
inline const char* unlisted(const DirectListing& m) {
  if (!m.stock.tidy()) return "stock";
  if (!one_of(m.eligible, "NY")) return "open eligibility";
  return fine(m.lowest) && fine(m.highest) && fine(m.near) && fine(m.lower_collar) && fine(m.upper_collar) ? nullptr : "price";
}

// Stocks are numbered from 1. Messages about no stock have 0, and by its own table so has the IPO's.
template <class T>
bool right_locate(const T& m) {
  constexpr bool none = std::is_same_v<T, SystemEvent> || std::is_same_v<T, BreakerLevels> || std::is_same_v<T, BreakerStatus> || std::is_same_v<T, IpoQuotingPeriod>;
  return (m.head.locate == 0) == none;
}
// Fields that are fine by themselves and do not go together, by the text around the tables. Or nullptr.
inline const char* inconsistent(const auto&) { return nullptr; }
inline const char* inconsistent(const HiddenTrade& m) { return m.order || m.side != 'B' ? "an order number or a side" : nullptr; }
inline const char* inconsistent(const IpoQuotingPeriod& m) {
  if (m.release >= 86'400) return "a release after midnight";
  return m.qualifier == 'C' && (m.release || m.price) ? "a time or a price, but it is canceled" : nullptr;
}
inline const char* inconsistent(const StockDirectory& m) {  // Two fields are only for stocks that are listed on Nasdaq.
  const bool ours = one_of(m.category, "QGS"), other = one_of(m.category, "NAPZV");
  if ((ours && m.financial == ' ') || (other && m.financial != ' ')) return "a financial status that does not fit its market";
  return (ours && m.ipo == ' ') || (other && m.ipo != ' ') ? "an IPO flag that does not fit its market" : nullptr;
}

// Nasdaq's public day files: before each message its length in two bytes, highest
// first, and nothing else. The files come packed with gzip: read them from a pipe.
// None of the documents above describes this format. A length of 0 is taken as a mark
// for the end of the file: nothing may follow it, and it may be missing.
inline void add_to_file(std::string& out, std::string_view m) {
  out.append(nasdaq::raw(Big<2>(m.size()))).append(m);
}
// The first message of `left`. Gives the bytes it takes with its length, or 0 if
// they are not all there yet.
inline size_t first_in_file(std::string_view left, std::string_view& m) {
  Big<2> n;
  if (left.size() < sizeof n) return 0;
  memcpy(&n, left.data(), sizeof n);
  if (left.size() - sizeof n < n) return 0;
  m = left.substr(sizeof n, n);
  return sizeof n + m.size();
}

class FileReader {
  FILE* file_;
  std::string held_;
  size_t at_ = 0;
  bool over_ = false, packed_ = false;
  u64 place_ = 0, next_ = 0;

 public:
  enum Got { Message, End, Cut, AfterEnd };
  explicit FileReader(FILE* f) : file_(f) {}
  // Where in the file the last answer is about, in bytes from the start. For a
  // message that is where its length begins.
  u64 place() const { return place_; }
  // It begins like a gzip file. Read as a length that is 8,075, which no message has.
  bool packed() const { return packed_; }

  // The message stays valid until the next call.
  Got next(std::string_view& m) {
    while (true) {
      const std::string_view left = std::string_view(held_).substr(at_);
      place_ = next_;
      if (size_t n = first_in_file(left, m)) {
        at_ += n, next_ += n;
        if (!m.empty()) return Message;
        m = {};
        while (at_ == held_.size() && !over_) more();
        place_ = next_;
        return at_ == held_.size() ? End : AfterEnd;
      }
      if (over_) return left.empty() ? End : Cut;
      more();
    }
  }

 private:
  void more() {
    constexpr size_t kPiece = 1 << 18;
    held_.erase(0, at_), at_ = 0;
    const size_t had = held_.size();
    held_.resize(had + kPiece);
    const size_t got = fread(held_.data() + had, 1, kPiece, file_);
    held_.resize(had + got);
    if (got < kPiece) over_ = true;
    if (!next_ && held_.starts_with("\x1f\x8b")) packed_ = true;
    if (ferror(file_)) throw std::runtime_error("the file can not be read any further");
  }
};
}  // namespace flux::itch
