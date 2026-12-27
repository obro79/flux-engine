"""Switches off the judge's checks one at a time, and puts mistakes into its books and into the
exchange. Each time a test must fail. Otherwise the check is there for show.

    python3 tests/judge_planted.py [WORD, to try only the names with it] [--jobs 2]

Works on copies, never on your files. First the code as it is has to pass, or every
change would seem noticed. A line that is no longer in the source is reported, so this
list cannot go stale quietly. Each change is one build of tests/day_judge.cpp: some 180 of them,
about an hour with two at a time. No forgeries at random here: they would notice
some of these by luck, and the next time not.
"""

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TOP = Path(__file__).parent.parent
JUDGE, BOOK, CORE, VENUE = "src/day/judge.cpp", "src/day/plain_book.hpp", "src/match.hpp", "src/venue.hpp"

# How the exchange knows an order that it has had. The planted one takes the last order a second time.
AGAIN = """    if (c.id <= t.taken) return tell(w, from, c.trader, What::Refused, Why::AlreadyDone);
    if (t.asks || c.id <= newest(c.trader)) return;  // A new program is coming in, or this one is on its way. Its report will tell.
    if (c.id != newest(c.trader) + 1) return"""

# The file, what no longer works, the text that is taken out and what is put in its place.
PLANTS = [
    # Is everything there?
    (JUDGE, "the tape's checksum", "if (crc(all.substr(sizeof head_)) != head_.crc)", "if (false)"),
    (JUDGE, "the tape's size", " || head_.lines * 32 + head_.trades * 8 != room", ""),
    (JUDGE, "the tape's head", "if (head_.zero || head_.from", "if (false && head_.from"),
    (JUDGE, "the tape's times", "if (n <= head_.standing ? l.due != 0 : l.due < due)", "if (false)"),
    (JUDGE, "the tape's first and last time", "if (head_.standing < head_.lines && (", "if (false && ("),
    (JUDGE, "a line that is no order", "if (l.trader == 0 || l.act > Replace || l.side > 1)", "if (false)"),
    (JUDGE, "trades from behind the tape", "if (u64(l.want) + l.wants > head_.trades)", "if (false)"),
    (JUDGE, "an order of somebody else", "if (l.target && line(l.target)", "if (false && line(l.target)"),
    (JUDGE, "an order that the tape means", "if (l.target >= n) bad", "if (false) bad"),
    (JUDGE, "an empty tape", 'if (!head_.lines) unknown("the tape is empty")', ""),
    (JUDGE, "no word about faults", "if (!notes_.faults) return unknown(", "if (!notes_.faults) return (void)("),
    (JUDGE, "a line about a fault", 'unknown("this line about a fault', '(void)("this line about a fault'),
    (JUDGE, "the proof of a fault", "if (!f.proven() || words >> more)", "if (false)"),
    (JUDGE, "the proof of a kill", 'return proof == "signal=9";', "return !proof.empty();"),
    (JUDGE, "the proof of a freeze", 'return proof == "state=T";', "return !proof.empty();"),
    (JUDGE, "a cut that cut nothing", " && std::stoull(value) > 0", ""),
    (JUDGE, "an unknown kind of fault", 'if (what != "cut" && what != "lose") return false;', ""),
    (JUDGE, "an empty list of faults", "if (v_.faults.empty() && notes_.faults->find", "if (false && notes_.faults->find"),
    (JUDGE, "missing notes", "if (!notes_.sent || !notes_.heard) throw", "if (!notes_.sent || !notes_.heard) return; if (false) throw"),
    (JUDGE, "notes of another tape", "if (notes_.sent->size() != head_.lines * 8)", "if (false)"),
    (JUDGE, "sent out of order", "if (!notes_.many && before && sent(n) < sent(before))", "if (false)"),
    (JUDGE, "sent before time began", "if (sent(n) < 0)", "if (false)"),
    (JUDGE, "half a row of a follower", "if (f.size() % sizeof(Seen) && ", "if (false && "),
    (JUDGE, "more than two copies", "if (notes_.logs.size() > 2)", "if (false)"),
    (JUDGE, "half a row", "if (h.size() % sizeof(Heard) && ", "if (false && "),
    (JUDGE, "no word about followers", "if (!notes_.seen) return unknown(", "if (!notes_.seen) return (void)("),
    (JUDGE, "ready notes of another tape", "if (notes_.ready && notes_.ready->size() != head_.lines * 8)", "if (false)"),
    (JUDGE, "sent before the player came to it", "(ready(n) <= 0 || ready(n) > sent(n))", "(ready(n) < 0)"),
    (JUDGE, "a log that begins with a snapshot", "h.seq > 1) throw", "false) throw"),
    (JUDGE, "a log without its beginning", "if (files.empty() || files[0].empty())", "if (false)"),
    # Reading the log.
    (JUDGE, "a missing file of the log", "if (file_ >= files_.size() || files_[file_].empty()) wrong", "if (false) wrong"),
    (JUDGE, "a hole in the log", "if (word(file_, at) && good_head(f, at, h) && h.seq > seq_) wrong", "if (false) wrong"),
    (JUDGE, "a log that goes on in a later file", "if (!all_zero(files_[later])) wrong", "if (false) wrong"),
    (JUDGE, "a hole just before the end", "h.seq > seq_) wrong", "h.seq > seq_ + 2) wrong"),
    (JUDGE, "the checksum of a record", " || crc(f.substr(at_ + sizeof h, h.len), kLogSeed) != h.crc", ""),
    (JUDGE, "a number that is left out", "if (h.seq != seq_ + 1)", "if (false)"),
    (JUDGE, "the length of a record", "if (more ? h.len < sizeof c : h.len != sizeof c)", "if (more && h.len < sizeof c)"),
    # Promise 1, and 2 in its place.
    (JUDGE, "times in the log", "if (c.t <= last_time_)", "if (false)"),
    (JUDGE, "two formats", "if (!books_ && c.magic == kBeforeStocks)", "if (c.magic == kBeforeStocks)"),
    (JUDGE, "a log that is no log", "if (c.magic != kLoggedMagic)", "if (false)"),
    (JUDGE, "a mark for a stock", " || c.side || c.stock)", " || c.side)"),
    (JUDGE, "an order from nobody", "if (c.act != Begin || c.id || c.target || c.program || c.price || c.qty || c.side || c.stock)", "if (false)"),
    (JUDGE, "a mark that says something", "if (c.act != Begin || c.id || c.target || c.program || c.price || c.qty || c.side || c.stock)", "if (c.act != Begin)"),
    (JUDGE, "a login with a wrong report", "if (c.id > t.made || i64(c.target)", "if (false && i64(c.target)"),
    (JUDGE, "more orders than the tape has", "if (n == 0 || n > head_.lines) throw", "if (n == 0 || n > head_.lines) return 1; if (false) throw"),
    (JUDGE, "a log without stocks", "if (!books_ && c.magic == kBeforeStocks)", "if (false)"),
    (JUDGE, "a line that is another one", "if (there == here) return;", "return;"),
    *[
        (JUDGE, f"of an order: {what}", f'    differs("{what}", ', f'    if (false) differs("{what}", ')
        for what in ("the trader", "the trader's number", "the act", "the side", "the price", "the quantity", "the stock", "the order it means")
    ],
    (JUDGE, "a program that was replaced", "if (c.program != t.program) throw", "if (false) throw"),
    (JUDGE, "a line without a note", "if (!sent(n)) unknown", "if (false) unknown"),
    (JUDGE, "the order between traders", "if (x.when < e.before)", "if (false)"),
    (JUDGE, "the order between traders, further apart", "latest_sent_ = std::max(latest_sent_, sent(n));", "latest_sent_ = sent(n);"),
    # Promise 3.
    (JUDGE, "the times of what was heard", "if (x.when <= 0 || x.when < last_heard_)", "if (false)"),
    (JUDGE, "a report without a number", 'if (!r.number) untrue(r, "which has no number");', "if (!r.number) return true;"),
    (JUDGE, "a report that was left out", "if (r.number != t.forgotten + 1) untrue", "if (false) untrue"),
    (JUDGE, "forgotten reports", 'unknown("the exchange had forgotten', '(void)("the exchange had forgotten'),
    (JUDGE, "what a report says", "    same(r, e.told, e.line);", ""),
    # Each field of a report has a test that expects its name. The trader has none: a report is looked up by it.
    *[
        (JUDGE, f"of a report: {what}", f'field("{what}", ', f'true ? void() : field("{what}", ')
        for what in ("the stock", "the reason", "the order", "the request", "the price", "the side", "who waited", "the program", "the session", "the mark")
    ],
    (JUDGE, "a field that nobody named", 'if (r == want) return;', 'if (r.number) { Told x = r; x.maker = want.maker; if (x == want) return; }'),
    (JUDGE, "what a repeat says", "    same(r, e.told, e.line);", "    if (!again) same(r, e.told, e.line);"),
    (JUDGE, "reports that the log does not give", "if (heard_at_ < heard_rows_) {", "if (false) {"),
    (JUDGE, "a welcome that no exchange says", "if (r.number || r.program || r.price || r.stock || r.side || r.maker || r.magic != kToldMagic || r.zero != Told{}.zero || !reason)", "if (false)"),
    (JUDGE, "a welcome with a stock", "r.price || r.stock || r.side", "r.price || r.side"),
    (JUDGE, "a welcome with something where nothing should be", " || r.zero != Told{}.zero", ""),
    (JUDGE, "a notice of no known kind", "if (r.what > Refused)", "if (false)"),
    (JUDGE, "a report that is repeated too late", 'unknown("a report was repeated', '(void)("a report was repeated'),
    (JUDGE, "a welcome that is older than its reports", "if (r.session < session_of(r.trader, r.request))", "if (false)"),
    (JUDGE, "a welcome that forgot", "if (welcome && r.request < t.heard)", "if (false)"),
    (JUDGE, "a welcome from no session", "if (!named && (welcome || r.session))", "if (false)"),
    (JUDGE, "the session of a report in a welcome", "if (r.qty > r.request || r.previous", "if (false && r.previous"),
    (JUDGE, "the counts in a welcome", "if (!e.whole || r.order != e.taken || r.open != e.open)", "if (false)"),
    (JUDGE, "answered before it was sent", "if (x.when < sent(e.cause)) unknown", "if (false) unknown"),
    (JUDGE, "a trade before its order was sent", "if (x.when < sent(e.cause)) unknown", "if (e.line && x.when < sent(e.cause)) unknown"),
    (JUDGE, "a refusal that excuses a lost report", "if (r.what == Refused && r.why == UnknownReport)", "if (r.what == Refused)"),
    # Promise 4.
    (JUDGE, "the tape's own trades", "same &= want.line == s.line && want.qty == s.qty;", ""),
    (JUDGE, "the number of trades", "if (same && count == l.wants) return;", "if (same) return;"),
    (JUDGE, "a made-up day that trades otherwise", "if (head_.from == From::MadeUp && !notes_.many) throw", "if (false) throw"),
    (JUDGE, "the fingerprint of another run", "if (*notes_.same_as != v_.fingerprint) throw", "if (false) throw"),
    (JUDGE, "a fingerprint with many connections", "if (notes_.same_as && notes_.many) unknown", "if (false) unknown"),
    (JUDGE, "a run that stopped is not another run", "print_books(!silent && !not_sent && !unheard);", "print_books(true);"),
    (JUDGE, "a price in the fingerprint", "for (u64 x : {u64(s.line), u64(n), s.qty, u64(s.price)})", "for (u64 x : {u64(s.line), u64(n), s.qty})"),
    (JUDGE, "the books in the fingerprint", "print_[stock] = mix(print_[stock], x);", "(void)x;"),
    (JUDGE, "lines without a trade count as good ones", "v_.with_trades += count || l.wants;", "v_.with_trades++;"),
    # Promise 5.
    (JUDGE, "a price change that was left out", "if (x.number != f.used + 1) wrong", "if (false) wrong"),
    (JUDGE, "what a price change says", "if (x != want) wrong", "if (false) wrong"),
    (JUDGE, "a follower that goes back", "if (x.number < f.used) wrong", "if (false) wrong"),
    (JUDGE, "a row of no known kind", 'wrong("a row of no known kind");', "(void)0;"),
    (JUDGE, "a first book that ends too early", "if (x.orders > f.rows - f.at - 1) wrong", "if (false) wrong"),
    (JUDGE, "a book from half a command", "if (x.number != v_.changes) wrong", "if (false) wrong"),
    (JUDGE, "half a command is good", "if (x.did == Good && !f.whole) wrong", "if (false) wrong"),
    (JUDGE, "good at another change", 'if (x.number != f.used) wrong("it called', 'if (false) wrong("it called'),
    (JUDGE, "a wrong first book", "|| there != std::pair{l.qty, l.orders}", ""),
    (JUDGE, "a price twice in a first book", " || !prices.insert({l.stock, l.side, l.price}).second", ""),
    (JUDGE, "a first book that lacks a price", "if (levels != x.orders) wrong", "if (false) wrong"),
    (JUDGE, "old prices", "if (heard && x.when > heard + kTooOld)", "if (false)"),
    (JUDGE, "prices that are a little too old", "kTooOld = 110 * kMs", "kTooOld = 190 * kMs"),
    (JUDGE, "prices that are not too old", "kTooOld = 110 * kMs", "kTooOld = 90 * kMs"),
    (JUDGE, "good again and too old", "if (f.good || x.did == Good) {", "if (f.good) {"),
    (JUDGE, "more changes than there were", "if (f.at < f.rows) throw", "if (false) throw"),
    (JUDGE, "a follower without the end", "if (f.used < v_.changes) stopped", "if (false) stopped"),
    (JUDGE, "a follower that saw nothing", 'if (!f.begun) unknown("a price', 'if (false) unknown("a price'),
    (JUDGE, "prices that were never good", "if (!followers_.empty() && !v_.good_checked) unknown", "if (false) unknown"),
    (JUDGE, "the times of a follower", "if (x.when <= 0 || (f.at && x.when <", "if (false && (f.at && x.when <"),
    (JUDGE, "a follower whose notes end early", "      f.next = std::max(f.next, public_from_);", ""),
    # Promise 6.
    (JUDGE, "copies that differ", "if (memcmp(&c, &d, sizeof c)) throw", "if (false) throw"),
    (JUDGE, "copies compared but for their end", "if (memcmp(&c, &d, sizeof c)) throw", "if (memcmp(&c, &d, 40)) throw"),
    (JUDGE, "copies compared but for their time", "if (memcmp(&c, &d, sizeof c)) throw", "if (memcmp(&c.id, &d.id, 40)) throw"),
    (JUDGE, "one copy of two", "if (notes_.logs.size() == 1 && notes_.of_a_pair) unknown", "if (false) unknown"),
    (JUDGE, "a copy without the end", "if (b && a.seq() != b->seq()) stopped", "if (false) stopped"),
    (JUDGE, "an empty copy", "if (b && !v_.copied) unknown", "if (false) unknown"),
    # Promise 7.
    (JUDGE, "an order that begins twice or not whole", "if (r.open != r.qty || !accounts_.insert", "if (!accounts_.insert"),
    (JUDGE, "the sum of a trade", "if (r.qty > a.open || a.open - r.qty != r.open) wrong_sum", "if (false) wrong_sum"),
    (JUDGE, "the sum of a cancel", "if (r.qty != a.open || r.open) wrong_sum", "if (false) wrong_sum"),
    (JUDGE, "the sum of a replace", "if (r.open + a.filled != r.qty) wrong_sum", "if (false) wrong_sum"),
    (JUDGE, "bought and sold", "if (v_.bought != sold_ || paid_ != got_) throw", "if (false) throw"),
    (JUDGE, "what is open at the end", "!= a.open) throw Broken{7", "== ~0u) throw Broken{7"),
    (JUDGE, "how many are open at the end", "if (accounts_.size() != books_->waiting()) throw", "if (false) throw"),
    # Promise 8.
    (JUDGE, "lines without an answer", "if (silent) stopped", "if (false) stopped"),
    (JUDGE, "reports that nobody heard", "if (unheard) stopped", "if (unheard) (void)0; if (false) stopped"),
    (JUDGE, "lines that were never sent", "if (not_sent) unknown", "if (false) unknown"),
    (JUDGE, "longer than allowed", "if (notes_.allowed && v_.longest > *notes_.allowed)", "if (false)"),
    (JUDGE, "nobody said the speed", "if (!notes_.speed) unknown", "if (false) unknown"),
    (JUDGE, "nobody said how long it may stop", "if (!notes_.allowed) unknown", "if (false) unknown"),
    (JUDGE, "the longest stop, not the last", "v_.longest = std::max(v_.longest, lasted)", "v_.longest = lasted"),
    (JUDGE, "a stop that shows later", "for (size_t i = pauses_.size(); i-- && pauses_[i].to - should > kOverdue;) {", "for (size_t i = pauses_.size(); i-- && pauses_[i].to == when;) {"),
    (JUDGE, "a stop that is the player's own", "&& v_.surely <= *notes_.allowed)", "&& false)"),
    (JUDGE, "a stop that is only in part the player's own", "lasted - (p.came - p.due)", "lasted"),
    (JUDGE, "a stop in which the player came to nothing", "if (p.came != INT64_MAX) v_.surely = std::max(v_.surely, lasted - (p.came - p.due));", "v_.surely = std::max(v_.surely, lasted - (p.came == INT64_MAX ? 0 : p.came - p.due));"),
    (JUDGE, "a fault while the player stood still", "meet(came, when);", "meet(should, when);"),
    (JUDGE, "a stop nobody waited in", "if (p.due == INT64_MAX) continue;", ""),
    (JUDGE, "a stop at the start", "if (any) last_answer_ = std::min(last_answer_, start_);", "last_answer_ = 0;"),
    (JUDGE, "a player that is slow at first", "s && (!any || s - since_first(n) < start_)", "s && !any"),
    (JUDGE, "10 s and not 5", "kHealed = 10'000 * kMs", "kHealed = 5'000 * kMs"),
    (JUDGE, "10 s and not 12", "kHealed = 10'000 * kMs", "kHealed = 12'000 * kMs"),
    (JUDGE, "the fault that was over last", "healed_ = std::max(healed_, f.end);", "healed_ = f.end;"),
    (JUDGE, "a fault at a time without orders", 'if (f->what != "lose" ||', 'if (false && f->what != "lose" ||'),
    (JUDGE, "a loss outside the day", '|| f->end < sent(1) || f->begin > last_heard_) unknown', ') unknown'),
    (JUDGE, "a fault that ended before an order was due", "if (from > std::max(f.end, f.begin + kNotices)) continue;", ""),
    (JUDGE, "one fault counted twice", "if (std::any_of(v_.faults.begin(), v_.faults.end(), twice)) unknown", "if (false) unknown"),
    (JUDGE, "10 s after the last fault", "when > healed_ + kHealed && too_late_++ == 0", "false"),
    (JUDGE, "counted from when it was due", "return notes_.speed && n > head_.standing ? start_", "return false ? start_"),
    # Checks that looked at nothing.
    (JUDGE, "an empty log", "if (!v_.in_log) unknown", "if (false) unknown"),
    (JUDGE, "nobody heard anything", "if (!v_.reports) unknown", "if (false) unknown"),
    (JUDGE, "no trades", "if (!v_.trades) unknown", "if (false) unknown"),
    (JUDGE, "no order after another", "if (notes_.many && !v_.ordered_pairs) unknown", "if (false) unknown"),
    # What it says.
    (JUDGE, "something is not known, and it says KEPT", "v_.word = !v_.unknown.empty() ? Word::NotKnown : ", "v_.word = "),
    (JUDGE, "sums that nobody checked", 'if (!v.added_up) add(', 'if (false) add('),
    (JUDGE, "faults that did harm", "if (!v.faults.empty() && v.word == Word::Kept) add(", "if (!v.faults.empty()) add("),
    (JUDGE, "results of half a judgement", "if (!v.finished || !v.in_log) return out", "if (!v.in_log) return out"),
    (JUDGE, "the 95% limit", "std::pow(0.05, 1 / n)", "std::pow(0.5, 1 / n)"),
    # Its books.
    (BOOK, "newest first", "l.orders.push_back(o);\n    l.qty += o.open;\n    find_[name(o.trader, o.id)] = std::prev(l.orders.end());", "l.orders.push_front(o);\n    l.qty += o.open;\n    find_[name(o.trader, o.id)] = l.orders.begin();"),
    (BOOK, "the worst price first", "auto best = o.side ? std::prev(there.end()) : there.begin();", "auto best = o.side ? there.begin() : std::prev(there.end());"),
    (BOOK, "a replace never loses its place", "const bool stays = a.price == old.price && left <= old.open;", "const bool stays = a.price == old.price;"),
    (BOOK, "a replace always loses its place", "const bool stays = a.price == old.price && left <= old.open;", "const bool stays = false;"),
    (BOOK, "own orders trade", "if (first.trader == in.trader) stop = OwnOrder;\n        else if", "if"),
    (BOOK, "trades without end", "else if (trades == kMostTrades) stop = TooManyTrades;", ""),
    (BOOK, "one trade too few", "kMostTrades = 1000", "kMostTrades = 999"),
    (BOOK, "one stock is all stocks", "if (at->second->stock != a.stock) return", "if (false) return"),
    (BOOK, "which stock it should have been", "refuse(a, OtherStock, at->second->stock)", "refuse(a, OtherStock)"),
    (BOOK, "no room is enough room", "if (waits && find_.size() >= limits_.orders)", "if (false)"),
    # The exchange. The judge does not change, and has to say BROKEN about runs that were good.
    (CORE, "the exchange cancels one share too few", "    u32 left = o.open;\n    o.open = 0;\n    say(What::Canceled, why, o, request, left);", "    u32 left = o.open - (o.open > 1);\n    o.open = 0;\n    say(What::Canceled, why, o, request, left);"),
    (CORE, "the exchange lets own orders trade", "if (maker.key >> 48 == in.trader) stop = Why::OwnOrder;", "if (false) stop = Why::OwnOrder;"),
    (CORE, "the exchange always keeps the place", "&& open <= in.open;", ";"),
    (CORE, "the exchange does not say that a level changed", "out_->push_back({0, 0, q.qty,", "if (false) out_->push_back({0, 0, q.qty,"),
    (VENUE, "the exchange does an order again", AGAIN, AGAIN.replace("c.id <= ", "c.id + 1 <= ").replace("!= newest(c.trader) + 1", "> newest(c.trader) + 1")),
    (VENUE, "the exchange counts reports from zero", "to.reports.add({said + 1,", "to.reports.add({said,"),
]


def attempt(plant):
    """(whether a test failed as it should, what it said). With nothing planted: whether all is well."""
    with tempfile.TemporaryDirectory(prefix="judge-planted-") as d:
        here = Path(d)
        shutil.copytree(TOP / "src", here / "src")
        (here / "tests").mkdir()
        shutil.copy(TOP / "tests/day_judge.cpp", here / "tests")
        if plant:
            file, _, old, new = plant
            text = (here / file).read_text()
            if text.count(old) != 1:
                return False, f"this text is there {text.count(old)} times: {old}"
            (here / file).write_text(text.replace(old, new))
        flags = "-std=c++20 -pthread -O0 -w -Isrc".split()
        build = [os.environ.get("CXX", "c++"), *flags, "tests/day_judge.cpp", "-o", "day_judge"]
        made = subprocess.run(build, cwd=here, capture_output=True, text=True)
        if made.returncode:
            return False, "does not compile: " + made.stderr[:800]
        try:
            ran = subprocess.run(["./day_judge", "0"], cwd=here, capture_output=True, text=True, timeout=600)
        except subprocess.TimeoutExpired:
            return False, "takes too long"  # Which is no notice: the machine may just be busy.
        if not plant:
            return not ran.returncode and not ran.stderr, ran.stderr[:2000] + ran.stdout[-500:]
        said = (ran.stderr + ran.stdout).strip().splitlines()
        return ran.returncode != 0, (said[0] if said else f"ended with {ran.returncode}") if ran.returncode else "NOT NOTICED"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("word", nargs="?", default="")
    parser.add_argument("--jobs", type=int, default=2)
    a = parser.parse_args()
    good, said = attempt(None)
    if not good:
        print(f"FAIL the code as it is: {said}")
        return 1
    todo, bad = [p for p in PLANTS if a.word in p[1]], 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for (file, name, *_), (good, said) in zip(todo, pool.map(attempt, todo), strict=True):
            bad += not good
            print(f"{'ok  ' if good else 'FAIL'} {Path(file).name}: {name}: {said}", flush=True)
    print(f"{len(todo) - bad} of {len(todo)} noticed")
    return bad != 0 or not todo


if __name__ == "__main__":
    sys.exit(main())
