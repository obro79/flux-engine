# Orders the way Nasdaq takes them

What [OUCH 5.0](https://www.nasdaqtrader.com/content/technicalsupport/specifications/TradingProducts/OUCH5.0.pdf) demands, one row for each rule, message, option and code. Revision 1.05 of October 7, 2025, in our own words.
OUCH messages travel inside [SoupBinTCP 3.00](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf), which numbers and repeats them.

[`src/nasdaq/ouch.hpp`](src/nasdaq/ouch.hpp) reads and writes every message, option and code below, and [`src/nasdaq/soup.hpp`](src/nasdaq/soup.hpp) does both ends of a connection.
The column "Ours" is what our exchange does with each one when it comes through [`nasdaq_gate`](src/nasdaq_gate.cpp). `tests/nasdaq_rules.py` asks the running programs for each row, reads this page, and fails if a row begins with anything else than it saw. "Refused" means that the order is rejected with that code. On a replace the same thing cancels the old order, as the document wants.
Nothing here has talked to Nasdaq. The documents were the only thing to compare with.

[Rules](#rules) · [Messages in](#messages-from-the-client) · [Messages out](#messages-from-the-exchange) · [Options](#options) · [Codes](#codes) · [Where the documents are unclear, and what we chose](#where-the-documents-are-unclear-and-what-we-chose) · [Two readings compared](#two-readings-compared)

## Rules

| Rule | What the document demands | Ours |
|---|---|---|
| Numbers on the wire | Big-endian. Sizes and prices are unsigned, the two peg offsets are signed | Same |
| Text on the wire | Padded with spaces on the right. Upper and lower case may both occur | Same |
| Price | 8 bytes, in ten-thousandths of a dollar. At most $199,999.99 | Different. The same unit, but at most $107,374.1823, as our core counts to 2^30. Anything above is refused with `0x001D` |
| Market order | A price of $214,748.3647 (`7FFFFFFF`) or of exactly $200,000 | Same. What does not trade is canceled at once, with reason `I` for an IOC order and `Z` for one of the day |
| Order quantity | From 1 to 999,999 | Same |
| UserRefNum | Starts at 1, and always rises during the day. Each order, replacement, mass cancel, and disabling or enabling of order entry needs a new one. A lower one than the last is taken for a repeat and ignored | Same. Holes are allowed |
| UserRefIdx | If it is there, each value is a channel with a UserRefNum count of its own. A replace has to name the channel of its order. 0 counts as no channel when the exchange answers | Same. 256 channels for each account |
| Time in force `6` | Needs option 15, the time to live | Refused with `0x000F`. There is no clock for orders |
| Handling, option 17 | Each code belongs to certain cross types, see [there](#handling-option-17) | Different: there are no cross types, so only a space is taken |
| ClOrdID | 14 letters, digits or spaces. Not checked for repeats | Same. One with anything else in it is refused with `0x000F`, and the answer leaves it out |
| Repeats | Every message from the client can be sent again without harm | Same. An account query is answered each time, and so is a modify, because neither has a number of its own |
| Order of work | Messages of one connection are handled in the order they came | Same |
| Two hosts | An account can be on two machines that mirror each other. Both take orders and both send every answer | Different. Two machines have the same streams under the same numbers. Only the one that leads lets anybody log in. The other closes the connection at once |
| Replace: old order gone, or new number used before | Ignored without an answer. The new number is not used up | Same |
| Replace: old order alive, new details not valid | The old order is canceled. The new number is not used up | Same. The cancel has reason `Z`. Whatever would be refused on an order is not valid here |
| Replace: old order can not be canceled now | Rejected. The old order stays as it was, and the new number is used up | Same. The only such time is while order entry is disabled: `0x0015` |
| Replace: all well | Replaced. The new order goes to the back of the queue at its price | Same |
| Replace: quantity | Counts the whole chain: what has traded, what self match prevention took off, and what is still wanted. At most 999,999 for the chain | Same. An order that self match prevention hits is gone whole, so there is no chain after it |
| Replace: options left out | Go back to their defaults. Firm and group are kept from the first order | Same |
| Cancel: quantity | The most that may trade in total from now on. 0 cancels the rest. The order keeps its place in the queue | Same |
| Cancel: nothing to do | Ignored without an answer. There is no "too late" message | Same |
| Modify | Changes only the side, between the three kinds of selling, or lowers the quantity. The order keeps its place. A higher quantity is ignored | Same |
| Accepted, then dead | If the order state is `D`, nothing more comes for that order | Same |
| Rejected | The UserRefNum is used up | Same |
| Cancel pending and cancel reject | Sent once for each order. More cancels for it are ignored | Never sent. There are no crosses, so a cancel never has to wait |
| Broken trade | Always after the execution it breaks | Never sent. A trade stands. Nobody can take one back |
| End of day | No new orders. Broken trades and cancels can still come | Same. Every order that waits is canceled with reason `T`. New ones are refused with `0x0002` |

## Messages from the client

"Options: length may be left out" means that the message may end right after its last field. Otherwise two bytes with the length of the options are always there, `0000` if there are none.

| Type | Message | What the document demands: field, and the byte where it starts | Ours |
|---|---|---|---|
| `O` | Enter order | UserRefNum 1, side 5, quantity 6, symbol 10, price 18, time in force 26, display 27, capacity 28, sweep 29, cross type 30, ClOrdID 31, options' length 45. Options: 2 3 4 5 6 7 9 10 11 12 13 15 16 17 24 25 26 28 29 30 | Same. What it may hold is below |
| `U` | Replace order | Old UserRefNum 1, new UserRefNum 5, quantity 9, price 13, time in force 21, display 22, sweep 23, ClOrdID 24, options' length 38. Options: 3 5 6 7 9 10 11 12 13 15 16 17 25 26 27 28 29 30 | Same. It is one command in the log, so no trade can come in between |
| `X` | Cancel order | UserRefNum 1, quantity 5, options' length 9. Options, length may be left out: 28 | Same |
| `M` | Modify order | UserRefNum 1, side 5, quantity 6, options' length 10. Options, length may be left out: 25 26 28 | Same |
| `C` | Mass cancel | UserRefNum 1, firm 5, symbol 9 (spaces: all), options' length 17. Options: 24 27 28. Group 0 cancels the orders without a group, no group cancels all | Same. For another firm or an unknown stock it is ignored |
| `D` | Disable order entry | UserRefNum 1, firm 5, options' length 9. Options: 28. New orders of that firm are blocked | Same. For another firm it is ignored |
| `E` | Enable order entry | UserRefNum 1, firm 5, options' length 9. Options: 28. Takes the block away | Same. For another firm it is ignored |
| `Q` | Account query | Options' length 1. Options, length may be left out: 28. Asks for the next free UserRefNum | Same |

## Messages from the exchange

All begin with the type at byte 0 and the time at byte 1, eight bytes of nanoseconds since midnight. All but `S` have the UserRefNum at 9.

| Type | Message | What the document demands: field, and the byte where it starts | Ours |
|---|---|---|---|
| `S` | System event | Event 9. No options. Always 10 bytes | Same. The first message of every account |
| `A` | Accepted | Side 13, quantity 14, symbol 18, price 26, time in force 34, display 35, order reference 36, capacity 44, sweep 45, cross type 46, order state 47, ClOrdID 48, options' length 62. Options: 2 3 4 5 6 7 9 10 11 12 13 14 15 16 17 18 24 25 28 29 30. Price may be better, time in force shorter than asked | Same. Price and time in force are always those that were asked for |
| `U` | Replaced | Old UserRefNum 9, new UserRefNum 13, side 17, quantity 18, symbol 22, price 30, time in force 38, display 39, order reference 40, capacity 48, sweep 49, cross type 50, order state 51, ClOrdID 52, options' length 66. Options: 2 3 5 6 12 15 16 17 18 28 29 30. Quantity is what can still trade | Same. With state `D` when the chain has already traded all of the new quantity |
| `C` | Canceled | Quantity 13, reason 17, options' length 18. Options, length may be left out: 28. Quantity is how many fewer, and the order may live on | Same |
| `D` | AIQ canceled | Shares taken off 13, reason 17 (always `Q`), shares that did not trade 18, price they would have had 22, liquidity 30, AIQ strategy 31, options' length 32. Options, length may be left out: 28 | Same. For every self match. The shares that did not trade are those of the order that it would have met first |
| `E` | Executed | Quantity 13, price 17, liquidity 25, match number 26, options' length 34. Options: 28. Both sides of a trade get the same match number | Same |
| `B` | Broken trade | Match number 13, reason 21, ClOrdID 22, options' length 36. Options, length may be left out: 28 | Never sent. See the rule |
| `J` | Rejected | Reason 13 (two bytes), ClOrdID 15, options' length 29. Options, length may be left out: 28. Answers enter and replace | Same |
| `P` | Cancel pending | Options' length 13. Options, length may be left out: 28. A cross order shortly before the cross: what does not trade there is canceled afterwards | Never sent. See the rule |
| `I` | Cancel reject | Options' length 13. Options, length may be left out: 28. The same for a partial cancel, but nothing happens later | Never sent. See the rule |
| `T` | Priority update | Price 13, display 21, new order reference 22, options' length 30. Options, length may be left out: 28. The exchange moved the order in its queue | Never sent. No order is ever moved |
| `M` | Modified | Side 13, quantity still open 14, options' length 18. Options, length may be left out: 25 26 28 | Same |
| `R` | Restated | Reason 13, options' length 14. Options: 1 22 23 28. The exchange changed what is shown of the order | Never sent. No order shows less than it has |
| `X` | Mass cancel response | Firm 13, symbol 17, options' length 25. Options: 24 27 28. Repeats the request | Same. It comes before the cancels |
| `G` | Disable order entry response | Firm 13, options' length 17. Options: 28 | Same |
| `K` | Enable order entry response | Firm 13, options' length 17. Options: 28 | Same |
| `Q` | Account query response | Next free UserRefNum 9, options' length 13. Options, length may be left out: 28 | Same |

## Options

One byte with the length of what follows, one with the number of the option, then the value. The size here is that of the value alone.

| Option | Name | Size | What the document demands | If left out | Ours |
|---|---|---|---|---|---|
| 1 | SecondaryOrdRefNum | 8 | Another order reference, used in the public price feed, for example for the shown part of a reserve order | not said | Never sent |
| 2 | Firm | 4 | The firm that enters the order, in capitals | spaces: the account's own | Same. Only the account's own. Another one is refused with `0x000C` |
| 3 | MinQty | 4 | The least that may trade. A round lot | 0: none | Refused with `0x000D`, unless it is 0 |
| 4 | CustomerType | 1 | [Codes](#customer-type-option-4) | space: as set for the port | Different: only not retail, and a space means that |
| 5 | MaxFloor | 4 | How much of the order is shown | 0: no limit | Refused with `0x0004`, unless it is 0 |
| 6 | PriceType | 1 | [Codes](#price-type-option-6) | `L` | Different: only `L`. One that does not exist is refused with `0x0005` |
| 7 | PegOffset | 4 | Signed. Added to the pegged price | 0 | Refused with `0x0011`, unless it is 0 |
| 9 | DiscretionPrice | 8 | The hidden price up to which the order may trade | 0: none | Refused with `0x000F`, unless it is 0 |
| 10 | DiscretionPriceType | 1 | [Codes](#discretion-price-type-option-10) | `L` | Different: only `L` |
| 11 | DiscretionPegOffset | 4 | Signed. Added to the pegged discretion price | 0 | Refused with `0x0011`, unless it is 0 |
| 12 | PostOnly | 1 | [Codes](#post-only-option-12) | `N` | Same. Not together with IOC or a market order: `0x000F` |
| 13 | RandomReserves | 4 | Shares by which the shown part is varied | 0: none | Refused with `0x0004`, unless it is 0 |
| 14 | Route | 4 | No values given. Only on Accepted | not said | Never sent |
| 15 | ExpireTime | 4 | Seconds to live, less than 86,400 | 0: none | Refused with `0x000F`, unless it is 0 |
| 16 | TradeNow | 1 | [Codes](#trade-now-option-16) | space: as set for the port | Different: only no, and a space means that |
| 17 | HandleInst | 1 | [Codes](#handling-option-17) | space: none | Different: only a space |
| 18 | BBO Weight Indicator | 1 | [Codes](#bbo-weight-option-18) | not said | Never sent |
| 22 | Display Quantity | 4 | Only on Restated: the new shown quantity | not said | Never sent |
| 23 | Display Price | 8 | Only on Restated: the new shown price | not said | Never sent |
| 24 | Group ID | 2 | The client's own name for a group of orders | 0: no group | Same |
| 25 | Shares Located | 1 | `Y` or `N`: for a short sale, the shares have been found | `N` | Different: taken and repeated in the answers that list it. Nothing checks it. A modify with anything but `Y` or `N` is ignored |
| 26 | Locate Broker | 4 | The broker they were found at | not said | Different: taken, and repeated on Modified. Nothing checks it, but a modify where it is no text is ignored |
| 27 | Side | 1 | [Codes](#side) | not said | Same |
| 28 | UserRefIdx | 1 | The channel that the UserRefNum belongs to | not said. 0 counts as left out | Same |
| 29 | AIQ Strategy | 1 | [Codes](#self-match-prevention-aiq-option-29) | `*`: as set for the port | Different: only `*` and `W` |
| 30 | AIQ Group ID | 2 | Narrows self match prevention to one group | `**`: as set for the port | Refused with `0x0040`, unless it is `**` |

## Codes

### Side

| Code | What the document demands | Ours |
|---|---|---|
| `B` | Buy | Same |
| `S` | Sell | Same |
| `T` | Sell short | Same. But no rule for short sales is checked |
| `E` | Sell short, exempt from the short sale price rule | Same. But no rule for short sales is checked |

### Time in force

| Code | What the document demands | Ours |
|---|---|---|
| `0` | The day, in market hours | Same |
| `3` | Trade now or cancel (IOC) | Same |
| `5` | The day with extended hours (GTX) | Refused with `0x000F` |
| `6` | Until the time in option 15 (GTT) | Refused with `0x000F` |
| `E` | After hours. Listed for enter, not for replace | Refused with `0x002E` |

### Display

| Code | What the document demands | Ours |
|---|---|---|
| `Y` | Shown. On a priority update it is the only code, and called anonymous, price to comply | Same |
| `N` | Hidden | Refused with `0x0003`. Our price lines show every order, and hidden ones would need a second queue behind them |
| `A` | Shown with the firm's name | Same. ITCH: Add Order with the firm |
| `Z` | Conformant. Only from the exchange | Never sent |

### Capacity

| Code | What the document demands | Ours |
|---|---|---|
| `A` | Agency | Same. It changes nothing |
| `P` | Principal | Same. It changes nothing |
| `R` | Riskless | Same. It changes nothing |
| `O` | Other | Same. It changes nothing |

### Intermarket sweep

| Code | What the document demands | Ours |
|---|---|---|
| `Y` | Eligible | Refused with `0x0008` |
| `N` | Not eligible | Same |

### Cross type

| Code | What the document demands | Ours |
|---|---|---|
| `N` | None, the continuous market | Same |
| `O` | Opening cross. Nasdaq only | Refused with `0x0014` |
| `C` | Closing cross. Nasdaq only | Refused with `0x0014` |
| `H` | Halt or IPO cross. Nasdaq only | Refused with `0x0014` |
| `S` | Supplemental. Nasdaq only | Refused with `0x0014` |
| `R` | Retail. BX only | Refused with `0x001A` |
| `E` | Extended life. Nasdaq only | Refused with `0x0014` |
| `A` | After hours close. Nasdaq only | Refused with `0x0014` |

### System event

| Code | What the document demands | Ours |
|---|---|---|
| `S` | Start of day: orders are taken | Same |
| `E` | End of day: no more new orders | Same. The session goes on for some seconds, so that everybody can come back for the rest |

### Order state

| Code | What the document demands | Ours |
|---|---|---|
| `L` | Live | Same |
| `D` | Dead: accepted and canceled at once | Same |

### Broken trade reason

| Code | What the document demands | Ours |
|---|---|---|
| `E` | Clearly erroneous | Never sent |
| `C` | Both sides agreed | Never sent |
| `S` | By a supervisor | Never sent |
| `X` | By a third party | Never sent |

### Restated reason

| Code | What the document demands | Ours |
|---|---|---|
| `R` | The shown part of a reserve order was refilled | Never sent |
| `P` | The shown price changed | Never sent |

### Customer type, option 4

| Code | What the document demands | Ours |
|---|---|---|
| `R` | Retail | Refused with `0x001A` |
| `N` | Not retail | Same |

### Price type, option 6

| Code | What the document demands | Ours |
|---|---|---|
| `L` | Limit | Same |
| `P` | Market peg | Refused with `0x0011` |
| `M` | Midpoint peg | Refused with `0x0011` |
| `R` | Primary peg | Refused with `0x0011` |
| `Q` | Market maker peg | Refused with `0x0011` |
| `m` | Midpoint | Refused with `0x0011` |

### Discretion price type, option 10

| Code | What the document demands | Ours |
|---|---|---|
| `L` | Limit | Same |
| `P` | Market peg | Refused with `0x0011` |
| `M` | Midpoint peg | Refused with `0x0011` |
| `R` | Primary peg | Refused with `0x0011` |

### Post only, option 12

| Code | What the document demands | Ours |
|---|---|---|
| `P` | Post only. Not for midpoint orders on BX | Same |
| `N` | No | Same |

### Trade now, option 16

| Code | What the document demands | Ours |
|---|---|---|
| `Y` | Yes | Refused with `0x000F` |
| `N` | No | Same |

### Handling, option 17

| Code | What the document demands | Ours |
|---|---|---|
| `I` | Imbalance only. Cross types `O` and `C` | Refused with `0x0014` |
| `O` | Retail order type 1. Cross type `R` | Refused with `0x001A` |
| `T` | Retail order type 2. Cross type `R` | Refused with `0x001A` |
| `Q` | Retail price improvement. Cross type `R` | Refused with `0x001A` |
| `B` | Extended life and continuous. Cross type `E` | Refused with `0x0014` |
| `D` | Direct listing capital raise. Cross type `H` | Refused with `0x0014` |

### BBO weight, option 18

| Code | What the document demands | Ours |
|---|---|---|
| `0` | Up to 0.2% | Never sent |
| `1` | 0.2% to 1% | Never sent |
| `2` | 1% to 2% | Never sent |
| `3` | More than 2% | Never sent |
| ` ` | Not specified | Never sent |
| `S` | Sets the best price on Nasdaq and joins the best of all markets | Never sent |
| `N` | Improves the best price of all markets | Never sent |

### Shares located, option 25

| Code | What the document demands | Ours |
|---|---|---|
| `Y` | Yes | Different: taken. Nothing checks it |
| `N` | No | Different: taken, also for a short sale. Nothing checks it |

### Self match prevention (AIQ), option 29

There is no `3`.

| Code | What the document demands | Ours |
|---|---|---|
| `*` | As set for the port | Same. It means `W` here |
| `N` | Off | Refused with `0x0040` |
| `Y` | Same firm: take the shares off both, without details | Refused with `0x0040` |
| `D` | Same firm: take the shares off both | Refused with `0x0040` |
| `O` | Same firm: cancel the older | Refused with `0x0040` |
| `W` | Same firm: cancel the newer | Same. A firm has one account all day, also if the setup changes, so it is every order of the account |
| `R` | Same firm: use remover | Refused with `0x0040` |
| `y` | Same organization: take the shares off both, without details | Refused with `0x0040` |
| `d` | Same organization: take the shares off both | Refused with `0x0040` |
| `o` | Same organization: cancel the older | Refused with `0x0040` |
| `w` | Same organization: cancel the newer | Refused with `0x0040` |
| `r` | Same organization: use remover | Refused with `0x0040` |
| `Z` | Affiliates: take the shares off both, without details | Refused with `0x0040` |
| `E` | Affiliates: take the shares off both | Refused with `0x0040` |
| `P` | Affiliates: cancel the older | Refused with `0x0040` |
| `X` | Affiliates: cancel the newer | Refused with `0x0040` |
| `S` | Affiliates: use remover | Refused with `0x0040` |
| `0` | Any match: take the shares off both, without details | Refused with `0x0040` |
| `1` | Any match: take the shares off both | Refused with `0x0040` |
| `2` | Any match: cancel the older | Refused with `0x0040` |
| `4` | Any match: cancel the newer | Refused with `0x0040` |
| `5` | Any match: use remover | Refused with `0x0040` |

### Cancel reason

| Code | What the document demands | Ours |
|---|---|---|
| `D` | A regulatory limit, such as a trade through | Never sent |
| `E` | A day order after the closing cross | Never sent. There is no closing cross. A day order ends with `T` |
| `F` | Post only, and it would have been repriced for the national market rules | Never sent |
| `G` | Post only, and it would have been repriced for a shown order on the other side | Same |
| `H` | An on-open order, and the stock was still halted after the opening cross | Never sent |
| `I` | What an IOC order had left | Same |
| `K` | Market collars | Never sent |
| `Q` | Self match prevention | Same. Only on `D` |
| `S` | By a supervisor | Never sent |
| `T` | Its time is up | Same. At the end of the day |
| `U` | The user asked | Same |
| `X` | Opening price protection | Never sent |
| `Z` | By the system | Same. What a market order for the day has left, one that has met 1,000 others, and a replace that is not valid |
| `e` | A direct listing capital raise for more shares than are offered | Never sent |

### Reject reason

There is nothing from 0x0034 to 0x003F.

| Code | What the document demands | Ours |
|---|---|---|
| `0x0001` | Quote unavailable | Never sent |
| `0x0002` | Destination closed | Same. After the end of the day |
| `0x0003` | Invalid display | Same |
| `0x0004` | Invalid max floor | Same |
| `0x0005` | Invalid peg type | Same |
| `0x0006` | Fat finger | Never sent |
| `0x0007` | Halted | Never sent. No stock is ever halted |
| `0x0008` | Sweep not allowed | Same |
| `0x0009` | Invalid side | Same |
| `0x000A` | Processing error | Same. The book has no room: 4,194,304 orders. Tested with less |
| `0x000B` | Cancel pending | Never sent |
| `0x000C` | Firm not authorized | Same. Another firm, or order entry is disabled |
| `0x000D` | Invalid min quantity | Same |
| `0x000E` | No closing reference price | Never sent |
| `0x000F` | Other | Same. For whatever has no code of its own |
| `0x0010` | Cancel not allowed | Never sent |
| `0x0011` | Pegging not allowed | Same |
| `0x0012` | Crossed market | Never sent |
| `0x0013` | Invalid quantity | Same. Not from 1 to 999,999 |
| `0x0014` | Invalid cross order | Same |
| `0x0015` | Replace not allowed | Same. A replace while order entry is disabled |
| `0x0016` | Routing not allowed | Never sent |
| `0x0017` | Invalid symbol | Same. Not in the setup |
| `0x0018` | Test | Never sent |
| `0x0019` | Late limit-on-close order too aggressive | Never sent |
| `0x001A` | Retail not allowed | Same |
| `0x001B` | Invalid midpoint post only price | Never sent |
| `0x001C` | Invalid destination | Never sent |
| `0x001D` | Invalid price | Same. Zero, or above $107,374.1823 |
| `0x001E` | Shares exceed threshold | Never sent |
| `0x001F` | Exceeds the largest value allowed | Never sent |
| `0x0020` | Risk: total exposure | Never sent |
| `0x0021` | Risk: market impact | Never sent |
| `0x0022` | Risk: restricted stock | Never sent |
| `0x0023` | Risk: short sale restricted | Never sent |
| `0x0024` | Risk: sweep not allowed | Never sent |
| `0x0025` | Risk: over the limit on average daily volume | Never sent |
| `0x0026` | Risk: fat finger | Never sent |
| `0x0027` | Risk: locate required | Never sent |
| `0x0028` | Risk: message rate, symbol | Never sent |
| `0x0029` | Risk: message rate, port | Never sent |
| `0x002A` | Risk: message rate, duplicates | Never sent |
| `0x002B` | Risk: short sale not allowed | Never sent |
| `0x002C` | Risk: market order not allowed | Never sent |
| `0x002D` | Risk: pre-market not allowed | Never sent |
| `0x002E` | Risk: post-market not allowed | Same. Time in force `E` |
| `0x002F` | Risk: short sale exempt not allowed | Never sent |
| `0x0030` | Risk: value of one order | Never sent |
| `0x0031` | Risk: largest quantity | Never sent |
| `0x0032` | Short sale state (Reg SHO) not available | Never sent |
| `0x0033` | Risk: market buy in an IPO not allowed | Never sent |
| `0x0040` | Invalid AIQ | Same |

### Liquidity

| Code | What the document demands | Ours |
|---|---|---|
| `A` | Added | Same |
| `R` | Removed | Same |
| `J` | Added, hidden | Never sent |
| `k` | Added, midpoint | Never sent |
| `m` | Removed, midpoint | Never sent |
| `u` | Added, hidden, reserve order | Never sent |
| `O` | Opening cross. Nasdaq only | Never sent |
| `M` | Opening cross, imbalance only. Nasdaq only | Never sent |
| `C` | Closing cross. Nasdaq only | Never sent |
| `L` | Closing cross, imbalance only. Nasdaq only | Never sent |
| `H` | Halt or IPO cross. Nasdaq only | Never sent |
| `K` | Halt cross. Nasdaq only | Never sent |
| `i` | After hours closing cross. Nasdaq only | Never sent |
| `0` | Supplemental order. Nasdaq only | Never sent |
| `n` | Midpoint extended life order. Nasdaq only | Never sent |
| `N` | Midpoint, passive. Nasdaq and BX | Never sent |
| `e` | Retail, added and shown. Nasdaq and BX | Never sent |
| `7` | Added, improves the best price of all markets. Nasdaq and BX | Never sent |
| `8` | Added, sets Nasdaq's best price and joins that of all markets. Nasdaq and BX | Never sent |
| `2` | Pre-market: added. Nasdaq only | Never sent |
| `3` | Pre-market: removed. Nasdaq only | Never sent |
| `5` | Pre-market: added, improves the best price of all markets. Nasdaq only | Never sent |
| `9` | Pre-market: added, hidden. Nasdaq only | Never sent |
| `j` | Retail price improving (RPI) order added. BX only | Never sent |
| `1` | RPI order added, no RPII. BX only | Never sent |
| `p` | Removed hidden shares at an improved price. BX only | Never sent |
| `q` | Retail order removed at the midpoint, not RPI. BX only | Never sent |
| `r` | Retail order removed RPI. BX only | Never sent |
| `t` | Retail order removed other hidden shares at an improved price. BX only | Never sent |

## Where the documents are unclear, and what we chose

OUCH 5.0. The first rows are about the format, the last about what an exchange does.

| What is unclear | What we chose |
|---|---|
| It says that every message type has a fixed length, and then gives nearly all of them a list of options | The fixed part has a fixed length |
| The letters of the appendices are one off. Options are called B and are in A, cancel reasons are called C and are in B, and so on | Went by the titles |
| Lengths of options are called "Integer", which is defined as 4 bytes, but the tables give them 2 | 2, as the offsets after them only fit that |
| Nothing says what happens to a message that is cut, too long, or has a wrong length inside | It is not a message. `read()` says which of these it was |
| Nothing says what to do with an unknown option, or one that is not listed for its message | From the client: an order or a replace is refused, because it must not trade without a wish that we did not understand. Any other message is ignored. From the exchange: skipped and counted, because the news is true all the same |
| Nothing says whether an option may be there twice | Not taken, both ways. From the client it is like an unknown option |
| `UserRefIdx` itself has the wrong size, or is there twice | The message is ignored. The same number in another channel is another order, and a guess could cancel that one |
| Nothing says in which order options come | Any order is read, and written again in the same order |
| Options' length `0000` where it may be left out | Read, and written again as it came. By itself our code leaves it out |
| The text on `M`, Modified, says that its options are absent unless a UserRefIdx was given. Its table also lists 25 and 26 | All three may be there, with or without 28 |
| Executed, Restated and the three responses do not say that the length may be left out. Their neighbors do | Then it is always there |
| Numbers 8, 19, 20 and 21 have no option | Unknown |
| Route (14) is on Accepted, but not on enter or replace | Refused there. An order can not ask for a route |
| Price type `m` is only "midpoint", beside `M`, "midpoint peg", and stands on the line of another code | A code of its own. What the difference is, it does not say |
| Customer type and trade now: the list says `N` is the default, the column beside it says a space, as set for the port | A space. That is what `value()` gives |
| BBO weight: a space is called the default, and the column beside it says not applicable | A space, if it is left out |
| Display on a priority update lists only `Y`, with another meaning | Only `Y` is right there |
| No highest time is given for "nanoseconds since midnight" | 24 hours or more is read, and `inconsistent()` calls it odd |
| `UserRefIdx` 0: the options say nothing about it, ten of the answers speak of a "non zero" one | The same as none |
| The table of Restated has the title of another message | Went by the section and by the type `R` |
| Liquidity `8`: the end of its text stands in the column of the market | Nasdaq and BX |
| "The max integer value" is a market order too, but a price has 8 bytes | `7FFFFFFF`, which the line before names. Section 1.2 calls 4 bytes an integer and 8 a long, so it is not eight bytes of `FF` |
| Prices between $199,999.99 and $200,000, and above | An invalid price. For us that begins at $107,374.1824 |
| A UserRefNum equal to the last one. The text says that lower ones are ignored, and that each may be used once | Ignore it too. Section 2 says that every message can be sent again without harm, and a repeat of the newest one has just this number |
| Replace has two rules for a new number that was used before: strictly rising, or just not used | Both at once: ignore it unless it is higher than the last. A number that was skipped is lower, and section 1.2 says that those are ignored |
| A good replace is answered by Replaced "or an Atomically Replaced and Canceled message", which does not exist | Probably Replaced with order state `D` |
| Modify with the side it already has, only to lower the quantity. The list has only changes from one kind of selling to another | `may_modify()` allows it, for buying too. The side has to be sent, so there is no other way |
| Cancel after a replace: whether "executed in total" counts from this order or from the start of the chain | From the start of the chain, as on a replace. So never more can trade than by the other reading |
| Modify with quantity 0 "will cancel any remaining open shares". Whether the answer is then Modified or Canceled | Modified, with 0 left. No Canceled follows |
| The next free UserRefNum after the highest there is, 4,294,967,295 | The answer names that one again. Nothing more can be entered in this channel |
| Modify keeps the order's place, "exception noted", and no exception is noted | It always keeps it |
| Self match prevention is a reason on both `C` and `D`, and nothing says which is sent when | Always `D`. `C` never has reason `Q` |
| Whether the responses to mass cancel, disable and enable can also say no | There is no message for it |
| Midnight in which time zone | New York |

SoupBinTCP 3.00. All of these are in the code.

| What is unclear | What we chose |
|---|---|
| A heartbeat after "more than 1 second", or "at least once per second" | When 1 second has passed |
| Whether heartbeats begin before the login | No. The server's first packet has to be the answer to the login, and the client's rule says "once logged in" |
| How long a client waits for a silent server | 15 seconds, as the server does for the client. All times can be set |
| Session and number in the login: on which side the spaces go. In the answer they are on the left | In the login: written on the left, read on both, also with zeros in front. In the answer: only as the document says |
| Number 0, "the most recently generated message" | The newest message there is comes first, and then the new ones |
| A number higher than the next message. The history says that a rule for this was added in 2014, but it is not in the document | From a pair, if the login also names the running session: the connection is closed without an answer, because then the client has been at the other machine and this one is behind. Else the login is accepted, and the answer has the true next number. Our client then stops, because messages are missing |
| A number above 9,223,372,036,854,775,807. The field has room for 20 digits, and we count no further than that | In a login it is past the end like any other. In the answer to a login our client closes: it could not count on from there |
| A number that is none | Rejected with `S`. There are only two codes, and the other one is about the password |
| "Alphanumeric" and "standard ASCII" are not told apart | Printable ASCII |
| A login that has the wrong size | The connection is closed without an answer |
| Packets that the other side can not send at that point, unknown ones, and a heartbeat with something in it | The connection is closed. One wrong length, and everything after it would be misread |
| The longest message. None is defined | 65,534 bytes, because the length has 16 bits and counts the type |
| A client that was cut off just before the end of the session can not log in to it again, so it can not get the last messages | As the document says. So end a session only when everyone has had time to come back |
| The client's messages in the last moment of the session | What was taken before it still gets its answer, if the exchange is there. What comes then is left out, and does not get into the log |
| More connections than there is room for (512), and some never log in | Whoever has been there longest without a login is closed for the new one. Who has logged in stays |
| The client's messages after its logout, or in the same piece as its login | The first are not read. The second are |
| Two connections of one user at once | Not said, and not checked in `soup.hpp`. `nasdaq_gate` keeps the newest and closes the other |

## Two readings compared

The four documents were read twice, by two authors who did not see each other's work: the C++ in [`src/nasdaq`](src/nasdaq), and [`tests/nasdaq_reference.py`](tests/nasdaq_reference.py).
`make nasdaq` holds them against each other: 100,000 messages of all 60 types, 20,000 broken ones, every value of every one-byte field, the edges of every number, and 20,000 messages changed at random.
**No field, offset, size, type, option number or list of codes differed.** What differed were rules about values. Each was settled on the page of the PDF, and the wrong side was changed.

| What differed | Who was right | What settled it |
|---|---|---|
| Priority update with a display other than `Y`: C++ let it through | Python | OUCH 3.11, the table lists only `Y` |
| A time of 24 hours or more: Python refused it | C++ | OUCH section 3 and ITCH, Data Types: "since midnight", and no limit. Both read it now and call it odd |
| ITCH, near execution time: Python refused 24 hours of nanoseconds | C++ | ITCH 1.8 does not even give a unit. Any number is read |
| ITCH, stock number other than 0 in the system event, the two breaker messages and the IPO message: C++ did not look | Python | ITCH 1.1, 1.2.5 and 1.2.6: always 0. For the IPO it is meant: Appendix A, August 2, 2013 |
| ITCH, a stock symbol with a space inside: C++ called it wrong | Python | ITCH, Data Types: left-justified, spaces on the right. Nothing forbids one inside |
| ITCH, the reserved byte: Python wanted printable text | C++ | ITCH 1.2.2 gives it no value |
| SoupBinTCP, login accepted with number 0 or without a session: Python read it | C++ | 1.2: the first number is 1. 2.2.1: it names the session that is logged into |
| SoupBinTCP, login accepted with spaces on the right, or with bytes that are no text: C++ read it | Python | 2.2.1: padded on the left. 1.5: ASCII |
| SoupBinTCP, login rejected with a code other than `A` and `S`: C++ took it | Python | 2.2.2 lists two |
| SoupBinTCP, a login with spaces on the other side or zeros in front: Python refused it | C++ | 2.3.1 does not say where they go. Both are read |
| SoupBinTCP, a login with a number above 2^63 - 1: C++ rejected it | Python | 2.3.1: the field has 20 digits. It is now treated as past the end |
| MoldUDP64, a session that is no text: C++ took it | Python | Header table: "ANUM". Not certain, as the messages are called that too, and they can be anything |
| MoldUDP64, more messages than there are numbers left: Python read it | C++ | Header, Sequence Number: they are numbered one by one, in 8 bytes |

One difference is left on purpose: a login accepted with a number above 2^63 - 1 is right by the document, and our client closes the connection.

Then the documents were read once more for rules that were missing. Some were only in the Python, and some in neither: all stock numbers start at 1, the two fields of the stock directory, trades outside system hours.
The C++ now has them, in `unlisted()`, `inconsistent()` and [`itch_day.hpp`](src/nasdaq/itch_day.hpp). The fields that do not go together are:
time in force `6` without a time, handling for another cross type, options in an answer without a channel, an IPO that is canceled but has a time or a price, a hidden trade that does not say `B` and order 0,
and a financial status or IPO flag on a stock that is not listed on Nasdaq, or none on one that is.
None of these makes a message unreadable. The exchange or the day file reader decides what to do.

Not done, because the documents do not hold what is needed: the compressed form of SoupBinTCP that ITCH mentions.

Later somebody wrote one more client from the documents, and a small exchange that says what has to come back ([`tests/nasdaq_second.py`](tests/nasdaq_second.py)). He had read the C++ before, so this is no independent reading.
`tests/nasdaq_attack.py` sends random messages of every type to it and to the running programs, and compares each answer and the books that ITCH gives.
