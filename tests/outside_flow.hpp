// Commands as they come from outside, for tests. All kinds, some of them nonsense.
#pragma once
#include "nasdaq/edge.hpp"
#include "snapshot_world.hpp"

namespace flux {
// Four traders from outside and three of our own, in three stocks, near one price. All kinds of
// commands, some of them nonsense, over one day. The middle of `most` commands is the busy part.
struct Flow {
  Random rnd;
  u64 most, n = 0;
  std::array<u64, 8> id{};
  std::array<std::array<u32, 8>, 8> number{};  // By trader and channel.
  static u32 price(u64 roll) { return 1000 + u32(roll); }
  Command next() {
    Command c{};
    Wish w{};
    c.magic = kCommandMagic, c.t = i64(++n);
    const u64 roll = rnd.below(1000);
    c.trader = u16(1 + rnd.below(7)), c.side = u8(rnd.below(2)), c.price = price(rnd.below(8)) + (c.side ? 3 : 0), c.qty = 1 + u32(rnd.below(60));
    c.stock = u16(1 + rnd.below(3));
    auto finish = [&](Act act) { return c.act = act, c.magic = kOutsideMagic, set_wish(c, w), c; };
    if (n < 40) {  // Some orders before anybody is an account, also of those who want to be one.
      if (rnd.below(8) == 0) return c.trader = u16(1 + rnd.below(4)), finish(Act::Account);
    } else if (n == 40) {
      return finish(Act::Day);
    } else if (n == most - most / 10) {
      return finish(Act::EndDay);
    } else if (roll < 5) {
      return c.trader = u16(rnd.below(20) ? 1 + rnd.below(4) : rnd.below(300)), finish(rnd.below(3) ? Act::Account : Act::Day);
    }
    if (c.trader > 4 || n < 40 || rnd.below(50) == 0) {  // Our own format. Also from somebody who is an account.
      c.id = ++id[c.trader] | u64(1) << 41;               // Apart from the numbers of the others, so that both can be told apart here.
      c.act = roll < 500 ? Act::Limit : roll < 550 ? Act::PostOnly : roll < 600 ? Act::Ioc : roll < 900 ? Act::Cancel : Act::Replace;
      c.target = (id[c.trader] - rnd.below(std::min<u64>(id[c.trader], 20))) | u64(1) << 41;
      return c;
    }
    const u64 channel = rnd.below(4) ? 0 : 1 + rnd.below(3);
    u32& last = number[c.trader][channel];
    const u32 mine = roll % 37 ? last + 1 + u32(rnd.below(30) ? 0 : rnd.below(5)) : last - u32(rnd.below(std::min<u32>(last + 1, 3)));
    c.id = channel << 32 | mine;
    const u32 recent = last - u32(rnd.below(std::min<u32>(last + 1, 15)));
    w.kind = Act(rnd.below(10) ? rnd.below(4) : 0), w.sale = u8(c.side ? rnd.below(3) : 0), w.group = u16(rnd.below(3));
    if (rnd.below(60) == 0) switch (rnd.below(8)) {
        case 0: c.price = u32(rnd.below(2)) * kPrices; break;
        case 1: c.qty = u32(rnd.below(2)) * (kMaxQty + 1); break;
        case 2: c.stock = u16(rnd.below(2) * 65'535); break;
        case 3: c.side = u8(rnd.below(256)); break;
        case 4: w.kind = Act(rnd.below(256)); break;
        case 5: w.sale = u8(rnd.below(256)); break;
        case 6: c.id |= rnd.below(1 << 20) << 40; break;
        case 7: c.trader = u16(rnd.below(2) ? 0 : rnd.below(65'536)); break;
      }
    if (roll < 480) return last = std::max(last, mine), finish(Act::Enter);
    c.target = channel << 32 | recent;
    if (roll < 700) {
      if (rnd.below(3)) w.sale = 3;
      w.bad = rnd.below(20) == 0;
      return last = std::max(last, mine), finish(Act::Swap);
    }
    if (roll < 850) return c.id = 0, c.qty = rnd.below(2) ? 0 : c.qty, finish(Act::Reduce);
    if (roll < 940) return c.id = 0, finish(Act::Modify);
    last = std::max(last, mine);
    if (roll < 955) return c.stock = u16(rnd.below(4)), w.sale = u8(rnd.below(16)), w.bad = u8(rnd.below(2)), finish(Act::MassCancel);
    if (roll < 965) return finish(Act::Block);
    if (roll < 980) return finish(Act::Unblock);
    if (roll < 990) return finish(Act::Query);
    return w.code = u16(rnd.below(64)), finish(Act::Refuse);
  }
};
}  // namespace flux
