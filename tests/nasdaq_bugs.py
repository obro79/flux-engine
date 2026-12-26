"""Breaks the gateway for Nasdaq's formats one line at a time, and checks that a test notices.

    python3 tests/nasdaq_bugs.py            every bug
    python3 tests/nasdaq_bugs.py lead line  only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. Then outside must fail, or the same rules
in Python (reference_outside.py), or sim_nasdaq within the 1,000 runs that `make sim` does. Those in
the second table are about what a client is told, and nasdaq_attack.py has to notice them on the real programs.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).parent
GATE, EDGE, MATCH, VENUE, SAFE, SOUP = "nasdaq/gate.hpp", "nasdaq/edge.hpp", "match.hpp", "venue.hpp", "safe.hpp", "nasdaq/soup.hpp"
RULES, OUCH, MOLD, MAIN = "nasdaq/rules.hpp", "nasdaq/ouch.hpp", "nasdaq/mold.hpp", "nasdaq_gate.cpp"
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
    ("an answer after the end of the session stops the program", EDGE, "if (!a.stream->over()) a.stream->add(out_);", "a.stream->add(out_);"),
    ("the session ends while a request is on its way", GATE, "if (ending_ && !(connected_ && waits()) && ", "if (ending_ && "),
    ("requests have no answer after the end of the day", GATE, "      if (ending_) return;\n", "      if (over_at_) return;\n"),
    ("a login at the end of the session gets no answer", GATE, "if (i == clients_.end() || !open()) return;", "if (i == clients_.end() || !open() || ending_) return;"),
    ("nonsense from somebody who never reads fills the memory", SOUP, "if (why_ == Closed::No && out_.size() < kAhead) put_packet(out_, Type::Debug", "if (why_ == Closed::No) put_packet(out_, Type::Debug"),
    ("the clock of another machine counts from where ours was", EDGE, "exchange_ = wall_at_ = c.t, wall_ = midnight_ + i64(time_)", "exchange_ = c.t"),
    ("a new gateway does not say what time it is", GATE, """      put(Act::Day, "");""", "      ;"),
    ("listens on while the session ends", GATE, "if (ending_) return;", ""),
    ("somebody who is logged in has to make room", GATE, "if (!c->who() || c->should_close()) return id;", "return id;"),
    ("somebody who still has to hear the end has to make room", GATE, "if (!c->who() || c->should_close()) return id;", "if (!c->logged_in()) return id;"),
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


def plant(live, name, file, right, wrong):
    box = Path(tempfile.mkdtemp(prefix="flux-nasdaq-bug-"))
    for part in ("src", "tests"):
        shutil.copytree(HERE.parent / part, box / part)
    shutil.copy(HERE.parent / "Makefile", box)
    text = (box / "src" / file).read_text()
    assert text.count(right) == 1, f"{name}: the text to replace is there {text.count(right)} times"
    (box / "src" / file).write_text(text.replace(right, wrong))
    # Without -Werror: a planted bug often leaves something unused.
    flags = "FLAGS=-std=c++20 -O2 -pthread -march=native -w"
    subprocess.run(["make", "-s", "-j2", flags, *(["build/venue", "build/nasdaq_gate"] if live else ["build/sim_nasdaq", "build/outside"])], cwd=box, check=True)
    return box


def found(box):
    if (box / "build/nasdaq_gate").exists():
        ran = subprocess.run([sys.executable, "-B", box / "tests/nasdaq_attack.py", "--seed", "3", "truth", "edges", "logins", "crowd"], capture_output=True, text=True)
        said = [x.strip() for x in ran.stderr.splitlines() if re.match(r"\w+(Error|Exception)\b", x) or x.lstrip().startswith("assert ")]
        return f"nasdaq_attack.py {len(re.findall('^ok', ran.stdout, re.M)) + 1}: {said[-1][:120]}" if ran.returncode else None
    trace = [sys.executable, "-B", box / "tests/reference_outside.py", "3000", "40", box / "build/outside"]
    for name, how in ("outside", [box / "build/outside"]), ("reference_outside.py", trace):  # The quick ones first.
        ran = subprocess.run(how, capture_output=True, text=True)
        if ran.returncode:
            return f"{name}: {(ran.stdout + ran.stderr).strip().splitlines()[-1][:120]}"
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
    bugs = [(b in LIVE, *b) for b in BUGS + LIVE if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for bug in bugs:
        box = plant(*bug)
        said = found(box)
        shutil.rmtree(box)
        missed += not said
        print(f"{bug[1]}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
