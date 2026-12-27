// OUCH 5.0, the messages that carry orders to Nasdaq and its answers back.
//
// Every message is a type letter, fields at fixed places, and then a list of options. An
// option is a length byte, a number that says which one it is, and its value. Numbers are
// big-endian. Text is padded with spaces on the right. A price is a whole number of
// ten-thousandths of a dollar. A letter means one thing from the client and another from
// the exchange, so there are two sets of messages, Inbound and Outbound.
//
// Each struct lists its fields once, with the offsets of the document. Reading, writing and
// the size all come from that list, and the compiler checks that it has no hole.
//
//     Inbound m;  Read r = read(bytes, m);      std::string out;  write(out, EnterOrder{...});
//
// read() checks the shape of a message and not what it asks for. A side of 'Q' or an order for
// no shares comes through as it is, because the exchange has to answer it with a reason.
// known() and the functions beside it tell what the document allows. unlisted() and
// inconsistent() ask all of them about a whole message.
//
// https://www.nasdaqtrader.com/content/technicalsupport/specifications/TradingProducts/OUCH5.0.pdf
// Revision 1.05 of October 7, 2025. Where it is silent or says two things, NASDAQ-ORDERS.md
// has what was chosen.
#pragma once
#include <algorithm>
#include <optional>
#include <type_traits>
#include <variant>

#include "../common.hpp"

namespace flux::ouch {
inline constexpr u32 kMaxShares = 999'999;             // In one order, and in a whole chain of replacements.
inline constexpr u64 kMaxPrice = 1'999'999'900;        // $199,999.99
inline constexpr u64 kMarketPrice = 0x7FFFFFFF;        // Not a price: "at any price". So is the next one.
inline constexpr u64 kMarketPriceToo = 2'000'000'000;  // $200,000
inline constexpr u32 kMaxExpireTime = 86'399;          // Seconds.
constexpr bool is_market(u64 price) { return price == kMarketPrice || price == kMarketPriceToo; }

// The options. It stands before the type Firm, or gcc says that one hides the other.
enum class Tag : u8 {
  SecondaryOrdRefNum = 1, Firm = 2, MinQty = 3, CustomerType = 4, MaxFloor = 5, PriceType = 6, PegOffset = 7, DiscretionPrice = 9, DiscretionPriceType = 10,
  DiscretionPegOffset = 11, PostOnly = 12, RandomReserves = 13, Route = 14, ExpireTime = 15, TradeNow = 16, HandleInst = 17, BboWeight = 18, DisplayQuantity = 22,
  DisplayPrice = 23, GroupId = 24, SharesLocated = 25, LocateBroker = 26, Side = 27, UserRefIdx = 28, AiqStrategy = 29, AiqGroupId = 30
};

// Text of a fixed size.
template <size_t N>
struct Text {
  std::array<char, N> c;
  constexpr Text() { c.fill(' '); }
  constexpr Text(std::string_view s) : Text() {
    if (s.size() > N) throw std::length_error("too long for its field");
    std::copy(s.begin(), s.end(), c.begin());
  }
  constexpr Text(const char* s) : Text(std::string_view(s)) {}
  constexpr std::string_view view() const {
    std::string_view s(c.data(), N);
    while (s.ends_with(' ')) s.remove_suffix(1);
    return s;
  }
  bool operator==(const Text&) const = default;
};
using Symbol = Text<8>;
using Firm = Text<4>;
using ClOrdId = Text<14>;

// The codes. A field can hold any other letter too, if that is what came.
enum class Side : char { Buy = 'B', Sell = 'S', SellShort = 'T', SellShortExempt = 'E' };
enum class TimeInForce : char { Day = '0', Ioc = '3', Gtx = '5', Gtt = '6', AfterHours = 'E' };  // Gtx: extended hours too. Gtt: until ExpireTime.
enum class Display : char { Visible = 'Y', Hidden = 'N', Attributable = 'A', Conformant = 'Z' };  // The last only from the exchange.
enum class Capacity : char { Agency = 'A', Principal = 'P', Riskless = 'R', Other = 'O' };
enum class YesNo : char { Yes = 'Y', No = 'N', PortDefault = ' ' };  // The last only for TradeNow, when it is left out.
enum class CrossType : char {
  Continuous = 'N', Opening = 'O', Closing = 'C', HaltIpo = 'H', Supplemental = 'S', Retail = 'R', ExtendedLife = 'E', AfterHoursClose = 'A'
};
enum class EventCode : char { StartOfDay = 'S', EndOfDay = 'E' };
enum class OrderState : char { Live = 'L', Dead = 'D' };  // Dead: accepted and canceled at once. No other message follows.
enum class BrokenReason : char { Erroneous = 'E', Consent = 'C', Supervisory = 'S', External = 'X' };
enum class RestatedReason : char { DisplayRefreshed = 'R', DisplayedPrice = 'P' };
enum class CustomerType : char { Retail = 'R', NotRetail = 'N', PortDefault = ' ' };
enum class PriceType : char { Limit = 'L', MarketPeg = 'P', MidpointPeg = 'M', PrimaryPeg = 'R', MarketMakerPeg = 'Q', Midpoint = 'm' };
enum class PostOnly : char { Yes = 'P', No = 'N' };
enum class HandleInst : char {
  None = ' ', ImbalanceOnly = 'I', RetailType1 = 'O', RetailType2 = 'T', RetailPriceImprovement = 'Q', ExtendedLifeAndContinuous = 'B', DirectListingCapitalRaise = 'D'
};
enum class BboWeight : char {
  Unspecified = ' ', UpTo0_2Percent = '0', UpTo1Percent = '1', UpTo2Percent = '2', Over2Percent = '3', SetsQbboJoinsNbbo = 'S', ImprovesNbbo = 'N'
};
// What happens when two orders of one owner meet, and how far "one owner" reaches.
enum class AiqStrategy : char {
  PortDefault = '*', Disabled = 'N',
  FirmDecrementBothNoDetails = 'Y', FirmDecrementBoth = 'D', FirmCancelOldest = 'O', FirmCancelNewest = 'W', FirmUseRemover = 'R',
  OrganizationDecrementBothNoDetails = 'y', OrganizationDecrementBoth = 'd', OrganizationCancelOldest = 'o', OrganizationCancelNewest = 'w', OrganizationUseRemover = 'r',
  AffiliateDecrementBothNoDetails = 'Z', AffiliateDecrementBoth = 'E', AffiliateCancelOldest = 'P', AffiliateCancelNewest = 'X', AffiliateUseRemover = 'S',
  AnyDecrementBothNoDetails = '0', AnyDecrementBoth = '1', AnyCancelOldest = '2', AnyCancelNewest = '4', AnyUseRemover = '5',
};
enum class CancelReason : char {
  Regulatory = 'D', Closed = 'E', PostOnlyWouldSlideNms = 'F', PostOnlyWouldSlideBook = 'G', Halted = 'H', ImmediateOrCancel = 'I', MarketCollars = 'K',
  SelfMatchPrevention = 'Q', Supervisory = 'S', Timeout = 'T', UserRequested = 'U', OpenProtection = 'X', System = 'Z', CapitalRaiseTooLarge = 'e'
};
enum class RejectReason : u16 {
  QuoteUnavailable = 0x01, DestinationClosed, InvalidDisplay, InvalidMaxFloor, InvalidPegType, FatFinger, Halted, IsoNotAllowed,
  InvalidSide = 0x09, ProcessingError, CancelPending, FirmNotAuthorized, InvalidMinQuantity, NoClosingReferencePrice, Other,
  CancelNotAllowed = 0x10, PeggingNotAllowed, CrossedMarket, InvalidQuantity, InvalidCrossOrder, ReplaceNotAllowed, RoutingNotAllowed, InvalidSymbol,
  Test = 0x18, LateLocTooAggressive, RetailNotAllowed, InvalidMidpointPostOnlyPrice, InvalidDestination, InvalidPrice, SharesExceedThreshold, ExceedsMaximumNotional,
  RiskAggregateExposure = 0x20, RiskMarketImpact, RiskRestrictedStock, RiskShortSellRestricted, RiskIsoNotAllowed, RiskExceedsAdvLimit, RiskFatFinger, RiskLocateRequired,
  RiskSymbolMessageRate = 0x28, RiskPortMessageRate, RiskDuplicateMessageRate, RiskShortSellNotAllowed, RiskMarketOrderNotAllowed, RiskPreMarketNotAllowed, RiskPostMarketNotAllowed, RiskShortSellExemptNotAllowed,
  RiskSingleOrderNotional = 0x30, RiskMaxQuantity, RegShoStateNotAvailable, RiskIpoMarketBuyNotAllowed,
  InvalidAiq = 0x40,
};
enum class Liquidity : char {
  Added = 'A', ClosingCross = 'C', RetailAddedDisplayed = 'e', HaltIpoCross = 'H', AfterHoursClosingCross = 'i', AddedHidden = 'J', RpiAdded = 'j', AddedMidpoint = 'k',
  HaltCross = 'K', ClosingCrossImbalanceOnly = 'L', OpeningCrossImbalanceOnly = 'M', RemovedMidpoint = 'm', PassiveMidpoint = 'N', MidpointExtendedLife = 'n', OpeningCross = 'O',
  RemovedPriceImprovingHidden = 'p', RetailRemovedMidpoint = 'q', Removed = 'R', RetailRemovedRpi = 'r', RetailRemovedPriceImprovingHidden = 't', AddedReserve = 'u',
  Supplemental = '0', AddedImprovesNbbo = '7', AddedSetsQbbo = '8', RpiAddedNoRpii = '1',
  PreMarketAdded = '2', PreMarketRemoved = '3', PreMarketAddedImprovesNbbo = '5', PreMarketAddedHidden = '9',
};

// What the document lists for each code.
template <class E>
constexpr bool one_of(std::string_view letters, E c) { return letters.find(char(c)) != std::string_view::npos; }
constexpr bool known(Side c) { return one_of("BSTE", c); }
constexpr bool may_enter(TimeInForce c) { return one_of("0356E", c); }
constexpr bool may_replace(TimeInForce c) { return one_of("0356", c); }
constexpr bool may_enter(Display c) { return one_of("YNA", c); }  // And replace.
constexpr bool known(Display c) { return one_of("YNAZ", c); }
constexpr bool known(Capacity c) { return one_of("APRO", c); }
constexpr bool known(YesNo c) { return one_of("YN", c); }
constexpr bool known_trade_now(YesNo c) { return one_of("YN ", c); }
constexpr bool known(CrossType c) { return one_of("NOCHSREA", c); }
constexpr bool known(EventCode c) { return one_of("SE", c); }
constexpr bool known(OrderState c) { return one_of("LD", c); }
constexpr bool known(BrokenReason c) { return one_of("ECSX", c); }
constexpr bool known(RestatedReason c) { return one_of("RP", c); }
constexpr bool known(CustomerType c) { return one_of("RN ", c); }
constexpr bool known(PriceType c) { return one_of("LPMRQm", c); }
constexpr bool known_discretion(PriceType c) { return one_of("LPMR", c); }
constexpr bool known(PostOnly c) { return one_of("PN", c); }
constexpr bool known(HandleInst c) { return one_of(" IOTQBD", c); }
constexpr bool known(BboWeight c) { return one_of(" 0123SN", c); }
constexpr bool known(AiqStrategy c) { return one_of("*NYDOWRydowrZEPXS01245", c); }
constexpr bool known(CancelReason c) { return one_of("DEFGHIKQSTUXZe", c); }
constexpr bool known(RejectReason c) { return (u16(c) >= 0x01 && u16(c) <= 0x33) || u16(c) == 0x40; }
constexpr bool known(Liquidity c) { return one_of("ACeHiJjkKLMmNnOpqRrtu07812359", c); }
constexpr bool known(const ClOrdId& id) {  // Letters, digits and spaces.
  return std::all_of(id.c.begin(), id.c.end(), [](char c) { return c == ' ' || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); });
}
// Which side an order may be changed to without losing its place. Between the three ways of selling.
constexpr bool may_modify(Side from, Side to) { return known(from) && known(to) && (from == to || (from != Side::Buy && to != Side::Buy)); }

// One field to bytes and back.
template <class T>
void put(char* to, const T& v) {
  if constexpr (requires { v.c; }) {
    memcpy(to, v.c.data(), sizeof v.c);
  } else if constexpr (std::is_enum_v<T>) {
    put(to, std::underlying_type_t<T>(v));
  } else {
    for (size_t i = 0; i < sizeof v; i++) to[i] = char(u64(v) >> 8 * (sizeof v - 1 - i));
  }
}
template <class T>
void get(const char* from, T& v) {
  if constexpr (requires { v.c; }) {
    memcpy(v.c.data(), from, sizeof v.c);
  } else if constexpr (std::is_enum_v<T>) {
    std::underlying_type_t<T> n;
    get(from, n), v = T(n);
  } else {
    u64 n = 0;
    for (size_t i = 0; i < sizeof v; i++) n = n << 8 | u8(from[i]);
    v = T(n);
  }
}

inline constexpr size_t kTags = 26, kLastTag = 30;

// The type of each option's value. `missing` is what it means to leave the option out, where the document says so.
template <Tag>
struct OptionOf { using type = void; };
template <class T>
struct Has { using type = T; };
template <class T, auto Default>
struct HasDefault { using type = T; static constexpr T missing = T(Default); };
template <class T>
struct HasSpaces { using type = T; static constexpr T missing{}; };
template <> struct OptionOf<Tag::SecondaryOrdRefNum> : Has<u64> {};
template <> struct OptionOf<Tag::Firm> : HasSpaces<Firm> {};  // The account's own firm.
template <> struct OptionOf<Tag::MinQty> : HasDefault<u32, 0> {};
template <> struct OptionOf<Tag::CustomerType> : HasDefault<CustomerType, CustomerType::PortDefault> {};
template <> struct OptionOf<Tag::MaxFloor> : HasDefault<u32, 0> {};
template <> struct OptionOf<Tag::PriceType> : HasDefault<PriceType, PriceType::Limit> {};
template <> struct OptionOf<Tag::PegOffset> : HasDefault<int32_t, 0> {};  // The two offsets are the only signed numbers.
template <> struct OptionOf<Tag::DiscretionPrice> : HasDefault<u64, 0> {};
template <> struct OptionOf<Tag::DiscretionPriceType> : HasDefault<PriceType, PriceType::Limit> {};
template <> struct OptionOf<Tag::DiscretionPegOffset> : HasDefault<int32_t, 0> {};
template <> struct OptionOf<Tag::PostOnly> : HasDefault<PostOnly, PostOnly::No> {};
template <> struct OptionOf<Tag::RandomReserves> : HasDefault<u32, 0> {};
template <> struct OptionOf<Tag::Route> : Has<Text<4>> {};
template <> struct OptionOf<Tag::ExpireTime> : HasDefault<u32, 0> {};
template <> struct OptionOf<Tag::TradeNow> : HasDefault<YesNo, YesNo::PortDefault> {};
template <> struct OptionOf<Tag::HandleInst> : HasDefault<HandleInst, HandleInst::None> {};
template <> struct OptionOf<Tag::BboWeight> : HasDefault<BboWeight, BboWeight::Unspecified> {};
template <> struct OptionOf<Tag::DisplayQuantity> : Has<u32> {};
template <> struct OptionOf<Tag::DisplayPrice> : Has<u64> {};
template <> struct OptionOf<Tag::GroupId> : HasDefault<u16, 0> {};
template <> struct OptionOf<Tag::SharesLocated> : HasDefault<YesNo, YesNo::No> {};
template <> struct OptionOf<Tag::LocateBroker> : Has<Text<4>> {};
template <> struct OptionOf<Tag::Side> : Has<Side> {};
template <> struct OptionOf<Tag::UserRefIdx> : HasDefault<u8, 0> {};  // The answers treat 0 like no channel.
template <> struct OptionOf<Tag::AiqStrategy> : HasDefault<AiqStrategy, AiqStrategy::PortDefault> {};
template <> struct OptionOf<Tag::AiqGroupId> { using type = Text<2>; static constexpr type missing{"**"}; };
template <Tag T>
using OptionType = typename OptionOf<T>::type;

inline constexpr auto kOptionSize = []<size_t... I>(std::index_sequence<I...>) {  // By number. 0 where there is no such option.
  auto size = []<class T>(Has<T>) { if constexpr (std::is_void_v<T>) return u8(0); else return u8(sizeof(T)); };
  return std::array<u8, sizeof...(I)>{size(Has<OptionType<Tag(I)>>{})...};
}(std::make_index_sequence<kLastTag + 1>{});
static_assert(std::count_if(kOptionSize.begin(), kOptionSize.end(), [](u8 n) { return n > 0; }) == kTags);

// A set of options, one bit for each.
template <class... T>
constexpr u32 tags(T... tag) { return (0u | ... | (1u << u32(tag))); }
constexpr bool is_in(u32 set, u8 tag) { return tag <= kLastTag && (set >> tag & 1); }

enum class Read : u8 {
  Ok,
  UnknownType,
  TooShort,        // It ends before its fields do.
  TooLong,         // Bytes after the end of a message that has no options.
  BadAppendage,    // The lengths in the list of options do not add up. No option can be trusted.
  // Everything but the option in question was read, so the exchange can say which order it refuses.
  // Not if it is the channel: see Options::channel_unclear.
  UnknownOption,   // It does not exist, or does not belong on this message.
  BadOption,       // It has the wrong size.
  RepeatedOption,  // It is there twice.
};

// The options of one message, in the order they have on the wire.
class Options {
  struct One {
    Tag tag{};
    std::array<char, 8> value{};
    bool operator==(const One&) const = default;
  };
  std::array<One, kTags> all_{};
  u8 count_ = 0;

  const One* find(Tag tag) const {
    for (u8 i = 0; i < count_; i++)
      if (all_[i].tag == tag) return &all_[i];
    return nullptr;
  }

 public:
  bool zero_length = false;  // No options, but their length is there and says 0. Only where the document lets both be left out.
  u16 skipped = 0;           // Options from the exchange that this program does not know. They are not written again.
  bool channel_unclear = false;  // UserRefIdx has the wrong size, or is there twice. So nobody can say which number is meant.

  u8 count() const { return count_; }
  Tag tag(u8 i) const { return all_.at(i).tag; }
  bool operator==(const Options&) const = default;

  template <Tag T>
  void set(OptionType<T> v) {
    One* one = const_cast<One*>(find(T));
    if (!one) one = &all_[count_++], one->tag = T;
    put(one->value.data(), v);
  }
  template <Tag T>
  std::optional<OptionType<T>> get() const {
    const One* one = find(T);
    if (!one) return {};
    OptionType<T> v;
    ouch::get(one->value.data(), v);
    return v;
  }
  // The value, or what leaving it out means. Does not compile where the document has no default.
  template <Tag T>
  OptionType<T> value() const { return get<T>().value_or(OptionOf<T>::missing); }

  Read read(std::string_view in, u32 allowed, bool may_be_left_out, bool from_client) {
    *this = {};
    if (in.empty() && may_be_left_out) return Read::Ok;
    if (in.size() < 2) return Read::TooShort;
    u16 length;
    ouch::get(in.data(), length);
    in.remove_prefix(2);
    if (length != in.size()) return Read::BadAppendage;
    zero_length = !length && may_be_left_out;
    for (Read found = Read::Ok;;) {  // Reads on after a bad option, but the first one is what counts.
      if (in.empty()) return found;
      const size_t n = u8(in[0]);  // Of the tag and the value.
      if (!n || n >= in.size()) return *this = {}, Read::BadAppendage;
      const u8 tag = u8(in[1]);
      const std::string_view value = in.substr(2, n - 1);
      in.remove_prefix(n + 1);
      Read bad = Read::Ok;
      if (!is_in(allowed, tag)) {
        // An order with a wish we do not understand must not be traded without it. But news from
        // the exchange is true with or without a detail that was added to it later.
        if (from_client) bad = Read::UnknownOption;
        else skipped++;
      } else if (value.size() != kOptionSize[tag]) {
        bad = Read::BadOption;
      } else if (find(Tag(tag))) {
        bad = Read::RepeatedOption;
      } else {
        One& one = all_[count_++];
        one.tag = Tag(tag);
        std::copy(value.begin(), value.end(), one.value.begin());
      }
      if (bad != Read::Ok && Tag(tag) == Tag::UserRefIdx) channel_unclear = true;
      if (found == Read::Ok) found = bad;
    }
  }
  void write(std::string& out, u32 allowed, bool may_be_left_out) const {
    if (!count_ && may_be_left_out && !zero_length) return;
    const size_t start = out.size();
    out.append(2, '\0');
    for (u8 i = 0; i < count_; i++) {
      const u8 tag = u8(all_[i].tag), size = kOptionSize[tag];
      if (!is_in(allowed, tag)) throw std::invalid_argument("option " + std::to_string(tag) + " does not belong on this message");
      out += char(size + 1), out += char(tag), out.append(all_[i].value.data(), size);
    }
    put(&out[start], u16(out.size() - start - 2));
  }
};

// Whether the length of the options may be left out together with them.
enum class Appendage : u8 { None, Always, MayBeLeftOut };

// ---- From the client ----

struct EnterOrder {
  static constexpr char kType = 'O';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::Firm, Tag::MinQty, Tag::CustomerType, Tag::MaxFloor, Tag::PriceType, Tag::PegOffset, Tag::DiscretionPrice, Tag::DiscretionPriceType,
                                       Tag::DiscretionPegOffset, Tag::PostOnly, Tag::RandomReserves, Tag::ExpireTime, Tag::TradeNow, Tag::HandleInst, Tag::GroupId,
                                       Tag::SharesLocated, Tag::LocateBroker, Tag::UserRefIdx, Tag::AiqStrategy, Tag::AiqGroupId);
  u32 user_ref_num = 0;  // From 1, always higher than the last. A lower one is taken for a repeat and ignored.
  Side side{};
  u32 quantity = 0;
  Symbol symbol;
  u64 price = 0;
  TimeInForce time_in_force{};
  Display display{};
  Capacity capacity{};
  YesNo inter_market_sweep{};
  CrossType cross_type{};
  ClOrdId cl_ord_id;
  Options options;
  static constexpr void fields(auto& m, auto f) {
    f(1, m.user_ref_num), f(5, m.side), f(6, m.quantity), f(10, m.symbol), f(18, m.price), f(26, m.time_in_force), f(27, m.display), f(28, m.capacity),
        f(29, m.inter_market_sweep), f(30, m.cross_type), f(31, m.cl_ord_id);
  }
  bool operator==(const EnterOrder&) const = default;
};
// An option that is left out here goes back to its default. It does not keep the old order's value.
struct ReplaceOrder {
  static constexpr char kType = 'U';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::MinQty, Tag::MaxFloor, Tag::PriceType, Tag::PostOnly, Tag::ExpireTime, Tag::TradeNow, Tag::HandleInst, Tag::RandomReserves, Tag::PegOffset,
                                       Tag::DiscretionPrice, Tag::DiscretionPriceType, Tag::DiscretionPegOffset, Tag::SharesLocated, Tag::LocateBroker, Tag::UserRefIdx, Tag::Side,
                                       Tag::AiqStrategy, Tag::AiqGroupId);
  u32 orig_user_ref_num = 0, user_ref_num = 0;
  u32 quantity = 0;  // Of the whole chain, with what has already traded.
  u64 price = 0;
  TimeInForce time_in_force{};
  Display display{};
  YesNo inter_market_sweep{};
  ClOrdId cl_ord_id;
  Options options;
  static constexpr void fields(auto& m, auto f) {
    f(1, m.orig_user_ref_num), f(5, m.user_ref_num), f(9, m.quantity), f(13, m.price), f(21, m.time_in_force), f(22, m.display), f(23, m.inter_market_sweep), f(24, m.cl_ord_id);
  }
  bool operator==(const ReplaceOrder&) const = default;
};
struct CancelOrder {
  static constexpr char kType = 'X';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u32 user_ref_num = 0;
  u32 quantity = 0;  // Not how many to cancel: the most that may trade in total from now on. 0 cancels all that is left.
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.user_ref_num), f(5, m.quantity); }
  bool operator==(const CancelOrder&) const = default;
};
struct ModifyOrder {
  static constexpr char kType = 'M';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx, Tag::SharesLocated, Tag::LocateBroker);
  u32 user_ref_num = 0;
  Side side{};
  u32 quantity = 0;  // As in CancelOrder.
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.user_ref_num), f(5, m.side), f(6, m.quantity); }
  bool operator==(const ModifyOrder&) const = default;
};
struct MassCancelRequest {
  static constexpr char kType = 'C';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::Side, Tag::GroupId, Tag::UserRefIdx);
  u32 user_ref_num = 0;
  Firm firm;
  Symbol symbol;  // Spaces: every symbol.
  Options options;  // Group 0 means the orders without a group. No group means all orders.
  static constexpr void fields(auto& m, auto f) { f(1, m.user_ref_num), f(5, m.firm), f(9, m.symbol); }
  bool operator==(const MassCancelRequest&) const = default;
};
struct DisableEntryRequest {
  static constexpr char kType = 'D';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u32 user_ref_num = 0;
  Firm firm;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.user_ref_num), f(5, m.firm); }
  bool operator==(const DisableEntryRequest&) const = default;
};
struct EnableEntryRequest {
  static constexpr char kType = 'E';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u32 user_ref_num = 0;
  Firm firm;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.user_ref_num), f(5, m.firm); }
  bool operator==(const EnableEntryRequest&) const = default;
};
struct AccountQueryRequest {
  static constexpr char kType = 'Q';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  Options options;
  static constexpr void fields(auto&, auto) {}
  bool operator==(const AccountQueryRequest&) const = default;
};

// ---- From the exchange. `timestamp` is in nanoseconds since midnight ----

struct SystemEvent {
  static constexpr char kType = 'S';
  static constexpr Appendage kAppendage = Appendage::None;
  u64 timestamp = 0;
  EventCode event{};
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.event); }
  bool operator==(const SystemEvent&) const = default;
};
struct Accepted {
  static constexpr char kType = 'A';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::Firm, Tag::MinQty, Tag::CustomerType, Tag::MaxFloor, Tag::PriceType, Tag::PegOffset, Tag::DiscretionPrice, Tag::DiscretionPriceType,
                                       Tag::DiscretionPegOffset, Tag::PostOnly, Tag::RandomReserves, Tag::Route, Tag::ExpireTime, Tag::TradeNow, Tag::HandleInst, Tag::BboWeight,
                                       Tag::GroupId, Tag::SharesLocated, Tag::UserRefIdx, Tag::AiqStrategy, Tag::AiqGroupId);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Side side{};
  u32 quantity = 0;
  Symbol symbol;
  u64 price = 0;  // May be better than what was entered.
  TimeInForce time_in_force{};
  Display display{};
  u64 order_reference = 0;  // The same number as in the public price feed.
  Capacity capacity{};
  YesNo inter_market_sweep{};
  CrossType cross_type{};
  OrderState state{};
  ClOrdId cl_ord_id;
  Options options;
  static constexpr void fields(auto& m, auto f) {
    f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.side), f(14, m.quantity), f(18, m.symbol), f(26, m.price), f(34, m.time_in_force), f(35, m.display), f(36, m.order_reference),
        f(44, m.capacity), f(45, m.inter_market_sweep), f(46, m.cross_type), f(47, m.state), f(48, m.cl_ord_id);
  }
  bool operator==(const Accepted&) const = default;
};
struct Replaced {
  static constexpr char kType = 'U';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::Firm, Tag::MinQty, Tag::MaxFloor, Tag::PriceType, Tag::PostOnly, Tag::ExpireTime, Tag::TradeNow, Tag::HandleInst, Tag::BboWeight,
                                       Tag::UserRefIdx, Tag::AiqStrategy, Tag::AiqGroupId);
  u64 timestamp = 0;
  u32 orig_user_ref_num = 0, user_ref_num = 0;
  Side side{};
  u32 quantity = 0;  // What can still trade. Not the number from the request, which counts what has traded.
  Symbol symbol;
  u64 price = 0;
  TimeInForce time_in_force{};
  Display display{};
  u64 order_reference = 0;
  Capacity capacity{};
  YesNo inter_market_sweep{};
  CrossType cross_type{};
  OrderState state{};
  ClOrdId cl_ord_id;
  Options options;
  static constexpr void fields(auto& m, auto f) {
    f(1, m.timestamp), f(9, m.orig_user_ref_num), f(13, m.user_ref_num), f(17, m.side), f(18, m.quantity), f(22, m.symbol), f(30, m.price), f(38, m.time_in_force), f(39, m.display),
        f(40, m.order_reference), f(48, m.capacity), f(49, m.inter_market_sweep), f(50, m.cross_type), f(51, m.state), f(52, m.cl_ord_id);
  }
  bool operator==(const Replaced&) const = default;
};
struct Canceled {
  static constexpr char kType = 'C';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  u32 quantity = 0;  // How many shares fewer. The order may still be alive.
  CancelReason reason{};
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.quantity), f(17, m.reason); }
  bool operator==(const Canceled&) const = default;
};
// Two orders of one owner met, and did not trade.
struct AiqCanceled {
  static constexpr char kType = 'D';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  u32 decrement_shares = 0;
  CancelReason reason = CancelReason::SelfMatchPrevention;  // Always.
  u32 quantity_prevented = 0;
  u64 execution_price = 0;
  Liquidity liquidity{};
  AiqStrategy strategy{};
  Options options;
  static constexpr void fields(auto& m, auto f) {
    f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.decrement_shares), f(17, m.reason), f(18, m.quantity_prevented), f(22, m.execution_price), f(30, m.liquidity), f(31, m.strategy);
  }
  bool operator==(const AiqCanceled&) const = default;
};
struct Executed {
  static constexpr char kType = 'E';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  u32 quantity = 0;
  u64 price = 0;
  Liquidity liquidity{};
  u64 match_number = 0;  // Both sides of the trade get the same one.
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.quantity), f(17, m.price), f(25, m.liquidity), f(26, m.match_number); }
  bool operator==(const Executed&) const = default;
};
struct BrokenTrade {
  static constexpr char kType = 'B';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  u64 match_number = 0;
  BrokenReason reason{};
  ClOrdId cl_ord_id;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.match_number), f(21, m.reason), f(22, m.cl_ord_id); }
  bool operator==(const BrokenTrade&) const = default;
};
struct Rejected {
  static constexpr char kType = 'J';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;  // Used up. It can not be sent again.
  RejectReason reason{};
  ClOrdId cl_ord_id;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.reason), f(15, m.cl_ord_id); }
  bool operator==(const Rejected&) const = default;
};
struct CancelPending {
  static constexpr char kType = 'P';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num); }
  bool operator==(const CancelPending&) const = default;
};
struct CancelReject {
  static constexpr char kType = 'I';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num); }
  bool operator==(const CancelReject&) const = default;
};
struct PriorityUpdate {
  static constexpr char kType = 'T';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  u64 price = 0;
  Display display{};
  u64 order_reference = 0;  // A new one.
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.price), f(21, m.display), f(22, m.order_reference); }
  bool operator==(const PriorityUpdate&) const = default;
};
struct Modified {
  static constexpr char kType = 'M';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx, Tag::SharesLocated, Tag::LocateBroker);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Side side{};
  u32 quantity = 0;  // What can still trade.
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.side), f(14, m.quantity); }
  bool operator==(const Modified&) const = default;
};
struct Restated {
  static constexpr char kType = 'R';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::DisplayQuantity, Tag::DisplayPrice, Tag::SecondaryOrdRefNum, Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  RestatedReason reason{};
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.reason); }
  bool operator==(const Restated&) const = default;
};
struct MassCancelResponse {
  static constexpr char kType = 'X';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::Side, Tag::GroupId, Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Firm firm;
  Symbol symbol;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.firm), f(17, m.symbol); }
  bool operator==(const MassCancelResponse&) const = default;
};
struct DisableEntryResponse {
  static constexpr char kType = 'G';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Firm firm;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.firm); }
  bool operator==(const DisableEntryResponse&) const = default;
};
struct EnableEntryResponse {
  static constexpr char kType = 'K';
  static constexpr Appendage kAppendage = Appendage::Always;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 user_ref_num = 0;
  Firm firm;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.user_ref_num), f(13, m.firm); }
  bool operator==(const EnableEntryResponse&) const = default;
};
struct AccountQueryResponse {
  static constexpr char kType = 'Q';
  static constexpr Appendage kAppendage = Appendage::MayBeLeftOut;
  static constexpr u32 kOptions = tags(Tag::UserRefIdx);
  u64 timestamp = 0;
  u32 next_user_ref_num = 0;
  Options options;
  static constexpr void fields(auto& m, auto f) { f(1, m.timestamp), f(9, m.next_user_ref_num); }
  bool operator==(const AccountQueryResponse&) const = default;
};

using Inbound = std::variant<EnterOrder, ReplaceOrder, CancelOrder, ModifyOrder, MassCancelRequest, DisableEntryRequest, EnableEntryRequest, AccountQueryRequest>;
using Outbound = std::variant<SystemEvent, Accepted, Replaced, Canceled, AiqCanceled, Executed, BrokenTrade, Rejected, CancelPending, CancelReject, PriorityUpdate, Modified, Restated,
                              MassCancelResponse, DisableEntryResponse, EnableEntryResponse, AccountQueryResponse>;
template <class M>
inline constexpr bool kFromClient = requires { Inbound(std::in_place_type<M>); };

// The bytes before the options.
template <class M>
inline constexpr size_t kFixed = [] {
  M m;
  size_t end = 1;
  M::fields(m, [&](size_t at, auto& v) {
    if (at != end) throw "this offset is not where the last field ended";  // So it does not compile.
    end += sizeof v;
  });
  return end;
}();

template <class M>
Read read_one(std::string_view in, M& m) {
  m = {};
  if (in.size() < kFixed<M>) return Read::TooShort;
  M::fields(m, [&](size_t at, auto& v) { get(in.data() + at, v); });
  in.remove_prefix(kFixed<M>);
  if constexpr (M::kAppendage == Appendage::None) return in.empty() ? Read::Ok : Read::TooLong;
  else return m.options.read(in, M::kOptions, M::kAppendage == Appendage::MayBeLeftOut, kFromClient<M>);
}
// One whole message, as the layer below handed it over. Any bytes are safe.
template <class... M>
Read read(std::string_view in, std::variant<M...>& out) {
  Read r = in.empty() ? Read::TooShort : Read::UnknownType;
  if (!in.empty()) (void)((in[0] == M::kType && (r = read_one(in, out.template emplace<M>()), true)) || ...);
  return r;
}
// Adds one message to the end. Throws if an option does not belong on it.
template <class M>
  requires requires { M::kType; }
void write(std::string& out, const M& m) {
  const size_t start = out.size();
  out.append(kFixed<M>, M::kType);
  M::fields(m, [&](size_t at, const auto& v) { put(&out[start + at], v); });
  if constexpr (M::kAppendage != Appendage::None) m.options.write(out, M::kOptions, M::kAppendage == Appendage::MayBeLeftOut);
}
template <class... M>
void write(std::string& out, const std::variant<M...>& any) {
  std::visit([&](const auto& m) { write(out, m); }, any);
}

// ---- What the document allows ----

constexpr bool known_price(u64 p) { return p <= kMaxPrice || is_market(p); }
template <size_t N>
constexpr bool tidy(const Text<N>& t) {  // Printable ASCII from the left, then spaces.
  return (t.c[0] != ' ' || t.view().empty()) && std::all_of(t.c.begin(), t.c.end(), [](char c) { return c >= ' ' && c <= '~'; });
}
constexpr bool known_firm(const Firm& f) { return tidy(f) && std::none_of(f.c.begin(), f.c.end(), [](char c) { return c >= 'a' && c <= 'z'; }); }

inline const char* unlisted(const Options& o) {
  auto fine = [](const auto& v, auto ok) { return !v || ok(*v); };
  auto listed = [](auto c) { return known(c); };
  auto text = [](const auto& t) { return tidy(t); };
  auto price = [](u64 p) { return p <= kMaxPrice; };
  if (!fine(o.get<Tag::Firm>(), known_firm)) return "Firm";
  if (!fine(o.get<Tag::CustomerType>(), listed)) return "CustomerType";
  if (!fine(o.get<Tag::PriceType>(), listed)) return "PriceType";
  if (!fine(o.get<Tag::DiscretionPrice>(), price)) return "DiscretionPrice";
  if (!fine(o.get<Tag::DiscretionPriceType>(), known_discretion)) return "DiscretionPriceType";
  if (!fine(o.get<Tag::PostOnly>(), listed)) return "PostOnly";
  if (!fine(o.get<Tag::Route>(), text)) return "Route";
  if (!fine(o.get<Tag::ExpireTime>(), [](u32 s) { return s <= kMaxExpireTime; })) return "ExpireTime";
  if (!fine(o.get<Tag::TradeNow>(), known_trade_now)) return "TradeNow";
  if (!fine(o.get<Tag::HandleInst>(), listed)) return "HandleInst";
  if (!fine(o.get<Tag::BboWeight>(), listed)) return "BBO weight";
  if (!fine(o.get<Tag::DisplayPrice>(), price)) return "DisplayPrice";
  if (!fine(o.get<Tag::SharesLocated>(), listed)) return "SharesLocated";
  if (!fine(o.get<Tag::LocateBroker>(), text)) return "LocateBroker";
  if (!fine(o.get<Tag::Side>(), listed)) return "Side";
  if (!fine(o.get<Tag::AiqStrategy>(), listed)) return "AIQ strategy";
  return fine(o.get<Tag::AiqGroupId>(), text) ? nullptr : "AIQ group";
}
// The first field with a value that the document does not allow there, or nullptr. For a message that read() took.
template <class M>
  requires requires { M::kType; }
const char* unlisted(const M& m) {
  constexpr bool enter = std::is_same_v<M, EnterOrder>, replace = std::is_same_v<M, ReplaceOrder>;
  if constexpr (requires { m.orig_user_ref_num; }) if (!m.orig_user_ref_num) return "old UserRefNum";
  if constexpr (requires { m.user_ref_num; }) if (!m.user_ref_num) return "UserRefNum";
  if constexpr (requires { m.next_user_ref_num; }) if (!m.next_user_ref_num) return "next UserRefNum";
  if constexpr (requires { m.side; }) if (!known(m.side)) return "side";
  if constexpr (enter || replace) if (!m.quantity || m.quantity > kMaxShares) return "quantity";
  if constexpr (requires { m.firm; }) if (!known_firm(m.firm)) return "firm";
  if constexpr (requires { m.symbol; }) if (!tidy(m.symbol)) return "symbol";
  if constexpr (std::is_same_v<M, Executed>) { if (m.price > kMaxPrice) return "price"; }
  else if constexpr (requires { m.price; }) if (!known_price(m.price)) return "price";
  if constexpr (requires { m.execution_price; }) if (m.execution_price > kMaxPrice) return "execution price";
  if constexpr (requires { m.time_in_force; }) if (replace ? !may_replace(m.time_in_force) : !may_enter(m.time_in_force)) return "time in force";
  if constexpr (std::is_same_v<M, PriorityUpdate>) { if (m.display != Display::Visible) return "display"; }  // The only one that is listed there.
  else if constexpr (requires { m.display; }) if (enter || replace ? !may_enter(m.display) : !known(m.display)) return "display";
  if constexpr (requires { m.capacity; }) if (!known(m.capacity)) return "capacity";
  if constexpr (requires { m.inter_market_sweep; }) if (!known(m.inter_market_sweep)) return "sweep";
  if constexpr (requires { m.cross_type; }) if (!known(m.cross_type)) return "cross type";
  if constexpr (requires { m.state; }) if (!known(m.state)) return "order state";
  if constexpr (requires { m.event; }) if (!known(m.event)) return "event";
  if constexpr (std::is_same_v<M, AiqCanceled>) { if (m.reason != CancelReason::SelfMatchPrevention) return "reason"; }
  else if constexpr (requires { m.reason; }) if (!known(m.reason)) return "reason";
  if constexpr (requires { m.liquidity; }) if (!known(m.liquidity)) return "liquidity";
  if constexpr (requires { m.strategy; }) if (!known(m.strategy)) return "AIQ strategy";
  if constexpr (requires { m.cl_ord_id; }) if (!known(m.cl_ord_id)) return "ClOrdID";
  if constexpr (requires { m.options; }) return unlisted(m.options);
  else return nullptr;
}
// The special handling belongs to certain crosses. None goes with all of them.
constexpr bool fits(HandleInst h, CrossType c) {
  switch (h) {
    case HandleInst::ImbalanceOnly: return c == CrossType::Opening || c == CrossType::Closing;
    case HandleInst::RetailType1:
    case HandleInst::RetailType2:
    case HandleInst::RetailPriceImprovement: return c == CrossType::Retail;
    case HandleInst::ExtendedLifeAndContinuous: return c == CrossType::ExtendedLife;
    case HandleInst::DirectListingCapitalRaise: return c == CrossType::HaltIpo;
    default: return true;
  }
}
// Fields that are fine by themselves and do not go together, by the text around the tables. Or nullptr.
template <class M>
  requires requires { M::kType; }
const char* inconsistent(const M& m) {
  if constexpr (requires { m.timestamp; }) if (m.timestamp >= 86'400'000'000'000) return "a time after midnight";
  if constexpr (std::is_same_v<M, EnterOrder> || std::is_same_v<M, ReplaceOrder>)
    if (m.time_in_force == TimeInForce::Gtt && !m.options.template value<Tag::ExpireTime>()) return "until a time, but no ExpireTime";
  if constexpr (requires { m.cross_type; }) if (!fits(m.options.template value<Tag::HandleInst>(), m.cross_type)) return "HandleInst for another cross type";
  // Where the exchange may leave the options out, it does so unless the request had a channel.
  if constexpr (!kFromClient<M> && M::kAppendage == Appendage::MayBeLeftOut)
    if ((m.options.count() || m.options.zero_length) && !m.options.template value<Tag::UserRefIdx>() && !(std::is_same_v<M, Modified> && m.options.count()))
      return "options without a UserRefIdx";
  return nullptr;
}
}  // namespace flux::ouch
