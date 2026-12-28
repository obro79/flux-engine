// The day as Nasdaq's documents tell it, worked out from the log and from nothing else.
//
// This follows the exchange's log with a book of its own. Each record makes some messages:
// OUCH answers in the stream of the account that they are for, and ITCH messages about every
// order and trade in one public stream. They get their numbers here, in the order of the log.
// So message N is the same after a restart, after a takeover and on either machine.
// The time in a message comes out of the log as well.
//
// The day in the log:
//   Day       has the name of the session and the midnight before it. ITCH: messages begin.
//   List      a stock has a name now. ITCH: Stock Directory and Trading Action, "trading".
//   Account   a trader who uses OUCH, with a stream of its own.
//   OpenDay   ITCH: system hours and market hours begin, and every order that waits already.
//             OUCH: start of day. A stock or an account can still be added after this.
//   EndDay    OUCH: end of day, and all day orders are canceled (reason T). ITCH: market
//             hours end, the orders go, system hours end, messages end.
// The first Day and the first name of a stock count. Orders in the exchange's own format may
// be for a stock without a name. It gets one when the first of them comes: #7 for number 7.
//
// Both machines read the same records with this same code. So a record that stops one stops
// the other too, and again at every start. That must never happen, whoever wrote the record:
// what makes no sense is left out, and nothing here may throw because of what a record says.
#pragma once
#include <functional>
#include <memory>
#include <unordered_map>

#include "itch.hpp"
#include "rules.hpp"
#include "soup.hpp"

namespace flux::nasdaq {
// What the text of a Command from outside begins with. Messages of clients follow it.
struct Stamp {
  i64 wall;  // Nanoseconds since 1970, when nasdaq_gate got the message.
  i64 gate;  // Which connection of a nasdaq_gate to the exchange brought it,
  u64 n;     // and it was the nth thing on that one.
};
struct DayText {
  i64 midnight;  // The one before, in New York.
  char session[10], zero[6];
};
struct AccountText {
  char user[6], firm[4];
};
// How names are written: that of a stock, a firm or a session.
inline bool plain(std::string_view s, size_t most) {
  return !s.empty() && s.size() <= most && std::all_of(s.begin(), s.end(), [](char c) { return c > ' ' && c <= '~' && !(c >= 'a' && c <= 'z'); });
}
inline std::string stamped(const Stamp& s, std::string_view text) { return std::string(bytes(s)).append(text); }

class Edge {
 public:
  using Make = std::function<std::unique_ptr<soup::Messages>(const std::string& name, u16 trader)>;  // Trader 0: the public stream.
  struct Account {
    u16 trader;
    std::string user, firm;
    std::unique_ptr<soup::Messages> stream;
    bool operator==(const Account& o) const { return trader == o.trader && user == o.user && firm == o.firm; }
  };

  explicit Edge(Make make, u32 orders = kMaxOrders) : make_(std::move(make)), book_(orders) {}

  // The next record of the log. `tails` is what follows the command in it.
  void follow(const Command& c, std::string_view tails = {}) {
    if (is_session_mark(c)) {
      // From here on the times can be from another machine, whose clock may be days ahead. So the
      // day goes on from the last thing that happened, until a gateway says what time it is.
      return void((exchange_ = wall_at_ = c.t, wall_ = midnight_ + i64(time_)));
    }
    if (c.act == Act::Login) return;
    // The exchange does what the command says, whatever is in the text. So this can not refuse
    // one either, and a text that makes no sense only leaves an answer out.
    std::string text = from_outside(c) ? text_of(tails) : "";
    if (Stamp s; text.size() >= sizeof s) {
      memcpy(&s, text.data(), sizeof s);
      text.erase(0, sizeof s);
      newest_ = s;
      // One from before this day, or later than a message can say, is no time.
      if (s.wall >= midnight_ && (itch_ ? s.wall - midnight_ <= kLatest : s.wall < i64(1) << 62)) wall_ = s.wall, wall_at_ = c.t;
    }
    // Our clock counts from the start of the computer. The last thing from outside says what
    // time that was in New York. Times never go back, whatever the clocks do.
    time_ = std::max(time_, u64(std::clamp<i64>(wall_ + (c.t - wall_at_) - midnight_, 0, kLatest)));
    events_.clear();
    if (c.act == Act::EndDay && open_) end_begins();
    book_.apply(c, events_);
    switch (c.act) {
      case Act::Day: return begin_day(text);
      case Act::List: return list(c.stock, text);
      case Act::Account: return account(c.trader, text);
      case Act::OpenDay: return open_day();
      default: break;
    }
    if (open_ || over_) tell(c, text);
    if (c.act == Act::EndDay && open_) end_ends();
  }

  i64 exchange() const { return exchange_; }  // The newest session of the exchange in the log.
  const Stamp& newest() const { return newest_; }  // Of the last thing from outside.
  bool begun() const { return bool(itch_); }
  bool opened() const { return open_ || over_; }
  bool over() const { return over_; }
  const std::string& session() const { return session_; }
  i64 last() const { return midnight_ + i64(time_); }  // The time of the newest message, since 1970.
  soup::Messages& prices() { return *itch_; }
  const std::map<u16, Account>& accounts() const { return accounts_; }
  Account* find(u16 trader) {
    const auto i = accounts_.find(trader);
    return i == accounts_.end() ? nullptr : &i->second;
  }
  Account* find(std::string_view user, std::string_view firm) {  // One that has this name or this firm.
    for (auto& [trader, a] : accounts_)
      if (a.firm == firm || soup::same_word(a.user, user)) return &a;
    return nullptr;
  }
  u16 stock(std::string_view name) const {
    const auto i = number_.find(std::string(name));
    return i == number_.end() ? 0 : i->second;
  }
  std::string name_of(u16 stock) const { return stock < kStocks ? name_[stock] : ""; }
  bool is_outside(u16 trader) const { return book_.is_outside(trader); }
  const Matcher& book() const { return book_; }

  // All that it knows, one way or the other, for a new one that goes on from here. It comes
  // from the log alone, so after the same record it is the same on both machines, byte for byte.
  template <class Io>
  void carry(Io& io) {
    book_.carry(io);
    io(newest_), io(exchange_), io(wall_), io(wall_at_), io(midnight_), io(time_), io(refs_), io(match_), io(open_), io(over_);
    io.text(session_);
    if constexpr (Io::kReads) {
      // The clock of a day is behind its midnight, and not later than a message can say. No record makes another one.
      constexpr i64 kFar = i64(1) << 61;
      const bool day = !session_.empty(), midnight = day ? midnight_ >= -kLongestDay && midnight_ < 2 * kFar : midnight_ == 0;
      if (!midnight || time_ > kLatest || wall_ < midnight_ || wall_ - midnight_ > (day ? kLatest : 2 * kFar) || wall_at_ < -kFar || wall_at_ > kFar)
        throw std::runtime_error("a state with a time that can not be");
    }
    if (!session_.empty()) stream(io, itch_, 0);
    for (u16 stock = 1; stock < kStocks; stock++) {
      io.text(name_[stock]);
      if (Io::kReads && !name_[stock].empty()) number_[name_[stock]] = stock;
    }
    std::vector<u16> traders;
    for (auto& [trader, a] : accounts_) traders.push_back(trader);
    io.list(traders);
    for (u16 trader : traders) {
      if (Io::kReads && !book_.is_outside(trader)) throw std::runtime_error("a state with an account that the exchange does not have");
      Account& a = accounts_[trader];
      a.trader = trader, io.text(a.user), io.text(a.firm), stream(io, a.stream, trader);
    }
    std::vector<u64> keys;
    for (auto& [k, l] : live_) keys.push_back(k);
    std::sort(keys.begin(), keys.end());
    io.list(keys);
    if constexpr (Io::kReads) live_.reserve(keys.size());
    for (u64 k : keys) {
      Live& l = live_[k];
      io(l.ref), io(l.price), io(l.open), io(l.side), io(l.capacity), io(l.named), io(l.ioc);
    }
  }

 private:
  struct Live {
    u64 ref;  // What everybody knows it by, in both formats.
    u32 price, open;
    ouch::Side side;
    ouch::Capacity capacity;
    bool named, ioc;  // Whether its firm is shown.
  };
  Make make_;
  Matcher book_;
  std::vector<Event> events_;
  std::unordered_map<u64, Live> live_;
  std::vector<std::string> name_ = std::vector<std::string>(kStocks);
  std::unordered_map<std::string, u16> number_;  // Asked for with every order.
  std::map<u16, Account> accounts_;
  std::unique_ptr<soup::Messages> itch_;
  std::string session_, out_;
  Stamp newest_{};
  i64 exchange_ = 0, wall_ = 0, wall_at_ = 0, midnight_ = 0;
  u64 time_ = 0, refs_ = 0, match_ = 0;
  bool open_ = false, over_ = false;

  static constexpr i64 kLatest = (i64(1) << 48) - 1;  // More does not fit in 6 bytes. That is after 78 hours.
  static constexpr i64 kLongestDay = i64(25) * 3600 * 1'000'000'000;  // When the clocks go back.
  static u64 key(u16 trader, u64 id) { return Orders::key(trader, id); }
  template <class Io>
  void stream(Io& io, std::unique_ptr<soup::Messages>& s, u16 trader) {
    std::string state;
    if constexpr (!Io::kReads) state = s->state();
    io.text(state);
    if constexpr (Io::kReads) s = make_(session_, trader), s->go_on(state);
  }

  // ---- The day.
  void begin_day(std::string_view text) {
    DayText d;
    if (itch_ || text.size() != sizeof d) return;
    memcpy(&d, text.data(), sizeof d);
    // The next gateway that begins finds no day then, and writes a better one.
    if (!plain({d.session, sizeof d.session}, sizeof d.session) || d.midnight > wall_ || d.midnight < wall_ - kLongestDay) return;
    session_.assign(d.session, sizeof d.session), midnight_ = d.midnight;
    time_ = u64(std::clamp<i64>(wall_ - midnight_, 0, kLatest));
    itch_ = make_(session_, 0);
    event('O');
  }
  void list(u16 stock, std::string_view text) {
    const std::string name(text);
    if (!itch_ || over_ || stock == 0 || stock >= kStocks || !name_[stock].empty() || !plain(name, 8) || number_.contains(name)) return;
    if (name[0] == '#' && name != "#" + std::to_string(stock)) return;  // It could be in the way of another one.
    name_[stock] = name, number_[name] = stock;
    auto r = itch::make<itch::StockDirectory>(stock, time_);
    // We know nothing of the company behind it. So this is as little as the document allows.
    r.stock = Alpha<8>(name), r.category = ' ', r.financial = ' ', r.round_lot = 100, r.round_lots_only = 'N', r.classification = 'C', r.sub_type = Alpha<2>("Z");
    r.authenticity = 'T', r.short_sale_threshold = ' ', r.ipo = ' ', r.luld_tier = ' ', r.etp = ' ', r.etp_leverage = 0, r.inverse = 'N';
    say(r);
    auto h = itch::make<itch::TradingAction>(stock, time_);
    h.stock = r.stock, h.state = 'T', h.reserved = ' ', h.reason = Alpha<4>("");
    say(h);
  }
  void account(u16 trader, std::string_view text) {
    AccountText a;
    if (!itch_ || over_ || accounts_.contains(trader) || !book_.is_outside(trader) || text.size() != sizeof a) return;
    memcpy(&a, text.data(), sizeof a);
    auto trimmed = [](std::string_view s) { return std::string(s.substr(0, s.find_last_not_of(' ') + 1)); };
    const std::string user = trimmed({a.user, sizeof a.user}), firm = trimmed({a.firm, sizeof a.firm});
    if (user.empty() || !plain(firm, sizeof a.firm)) return;
    // Two accounts of one firm could trade with each other, and a user has one stream. The first one counts.
    if (find(user, firm)) return;
    Account& x = accounts_.emplace(trader, Account{trader, user, firm, make_(session_, trader)}).first->second;
    if (open_) answer(x, ouch::SystemEvent{time_, ouch::EventCode::StartOfDay});
  }
  void open_day() {
    if (!itch_ || open_ || over_) return;
    open_ = true;
    event('S'), event('Q');
    for (auto& [trader, a] : accounts_) answer(a, ouch::SystemEvent{time_, ouch::EventCode::StartOfDay});
    for (u16 stock = 1; stock < kStocks; stock++)
      book_.each_order(stock, [&](u8 side, u32 price, u16 trader, u64 id, u32 open, u32) {
        needs_name(stock);
        Live& l = live_[key(trader, id)] = {++refs_, price, open, side ? ouch::Side::Sell : ouch::Side::Buy, ouch::Capacity::Principal, false, false};
        add(l, trader, stock);
      });
  }
  void end_begins() {
    for (auto& [trader, a] : accounts_) answer(a, ouch::SystemEvent{time_, ouch::EventCode::EndOfDay});
    event('M');
  }
  void end_ends() {
    event('E'), event('C');
    open_ = false, over_ = true;
    live_.clear();
  }
  void needs_name(u16 stock) {
    if (name_[stock].empty()) list(stock, "#" + std::to_string(stock));
  }

  // ---- The public stream.
  void say(std::string_view m) {
    if (!over_) itch_->add(m);  // After the end of messages there are none, also if somebody trades on in our own format.
  }
  template <class M>
  void say(const M& m) { say(raw(m)); }
  void event(char code) {
    auto m = itch::make<itch::SystemEvent>(0, time_);
    m.event = code;
    say(m);
  }
  void add(const Live& l, u16 trader, u16 stock) {
    itch::AddOrderNamed m = itch::make<itch::AddOrderNamed>(stock, time_);
    m.order = l.ref, m.side = l.side == ouch::Side::Buy ? 'B' : 'S', m.shares = l.open, m.stock = Alpha<8>(name_[stock]), m.price = l.price;
    if (const Account* a = l.named ? find(trader) : nullptr) return m.mpid = Alpha<4>(a->firm), say(m);
    m.head.type = itch::AddOrder::kType;
    say(raw(m).substr(0, sizeof(itch::AddOrder)));
  }
  void gone(u16 stock, u64 ref) {
    auto m = itch::make<itch::Deleted>(stock, time_);
    m.order = ref, say(m);
  }
  void less(u16 stock, const Live& l, u64 shares) {  // l.open is what is left.
    if (!l.open) return gone(stock, l.ref);
    auto m = itch::make<itch::Cancelled>(stock, time_);
    m.order = l.ref, m.shares = shares, say(m);
  }

  // ---- The answers.
  template <class M>
  void answer(Account& a, const M& m) {
    out_.clear();
    ouch::write(out_, m);
    a.stream->add(out_);
  }
  // With the channel of the order, if it has one.
  template <class M>
  void answer(u16 trader, u64 id, M m) {
    Account* a = find(trader);
    if (!a) return;
    if (const u8 channel = u8(id >> 32)) m.options.template set<ouch::Tag::UserRefIdx>(channel);
    answer(*a, m);
  }
  // What the message asked for, as far as the answer has a place for it. Channel 0 is none.
  template <class M>
  static void echo(ouch::Options& to, const ouch::Options& from) {
    for (u8 tag = 1; tag <= ouch::kLastTag; tag++)
      if (ouch::is_in(M::kOptions, tag) && (tag != u8(ouch::Tag::UserRefIdx) || from.value<ouch::Tag::UserRefIdx>())) [&]<size_t... I>(std::index_sequence<I...>) {
        ([&] {
          if constexpr (constexpr auto T = ouch::Tag(I); !std::is_void_v<ouch::OptionType<T>>)
            if (I == tag)
              if (const auto v = from.get<T>()) to.set<T>(*v);
        }(), ...);
      }(std::make_index_sequence<ouch::kLastTag + 1>{});
  }

  // The message that a command was made from. If the command says anything else than its text, the text is
  // worth nothing: the books go by the command, and what the public hears has to be what is in them.
  ouch::Inbound asked_for(const Command& c, std::string_view text) {
    ouch::Inbound m;
    const ouch::Read how = ouch::read(text, m);
    if (const Account* a = from_outside(c) ? find(c.trader) : nullptr) {
      Translated t = to_command(m, how, c.trader, ouch::Firm(std::string_view(a->firm)), [&](const ouch::Symbol& s) { return stock(s.view()); });
      Wish w = wish(t.c);
      w.more = wish(c).more, t.c.t = c.t, set_wish(t.c, w);
      if (!t.ignored && bytes(t.c) == bytes(c)) return m;
    }
    return ouch::AccountQueryRequest{};  // It says nothing.
  }

  // What one command did. First its events go through, and then we know whether the new order
  // waits in the book. Only then is it public: one that trades at once is never shown.
  void tell(const Command& c, std::string_view text) {
    if (events_.empty()) return;
    const ouch::Inbound asked = asked_for(c, text);
    u64 in = 0;     // The order that this command brings, until it is dead.
    u64 before = 0;  // The number of the one whose place it takes, until that is told.
    bool renamed = false;
    auto old_goes = [&](u16 stock) {
      if (before) gone(stock, std::exchange(before, 0));
    };
    u16 stock = 0;
    for (const Event& e : events_) {
      if (e.what == What::LevelSet) continue;
      if (e.stock && e.stock < kStocks) stock = e.stock;
      const u64 k = key(e.trader, e.order);
      switch (e.what) {
        case What::Accepted: {
          needs_name(stock);
          in = k;
          Live& l = live_[k] = {++refs_, e.price, e.open, e.side ? ouch::Side::Sell : ouch::Side::Buy, ouch::Capacity::Principal, false, false};
          if (const auto* m = std::get_if<ouch::EnterOrder>(&asked)) accepted(e, l, *m);
          break;
        }
        case What::Replaced: {
          const auto i = live_.find(k);
          if (i == live_.end()) break;
          Live l = i->second;
          live_.erase(i);
          in = key(e.trader, e.request);
          const u32 had = l.open;
          l.open = e.open;
          if (c.act == Act::Replace && e.price == l.price && e.open <= had) {  // It keeps its place, and its number.
            if (e.open < had) less(stock, l, had - e.open);
            live_[in] = l, in = 0;
            break;
          }
          before = l.ref;
          l.ref = ++refs_, l.price = e.price;
          if (const auto* m = std::get_if<ouch::ReplaceOrder>(&asked)) renamed = replaced(e, l, *m);
          if (renamed || !l.open) old_goes(stock);  // The replace message can not change whose name is shown.
          if (l.open) live_[in] = l;
          else in = 0;
          break;
        }
        case What::Traded: {
          const auto i = live_.find(k);
          if (i == live_.end()) break;
          Live& l = i->second;
          l.open = e.open;
          old_goes(stock);
          if (e.maker) {
            match_++;
            auto m = itch::make<itch::Executed>(stock, time_);
            m.order = l.ref, m.shares = e.qty, m.match = match_, say(m);
          }
          answer(e.trader, e.order, ouch::Executed{time_, u32(e.order), u32(e.qty), e.price, e.maker ? ouch::Liquidity::Added : ouch::Liquidity::Removed, match_, {}});
          if (!l.open) live_.erase(i), in = k == in ? 0 : in;
          break;
        }
        case What::Canceled:
        case What::Modified: {
          const auto i = live_.find(k);
          if (i == live_.end()) break;
          Live& l = i->second;
          l.open = e.open;
          old_goes(stock);
          if (k != in && e.qty) less(stock, l, e.qty);
          if (e.what == What::Modified) modified(e, l, asked);
          else canceled(e, l);
          if (!l.open) live_.erase(i), in = k == in ? 0 : in;
          break;
        }
        case What::Rejected: rejected(c, e, asked); break;
        case What::Done: done(c, e, asked); break;
        default: break;
      }
    }
    const auto i = live_.find(in);
    if (i == live_.end()) return;  // Also if `in` is 0.
    const Live& l = i->second;
    if (!before) return add(l, u16(in >> 48), stock);
    auto m = itch::make<itch::Replaced>(stock, time_);
    m.order = before, m.new_order = l.ref, m.shares = l.open, m.price = l.price, say(m);
  }
  void accepted(const Event& e, Live& l, const ouch::EnterOrder& m) {
    l.side = m.side, l.capacity = m.capacity, l.named = m.display == ouch::Display::Attributable, l.ioc = m.time_in_force == ouch::TimeInForce::Ioc;
    ouch::Accepted a{time_, m.user_ref_num, m.side, m.quantity, m.symbol, m.price, m.time_in_force, m.display, l.ref, m.capacity, m.inter_market_sweep, m.cross_type, ouch::OrderState::Live, m.cl_ord_id, {}};
    echo<ouch::Accepted>(a.options, m.options);
    if (Account* to = find(e.trader)) answer(*to, a);
  }
  bool replaced(const Event& e, Live& l, const ouch::ReplaceOrder& m) {
    const bool was = std::exchange(l.named, m.display == ouch::Display::Attributable);
    l.side = m.options.get<ouch::Tag::Side>().value_or(l.side), l.ioc = m.time_in_force == ouch::TimeInForce::Ioc;
    ouch::Replaced a{time_, m.orig_user_ref_num, m.user_ref_num, l.side, l.open, ouch::Symbol(std::string_view(name_[e.stock])), m.price, m.time_in_force, m.display, l.ref, l.capacity, m.inter_market_sweep,
                     ouch::CrossType::Continuous, l.open ? ouch::OrderState::Live : ouch::OrderState::Dead, m.cl_ord_id, {}};
    echo<ouch::Replaced>(a.options, m.options);
    if (Account* to = find(e.trader)) answer(*to, a);
    return was != l.named;
  }
  void canceled(const Event& e, const Live& l) {
    if (e.why != Why::OwnOrder) return answer(e.trader, e.order, ouch::Canceled{time_, u32(e.order), u32(e.qty), cancel_reason(e.why, l.ioc), {}});
    // The order that it met is still the next one to trade there.
    const auto [price, open] = book_.front(e.stock, e.side ^ 1);
    answer(e.trader, e.order, ouch::AiqCanceled{time_, u32(e.order), u32(e.qty), ouch::CancelReason::SelfMatchPrevention, std::min(u32(e.qty), open), price, ouch::Liquidity::Removed,
                                                ouch::AiqStrategy::FirmCancelNewest, {}});
  }
  void modified(const Event& e, Live& l, const ouch::Inbound& asked) {
    ouch::Modified a{time_, u32(e.order), l.side, e.open, {}};
    if (const auto* m = std::get_if<ouch::ModifyOrder>(&asked)) l.side = a.side = m->side, echo<ouch::Modified>(a.options, m->options);
    answer(e.trader, e.order, a);
  }
  void rejected(const Command& c, const Event& e, const ouch::Inbound& asked) {
    if (!from_outside(c)) return;
    ouch::ClOrdId name;
    if (const auto* m = std::get_if<ouch::EnterOrder>(&asked)) name = m->cl_ord_id;
    if (const auto* m = std::get_if<ouch::ReplaceOrder>(&asked)) name = m->cl_ord_id;
    if (!known(name)) name = {};  // That may be the reason. We send nothing that the document does not allow.
    const auto why = e.why == Why::Blocked && c.act == Act::Swap ? ouch::RejectReason::ReplaceNotAllowed : reject_reason(e.why, e.qty);
    answer(e.trader, e.request, ouch::Rejected{time_, u32(e.request), why, name, {}});
  }
  void done(const Command& c, const Event& e, const ouch::Inbound& asked) {
    Account* to = find(e.trader);
    if (!to) return;
    if (const auto* m = std::get_if<ouch::MassCancelRequest>(&asked)) {
      ouch::MassCancelResponse a{time_, m->user_ref_num, m->firm, m->symbol, {}};
      return echo<ouch::MassCancelResponse>(a.options, m->options), answer(*to, a);
    }
    if (const auto* m = std::get_if<ouch::DisableEntryRequest>(&asked)) return answer(e.trader, e.request, ouch::DisableEntryResponse{time_, m->user_ref_num, m->firm, {}});
    if (const auto* m = std::get_if<ouch::EnableEntryRequest>(&asked)) return answer(e.trader, e.request, ouch::EnableEntryResponse{time_, m->user_ref_num, m->firm, {}});
    if (c.act == Act::Query) answer(e.trader, e.request, ouch::AccountQueryResponse{time_, u32(std::min<u64>(e.qty + 1, ~u32(0))), {}});
  }
};
}  // namespace flux::nasdaq
