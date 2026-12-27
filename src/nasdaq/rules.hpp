// What our exchange does with each thing that OUCH 5.0 allows: takes it, or refuses it with
// the code that the document has for it. NASDAQ-ORDERS.md has the same as a table.
//
// to_command() turns one message from a client into one command for the log. It looks at the
// message and at nothing that changes: whether an order still lives, or a number was used, is
// only known once the command has its place in the log, and that is for the core (Wish in
// match.hpp). So it does not matter which program does this, or how often.
#pragma once
#include "../venue_proto.hpp"
#include "ouch.hpp"

namespace flux::nasdaq {
// Our prices are whole ticks, and a tick is a ten-thousandth of a dollar, as in OUCH. But we
// count to 2^30 only, which is $107,374.1823. An order above that is refused.
inline constexpr u64 kHighest = kPrices - 1;
static_assert(kMaxQty >= ouch::kMaxShares);

struct Translated {
  Command c{};
  const char* ignored = nullptr;  // Why nothing is done with it, and it does not get into the log.
};

namespace rules {
using ouch::Tag, ouch::RejectReason;
inline RejectReason of_crossing(ouch::CrossType c) { return c == ouch::CrossType::Retail ? RejectReason::RetailNotAllowed : RejectReason::InvalidCrossOrder; }
inline RejectReason of_price_type(bool listed) { return listed ? RejectReason::PeggingNotAllowed : RejectReason::InvalidPegType; }

// What Enter and Replace have in common. The first thing that is wrong counts.
template <class M>
std::optional<RejectReason> refusal(const M& m) {
  constexpr bool enter = std::is_same_v<M, ouch::EnterOrder>;
  const ouch::Options& o = m.options;
  if (!m.quantity || m.quantity > ouch::kMaxShares) return RejectReason::InvalidQuantity;
  const bool market = ouch::is_market(m.price), post = o.template value<Tag::PostOnly>() == ouch::PostOnly::Yes, now = m.time_in_force == ouch::TimeInForce::Ioc;
  if (!market && (!m.price || m.price > kHighest)) return RejectReason::InvalidPrice;
  if (m.time_in_force == ouch::TimeInForce::AfterHours && enter) return RejectReason::RiskPostMarketNotAllowed;
  if (m.time_in_force != ouch::TimeInForce::Day && !now) return RejectReason::Other;  // There is no code for it. We have one day and no clock for orders.
  if (m.display != ouch::Display::Visible && m.display != ouch::Display::Attributable) return RejectReason::InvalidDisplay;
  if (m.inter_market_sweep == ouch::YesNo::Yes) return RejectReason::IsoNotAllowed;
  if (m.inter_market_sweep != ouch::YesNo::No || !known(m.cl_ord_id)) return RejectReason::Other;
  if (o.template value<Tag::MinQty>()) return RejectReason::InvalidMinQuantity;
  if (o.template value<Tag::MaxFloor>() || o.template value<Tag::RandomReserves>()) return RejectReason::InvalidMaxFloor;
  if (const auto t = o.template value<Tag::PriceType>(); t != ouch::PriceType::Limit) return of_price_type(known(t));
  if (const auto t = o.template value<Tag::DiscretionPriceType>(); t != ouch::PriceType::Limit) return of_price_type(known_discretion(t));
  if (o.template value<Tag::PegOffset>() || o.template value<Tag::DiscretionPegOffset>()) return RejectReason::PeggingNotAllowed;
  if (o.template value<Tag::DiscretionPrice>() || o.template value<Tag::ExpireTime>()) return RejectReason::Other;
  if (!known(o.template value<Tag::PostOnly>()) || (post && (market || now))) return RejectReason::Other;
  if (const auto t = o.template value<Tag::TradeNow>(); t != ouch::YesNo::PortDefault && t != ouch::YesNo::No) return RejectReason::Other;
  switch (o.template value<Tag::HandleInst>()) {
    case ouch::HandleInst::None: break;
    case ouch::HandleInst::RetailType1:
    case ouch::HandleInst::RetailType2:
    case ouch::HandleInst::RetailPriceImprovement: return RejectReason::RetailNotAllowed;
    default: return RejectReason::InvalidCrossOrder;
  }
  if (!known(o.template value<Tag::SharesLocated>())) return RejectReason::Other;
  // Two orders of one account never trade with each other: what is left of the newer one is
  // canceled. That is what W says, as each of our firms has one account.
  if (const auto a = o.template value<Tag::AiqStrategy>(); a != ouch::AiqStrategy::PortDefault && a != ouch::AiqStrategy::FirmCancelNewest) return RejectReason::InvalidAiq;
  if (o.template value<Tag::AiqGroupId>() != ouch::Text<2>("**")) return RejectReason::InvalidAiq;
  if constexpr (enter) {
    if (!known(m.capacity)) return RejectReason::Other;
    if (m.cross_type != ouch::CrossType::Continuous) return of_crossing(m.cross_type);
    if (const auto t = o.template value<Tag::CustomerType>(); t == ouch::CustomerType::Retail) return RejectReason::RetailNotAllowed;
    else if (!known(t)) return RejectReason::Other;
  }
  return {};
}
template <class M>
Act kind_of(const M& m) {
  return ouch::is_market(m.price) ? Act::Market : m.time_in_force == ouch::TimeInForce::Ioc ? Act::Ioc : m.options.template value<Tag::PostOnly>() == ouch::PostOnly::Yes ? Act::PostOnly : Act::Limit;
}
inline u8 sale(ouch::Side s) { return s == ouch::Side::SellShort ? 1 : s == ouch::Side::SellShortExempt ? 2 : 0; }
inline u8 side(ouch::Side s) { return s != ouch::Side::Buy; }
inline u64 number(const ouch::Options& o, u32 ref) { return u64(o.value<Tag::UserRefIdx>()) << 32 | ref; }
}  // namespace rules

// `firm` is the account's own. `stock` gives the number for a symbol, or 0.
template <class Stock>
Translated to_command(const ouch::Inbound& in, ouch::Read how, u16 trader, const ouch::Firm& firm, Stock stock) {
  using namespace rules;
  Translated t;
  Command& c = t.c;
  c.trader = trader, c.magic = kOutsideMagic;
  Wish w{};
  const bool readable = how == ouch::Read::Ok, options = how >= ouch::Read::UnknownOption;  // Everything but an option.
  auto ours = [&](const ouch::Firm& f) { return f.view().empty() || f == firm; };
  auto finish = [&](Act act) { return c.act = act, set_wish(c, w), t; };
  auto ignore = [&](const char* why) { return t.ignored = why, t; };
  if (how == ouch::Read::UnknownType) return ignore("no such message");
  return std::visit([&]<class M>(const M& m) -> Translated {
    constexpr bool enter = std::is_same_v<M, ouch::EnterOrder>, swap = std::is_same_v<M, ouch::ReplaceOrder>;
    // If the lengths do not add up we do not even know its channel, so there is no number to refuse.
    if (!readable && !options) return ignore("a message of the wrong length");
    // The same number in another channel is another order. A guess could cancel that one.
    if (m.options.channel_unclear) return ignore("its channel can not be told");
    if constexpr (enter) {
      c.id = number(m.options, m.user_ref_num);
      auto refuse = [&](RejectReason why) { return w = {}, w.code = u16(why), c.stock = 0, c.price = c.qty = 0, finish(Act::Refuse); };
      if (!readable) return refuse(RejectReason::Other);
      if (!known(m.side)) return refuse(RejectReason::InvalidSide);
      if (!ours(m.options.template value<Tag::FirmName>())) return refuse(RejectReason::FirmNotAuthorized);
      if (!(c.stock = stock(m.symbol))) return refuse(RejectReason::InvalidSymbol);
      if (const auto why = refusal(m)) return refuse(*why);
      c.side = side(m.side), w.sale = sale(m.side), c.qty = m.quantity, w.group = m.options.template value<Tag::GroupId>(), w.kind = kind_of(m);
      c.price = w.kind == Act::Market ? 0 : u32(m.price);
      return finish(Act::Enter);
    } else if constexpr (swap) {
      c.id = number(m.options, m.user_ref_num), c.target = number(m.options, m.orig_user_ref_num);
      w.sale = 3;
      const auto s = m.options.template get<Tag::Side>();
      w.bad = !readable || refusal(m) || (s && !known(*s));
      if (w.bad) return finish(Act::Swap);
      if (s) c.side = side(*s), w.sale = sale(*s);
      c.qty = m.quantity, w.kind = kind_of(m), c.price = w.kind == Act::Market ? 0 : u32(m.price);
      return finish(Act::Swap);
    } else {
      if (!readable) return ignore("an option that does not belong there, or is wrong");
      if constexpr (requires { m.user_ref_num; }) c.id = number(m.options, m.user_ref_num);
      if constexpr (requires { m.firm; })
        if (!ours(m.firm)) return ignore("this account has another firm");
      if constexpr (std::is_same_v<M, ouch::CancelOrder> || std::is_same_v<M, ouch::ModifyOrder>) {
        c.target = std::exchange(c.id, 0), c.qty = m.quantity;
        if constexpr (std::is_same_v<M, ouch::CancelOrder>) return finish(Act::Reduce);
        else {
          if (!known(m.side)) return ignore("no such side");
          // The answer repeats these two, and it says nothing that the document does not allow.
          if (!known(m.options.template value<Tag::SharesLocated>()) || !ouch::tidy(m.options.template get<Tag::LocateBroker>().value_or(""))) return ignore("a locate that can not be");
          return c.side = side(m.side), w.sale = sale(m.side), finish(Act::Modify);
        }
      } else if constexpr (std::is_same_v<M, ouch::MassCancelRequest>) {
        if (!m.symbol.view().empty() && !(c.stock = stock(m.symbol))) return ignore("no such stock");
        if (const auto g = m.options.template get<Tag::GroupId>()) w.bad = true, w.group = *g;
        if (const auto s = m.options.template get<Tag::Side>()) {
          if (!known(*s)) return ignore("no such side");
          w.sale = u8(1 << (side(*s) + sale(*s)));
        }
        return finish(Act::MassCancel);
      } else if constexpr (std::is_same_v<M, ouch::DisableEntryRequest>) {
        return finish(Act::Block);
      } else if constexpr (std::is_same_v<M, ouch::EnableEntryRequest>) {
        return finish(Act::Unblock);
      } else {
        return c.id = number(m.options, 0), finish(Act::Query);
      }
    }
  }, in);
}
// The same from the bytes of the message.
template <class Stock>
Translated to_command(std::string_view message, u16 trader, const ouch::Firm& firm, Stock stock) {
  ouch::Inbound in;
  const ouch::Read how = ouch::read(message, in);
  return to_command(in, how, trader, firm, stock);
}

// Why the core refused an order, in the words of OUCH.
inline ouch::RejectReason reject_reason(Why why, u64 code) {
  switch (why) {
    case Why::NotTaken: return ouch::RejectReason(code);
    case Why::DayOver: return ouch::RejectReason::DestinationClosed;
    case Why::Blocked: return ouch::RejectReason::FirmNotAuthorized;
    case Why::UnknownStock: return ouch::RejectReason::InvalidSymbol;
    case Why::BadPrice: return ouch::RejectReason::InvalidPrice;
    case Why::BadQty: return ouch::RejectReason::InvalidQuantity;
    default: return ouch::RejectReason::ProcessingError;  // BookFull.
  }
}
inline ouch::CancelReason cancel_reason(Why why, bool ioc) {
  switch (why) {
    case Why::Asked: return ouch::CancelReason::UserRequested;
    case Why::NoMoreToTrade: return ioc ? ouch::CancelReason::ImmediateOrCancel : ouch::CancelReason::System;  // System: a market order for the day.
    case Why::OwnOrder: return ouch::CancelReason::SelfMatchPrevention;
    case Why::WouldTrade: return ouch::CancelReason::PostOnlyWouldSlideBook;
    case Why::DayOver: return ouch::CancelReason::Timeout;
    default: return ouch::CancelReason::System;
  }
}
}  // namespace flux::nasdaq
