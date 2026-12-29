"""Breaks the gateway for Nasdaq's formats one line at a time, and checks that a test notices.

    python3 tests/nasdaq_bugs.py            every bug
    python3 tests/nasdaq_bugs.py lead line  only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. Then outside or saved must fail, or the same rules
in Python (reference_outside.py), or sim_nasdaq within the 1,000 runs that `make sim` does. Those in
the second table are about what a client is told, and nasdaq_attack.py has to notice them on the real programs. Two are about the price lines.
Those in the last are about what a gateway keeps, and nasdaq_forgets.py has to notice them there. No test
here cuts the power of a real disk. saved looks at the order in which the files are synced.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).parent
GATE, EDGE, MATCH, VENUE, SAFE, SOUP = "nasdaq/gate.hpp", "nasdaq/edge.hpp", "match.hpp", "venue.hpp", "safe.hpp", "nasdaq/soup.hpp"
RULES, OUCH, MOLD, MAIN = "nasdaq/rules.hpp", "nasdaq/ouch.hpp", "nasdaq/mold.hpp", "nasdaq_gate.cpp"
SAVED, FILES = "nasdaq/saved.hpp", "nasdaq/gate_files.hpp"
BUGS = [
    ("lets clients in before the log was read to its end", GATE, "return ready_ && edge_.opened();", "return welcome_ && edge_.opened();"),
    ("does not wait for the mark of the session", GATE, "if (welcome_ && edge_.exchange() == exchange_) ready_", "if (welcome_) ready_"),
    ("clients stay when the lead is lost", GATE, "for (auto& [id, c] : clients_) c->lost();", ""),
    ("a leader that is behind lets in a client who knows more", GATE, "a->stream.get(), of_a_pair}", "a->stream.get(), false}"),
    ("the old connection of an account goes on", GATE, "x->who() == c.who()) x->lost();", "x->who() == c.who()) continue;"),
    ("a new leader does not send the last prices again", GATE, "sent_ = p.next() > kAgain ? p.next() - kAgain : 1;", "sent_ = p.next();"),
    ("no heartbeat on the price lines", GATE, "if (now - beat_ >= times_.beat) send(", "if (p.over()) send("),
    ("a trader of our own can send what only a gateway may", MATCH, "return c.magic == kOutsideMagic && c.act >= Act::Gate", "return c.act >= Act::Gate"),
    ("an old connection of a gateway can still order", VENUE, "if (from != gate_ || c.trader", "if (c.trader"),
    ("goes on after a command that did not get into the log", VENUE, "if (!put_forward(w, c, whole)) gate_ = 0, tell(w, from, 0, What::Refused, Why::NotLoggedIn);", "put_forward(w, c, whole);"),
    ("the text of an order is not copied to the other machine", SAFE, "stored(c, whole), is_session_mark(c));", "stored(c), is_session_mark(c));"),
    ("a number can be used twice", MATCH, "return u32(c.id) > (i == last_.end() ? 0 : i->second);", "return true;"),
    ("a number must be the next one", MATCH, "return u32(c.id) > (i == last_.end() ? 0 : i->second);", "return u32(c.id) == (i == last_.end() ? 0 : i->second) + 1;"),
    ("an order is public before it has traded", EDGE, "          in = k;\n          Live& l = live_[k] =", "          Live& l = live_[k] ="),
    ("a replace that trades at once keeps the old order in the book", EDGE, "          l.open = e.open;\n          old_goes(stock);\n          if (e.maker) {", "          l.open = e.open;\n          if (e.maker) {"),
    ("a trade is published for the wrong side", EDGE, "          if (e.maker) {\n", "          if (!e.maker) {\n"),
    ("what is left after a part is cancelled", EDGE, "m.order = l.ref, m.shares = shares, say(m);", "m.order = l.ref, m.shares = l.open, say(m);"),
    ("the time of an answer comes from the clock of the machine", EDGE, "time_ = u64(std::clamp<i64>(wall_ - midnight_, 0, kLatest));\n    itch_", "time_ = u64(uintptr_t(this) % 1000000);\n    itch_"),
    ("a slow reader's messages are skipped", SOUP, "while (next_ < stream.next() && out_.size() < kAhead) put_packet(out_, Type::SequencedData, stream.at(next_++));", "for (; next_ < stream.next(); next_++) if (out_.size() < 700) put_packet(out_, Type::SequencedData, stream.at(next_));"),
    ("an answer after the end of the session is still told", SOUP, "return end_ ? end_ : count() + 1;", "return count() + 1;"),
    ("an answer after the end of the session is kept by one gateway only", SOUP, "    put(message);\n", "    if (!end_) put(message);\n"),
    ("the session ends while a request is on its way", GATE, "if (ending_ && !(connected_ && waits()) && ", "if (ending_ && "),
    ("requests have no answer after the end of the day", GATE, "if (ending_) return;", "if (over_at_) return;"),
    ("a login at the end of the session gets no answer", GATE, "if (i == clients_.end() || !open()) return;", "if (i == clients_.end() || !open() || ending_) return;"),
    ("nonsense from somebody who never reads fills the memory", SOUP, "if (why_ == Closed::No && out_.size() < kAhead) put_packet(out_, Type::Debug", "if (why_ == Closed::No) put_packet(out_, Type::Debug"),
    ("the clock of another machine counts from where ours was", EDGE, "exchange_ = wall_at_ = c.t, wall_ = midnight_ + i64(time_)", "exchange_ = c.t"),
    ("a new gateway does not say what time it is", GATE, """      put(Act::Day, "");""", "      ;"),
    ("listens on while the session ends", GATE, "if (ending_) return;", ""),
    ("somebody who is logged in has to make room", GATE, "if (!c->who() || c->should_close()) return id;", "return id;"),
    ("somebody who still has to hear the end has to make room", GATE, "if (!c->who() || c->should_close()) return id;", "if (!c->logged_in()) return id;"),
    ("tells what a bad disk says", SAVED, 'if (!b.right(bytes)) throw StartAgain{"messages on the disk are damaged"};', ""),
    ("goes on from a record that the log has lost", SAVED, "at->seq != all[i] || !in_log_(*at)) continue;", "at->seq != all[i]) continue;"),
    ("goes on from a damaged state", SAVED, "      if (good_state(b.whole)) return b;", "      return b;"),
    ("newer states of no use stay in the way", SAVED, "        if (seq > b->at.seq) disk_.drop(seq);", "        (void)seq;"),
    ("states from before stay when it begins with the first record", SAVED, "    for (u64 seq : disk_.states()) disk_.drop(seq);\n    return Beginning{};", "    return Beginning{};"),
    ("goes back to what just failed", SAVED, "if (auto b = again_ ? first_record() : own()) return b;", "if (auto b = own()) return b;"),
    ("takes damaged messages from the other gateway", SAVED, 'if (!b.right(part)) return void(complaint = "the other gateway has damaged messages");', ""),
    ("takes a damaged state from the other gateway", SAVED, "!(good_state(got_) && place_of(got_)->seq == seq_ && ", "!(place_of(got_)->seq == seq_ && "),
    ("does not look which messages it lacks", SAVED, "      if (!b.right(disk_.read(b.at, b.size))) return;\n", ""),
    ("takes an old answer for the new one", SAVED, "h.question != asked_ || ", ""),
    ("never makes a newer state for the other gateway", SAVED, "save |= followed > h.state;", "(void)followed, (void)save;"),
    ("never asks for a newer state", SAVED, "if (now - full_at_ > kPatience / 2) useless_++, forget_state(seq_), news_ = now;", ""),
    ("a state that makes no sense stays on the disk", SAVED, "    disk.drop(b.at.seq);\n", ""),
    ("takes a state that is longer than it should be", SAVED, "bool fine = r.in.empty() && ", "bool fine = "),
    ("takes a state with a block that is not there", SAVED, "|| !known ", ""),
    ("takes an order whose number belongs to another trader", MATCH, "if (o.id >> 48 || ", "if ("),
    ("begins with a state that has the number of another one", SAVED, "at->seq != all[i] || ", ""),
    ("does not look whether the other gateway's state makes sense", SAVED, " && makes_sense())", ")"),
    ("keeps all that the other gateway sends", SAVED, "h.whole > kMostState || got_.size() + h.size > h.whole || ", ""),
    ("asks for ever for what nobody has", SAVED, "    if (asks_ && !heard_) forget_state(0);\n", ""),
    ("listens to nonsense for ever", SAVED, " && useless_ < 3) return {};", ") return {};"),
    ("forgets the messages that do not fill a block yet", SAVED, "w.list(full_), w.text(newest_.bytes);", 'w.list(full_), w.text("");'),
    ("goes on with the numbers of the orders from the start", EDGE, "io(refs_), ", ""),
    ("goes on with the numbers of the trades from the start", EDGE, "io(match_), ", ""),
    ("forgets whose name is shown", EDGE, "io(l.named), ", ""),
    ("forgets what time it is", EDGE, "io(wall_), ", ""),
    ("two gateways save the same in another order", EDGE, "    std::sort(keys.begin(), keys.end());\n", ""),
    ("a state has its name before it is finished", FILES, 'const std::string unnamed = dir_ + "/state.new";', "const std::string unnamed = path(seq);"),
    ("the messages are not on the disk before the state", FILES, 'sync_disk(messages_.fd), step_("messages-saved");', 'step_("messages-saved");'),
    ("the state is not on the disk before it has its name", FILES, 'sync_disk(f.fd), step_("saved");', 'step_("saved");'),
    ("keeps only the newest state", FILES, "i + 2 < all.size()", "i + 1 < all.size()"),
    ("a replace with another kind of sale loses the group", MATCH, "in.note = (in.note & ~3u) | w.sale;", "in.note = w.sale;"),
    ("a modify loses the group", MATCH, "o.note = (o.note & ~3u) | w.sale;", "o.note = w.sale;"),
    ("a mass cancel does not look at the group", MATCH, "        if (w.bad && o.note >> 2 != w.group) return;\n", ""),
    ("a mass cancel of the orders without a group takes all", RULES, "w.bad = true, w.group = *g;", "w.bad = *g != 0, w.group = *g;"),
    ("a replace shows the name as before, whatever it asks for", EDGE, "std::exchange(l.named, m.display == ouch::Display::Attributable)", "l.named"),
    ("a replace never shows the name", EDGE, "std::exchange(l.named, m.display == ouch::Display::Attributable)", "std::exchange(l.named, false)"),
    ("an order has the name of the first firm", EDGE, "Alpha<4>(a->firm)", "Alpha<4>(accounts_.begin()->second.firm)"),
    ("forgets which kind of sale an order is", EDGE, "io(l.side), ", ""),
    ("forgets for whom an order is", EDGE, "io(l.capacity), ", ""),
    ("the books forget the groups", MATCH, "[&](u32 i) { io(order(i)); }", "[&](u32 i) { Order o = order(i); o.note &= 3, io(o); }"),
    ("the books forget who is blocked", MATCH, "for (u8& x : outside_) io(x);", "for (u8& x : outside_) io(x), x &= 1;"),
    ("an order with a locate that is neither yes nor no is taken", RULES, "  if (!known(o.template value<Tag::SharesLocated>())) return RejectReason::Other;\n", ""),
    ("only a replace may have a locate that is neither yes nor no", RULES, "if (!known(o.template value<Tag::SharesLocated>())) return", "if (enter && !known(o.template value<Tag::SharesLocated>())) return"),
    ("a modify with a locate that is neither yes nor no is taken", RULES, "!known(m.options.template value<Tag::SharesLocated>()) || ", ""),
    ("a name of the session with a space in it stops every gateway", EDGE, "!plain({d.session, sizeof d.session}, sizeof d.session) || ", ""),
    ("a midnight that has not been yet is taken", EDGE, "d.midnight > wall_ || ", ""),
    ("a midnight of long ago is taken", EDGE, " || d.midnight < wall_ - kLongestDay", ""),
    ("one firm gets two accounts", EDGE, "if (find(user, firm)) return;", ""),
    ("a firm without a name gets an account", EDGE, "if (user.empty() || !plain(firm, sizeof a.firm)) return;", ""),
    ("a stock with any name is listed", EDGE, "!plain(name, 8) || ", ""),
    ("a time that can not be is taken", EDGE, "if (s.wall >= midnight_ && (itch_ ? s.wall - midnight_ <= kLatest : s.wall < i64(1) << 62)) wall_", "wall_"),
    ("believes a count of its commands that it never sent", GATE, " && edge_.newest().n <= said_", ""),
    ("the public hears a text that is not what the command says", EDGE, "if (!t.ignored && bytes(t.c) == bytes(c)) return m;", "return m;"),
    ("takes a state whose time no message can say", EDGE, "!midnight || time_ > kLatest ||", "!midnight ||"),
]  # fmt: skip
LIVE = [
    ("a replace that shows or hides the name is no new order for the public", EDGE, "if (renamed || !l.open) old_goes(stock);", "if (!l.open) old_goes(stock);"),
    ("a refusal does not name the channel", EDGE, "answer(e.trader, e.request, ouch::Rejected{", "answer(e.trader, u32(e.request), ouch::Rejected{"),
    ("the wrong reason for what an IOC replacement had left", EDGE, ".value_or(l.side), l.ioc = m.time_in_force == ouch::TimeInForce::Ioc;", ".value_or(l.side);"),
    ("a replacement forgets for whom it is", EDGE, "l.side = m.side, l.capacity = m.capacity, l.named", "l.side = m.side, l.named"),
    ("a replacement forgets that it was modified", EDGE, "l.side = a.side = m->side, echo<ouch::Modified>", "a.side = m->side, echo<ouch::Modified>"),
    ("an order with many options is too long", GATE, "kLongest = 512;", "kLongest = 60;"),
    ("one message more than was asked for", MOLD, "n < next && w.count() < h.count;", "n < next && w.count() <= h.count;"),
    ("no heartbeats for a client", SOUP, "    beat(now, Type::ServerHeartbeat);\n", ""),
    ("a broken channel is taken for none", RULES, 'if (m.options.channel_unclear) return ignore("its channel can not be told");', ""),
    ("channel 0 is repeated as if it were one", EDGE, "(tag != u8(ouch::Tag::UserRefIdx) || from.value<ouch::Tag::UserRefIdx>())", "true"),
    ("a locate without sense is repeated", RULES, 'return ignore("a locate that can not be");', "void();"),
    ("those who never log in keep everybody out", MAIN, "clients.find(gate.to_make_room())", "clients.end()"),
]  # fmt: skip
KEEPS = [
    ("waits for ever if its log came with a snapshot", MAIN, "snapshot::all(dir, name).empty() && ", ""),
    ("never saves its state", MAIN, "if (before.seq && log.place().file != before.file) save(before, before.file);", ""),
    ("never saves when the other gateway needs it", MAIN, "if (giver.save) save(log.place(), 0);", ""),
    ("the state is of another record than it says", MAIN, "save(before, before.file);", "save(log.place(), before.file);"),
    ("stops when its messages are damaged", MAIN, "    } catch (const StartAgain& s) {\n", "    } catch (const StartAgain& s) {\n      return 1;\n"),
    ("the log keeps nothing for a gateway", "safe_files.hpp", "std::min(file, reads.load()), most_,", "std::min(file, reads.load()), 0,"),
]  # fmt: skip
# About the price lines. nasdaq_trade.py listens to both.
LINES = [
    ("prices on one line only", MAIN, "prices.send(line, p);", "prices.send(0, p);"),
    ("nothing on the first line", MAIN, "for (int line = 0; line < 2; line++) prices.send(", "for (int line = 1; line < 2; line++) prices.send("),
]


def plant(programs, name, file, right, wrong):
    box = Path(tempfile.mkdtemp(prefix="flux-nasdaq-bug-"))
    for part in ("src", "tests"):
        shutil.copytree(HERE.parent / part, box / part)
    shutil.copy(HERE.parent / "Makefile", box)
    text = (box / "src" / file).read_text()
    assert text.count(right) == 1, f"{name}: the text to replace is there {text.count(right)} times"
    (box / "src" / file).write_text(text.replace(right, wrong))
    # Without -Werror: a planted bug often leaves something unused.
    flags = "FLAGS=-std=c++20 -O2 -pthread -march=native -w"
    subprocess.run(["make", "-s", "-j2", flags, *(f"build/{p}" for p in programs)], cwd=box, check=True)
    return box


def complaints(program):
    """What one of the quick tests says is wrong."""
    ran = subprocess.run([program], capture_output=True, text=True, timeout=600)
    bad = [x for x in ran.stdout.splitlines() if x.strip() and not x.startswith("ok ")]
    return ran.returncode and (bad or [ran.stderr.strip()[-200:] or f"it ended with {ran.returncode}"]) or []


def noticed(box, name):
    """What it says only with the bug. A fault of the gateway that is not mended yet makes it fail without any bug, and then
    everything here would count as noticed."""
    known = complaints(HERE.parent / "build" / name)
    return next((x for x in complaints(box / "build" / name) if x not in known), None)


def found(box, lines=False):
    if (box / "build/nasdaq_gate").exists():
        tests = [["nasdaq_attack.py", "--seed", "3", "truth", "edges", "logins", "crowd"]]
        if lines:
            tests = [["nasdaq_trade.py", "--seconds", "8", "quiet"]]
        elif (box / "build/safe").exists():
            tests = [["nasdaq_forgets.py", "kept", "newer", "steps", "away", "new_disk", "damaged"], ["nasdaq_joined.py", "room_two"]]
        env = {**os.environ, "TMPDIR": str(box)}  # What a failed test leaves goes with it.
        for name, *which in tests:
            ran = subprocess.run([sys.executable, "-B", box / "tests" / name, *which], capture_output=True, text=True, env=env)
            said = [x.strip() for x in ran.stderr.splitlines() if re.match(r"\w+(Error|Exception)\b", x) or x.lstrip().startswith("assert ")]
            if ran.returncode:
                return f"{name} {len(re.findall('^ok', ran.stdout, re.M)) + 1}: {(said or ['it ended with ' + str(ran.returncode)])[-1][:120]}"
        return None
    trace = [sys.executable, "-B", box / "tests/reference_outside.py", "3000", "40", box / "build/outside"]
    for name in ("outside", "saved"):  # The quick ones first.
        if says := noticed(box, name):
            return f"{name}: {says[:120]}"
    ran = subprocess.run(trace, capture_output=True, text=True)
    if ran.returncode:
        return f"reference_outside.py: {(ran.stdout + ran.stderr).strip().splitlines()[-1][:120]}"
    with subprocess.Popen(
        [box / "build/sim_nasdaq", "--runs", "1000", "--threads", "2"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    ) as p:
        for line in p.stdout:
            if hit := re.search(r"^(.*?)(?:: seed (\d+))? FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return f"{hit[1]}, run {int(hit[2] or 1):,}: {hit[3]}"
            if "crashed while" in line:
                return "sim_nasdaq crashed"
    return None


def main():
    quick, live = ("sim_nasdaq", "outside", "saved"), ("venue", "nasdaq_gate")
    tables = (quick, BUGS), (live, LIVE), (live, LINES), ((*live, "safe", "pair", "venue_client"), KEEPS)
    bugs = [(programs, *b) for programs, table in tables for b in table if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for bug in bugs:
        box = plant(*bug)
        said = found(box, bug[1:] in LINES)
        shutil.rmtree(box)
        missed += not said
        print(f"{bug[1]}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
