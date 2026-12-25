// Our C++ reading of Nasdaq's formats, as a filter, so that tests/nasdaq_mirror.py can hold
// it against the second reading in tests/nasdaq_reference.py. One line in, one line out.
// Tabs lie between the parts:
//
//     read   FORMAT  NAME  HEX             ->  ok  NAME  field=value ...    or  no  KIND  WHY
//     write  FORMAT  NAME  field=value ... ->  ok  HEX                      or  no  KIND  WHY
//
// The names of the fields are the document's. They are listed here by hand, next to our
// own, so two fields of one size that changed places are noticed. An option is a
// field with a + before its name. The packets of SoupBinTCP are read by the real Server and
// Client, not by code of this file.
#include <iostream>
#include <sstream>

#include "nasdaq/itch.hpp"
#include "nasdaq/mold.hpp"
#include "nasdaq/ouch.hpp"
#include "nasdaq/soup.hpp"

using namespace flux;
namespace {
struct No : std::runtime_error {
  std::string kind;
  No(std::string k, const std::string& why) : std::runtime_error(why), kind(std::move(k)) {}
};

std::string to_hex(std::string_view s) {
  std::string out;
  for (char c : s) out += "0123456789abcdef"[u8(c) >> 4], out += "0123456789abcdef"[u8(c) & 15];
  return out;
}
std::string from_hex(std::string_view s) {
  std::string out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) out += char(std::stoi(std::string(s.substr(i, 2)), nullptr, 16));
  return out;
}

// ---- One value as text and back ----

template <class T>
concept Letters = requires(T t) { t.c[0]; };
template <class T>
concept Letter = std::is_same_v<T, char> || (std::is_enum_v<T> && sizeof(T) == 1);
std::string_view letters(const Letters auto& t) {
  if constexpr (requires { t.view(); }) return t.view();
  else return t.text();
}
template <class T>
std::string show(const T& v) {
  if constexpr (Letters<T>) return std::string(letters(v));
  else if constexpr (Letter<T>) return std::string(1, char(v));
  else if constexpr (std::is_enum_v<T>) return std::to_string(u16(v));
  else if constexpr (std::is_convertible_v<T, u64> && !std::is_arithmetic_v<T>) return std::to_string(u64(v));
  else return std::to_string(v);
}
template <class T>
void take(const std::string& s, T& v) {
  if constexpr (Letters<T>) v = T(std::string_view(s));
  else if constexpr (Letter<T>) v = T(s.starts_with("\\x") ? from_hex(s.substr(2)).at(0) : s.at(0));
  else if constexpr (std::is_signed_v<T>) v = T(std::stoll(s));
  else v = T(std::stoull(s));
}

// ---- The fields of every message, by the document's names ----

void each(ouch::EnterOrder& m, auto f) {
  f("user_ref_num", m.user_ref_num), f("side", m.side), f("quantity", m.quantity), f("symbol", m.symbol), f("price", m.price), f("time_in_force", m.time_in_force);
  f("display", m.display), f("capacity", m.capacity), f("intermarket_sweep_eligibility", m.inter_market_sweep), f("cross_type", m.cross_type), f("cl_ord_id", m.cl_ord_id);
}
void each(ouch::ReplaceOrder& m, auto f) {
  f("orig_user_ref_num", m.orig_user_ref_num), f("user_ref_num", m.user_ref_num), f("quantity", m.quantity), f("price", m.price), f("time_in_force", m.time_in_force);
  f("display", m.display), f("intermarket_sweep_eligibility", m.inter_market_sweep), f("cl_ord_id", m.cl_ord_id);
}
void each(ouch::CancelOrder& m, auto f) { f("user_ref_num", m.user_ref_num), f("quantity", m.quantity); }
void each(ouch::ModifyOrder& m, auto f) { f("user_ref_num", m.user_ref_num), f("side", m.side), f("quantity", m.quantity); }
void each(ouch::MassCancelRequest& m, auto f) { f("user_ref_num", m.user_ref_num), f("firm", m.firm), f("symbol", m.symbol); }
void each(ouch::DisableEntryRequest& m, auto f) { f("user_ref_num", m.user_ref_num), f("firm", m.firm); }
void each(ouch::EnableEntryRequest& m, auto f) { f("user_ref_num", m.user_ref_num), f("firm", m.firm); }
void each(ouch::AccountQueryRequest&, auto) {}

void each(ouch::SystemEvent& m, auto f) { f("timestamp", m.timestamp), f("event_code", m.event); }
void each(ouch::Accepted& m, auto f) {
  f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("side", m.side), f("quantity", m.quantity), f("symbol", m.symbol), f("price", m.price);
  f("time_in_force", m.time_in_force), f("display", m.display), f("order_reference_number", m.order_reference), f("capacity", m.capacity);
  f("intermarket_sweep_eligibility", m.inter_market_sweep), f("cross_type", m.cross_type), f("order_state", m.state), f("cl_ord_id", m.cl_ord_id);
}
void each(ouch::Replaced& m, auto f) {
  f("timestamp", m.timestamp), f("orig_user_ref_num", m.orig_user_ref_num), f("user_ref_num", m.user_ref_num), f("side", m.side), f("quantity", m.quantity), f("symbol", m.symbol);
  f("price", m.price), f("time_in_force", m.time_in_force), f("display", m.display), f("order_reference_number", m.order_reference), f("capacity", m.capacity);
  f("intermarket_sweep_eligibility", m.inter_market_sweep), f("cross_type", m.cross_type), f("order_state", m.state), f("cl_ord_id", m.cl_ord_id);
}
void each(ouch::Canceled& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("quantity", m.quantity), f("reason", m.reason); }
void each(ouch::AiqCanceled& m, auto f) {
  f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("decrement_shares", m.decrement_shares), f("reason", m.reason);
  f("quantity_prevented_from_trading", m.quantity_prevented), f("execution_price", m.execution_price), f("liquidity_flag", m.liquidity), f("aiq_strategy", m.strategy);
}
void each(ouch::Executed& m, auto f) {
  f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("quantity", m.quantity), f("price", m.price), f("liquidity_flag", m.liquidity), f("match_number", m.match_number);
}
void each(ouch::BrokenTrade& m, auto f) {
  f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("match_number", m.match_number), f("reason", m.reason), f("cl_ord_id", m.cl_ord_id);
}
void each(ouch::Rejected& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("reason", m.reason), f("cl_ord_id", m.cl_ord_id); }
void each(ouch::CancelPending& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num); }
void each(ouch::CancelReject& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num); }
void each(ouch::PriorityUpdate& m, auto f) {
  f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("price", m.price), f("display", m.display), f("order_reference_number", m.order_reference);
}
void each(ouch::Modified& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("side", m.side), f("quantity", m.quantity); }
void each(ouch::Restated& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("reason", m.reason); }
void each(ouch::MassCancelResponse& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("firm", m.firm), f("symbol", m.symbol); }
void each(ouch::DisableEntryResponse& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("firm", m.firm); }
void each(ouch::EnableEntryResponse& m, auto f) { f("timestamp", m.timestamp), f("user_ref_num", m.user_ref_num), f("firm", m.firm); }
void each(ouch::AccountQueryResponse& m, auto f) { f("timestamp", m.timestamp), f("next_user_ref_num", m.next_user_ref_num); }

void rest(itch::SystemEvent& m, auto f) { f("event_code", m.event); }
void rest(itch::StockDirectory& m, auto f) {
  f("stock", m.stock), f("market_category", m.category), f("financial_status_indicator", m.financial), f("round_lot_size", m.round_lot), f("round_lots_only", m.round_lots_only);
  f("issue_classification", m.classification), f("issue_sub_type", m.sub_type), f("authenticity", m.authenticity), f("short_sale_threshold_indicator", m.short_sale_threshold);
  f("ipo_flag", m.ipo), f("luld_reference_price_tier", m.luld_tier), f("etp_flag", m.etp), f("etp_leverage_factor", m.etp_leverage), f("inverse_indicator", m.inverse);
}
void rest(itch::TradingAction& m, auto f) { f("stock", m.stock), f("trading_state", m.state), f("reserved", m.reserved), f("reason", m.reason); }
void rest(itch::ShortSaleRestriction& m, auto f) { f("stock", m.stock), f("reg_sho_action", m.action); }
void rest(itch::ParticipantPosition& m, auto f) {
  f("mpid", m.mpid), f("stock", m.stock), f("primary_market_maker", m.primary), f("market_maker_mode", m.mode), f("market_participant_state", m.state);
}
void rest(itch::BreakerLevels& m, auto f) { f("level_1", m.level1), f("level_2", m.level2), f("level_3", m.level3); }
void rest(itch::BreakerStatus& m, auto f) { f("breached_level", m.level); }
void rest(itch::IpoQuotingPeriod& m, auto f) {
  f("stock", m.stock), f("ipo_quotation_release_time", m.release), f("ipo_quotation_release_qualifier", m.qualifier), f("ipo_price", m.price);
}
void rest(itch::AuctionCollar& m, auto f) {
  f("stock", m.stock), f("auction_collar_reference_price", m.reference), f("upper_auction_collar_price", m.upper), f("lower_auction_collar_price", m.lower);
  f("auction_collar_extension", m.extension);
}
void rest(itch::OperationalHalt& m, auto f) { f("stock", m.stock), f("market_code", m.market), f("operational_halt_action", m.action); }
void add(auto& m, auto f) { f("order_reference_number", m.order), f("buy_sell_indicator", m.side), f("shares", m.shares), f("stock", m.stock), f("price", m.price); }
void rest(itch::AddOrder& m, auto f) { add(m, f); }
void rest(itch::AddOrderNamed& m, auto f) { add(m, f), f("attribution", m.mpid); }
void rest(itch::Executed& m, auto f) { f("order_reference_number", m.order), f("executed_shares", m.shares), f("match_number", m.match); }
void rest(itch::ExecutedAtPrice& m, auto f) {
  f("order_reference_number", m.order), f("executed_shares", m.shares), f("match_number", m.match), f("printable", m.printable), f("execution_price", m.price);
}
void rest(itch::Cancelled& m, auto f) { f("order_reference_number", m.order), f("cancelled_shares", m.shares); }
void rest(itch::Deleted& m, auto f) { f("order_reference_number", m.order); }
void rest(itch::Replaced& m, auto f) {
  f("original_order_reference_number", m.order), f("new_order_reference_number", m.new_order), f("shares", m.shares), f("price", m.price);
}
void rest(itch::HiddenTrade& m, auto f) { add(m, f), f("match_number", m.match); }
void rest(itch::CrossTrade& m, auto f) { f("shares", m.shares), f("stock", m.stock), f("cross_price", m.price), f("match_number", m.match), f("cross_type", m.cross); }
void rest(itch::BrokenTrade& m, auto f) { f("match_number", m.match); }
void rest(itch::Imbalance& m, auto f) {
  f("paired_shares", m.paired), f("imbalance_shares", m.imbalance), f("imbalance_direction", m.direction), f("stock", m.stock), f("far_price", m.far), f("near_price", m.near);
  f("current_reference_price", m.reference), f("cross_type", m.cross), f("price_variation_indicator", m.variation);
}
void rest(itch::RetailInterest& m, auto f) { f("stock", m.stock), f("interest_flag", m.interest); }
void rest(itch::DirectListing& m, auto f) {
  f("stock", m.stock), f("open_eligibility_status", m.eligible), f("minimum_allowable_price", m.lowest), f("maximum_allowable_price", m.highest), f("near_execution_price", m.near);
  f("near_execution_time", m.near_time), f("lower_price_range_collar", m.lower_collar), f("upper_price_range_collar", m.upper_collar);
}
template <class M>
  requires requires(M m) { m.head; }
void each(M& m, auto f) { f("stock_locate", m.head.locate), f("tracking_number", m.head.tracking), f("timestamp", m.head.time), rest(m, f); }

// ---- The names of the messages ----

using Names = std::vector<std::pair<char, const char*>>;
const Names kIn{{'O', "Enter Order"}, {'U', "Replace Order Request"}, {'X', "Cancel Order Request"}, {'M', "Modify Order Request"}, {'C', "Mass Cancel Request"},
                {'D', "Disable Order Entry Request"}, {'E', "Enable Order Entry Request"}, {'Q', "Account Query Request"}};
const Names kOut{{'S', "System Event"}, {'A', "Order Accepted"}, {'U', "Order Replaced"}, {'C', "Order Canceled"}, {'D', "AIQ Canceled"}, {'E', "Order Executed"},
                 {'B', "Broken Trade"}, {'J', "Rejected"}, {'P', "Cancel Pending"}, {'I', "Cancel Reject"}, {'T', "Order Priority Update"}, {'M', "Order Modified"},
                 {'R', "Order Restated"}, {'X', "Mass Cancel Response"}, {'G', "Disable Order Entry Response"}, {'K', "Enable Order Entry Response"}, {'Q', "Account Query Response"}};
const Names kItch{{'S', "System Event"}, {'R', "Stock Directory"}, {'H', "Stock Trading Action"}, {'Y', "Reg SHO Restriction"}, {'L', "Market Participant Position"},
                  {'V', "MWCB Decline Level"}, {'W', "MWCB Status"}, {'K', "IPO Quoting Period Update"}, {'J', "LULD Auction Collar"}, {'h', "Operational Halt"}, {'A', "Add Order"},
                  {'F', "Add Order with MPID Attribution"}, {'E', "Order Executed"}, {'C', "Order Executed With Price"}, {'X', "Order Cancel"}, {'D', "Order Delete"},
                  {'U', "Order Replace"}, {'P', "Trade"}, {'Q', "Cross Trade"}, {'B', "Broken Trade"}, {'I', "Net Order Imbalance Indicator"},
                  {'N', "Retail Price Improvement Indicator"}, {'O', "Direct Listing with Capital Raise"}};
const Names kSoup{{'+', "Debug Packet"}, {'A', "Login Accepted Packet"}, {'J', "Login Rejected Packet"}, {'S', "Sequenced Data Packet"}, {'H', "Server Heartbeat Packet"},
                  {'Z', "End of Session Packet"}, {'L', "Login Request Packet"}, {'U', "Unsequenced Data Packet"}, {'R', "Client Heartbeat Packet"}, {'O', "Logout Request Packet"}};
const char* name_of(const Names& all, char type) {
  for (auto& [t, name] : all) if (t == type) return name;
  return nullptr;
}
char type_of(const Names& all, const std::string& name) {
  for (auto& [t, n] : all) if (n == name) return t;
  throw No("type", "no such message");
}
const char* const kOptionNames[] = {"", "SecondaryOrdRefNum", "Firm", "MinQty", "CustomerType", "MaxFloor", "PriceType", "PegOffset", "", "DiscretionPrice", "DiscretionPriceType",
                                    "DiscretionPegOffset", "PostOnly", "RandomReserves", "Route", "ExpireTime", "TradeNow", "HandleInst", "BBOWeightIndicator", "", "", "",
                                    "DisplayQuantity", "DisplayPrice", "GroupID", "SharesLocated", "LocateBroker", "Side", "UserRefIdx", "AIQStrategy", "AIQGroupID"};
template <class F>
void with_option(u8 tag, F f) {
  [&]<size_t... I>(std::index_sequence<I...>) {
    ([&] { if constexpr (ouch::kOptionSize[I] > 0) if (tag == I) f.template operator()<ouch::Tag(I)>(); }(), ...);
  }(std::make_index_sequence<ouch::kLastTag + 1>{});
}

// ---- Reading ----

struct Out {
  std::string line;
  void operator()(std::string_view name, const auto& v) { put(name, show(v)); }
  void put(std::string_view name, std::string_view v) {
    line.append("\t").append(name).append("=");
    for (char c : v) {  // Bytes from outside must not break the line.
      if (c >= ' ' && c <= '~') line += c;
      else line.append("\\x").append(to_hex({&c, 1}));
    }
  }
};

template <class Any>
std::string read_ouch(std::string_view in, const Names& names) {
  Any any;
  const ouch::Read r = ouch::read(in, any);
  using enum ouch::Read;
  if (r == UnknownType) throw No("type", "unknown type");
  if (r == UnknownOption || r == RepeatedOption) throw No("option", "unknown or repeated option");
  if (r != Ok) throw No("shape", "Read " + std::to_string(int(r)));
  return std::visit([&](auto& m) {
    if constexpr (requires { m.options; }) if (m.options.skipped) throw No("option", "skipped an option");
    if (const char* field = ouch::unlisted(m)) throw No("value", field);
    Out out;
    each(m, [&](const char* name, auto& v) { out(name, v); });
    if constexpr (requires { m.options; }) {
      using M = std::remove_reference_t<decltype(m)>;
      if (M::kAppendage == ouch::Appendage::Always || m.options.count() || m.options.zero_length) out.line += "\tappendage";
      for (u8 i = 0; i < m.options.count(); i++) {
        const u8 tag = u8(m.options.tag(i));
        with_option(tag, [&]<ouch::Tag T>() { out("+" + std::string(kOptionNames[tag]), *m.options.template get<T>()); });
      }
    }
    if (ouch::inconsistent(m)) out.line += "\todd";
    std::string again;
    write(again, m);
    if (again != in) throw No("BUG", "written differently: " + to_hex(again));
    return name_of(names, m.kType) + out.line;
  }, any);
}
std::string read_itch(std::string_view in) {
  if (in.empty()) throw No("shape", "nothing");
  if (!itch::length_of(in[0])) throw No("type", "unknown type");
  std::string line;
  const bool ok = itch::read(in, [&](auto m) {
    if (const char* field = itch::unlisted(m)) throw No("value", field);
    if (!itch::right_locate(m)) throw No("value", "stock locate");
    Out out;
    each(m, [&](const char* name, auto& v) { out(name, v); });
    if (itch::inconsistent(m) || m.head.time >= 86'400'000'000'000) out.line += "\todd";
    if (std::string(nasdaq::raw(m)) != in) throw No("BUG", "written differently");
    line = name_of(kItch, in[0]) + out.line;
  });
  return ok ? line : throw No("shape", "wrong length");
}
std::string read_mold(std::string_view in, const std::string& name) {
  Out out;
  mold::Header h;
  if (name == "Request Packet") {
    if (in.size() != sizeof h) throw No("shape", "wrong length");
    memcpy(&h, in.data(), sizeof h);
    if (!nasdaq::printable({h.session.c, 10})) throw No("value", "session");  // answer() compares it with its own.
  } else if (!mold::read_header(in, h)) {
    throw No(in.size() >= sizeof h && !nasdaq::printable(in.substr(0, 10)) ? "value" : "shape", "not a packet");
  }
  out.put("session", {h.session.c, 10});
  out("sequence_number", h.first), out(name == "Request Packet" ? "requested_message_count" : "message_count", h.count);
  if (name != "Request Packet")
    if (h.count != mold::kEnd) mold::each_message(in, h, [&](u64, std::string_view m) { out.put("messages", to_hex(m)); });
  return name + out.line;
}
// The real code that cuts the stream into packets.
struct Frames : soup::Connection {
  size_t count = 0;
  Frames(std::string_view in) : Connection({}) { packets(1, in, [&](auto, auto) { count++; }); }
  bool one_packet() const { return count == 1 && held_.empty() && why_ == soup::Closed::No; }
};
std::string read_soup(std::string_view in) {
  if (!Frames(in).one_packet()) throw No("shape", "not one packet");
  const char type = in[2];
  const char* name = name_of(kSoup, type);
  if (!name) name = "";
  const std::string_view rest = in.substr(3);
  Out out;
  auto expect = [&](const soup::Connection& c, soup::Closed why) {
    if (c.why() == why) return;
    throw No(!*name ? "type" : rest.size() == (type == 'A' ? 30 : type == 'J' ? 1 : 0) ? "value" : "shape", "closed because of " + std::to_string(int(c.why())));
  };
  auto message = [&](std::string_view m) { out.put("message", to_hex(m)); };
  if (type == 'L') {
    if (rest.size() != 46) throw No("shape", "wrong length");
    const std::string user(rest.substr(0, soup::kUser)), password(rest.substr(soup::kUser, soup::kPassword)), session(soup::trim(rest.substr(16, soup::kSession)));
    const auto number = soup::read_number(soup::trim(rest.substr(26)));
    const ouch::Text<soup::kUser> u(user);
    const ouch::Text<soup::kPassword> p(password);
    if (!tidy(u) || !tidy(p) || !nasdaq::printable(session) || !number) throw No("value", number ? "text" : "no number");
    const soup::Account account{user, password};
    const soup::Stream stream(session.empty() || session.find(' ') != session.npos ? "other" : session);
    soup::Server server(account, stream, 0);
    server.receive(0, in, [](auto) {});
    if (session.find(' ') == session.npos && !server.logged_in()) throw No("BUG", "a good login is refused");
    out("username", u), out("password", p), out.put("requested_session", session), out("requested_sequence_number", *number);
  } else if (type == 'U' || type == 'R' || type == 'O') {
    const soup::Account account{"user", "password"};
    const soup::Stream stream("S");
    soup::Server server(account, stream, 0);
    std::string login;
    put(login, soup::LoginRequest{"user", "password", "", 1});
    server.receive(0, login, [](auto) {});
    server.receive(0, in, message);
    expect(server, type == 'O' ? soup::Closed::LoggedOut : soup::Closed::No);
  } else {
    soup::Client client("user", "password");
    client.start_over(0);  // Any number will do.
    client.connected(0);
    std::string login;
    soup::put_accepted(login, "S", 1);
    if (type != 'A' && type != 'J') client.receive(0, login, [](auto, auto) {});
    client.receive(0, in, [&](u64, std::string_view m) { message(m); });
    expect(client, type == 'J' ? soup::Closed::Refused : type == 'Z' ? soup::Closed::SessionOver : soup::Closed::No);
    if (type == 'A') out.put("session", client.session()), out("sequence_number", client.next());
    if (type == 'J') out("reject_reason_code", client.reject());
    if (type == '+') out.put("text", to_hex(rest));
  }
  return name + out.line;
}

// ---- Writing ----

struct In {
  std::vector<std::pair<std::string, std::string>> values;
  const std::string& at(std::string_view name) const {
    for (auto& [n, v] : values) if (n == name) return v;
    throw No("value", "missing " + std::string(name));
  }
  void operator()(const char* name, auto& v) const { take(at(name), v); }
};
template <class... M>
std::string write_ouch(std::type_identity<std::variant<M...>>, const std::string& name, const Names& names, const In& in) {
  const char type = type_of(names, name);
  std::string out;
  auto one = [&]<class T>(std::type_identity<T>) {
    T m;
    each(m, in);
    if constexpr (requires { m.options; })
      for (auto& [n, v] : in.values) {
        if (n == "appendage") m.options.zero_length = T::kAppendage == ouch::Appendage::MayBeLeftOut;
        if (n[0] == '+') m.options.zero_length = false;
        for (u8 tag = 0; tag <= ouch::kLastTag; tag++)
          if (n[0] == '+' && n.substr(1) == kOptionNames[tag])
            with_option(tag, [&]<ouch::Tag O>() {
              ouch::OptionType<O> value;
              take(v, value), m.options.template set<O>(value);
            });
      }
    write(out, m);
    return true;
  };
  (void)((M::kType == type && one(std::type_identity<M>{})) || ...);
  return out;
}
std::string write_itch(const std::string& name, const In& in) {
  std::string out;
  itch::with_type(type_of(kItch, name), [&](auto t) {
    auto m = itch::make<typename decltype(t)::type>(0, 0);
    each(m, in);
    out = nasdaq::raw(m);
  });
  return out;
}
std::string write_mold(const std::string& name, const In& in) {
  const mold::Session session(in.at("session"));
  const u64 number = std::stoull(in.at("sequence_number"));
  if (name == "Request Packet") return mold::question(session, number, u16(std::stoul(in.at("requested_message_count"))));
  if (in.at("message_count") == "65535") return mold::end_of_session(session, number);
  mold::Writer w(session, number, 65'507);
  for (auto& [n, v] : in.values)
    if (n == "messages" && !w.add(from_hex(v))) throw No("shape", "no room");
  return w.packet();
}
std::string write_soup(const std::string& name, const In& in) {
  const auto type = soup::Type(type_of(kSoup, name));
  std::string out;
  using enum soup::Type;
  if (type == LoginAccepted) soup::put_accepted(out, in.at("session"), std::stoull(in.at("sequence_number")));
  else if (type == LoginRequest) put(out, soup::LoginRequest{in.at("username"), in.at("password"), in.at("requested_session"), std::stoull(in.at("requested_sequence_number"))});
  else if (type == LoginRejected) put_packet(out, type, in.at("reject_reason_code"));
  else if (type == SequencedData || type == UnsequencedData) put_packet(out, type, from_hex(in.at("message")));
  else if (type == Debug) put_packet(out, type, from_hex(in.at("text")));
  else put_packet(out, type);
  return out;
}

std::string answer(const std::string& line) {
  std::vector<std::string> part;
  std::istringstream in(line);
  for (std::string s; std::getline(in, s, '\t');) part.push_back(s);
  if (part.size() < 3) throw No("input", "too few parts");
  const std::string &format = part[1], &name = part[2];
  if (part[0] == "read") {
    const std::string bytes = part.size() > 3 ? from_hex(part[3]) : "";
    // A copy that ends where the message ends, so that the memory checks see one byte too many.
    const std::vector<char> exact(bytes.begin(), bytes.end());
    const std::string_view m(exact.data(), exact.size());
    if (format == "ouch_in") return read_ouch<ouch::Inbound>(m, kIn);
    if (format == "ouch_out") return read_ouch<ouch::Outbound>(m, kOut);
    if (format == "itch") return read_itch(m);
    if (format == "mold") return read_mold(m, name);
    if (format == "soup") return read_soup(m);
  } else if (part[0] == "write") {
    In values;
    for (size_t i = 3; i < part.size(); i++) {
      const size_t at = part[i].find('=');
      values.values.emplace_back(part[i].substr(0, at), at == std::string::npos ? "" : part[i].substr(at + 1));
    }
    if (format == "ouch_in") return to_hex(write_ouch(std::type_identity<ouch::Inbound>{}, name, kIn, values));
    if (format == "ouch_out") return to_hex(write_ouch(std::type_identity<ouch::Outbound>{}, name, kOut, values));
    if (format == "itch") return to_hex(write_itch(name, values));
    if (format == "mold") return to_hex(write_mold(name, values));
    if (format == "soup") return to_hex(write_soup(name, values));
  }
  throw No("input", "what is \"" + part[0] + " " + format + "\"?");
}
}  // namespace

int main() {
  std::ios::sync_with_stdio(false);
  for (std::string line; std::getline(std::cin, line);) {
    try {
      const std::string a = answer(line);
      std::cout << "ok\t" << a << '\n';
    } catch (const No& no) {
      std::cout << "no\t" << no.kind << '\t' << no.what() << '\n';
    } catch (const std::out_of_range& e) {  // A number or a text that has no room in our types.
      std::cout << "no\trange\t" << e.what() << '\n';
    }
  }
}
