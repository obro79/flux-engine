"""Breaks the exchange on two machines one line at a time, and checks that sim_safe notices.

    python3 tests/safe_bugs.py             every bug
    python3 tests/safe_bugs.py login time  only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. sim_safe must fail within 5,000
runs of one of its parts. Prints how many runs that took and which check it was.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).parent
RUNS = "5000"  # Of each part of sim_safe.
SAFE, VENUE, FEED, PAIR = "safe.hpp", "venue.hpp", "feed.hpp", "pair.hpp"
BUGS = [
    ("tells what is not released yet", SAFE, "while (applied_ < pair_.released()) {", "while (applied_ < (speaks() ? pair_.last() : pair_.released())) {"),
    ("counts only what has happened, not what is on its way", SAFE, "return pair_.newest_from(trader); }", "return VenueNode::newest(trader); }"),
    ("speaks as soon as it won", SAFE, "return mine_ && session() == mine_;", "return mine_;"),
    ("an old leader tells a trader that the log lost a report", SAFE, "if (speaks() && !knows_more)", "if (speaks())"),
    ("prices carry the time now", SAFE, "return pair_.sure_at(w.now());", "return w.now();"),
    ("sure while alone, before the witness agreed", PAIR, "return alone() && agreed_ ? now", "return alone() ? now"),
    ("time from its own clock only", VENUE, "std::max({w.now(), newest_t_ + 1, after + 1})", "w.now()"),
    ("time not after what is still on its way", SAFE, "pair_.last() ? command(pair_.last()).t : 0", "0"),
    ("welcome before the login is released", VENUE, "        return put_forward(w, c);\n      }\n      t.at", "        put_forward(w, c), t.asks = 0;\n      }\n      t.at"),
    ("takes orders while a new program's login is on its way", VENUE, "if (t.asks || c.id <= newest(c.trader)) return;", "if (c.id <= newest(c.trader)) return;"),
    ("a login that is in the log twice replaces itself", VENUE, "    if (login.program == t.program || t.replaced.contains(login.program)) return;\n", ""),
    ("the first of two logins on their way lets in the second", VENUE, "if (t.asks && c.t == t.login)", "if (t.asks && c.act == Act::Login)"),
    ("a login lost with the lead is waited for", VENUE, "    for (auto& t : trader_) t.asks = 0;\n", ""),
    ("a trader stays with one machine", FEED, "    if (asked_) next_machine();", ""),
    ("a trader with nothing to do does not notice a dead machine", FEED, "    if (asked_) next_machine();", "    if (lost_) next_machine();"),
    ("a follower goes back to an older session", FEED, "    if (h.session < session_.name) return;", "    if (h.session == session_.previous && h.session) return;"),
    ("a follower keeps the old machine's clock", FEED, "    timed_ = false;  //", "    //"),
    ("a machine answers for a session that is not its own", VENUE, "      live_ = !old;", "      if (!old) live_ = true;"),
    ("a machine that follows answers questions", VENUE, "      live_ = !old;", "      live_ = true;"),
    ("a refused trader is not told", SAFE, "      else if (c.magic == kCommandMagic", "      else if (false && c.magic == kCommandMagic"),
    ("a trader hears both machines at once", FEED, " || from != at_) return;", ") return;"),
    ("a machine without syncs trusts its disk after a restart", "../tests/sim_safe.cpp", "if (i < 2 && memory && std::exchange(restarted[kExchange + i], false)) return disks++, 0;", ""),
]  # fmt: skip


def plant(name, file, right, wrong):
    """A copy of the engine with one bug in it."""
    box = Path(tempfile.mkdtemp(prefix="flux-safe-bug-"))
    for part in ("src", "tests"):
        shutil.copytree(HERE.parent / part, box / part)
    shutil.copy(HERE.parent / "Makefile", box)
    text = (box / "src" / file).read_text()
    assert text.count(right) == 1, f"{name}: the text to replace is there {text.count(right)} times"
    (box / "src" / file).write_text(text.replace(right, wrong))
    # Without -Werror: a planted bug often leaves something unused.
    flags = "FLAGS=-std=c++20 -O2 -pthread -march=native -w"
    subprocess.run(["make", "-s", flags, "build/sim_safe"], cwd=box, check=True)
    return box


def found(box):
    """What failed first, and after how many runs of that part."""
    with subprocess.Popen(
        [box / "build/sim_safe", "--runs", RUNS], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    ) as p:
        for line in p.stdout:
            if hit := re.search(r"^(.*): seed (\d+) FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return f"{hit[1]}, run {int(hit[2]):,}: {hit[3]}"
            if "crashed while" in line:
                return "crashed"
    return None


def main():
    bugs = [b for b in BUGS if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for name, file, right, wrong in bugs:
        box = plant(name, file, right, wrong)
        said = found(box)
        shutil.rmtree(box)
        missed += not said
        print(f"{name}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
