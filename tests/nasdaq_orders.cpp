// Nasdaq's order entry: OUCH 5.0 messages, and SoupBinTCP 3.00 under them.
// The bytes below were typed by hand from the documents, field by field.
#include <algorithm>
#include <map>
#include <random>

#include "fuzz_ouch.hpp"
#include "nasdaq/ouch.hpp"
#include "nasdaq/soup.hpp"
using namespace flux;
using ouch::Read, ouch::Tag, ouch::Inbound, ouch::Outbound, ouch::Options;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
// "'O' 0001" is the letter O and two bytes. Spaces outside of quotes mean nothing.
std::string bytes(std::string_view text) {
  std::string out, digits;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == '\'') {
      const size_t end = text.find('\'', i + 1);
      out += text.substr(i + 1, end - i - 1), i = end;
    } else if (text[i] != ' ') {
      digits += text[i];
      if (digits.size() == 2) out += char(std::stoi(digits, nullptr, 16)), digits.clear();
    }
  }
  if (!digits.empty()) throw std::invalid_argument("half a byte in " + std::string(text));
  return out;
}
bool throws(auto f) {
  try {
    f();
  } catch (const std::logic_error&) {
    return true;
  }
  return false;
}
template <Tag T>
Options with(ouch::OptionType<T> v) {
  Options o;
  o.set<T>(v);
  return o;
}

constexpr u64 kOpen = 34'200'000'000'000;  // 9:30:00 in nanoseconds since midnight, 00001F1ACED9F000.
// One message of each kind.
std::vector<std::pair<std::string, Inbound>> inbound() {
  using namespace ouch;
  Options many;
  many.set<Tag::FirmName>("NSDQ"), many.set<Tag::PegOffset>(-100), many.set<Tag::UserRefIdx>(3), many.set<Tag::DiscretionPrice>(1'502'500);
  Options group;
  group.set<Tag::Side>(Side::SellShort), group.set<Tag::GroupId>(258);
  Options located;
  located.set<Tag::SharesLocated>(YesNo::Yes), located.set<Tag::LocateBroker>("ABC");
  Options zero;
  zero.zero_length = true;
  return {
      //         ref      side quantity symbol     price            tif display capacity sweep cross ClOrdID          no options
      {bytes("'O' 00000001 'B' 00000064 'AAPL    ' 000000000016ED24 '0' 'Y' 'A' 'N' 'N' 'order-1       ' 0000"),
       EnterOrder{1, Side::Buy, 100, "AAPL", 1'502'500, TimeInForce::Day, Display::Visible, Capacity::Agency, YesNo::No, CrossType::Continuous, "order-1", {}}},
      //                                     market price                                              24 bytes: Firm           PegOffset     UserRefIdx DiscretionPrice
      {bytes("'O' FFFFFFFF 'E' 000F423F 'ZVZZT   ' 000000007FFFFFFF 'E' 'A' 'O' 'Y' 'C' 'ABCDEFGHIJKLMN' 0019 05 02 'NSDQ' 05 07 FFFFFF9C 02 1C 03 09 09 000000000016ED24"),
       EnterOrder{0xFFFFFFFF, Side::SellShortExempt, 999'999, "ZVZZT", kMarketPrice, TimeInForce::AfterHours, Display::Attributable, Capacity::Other, YesNo::Yes, CrossType::Closing,
                  "ABCDEFGHIJKLMN", many}},
      {bytes("'U' 00000001 00000002 000001F4 000000007735939C '3' 'N' 'Y' 'order-2       ' 0003 02 1D '*'"),
       ReplaceOrder{1, 2, 500, 1'999'999'900, TimeInForce::Ioc, Display::Hidden, YesNo::Yes, "order-2", with<Tag::AiqStrategy>(AiqStrategy::PortDefault)}},
      {bytes("'X' 00000002 00000000"), CancelOrder{2, 0, {}}},
      {bytes("'X' 00000002 00000032 0000"), CancelOrder{2, 50, zero}},
      {bytes("'X' 00000002 00000032 0003 02 1C FF"), CancelOrder{2, 50, with<Tag::UserRefIdx>(255)}},
      {bytes("'M' 00000003 'S' 0000000A 0009 02 19 'Y' 05 1A 'ABC '"), ModifyOrder{3, Side::Sell, 10, located}},
      {bytes("'C' 00000004 'NSDQ' '        ' 0007 02 1B 'T' 03 18 0102"), MassCancelRequest{4, "NSDQ", "", group}},
      {bytes("'D' 00000005 'NSDQ' 0000"), DisableEntryRequest{5, "NSDQ", {}}},
      {bytes("'E' 00000006 'NSDQ' 0003 02 1C 01"), EnableEntryRequest{6, "NSDQ", with<Tag::UserRefIdx>(1)}},
      {bytes("'Q'"), AccountQueryRequest{}},
      {bytes("'Q' 0003 02 1C 07"), AccountQueryRequest{with<Tag::UserRefIdx>(7)}},
  };
}
std::vector<std::pair<std::string, Outbound>> outbound() {
  using namespace ouch;
  Options shown;
  shown.set<Tag::DisplayQuantity>(100), shown.set<Tag::DisplayPrice>(1'500'000), shown.set<Tag::SecondaryOrdRefNum>(0x1122334455667788);
  return {
      {bytes("'S' 00001F1ACED9F000 'S'"), SystemEvent{kOpen, EventCode::StartOfDay}},
      //      time             ref      side quantity symbol     price            tif display order reference   capacity sweep cross state ClOrdID
      {bytes("'A' 00001F1ACED9F000 00000001 'B' 00000064 'AAPL    ' 000000000016ED24 '6' 'Z' 0102030405060708 'P' 'N' 'O' 'L' 'order-1       ' 0009 05 0F 0001517F 02 12 'S'"),
       [] {
         Accepted a{kOpen, 1, Side::Buy, 100, "AAPL", 1'502'500, TimeInForce::Gtt, Display::Conformant, 0x0102030405060708, Capacity::Principal, YesNo::No, CrossType::Opening, OrderState::Live, "order-1", {}};
         a.options.set<Tag::ExpireTime>(86'399), a.options.set<Tag::BboWeight>(BboWeight::SetsQbboJoinsNbbo);
         return a;
       }()},
      {bytes("'U' 00001F1ACED9F000 00000001 00000002 'S' 00000190 'AAPL    ' 000000000016E360 '5' 'Y' 0000000000000009 'R' 'N' 'N' 'D' 'order-2       ' 0000"),
       Replaced{kOpen, 1, 2, Side::Sell, 400, "AAPL", 1'500'000, TimeInForce::Gtx, Display::Visible, 9, Capacity::Riskless, YesNo::No, CrossType::Continuous, OrderState::Dead, "order-2", {}}},
      {bytes("'C' 00001F1ACED9F000 00000002 00000190 'U'"), Canceled{kOpen, 2, 400, CancelReason::UserRequested, {}}},
      {bytes("'D' 00001F1ACED9F000 00000002 00000190 'Q' 00000064 000000000016E360 'R' 'd'"),
       AiqCanceled{kOpen, 2, 400, CancelReason::SelfMatchPrevention, 100, 1'500'000, Liquidity::Removed, AiqStrategy::OrganizationDecrementBoth, {}}},
      {bytes("'E' 00001F1ACED9F000 00000002 00000064 000000000016E360 'k' 00000000000F4240 0000"),
       Executed{kOpen, 2, 100, 1'500'000, Liquidity::AddedMidpoint, 1'000'000, {}}},
      {bytes("'B' 00001F1ACED9F000 00000002 00000000000F4240 'C' 'order-2       '"), BrokenTrade{kOpen, 2, 1'000'000, BrokenReason::Consent, "order-2", {}}},
      {bytes("'J' 00001F1ACED9F000 00000003 0013 'order-3       ' 0003 02 1C 02"), Rejected{kOpen, 3, RejectReason::InvalidQuantity, "order-3", with<Tag::UserRefIdx>(2)}},
      {bytes("'P' 00001F1ACED9F000 00000004"), CancelPending{kOpen, 4, {}}},
      {bytes("'I' 00001F1ACED9F000 00000004"), CancelReject{kOpen, 4, {}}},
      {bytes("'T' 00001F1ACED9F000 00000005 000000000016E360 'Y' 000000000000000A"), PriorityUpdate{kOpen, 5, 1'500'000, Display::Visible, 10, {}}},
      {bytes("'M' 00001F1ACED9F000 00000005 'E' 0000000A 0003 02 1C 02"), Modified{kOpen, 5, Side::SellShortExempt, 10, with<Tag::UserRefIdx>(2)}},
      {bytes("'R' 00001F1ACED9F000 00000005 'R' 001A 05 16 00000064 09 17 000000000016E360 09 01 1122334455667788"), Restated{kOpen, 5, RestatedReason::DisplayRefreshed, shown}},
      {bytes("'X' 00001F1ACED9F000 00000004 'NSDQ' 'AAPL    ' 0003 02 1B 'B'"), MassCancelResponse{kOpen, 4, "NSDQ", "AAPL", with<Tag::Side>(Side::Buy)}},
      {bytes("'G' 00001F1ACED9F000 00000005 'NSDQ' 0000"), DisableEntryResponse{kOpen, 5, "NSDQ", {}}},
      {bytes("'K' 00001F1ACED9F000 00000006 'NSDQ' 0000"), EnableEntryResponse{kOpen, 6, "NSDQ", {}}},
      {bytes("'Q' 00001F1ACED9F000 00000007"), AccountQueryResponse{kOpen, 7, {}}},
  };
}
template <class V>
int same_bytes(const std::vector<std::pair<std::string, V>>& all) {
  std::set<size_t> kinds;
  for (auto& [want, message] : all) {
    kinds.insert(message.index());
    std::string wrote = "before";  // It adds to what is there.
    ouch::write(wrote, message);
    CHECK(wrote == "before" + want);
    V got;
    CHECK(ouch::read(want, got) == Read::Ok && got == message);
  }
  CHECK(kinds.size() == std::variant_size_v<V>);  // No kind was forgotten.
  return 0;
}
int bytes_by_hand() { return same_bytes(inbound()) || same_bytes(outbound()); }

// Every option by hand, on a message that it belongs on.
int options_by_hand() {
  using namespace ouch;
  std::map<int, std::string> seen;
  auto check = [&]<Tag T, class M>(std::type_identity<M>, std::string_view want, OptionType<T> v) {
    M m;
    m.options = with<T>(v);
    std::string out, element = bytes(want);
    write(out, m);
    seen[int(T)] = element;
    std::conditional_t<kFromClient<M>, Inbound, Outbound> back;
    return out.ends_with(std::string{0, char(element.size())} + element) && read(out, back) == Read::Ok && std::get<M>(back).options.template get<T>() == v;
  };
  const std::type_identity<EnterOrder> enter;
  const std::type_identity<Accepted> accepted;
  const std::type_identity<Restated> restated;
  const std::type_identity<MassCancelRequest> mass;
  CHECK(check.operator()<Tag::SecondaryOrdRefNum>(restated, "09 01 0000000000000102", 258));
  CHECK(check.operator()<Tag::FirmName>(enter, "05 02 'AB  '", "AB"));
  CHECK(check.operator()<Tag::MinQty>(enter, "05 03 00000064", 100));
  CHECK(check.operator()<Tag::CustomerType>(enter, "02 04 'R'", CustomerType::Retail));
  CHECK(check.operator()<Tag::MaxFloor>(enter, "05 05 000000C8", 200));
  CHECK(check.operator()<Tag::PriceType>(enter, "02 06 'M'", PriceType::MidpointPeg));
  CHECK(check.operator()<Tag::PegOffset>(enter, "05 07 FFFFFFFF", -1));
  CHECK(check.operator()<Tag::DiscretionPrice>(enter, "09 09 000000000016E360", 1'500'000));
  CHECK(check.operator()<Tag::DiscretionPriceType>(enter, "02 0A 'R'", PriceType::PrimaryPeg));
  CHECK(check.operator()<Tag::DiscretionPegOffset>(enter, "05 0B 00000064", 100));
  CHECK(check.operator()<Tag::PostOnly>(enter, "02 0C 'P'", PostOnly::Yes));
  CHECK(check.operator()<Tag::RandomReserves>(enter, "05 0D 0000000A", 10));
  CHECK(check.operator()<Tag::Route>(accepted, "05 0E 'SCAN'", "SCAN"));
  CHECK(check.operator()<Tag::ExpireTime>(enter, "05 0F 0000003C", 60));
  CHECK(check.operator()<Tag::TradeNow>(enter, "02 10 'Y'", YesNo::Yes));
  CHECK(check.operator()<Tag::HandleInst>(enter, "02 11 'I'", HandleInst::ImbalanceOnly));
  CHECK(check.operator()<Tag::BboWeight>(accepted, "02 12 '3'", BboWeight::Over2Percent));
  CHECK(check.operator()<Tag::DisplayQuantity>(restated, "05 16 00000064", 100));
  CHECK(check.operator()<Tag::DisplayPrice>(restated, "09 17 000000000016E360", 1'500'000));
  CHECK(check.operator()<Tag::GroupId>(enter, "03 18 FFFE", 65'534));
  CHECK(check.operator()<Tag::SharesLocated>(enter, "02 19 'Y'", YesNo::Yes));
  CHECK(check.operator()<Tag::LocateBroker>(enter, "05 1A 'BRKR'", "BRKR"));
  CHECK(check.operator()<Tag::Side>(mass, "02 1B 'S'", Side::Sell));
  CHECK(check.operator()<Tag::UserRefIdx>(enter, "02 1C C8", 200));
  CHECK(check.operator()<Tag::AiqStrategy>(enter, "02 1D 'o'", AiqStrategy::OrganizationCancelOldest));
  CHECK(check.operator()<Tag::AiqGroupId>(enter, "03 1E 'A1'", "A1"));
  CHECK(seen.size() == kTags);
  for (int tag = 0; tag < 256; tag++) CHECK(seen.contains(tag) == (slow::option_size(tag) > 0) && (!seen.contains(tag) || seen[tag].size() == slow::option_size(tag) + 2));

  // What it means to leave one out.
  const Options none;
  CHECK(none.value<Tag::FirmName>() == Firm("    ") && none.value<Tag::MinQty>() == 0 && none.value<Tag::CustomerType>() == CustomerType(' ') && none.value<Tag::MaxFloor>() == 0);
  CHECK(none.value<Tag::PriceType>() == PriceType('L') && none.value<Tag::PegOffset>() == 0 && none.value<Tag::DiscretionPrice>() == 0 && none.value<Tag::DiscretionPriceType>() == PriceType('L'));
  CHECK(none.value<Tag::DiscretionPegOffset>() == 0 && none.value<Tag::PostOnly>() == PostOnly('N') && none.value<Tag::RandomReserves>() == 0 && none.value<Tag::ExpireTime>() == 0);
  CHECK(none.value<Tag::TradeNow>() == YesNo(' ') && none.value<Tag::HandleInst>() == HandleInst(' ') && none.value<Tag::BboWeight>() == BboWeight(' ') && none.value<Tag::GroupId>() == 0);
  CHECK(none.value<Tag::SharesLocated>() == YesNo('N') && none.value<Tag::AiqStrategy>() == AiqStrategy('*') && none.value<Tag::AiqGroupId>() == Text<2>("**"));

  // Set twice is the last one, once. And one that does not belong is not written.
  EnterOrder m;
  m.options.set<Tag::MinQty>(1), m.options.set<Tag::MinQty>(2);
  CHECK(m.options.count() == 1 && m.options.get<Tag::MinQty>() == 2u && !m.options.get<Tag::Side>());
  m.options.set<Tag::Side>(Side::Buy);
  CHECK(throws([&] { std::string out; write(out, m); }));
  return 0;
}

// Read, and checked against the slow reader. If it is good, written again it has to be the same bytes.
int agrees(bool from_client, std::string_view text) {
  const std::vector<char> exact(text.begin(), text.end());  // Of its own size, so that a sanitizer notices one byte too far.
  const std::string_view in(exact.data(), exact.size());
  const auto [want, skipped] = slow::check(from_client, in);
  auto run = [&](auto any) {
    CHECK(ouch::read(in, any) == want);
    if (want != Read::Ok) return 0;
    int missed = 0;
    std::visit([&](auto& m) { if constexpr (requires { m.options; }) missed = m.options.skipped; }, any);
    CHECK(missed == skipped);
    std::string out;
    ouch::write(out, any);
    CHECK(skipped ? out.size() < in.size() : out == in);
    return 0;
  };
  return from_client ? run(Inbound{}) : run(Outbound{});
}
std::string noise(std::mt19937_64& rnd, size_t n) {
  std::string s;
  while (n--) s += char(rnd());
  return s;
}
std::string element(int tag, std::string_view value) { return std::string{char(value.size() + 1), char(tag)}.append(value); }
std::string list(std::string_view elements) { return std::string{char(elements.size() >> 8), char(elements.size())}.append(elements); }

// Every kind with every byte of its fields at random, and any of its options in any order.
int written_and_read_again() {
  std::mt19937_64 rnd(1);
  for (auto& m : slow::kMessages)
    for (int i = 0; i < 2000; i++) {
      std::string all = m.type + noise(rnd, m.fixed - 1), options;
      std::vector<int> tag(m.tag.begin(), m.tag.end());
      std::shuffle(tag.begin(), tag.end(), rnd);
      tag.resize(i ? rnd() % (tag.size() + 1) : tag.size());
      for (int t : tag) options += element(t, noise(rnd, slow::option_size(t)));
      if (m.options == '+' || (m.options == '?' && (rnd() % 2 || !options.empty()))) all += list(options);
      CHECK(slow::check(m.from_client, all).first == Read::Ok);
      CHECK(!agrees(m.from_client, all));
    }
  return 0;
}
int cut_at_every_length() {
  std::vector<std::pair<bool, std::string>> all;
  for (auto& [text, m] : inbound()) all.push_back({true, text});
  for (auto& [text, m] : outbound()) all.push_back({false, text});
  for (auto& [from_client, text] : all) {
    const slow::Message& m = *slow::find(from_client, text[0]);
    for (size_t n = 0; n < text.size(); n++) {
      CHECK(!agrees(from_client, text.substr(0, n)));
      Inbound in;
      Outbound out;
      const Read r = from_client ? ouch::read(std::string_view(text).substr(0, n), in) : ouch::read(std::string_view(text).substr(0, n), out);
      CHECK((r == Read::Ok) == (m.options == '?' && n == m.fixed));  // Only a cut that takes away all the options leaves a message.
    }
    CHECK(!agrees(from_client, text + '\0'));
  }
  return 0;
}
int unknown_types_and_tags() {
  std::mt19937_64 rnd(2);
  int types = 0;
  for (int from_client = 0; from_client < 2; from_client++)
    for (int type = 0; type < 256; type++) {
      types += slow::find(from_client, char(type)) != nullptr;
      for (size_t n : {0, 1, 10, 50, 100}) CHECK(!agrees(from_client, char(type) + noise(rnd, n)));
    }
  CHECK(types == 25);
  for (auto& m : slow::kMessages) {
    const std::string start = m.type + noise(rnd, m.fixed - 1);
    CHECK(!agrees(m.from_client, start + list("") + element(28, "\1")));  // More options than the length says.
    for (int tag = 0; tag < 256; tag++) {
      const size_t right = slow::option_size(tag);
      for (size_t n = 0; n < 12; n++) CHECK(!agrees(m.from_client, start + list(element(tag, noise(rnd, n)))));  // Every size, right or wrong.
      CHECK(!agrees(m.from_client, start + list(element(tag, noise(rnd, 254)))));                                 // As long as one can be.
      const std::string one = element(tag, noise(rnd, right));
      CHECK(!agrees(m.from_client, start + list(one + one)));
      CHECK(!agrees(m.from_client, start + list(one + element(28, "\1") + one)));
      CHECK(!agrees(m.from_client, start + list(one + '\0')));  // An option of no length, which would never end.
      CHECK(!agrees(m.from_client, start + list(one + '\1')));  // One that ends before its tag.
    }
  }
  // An order with an option that nobody knows can still be named in the answer.
  Inbound order;
  std::string text = bytes("'O' 00000009 'B' 00000064 'AAPL    ' 000000000016ED24 '0' 'Y' 'A' 'N' 'N' 'order-9       '") + list(element(99, "?") + element(28, "\5"));
  CHECK(ouch::read(text, order) == Read::UnknownOption);
  auto& o = std::get<ouch::EnterOrder>(order);
  CHECK(o.user_ref_num == 9 && o.cl_ord_id == ouch::ClOrdId("order-9") && o.options.get<Tag::UserRefIdx>() == 5);
  // A trade with one is still a trade.
  Outbound trade;
  text = bytes("'E' 00001F1ACED9F000 00000002 00000064 000000000016E360 'k' 00000000000F4240") + list(element(99, "?") + element(28, "\5"));
  CHECK(ouch::read(text, trade) == Read::Ok);
  auto& e = std::get<ouch::Executed>(trade);
  CHECK(e.quantity == 100 && e.options.skipped == 1 && e.options.get<Tag::UserRefIdx>() == 5);
  return 0;
}

// Each list of codes, typed again from the document. No other letter may pass.
template <class E>
bool exactly(std::string_view letters, bool (*allowed)(E)) {
  for (int c = 0; c < 256; c++)
    if (allowed(E(char(c))) != (c && letters.find(char(c)) != std::string_view::npos)) return false;
  return true;
}
int codes() {
  using namespace ouch;
  CHECK(exactly<Side>("BSTE", known) && exactly<TimeInForce>("0356E", may_enter) && exactly<TimeInForce>("0356", may_replace));
  CHECK(exactly<Display>("YNA", may_enter) && exactly<Display>("YNAZ", known) && exactly<Capacity>("APRO", known) && exactly<YesNo>("YN", known) && exactly<YesNo>("YN ", known_trade_now));
  CHECK(exactly<CrossType>("NOCHSREA", known) && exactly<EventCode>("SE", known) && exactly<OrderState>("LD", known) && exactly<BrokenReason>("ECSX", known) && exactly<RestatedReason>("RP", known));
  CHECK(exactly<CustomerType>("RN ", known) && exactly<PriceType>("LPMRQm", known) && exactly<PriceType>("LPMR", known_discretion) && exactly<PostOnly>("PN", known));
  CHECK(exactly<HandleInst>("IOTQBD ", known) && exactly<BboWeight>("0123 SN", known) && exactly<AiqStrategy>("*NYDOWRydowrZEPXS01245", known));
  CHECK(exactly<CancelReason>("DEFGHIKQSTUXZe", known) && exactly<Liquidity>("ACeHiJjkKLMmNnOpqRrtu07812359", known));
  int reasons = 0;
  for (int r = 0; r < 65536; r++) reasons += known(RejectReason(r));
  CHECK(reasons == 52 && !known(RejectReason(0)) && !known(RejectReason(0x34)) && !known(RejectReason(0x3F)) && known(RejectReason(0x40)));
  // Names in the middle of the rows of reject reasons that are only counted from the left.
  CHECK(u16(RejectReason::IsoNotAllowed) == 0x08 && u16(RejectReason::Other) == 0x0F && u16(RejectReason::InvalidQuantity) == 0x13 && u16(RejectReason::InvalidSymbol) == 0x17);
  CHECK(u16(RejectReason::ExceedsMaximumNotional) == 0x1F && u16(RejectReason::RiskLocateRequired) == 0x27 && u16(RejectReason::RiskShortSellExemptNotAllowed) == 0x2F);
  CHECK(u16(RejectReason::RiskIpoMarketBuyNotAllowed) == 0x33 && u16(RejectReason::InvalidPrice) == 0x1D && u16(RejectReason::RiskMarketOrderNotAllowed) == 0x2C);
  CHECK(known(ClOrdId("Ab 09")) && !known(ClOrdId("a-b")) && !known(ClOrdId(std::string_view("\0", 1))));
  CHECK(may_modify(Side::Sell, Side::SellShort) && may_modify(Side::SellShortExempt, Side::Sell) && !may_modify(Side::Buy, Side::Sell) && !may_modify(Side::Sell, Side::Buy) && !may_modify(Side('x'), Side('x')));
  // What goes together, on whole messages. tests/nasdaq_mirror.py tries every code of every message.
  EnterOrder o{1, Side::Buy, 100, "AAPL", 1'500'000, TimeInForce::Day, Display::Visible, Capacity::Agency, YesNo::No, CrossType::Continuous, "a", {}};
  auto but = [&](auto change) { EnterOrder other = o; change(other); return other; };
  CHECK(!unlisted(o) && !inconsistent(o));
  CHECK(unlisted(but([](auto& m) { m.user_ref_num = 0; })) && unlisted(but([](auto& m) { m.quantity = 1'000'000; })) && unlisted(but([](auto& m) { m.quantity = 0; })));
  CHECK(unlisted(but([](auto& m) { m.price = kMaxPrice + 1; })) && !unlisted(but([](auto& m) { m.price = kMarketPrice; })) && unlisted(but([](auto& m) { m.symbol = " AAPL"; })));
  CHECK(unlisted(but([](auto& m) { m.options.template set<Tag::FirmName>("nsdq"); })) && unlisted(but([](auto& m) { m.options.template set<Tag::ExpireTime>(86'400); })));
  CHECK(inconsistent(but([](auto& m) { m.time_in_force = TimeInForce::Gtt; })) && inconsistent(but([](auto& m) { m.time_in_force = TimeInForce::Gtt, m.options.template set<Tag::ExpireTime>(0); })));
  CHECK(!inconsistent(but([](auto& m) { m.time_in_force = TimeInForce::Gtt, m.options.template set<Tag::ExpireTime>(60); })));
  for (char h : std::string_view(" IOTQBD"))
    for (char c : std::string_view("NOCHSREA")) {
      const std::string_view right = h == 'I' ? "OC" : h == 'B' ? "E" : h == 'D' ? "H" : h == ' ' ? "NOCHSREA" : "R";
      CHECK(!inconsistent(but([&](auto& m) { m.cross_type = CrossType(c), m.options.template set<Tag::HandleInst>(HandleInst(h)); })) == (right.find(c) != right.npos));
    }
  // A channel of 0 is none, and then the answer has no options.
  CHECK(!inconsistent(CancelPending{1, 1, with<Tag::UserRefIdx>(1)}) && inconsistent(CancelPending{1, 1, with<Tag::UserRefIdx>(0)}) && !inconsistent(CancelPending{1, 1, {}}));
  CHECK(inconsistent(CancelPending{86'400'000'000'000, 1, {}}) && !unlisted(CancelPending{86'400'000'000'000, 1, {}}));
  CHECK(is_market(2'000'000'000) && is_market(0x7FFFFFFF) && !is_market(kMaxPrice) && kMaxPrice == 0x7735939C);
  return 0;
}

// ---- SoupBinTCP ----

using soup::kSecond;
const soup::Account kAccount{"trader", "Secret1"};
std::string flush(soup::Connection& c, i64 now) {
  std::string all(c.output());
  c.sent(now, all.size());
  return all;
}
constexpr auto ignore = [](auto&&...) {};
const std::string kLogin = bytes("002F 'L' 'trader' 'Secret1   ' '          ' '                   1'");
const std::string kAccept = bytes("001F 'A' '      DAY1' '                   1'");

int soup_bytes_by_hand() {
  using namespace soup;
  Stream day("DAY1");
  Server server(kAccount, day, 0);
  Client client("trader", "Secret1");
  CHECK(!client.send("too early") && client.output().empty());
  client.connected(0);
  CHECK(!client.send("too early"));
  std::string wire = flush(client, 0);
  CHECK(wire == kLogin);
  server.debug("hello");
  server.receive(0, wire, ignore);
  CHECK(server.logged_in() && server.next() == 1);
  wire = flush(server, 0);
  CHECK(wire == bytes("0006 '+' 'hello'") + kAccept);
  client.receive(0, wire, ignore);
  CHECK(client.logged_in() && client.session() == "DAY1" && client.next() == 1);

  day.add("one"), day.add(""), day.add(std::string("\0\n", 2));  // A message can be any bytes, and none.
  server.tick(0);
  wire = flush(server, 0);
  CHECK(wire == bytes("0004 'S' 'one' 0001 'S' 0003 'S' 000A"));
  std::vector<std::pair<u64, std::string>> got;
  client.receive(0, wire, [&](u64 number, std::string_view m) { got.push_back({number, std::string(m)}); });
  CHECK((got == std::vector<std::pair<u64, std::string>>{{1, "one"}, {2, ""}, {3, std::string("\0\n", 2)}}) && client.next() == 4);

  CHECK(client.send("order"));
  client.debug("hi"), client.logout(), client.logout();
  CHECK(!client.send("after goodbye"));
  wire = flush(client, 0);
  CHECK(wire == bytes("0006 'U' 'order' 0003 '+' 'hi' 0001 'O'"));
  std::string heard;
  day.add("four"), server.tick(0);
  server.receive(0, wire + bytes("0002 'U' 'x'"), [&](std::string_view m) { heard += m; });
  CHECK(heard == "order" && server.why() == Closed::LoggedOut && server.should_close());  // At once: nothing more is said or heard.

  Server last(kAccount, day, 0);
  last.receive(0, kLogin, ignore), day.end(), last.tick(0);
  wire = flush(last, 0);
  CHECK(wire == kAccept + bytes("0004 'S' 'one' 0001 'S' 0003 'S' 000A 0005 'S' 'four' 0001 'Z'") && last.should_close() && last.why() == Closed::SessionOver);
  Client late("TRADER", "SECRET1");
  late.connected(0), late.receive(0, wire, ignore);
  CHECK(late.why() == Closed::SessionOver && late.next() == 5);
  late.connected(0);  // For the next session, whatever its name.
  CHECK(late.session().empty() && late.next() == 1);
  // The longest message there is.
  Stream big("BIG");
  big.add(std::string(kMaxMessage, 'x'));
  Server wide(kAccount, big, 0);
  wide.receive(0, kLogin, ignore), flush(wide, 0), wide.tick(0);
  CHECK(wide.output().size() == 65'537 && wide.output().starts_with(bytes("FFFF 'S' 'x'")));
  CHECK(throws([&] { big.add(std::string(kMaxMessage + 1, 'x')); }));
  CHECK(throws([] { Stream("ELEVEN CHAR"); }) && throws([] { Stream(""); }) && throws([] { Client("1234567", ""); }));
  return 0;
}

// The answer to one login. `messages` were said before.
std::string answer(std::string_view login, int messages = 0, bool over = false) {
  soup::Stream day("DAY1");
  for (int i = 0; i < messages; i++) day.add("m");
  if (over) day.end();
  soup::Server server(kAccount, day, 0);
  server.receive(0, login, ignore);
  if (server.why() == soup::Closed::Refused && server.should_close()) return "closed too early";
  std::string said = flush(server, 0);
  if (server.should_close()) said += "|";
  return said;
}
int logins() {
  auto login = [](std::string_view user, std::string_view password, std::string_view session, std::string_view number) {
    std::string out;
    soup::put_packet(out, soup::Type::LoginRequest, soup::pad_right(user, 6) + soup::pad_right(password, 10) + std::string(session) + std::string(number));
    return out;
  };
  const std::string any = "          ", one = "                   1", no_name = bytes("0002 'J' 'A'") + "|", no_session = bytes("0002 'J' 'S'") + "|";
  auto accept = [](std::string_view number) { return bytes("001F 'A' '      DAY1'") + soup::pad_left(number, 20); };
  CHECK(answer(login("trader", "Secret1", any, one)) == accept("1"));
  CHECK(answer(login("TRADER", "sECRET1", "      DAY1", one)) == accept("1"));  // Upper and lower case are the same, but not in a session.
  CHECK(answer(login("trader", "Secret1", "DAY1      ", one)) == accept("1"));  // The document does not say on which side the spaces go.
  CHECK(answer(login("trader", "Secret2", any, one)) == no_name && answer(login("trade", "Secret1", any, one)) == no_name && answer(login(" rader", "Secret1", any, one)) == no_name);
  CHECK(answer(login("trader", "Secret1", "      DAY2", one)) == no_session && answer(login("trader", "Secret1", "      day1", one)) == no_session);
  CHECK(answer(login("trader", "Secret2", "      DAY2", one)) == no_name);  // Who does not know the password does not learn which sessions there are.
  CHECK(answer(login("trader", "Secret1", any, one), 3, true) == no_session && answer(login("trader", "Secret1", "      DAY1", one), 3, true) == no_session);
  // The number: 3 messages were said, so 4 is next.
  CHECK(answer(login("trader", "Secret1", any, "                   2"), 3) == accept("2"));
  CHECK(answer(login("trader", "Secret1", any, "2                   "), 3) == accept("2") && answer(login("trader", "Secret1", any, "00000000000000000002"), 3) == accept("2"));
  CHECK(answer(login("trader", "Secret1", any, "                   4"), 3) == accept("4"));
  CHECK(answer(login("trader", "Secret1", any, "                   9"), 3) == accept("4"));  // More than there is: told the truth.
  CHECK(answer(login("trader", "Secret1", any, "                   0"), 3) == accept("3"));  // The newest one there is.
  CHECK(answer(login("trader", "Secret1", any, "                   0"), 0) == accept("1"));
  for (const char* bad : {"                    ", "                  -1", "                 1 1", "                 0x1", "9999999999999999999x"})
    CHECK(answer(login("trader", "Secret1", any, bad), 3) == no_session);
  // The field has room for more than we can count. That is past the end like any other.
  for (const char* big : {" 9223372036854775807", " 9223372036854775808", "18446744073709551617", "99999999999999999999"})
    CHECK(answer(login("trader", "Secret1", any, big), 3) == accept("4"));
  // Not a login at all.
  for (auto bad : {"0000", "0001 'L'", "0001 'R'", "0002 'U' 'x'", "0001 'O'", "0001 'S'", "0001 'x'", "0002 'L' 'x'"}) CHECK(answer(bytes(bad)) == "|");
  for (auto bad : {"0002 'R' 'x'", "0002 'O' 'x'", "0001 'S'", "0001 'H'", "0001 'Z'", "0001 'A'", "0001 'q'", "0000"}) CHECK(answer(kLogin + bytes(bad)) == "|");
  CHECK(answer(kLogin + kLogin) == "|");
  CHECK(answer(bytes("0003 '+' 'hi'") + kLogin) == accept("1"));

  // The client's side of it.
  auto client = [](std::string_view said, u64 number = 1) {
    soup::Client c("trader", "Secret1");
    c.start_over(number), c.connected(0), flush(c, 0), c.receive(0, said, ignore);
    return c;
  };
  CHECK(client(kAccept).logged_in());
  CHECK(client(bytes("0002 'J' 'A'")).reject() == soup::Reject::NotAuthorized && client(bytes("0002 'J' 'S'")).reject() == soup::Reject::SessionNotAvailable);
  CHECK(client(bytes("0002 'J' 'A'")).why() == soup::Closed::Refused);
  CHECK(client(accept("7"), 0).next() == 7 && client(accept("7"), 7).logged_in());
  CHECK(client(accept("7"), 8).why() == soup::Closed::OtherStart && client(accept("9"), 8).why() == soup::Closed::OtherStart);
  for (auto bad : {"0000", "0001 'S'", "0001 'H'", "0001 'Z'", "0001 'A'", "0001 'J'", "0002 'U' 'x'", "001F 'A' '          ' '                   1'", "001F 'A' '      DAY1' '                   0'",
                   "001F 'A' '      DAY1' '                   x'", "001F 'A' 'DAY1      ' '                   1'", "001F 'A' '      DAY1' '1                   '",
                   "001F 'A' '      DAY1' '00000000000000000001'", "001F 'A' '     DAY1' 07 '                   1'", "0002 'J' 'B'", "0002 'J' 00"})
    CHECK(client(bytes(bad)).why() == soup::Closed::BadPacket);
  CHECK(client(accept("18446744073709551617"), 0).why() == soup::Closed::BadPacket);  // Nobody can count on from there.
  for (auto bad : {"0000", "0002 'H' 'x'", "0002 'Z' 'x'", "0001 'L'", "0001 'R'", "0001 'U'", "0001 'O'", "0002 'J' 'A'", "0001 'q'"})
    CHECK(client(kAccept + bytes(bad)).why() == soup::Closed::BadPacket);
  CHECK(client(kAccept + kAccept).why() == soup::Closed::BadPacket);
  // A client that knows its session is not talked into another one.
  soup::Client c = client(kAccept);
  c.send("half gone"), c.connected(1);  // What the old connection did not take does not get in front of the login.
  CHECK(c.output().starts_with(bytes("002F 'L'")));
  c.receive(1, kAccept, ignore);
  c.lost();
  CHECK(!c.send("into nowhere") && !c.logged_in());
  c.connected(1);
  CHECK(flush(c, 1) == bytes("002F 'L' 'trader' 'Secret1   ' '      DAY1' '                   1'"));
  c.receive(1, bytes("001F 'A' '      DAY2' '                   1'"), ignore);
  CHECK(c.why() == soup::Closed::OtherStart);
  return 0;
}

int heartbeats_and_timeouts() {
  using namespace soup;
  Stream day("DAY1");
  const i64 t = 1'000'000 * kSecond;
  {
    Server server(kAccount, day, t);
    server.tick(t + 5 * kSecond);
    CHECK(server.output().empty());  // Not before the login.
    server.receive(t + 5 * kSecond, kLogin.substr(0, 20), ignore);  // Half of one does not count.
    server.tick(t + 30 * kSecond - 1);
    CHECK(server.why() == Closed::No);
    server.tick(t + 30 * kSecond);
    CHECK(server.why() == Closed::NoLogin && server.should_close());
  }
  {
    Server server(kAccount, day, t);
    server.receive(t, kLogin, ignore), flush(server, t);
    server.tick(t + kSecond - 1);
    CHECK(server.output().empty());
    server.tick(t + kSecond);
    CHECK(server.output().size() == 3);
    server.tick(t + 2 * kSecond);
    CHECK(flush(server, t + 2 * kSecond) == bytes("0001 'H'"));  // Once, while the socket takes nothing.
    server.tick(t + 3 * kSecond - 1);
    CHECK(server.output().empty());
    day.add("news"), server.tick(t + 3 * kSecond - 1), flush(server, t + 3 * kSecond - 1);
    server.tick(t + 3 * kSecond);
    CHECK(server.output().empty());  // Data is as good as a heartbeat.
    server.receive(t + 10 * kSecond, bytes("0001 'R'"), ignore);
    server.tick(t + 25 * kSecond - 1);
    CHECK(server.why() == Closed::No);
    server.tick(t + 25 * kSecond);
    CHECK(server.why() == Closed::Silent && server.should_close());
  }
  {
    Client client("trader", "Secret1");
    client.connected(t), flush(client, t);
    client.tick(t + 5 * kSecond);
    CHECK(client.output().empty());  // Not before the login.
    client.receive(t + 5 * kSecond, kAccept, ignore), client.tick(t + 5 * kSecond);
    CHECK(flush(client, t + 5 * kSecond) == bytes("0001 'R'"));
    client.tick(t + 6 * kSecond - 1);
    CHECK(client.output().empty() && client.send("x"));
    flush(client, t + 6 * kSecond - 1), client.tick(t + 6 * kSecond);
    CHECK(client.output().empty());
    client.tick(t + 20 * kSecond - 1);
    CHECK(client.why() == Closed::No);
    client.tick(t + 20 * kSecond);
    CHECK(client.why() == Closed::Silent && client.should_close());
  }
  {  // A server that never answers the login.
    Client client("trader", "Secret1");
    client.connected(t), client.tick(t + 15 * kSecond);
    CHECK(client.why() == Closed::Silent);
  }
  {  // The last words are not read. The socket is closed all the same.
    Server server(kAccount, day, t);
    server.receive(t, bytes("002F 'L' 'nobody' 'Secret1   ' '          ' '                   1'"), ignore);
    CHECK(server.why() == Closed::Refused && !server.should_close());
    server.tick(t + 15 * kSecond);
    CHECK(server.should_close());
  }
  {  // A reader who takes nothing does not fill the memory.
    Stream busy("DAY1");
    for (int i = 0; i < 1000; i++) busy.add(std::string(1000, 'x'));
    Server server(kAccount, busy, t);
    server.receive(t, kLogin, ignore);
    for (int i = 0; i < 100; i++) server.tick(t);
    CHECK(server.output().size() < 70'000);
    busy.end();  // What is left still comes before the end does.
    size_t all = 0;
    for (std::string part = "x"; !part.empty() && !server.should_close(); all += part.size()) server.tick(t), part = flush(server, t);
    CHECK(server.why() == Closed::SessionOver && all == 33 + 1000 * 1003 + 3);
  }
  return 0;
}

// The same bytes in one piece, in two, and one at a time. What comes of it is the same.
int packets_cut_anywhere() {
  using namespace soup;
  Stream day("DAY1"), empty("DAY1");
  for (int i = 0; i < 5; i++) day.add("message " + std::to_string(i));
  const std::string up = bytes("0001 '+'") + kLogin + bytes("0006 'U' 'first' 0001 'R' 0001 'U' 0003 '+' 'hi' 0104") + 'U' + std::string(259, 'z') + bytes("0001 'O'");
  auto serve = [&](const std::vector<std::string>& pieces) {
    Server server(kAccount, empty, 0);  // Nothing to say, so where the pieces end can not change when it is said.
    std::string all;
    for (auto& p : pieces) server.receive(0, p, [&](std::string_view m) { all.append(m) += '|'; }), server.tick(0), all += flush(server, 0);
    return all + std::to_string(int(server.why()));
  };
  std::string down;
  {
    Server server(kAccount, day, 0);
    server.debug("x"), server.receive(0, kLogin, ignore), day.end(), server.tick(0);
    down = flush(server, 0);
  }
  auto listen = [&](const std::vector<std::string>& pieces) {
    Client client("trader", "Secret1");
    client.connected(0);
    std::string all;
    for (auto& p : pieces) client.receive(0, p, [&](u64 n, std::string_view m) { all.append(std::to_string(n)).append(m) += '|'; });
    return all + std::to_string(int(client.why()));
  };
  const std::string served = serve({up}), heard = listen({down});
  CHECK(served.starts_with("first||zzz") && served.ends_with(std::to_string(int(Closed::LoggedOut))));
  CHECK(heard == "1message 0|2message 1|3message 2|4message 3|5message 4|" + std::to_string(int(Closed::SessionOver)));
  auto without = [](std::string s) {  // A piece decides when the answer to the login is fetched, not what it is.
    const size_t at = s.find(kAccept);
    return at == std::string::npos ? s : s.erase(at, kAccept.size());
  };
  for (size_t i = 0; i <= up.size(); i++) CHECK(without(serve({up.substr(0, i), up.substr(i)})) == without(served));
  for (size_t i = 0; i <= down.size(); i++) CHECK(listen({down.substr(0, i), down.substr(i)}) == heard);
  std::vector<std::string> ones;
  for (char c : up) ones.push_back({c});
  CHECK(without(serve(ones)) == without(served));
  ones.clear();
  for (char c : down) ones.push_back({c});
  CHECK(listen(ones) == heard);
  return 0;
}

// An exchange that only says yes, and a trader. Every connection between them breaks after a
// given number of bytes in one direction.
struct Day {
  static constexpr u32 kOrders = 5;
  soup::Stream stream{"DAY1"};
  soup::Client client{"trader", "Secret1"};
  u32 taken = 0;      // The last order number the exchange took.
  u32 sent = 0;       // The last one the trader sent.
  u64 heard = 0;      // How many messages it has.
  bool fine = true;
  int connections = 0;
  size_t up = 0, down = 0;  // Bytes each way, on the last connection.

  void exchange(std::string_view text) {
    Inbound in;
    if (ouch::read(text, in) != Read::Ok) return void(fine = false);
    auto& o = std::get<ouch::EnterOrder>(in);
    if (o.user_ref_num <= taken) return;  // A repeat. It was answered.
    if (o.user_ref_num != ++taken) fine = false;
    std::string out;
    ouch::write(out, ouch::Accepted{kOpen, taken, o.side, o.quantity, o.symbol, o.price, o.time_in_force, o.display, taken, o.capacity, o.inter_market_sweep, o.cross_type, ouch::OrderState::Live, o.cl_ord_id, {}});
    stream.add(out), out.clear();
    ouch::write(out, ouch::Executed{kOpen, taken, o.quantity, o.price, ouch::Liquidity::Removed, taken, {}});
    stream.add(out);
  }
  void trader(u64 number, std::string_view text) {  // Has to hear: order 1 accepted, order 1 traded, order 2 accepted...
    Outbound out;
    if (number != ++heard || ouch::read(text, out) != Read::Ok) return void(fine = false);
    const u32 order = u32(number + 1) / 2;
    if (number % 2) fine &= std::holds_alternative<ouch::Accepted>(out) && std::get<ouch::Accepted>(out).user_ref_num == order;
    else fine &= std::holds_alternative<ouch::Executed>(out) && std::get<ouch::Executed>(out).match_number == order;
  }
  bool done() const { return heard == 2 * kOrders; }
  // Until the trader has everything, or one direction has carried its last byte. `rest`: whether
  // what was on its way in the other direction still arrives.
  void connect(size_t max_up, size_t max_down, bool rest) {
    connections++, up = down = 0;
    soup::Server server(kAccount, stream, 0);
    client.connected(0);
    sent = u32(heard / 2);  // What was not answered is sent again.
    for (int i = 0; i < 100 && !done() && client.why() == soup::Closed::No && server.why() == soup::Closed::No; i++) {
      for (int k = 0; k < 2 && client.logged_in() && sent < kOrders; k++) {
        std::string out;
        ouch::write(out, ouch::EnterOrder{++sent, ouch::Side::Buy, 100, "AAPL", 1'500'000, ouch::TimeInForce::Ioc, ouch::Display::Visible, ouch::Capacity::Agency, ouch::YesNo::No, ouch::CrossType::Continuous, "x", {}});
        client.send(out);
      }
      const std::string a = flush(client, 0).substr(0, max_up - up);
      server.tick(0);
      const std::string b = flush(server, 0).substr(0, max_down - down);
      up += a.size(), down += b.size();
      const bool broken_up = up == max_up, broken_down = down == max_down;
      if (!broken_down || rest || broken_up) server.receive(0, a, [&](std::string_view m) { exchange(m); });
      if (!broken_up || rest || broken_down) client.receive(0, b, [&](u64 n, std::string_view m) { trader(n, m); });
      if (broken_up || broken_down) break;
    }
    client.lost();
  }
};
int every_message_once() {
  constexpr size_t never = 1'000'000'000;
  Day quiet;
  quiet.connect(never, never, true);
  CHECK(quiet.done() && quiet.fine && quiet.taken == Day::kOrders);
  const size_t up = quiet.up, down = quiet.down;
  auto check = [&](Day& d) { return d.done() && d.fine && d.taken == Day::kOrders && d.stream.next() == 2 * Day::kOrders + 1; };
  int runs = 0;
  for (bool rest : {false, true}) {
    // One break, at every byte of either direction.
    for (size_t at = 0; at <= up; at++) {
      Day d;
      d.connect(at, never, rest), d.connect(never, never, rest);
      CHECK(check(d));
      runs++;
    }
    for (size_t at = 0; at <= down; at++) {
      Day d;
      d.connect(never, at, rest), d.connect(never, never, rest);
      CHECK(check(d));
      runs++;
    }
    // Two breaks: every byte with every seventh of the next connection.
    for (size_t at = 0; at <= down; at++)
      for (size_t then = at % 7; then <= down; then += 7) {
        Day d;
        d.connect(never, at, rest), d.connect(then % 2 ? then : never, then % 2 ? never : then, rest), d.connect(never, never, rest);
        CHECK(check(d));
      runs++;
      }
    // Every connection breaks after so many bytes. 33 are the answer to the login, 67 the longest message.
    for (size_t at = 33 + 67 + 1; at <= down; at++) {
      Day d;
      while (!d.done() && d.connections < 100) d.connect(never, at, rest);
      CHECK(check(d));
      runs++;
    }
  }
  printf("     %zu bytes to the exchange, %zu back, %d days with breaks\n", up, down, runs);
  return 0;
}
}  // namespace

int main() {
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"bytes by hand", bytes_by_hand}, {"options by hand", options_by_hand}, {"written and read again", written_and_read_again}, {"cut at every length", cut_at_every_length},
           {"unknown types and tags", unknown_types_and_tags}, {"codes", codes}, {"soup bytes by hand", soup_bytes_by_hand}, {"logins", logins},
           {"heartbeats and timeouts", heartbeats_and_timeouts}, {"packets cut anywhere", packets_cut_anywhere}, {"every message once", every_message_once}}) {
    int r = 1;
    try {
      r = test();
    } catch (const std::exception& e) {
      fprintf(stderr, "%s\n", e.what());
    }
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    bad += r;
  }
  return bad != 0;
}
