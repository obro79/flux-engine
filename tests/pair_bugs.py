"""Breaks the pair's rules one line at a time, and checks that a test notices.

    python3 tests/pair_bugs.py             every bug, and writes tests/pair_bugs.txt
    python3 tests/pair_bugs.py vote note   only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. sim_pair must fail within
its own default number of runs. It is tried from three far apart first seeds,
because one lucky seed proves little. pair_node, the second simulation with its
fixed stories, is run once as well.
"""

import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).parent
FIRST = (1, 1_000_001, 2_000_001)
RULES, LOG, FORMAT = "pair.hpp", "pair_log.hpp", "pair_msg.hpp"
# Four more were tried and are not here, because they turned out to be harmless.
#   A voter answers a request for an old term: its answer carries the newer term,
#   and the asker gives up when it sees that.
#   A new term is not stored: every promise in that term stores the term with it.
#   A candidate does not store its vote for itself: if it wins, the note it writes
#   first of all stores the vote too. If it dies before, nobody counts that vote.
#   Records are released without asking whether the leader's own disk has them: it
#   syncs them in the same step that sends them, so by the time an answer comes it has.
# (what is wrong, file, the right text, the wrong text)
BUGS = [
    ("votes twice in one term", RULES, "(state_.vote == kNobody || state_.vote == from) && ", ""),
    ("vote not stored", RULES, "state_.vote = from, save(w), be_patient(w)", "state_.vote = from, be_patient(w)"),
    ("counts a vote from an old term", RULES, "role_ != Candidate || m.seq != state_.term", "role_ != Candidate"),
    ("votes against the note", RULES, "(state_.note.allows(who) || (shown.newer_than(state_.note) && shown.allows(who)))", "true"),
    ("believes an older note that is shown", RULES, "shown.newer_than(state_.note) && ", ""),
    ("does not look at a newer note that is shown", RULES, " || (shown.newer_than(state_.note) && shown.allows(who))", ""),
    ("notes compared without their term", FORMAT, "term != o.term ? term > o.term : turn > o.turn", "turn > o.turn"),
    ("an older note replaces a newer one", RULES, "if (m.note.newer_than(state_.note)) state_.note", "if (m.note != state_.note) state_.note"),
    ("follower does not store the note", RULES, "state_.note = m.note, save(w);", "state_.note = m.note;"),
    ("leader does not store the note", RULES, "state_.note.turn + 1, only};\n    save(w);", "state_.note.turn + 1, only};"),
    ("new leader starts at either", RULES, "    lose_place();\n    write_note(w, me_);\n  }\n  // Rule 3", "    lose_place();\n    write_note(w, kNobody);\n  }\n  // Rule 3"),
    ("says either without the old leader's records", RULES, "std::max(released_, floor_)", "released_"),
    ("says either at once", RULES, "match_ >= std::max(released_, floor_)", "true"),
    ("releases alone before the witness agrees", RULES, "state_.note.only == me_ && agreed_ && !nearly", "state_.note.only == me_ && !nearly"),
    ("an old agreement counts for a new note", RULES, "agreed_ = m.note == state_.note;", "agreed_ = true;"),
    ("releases before the partner confirms", RULES, "std::min(durable_, match_) : 0", "durable_ : 0"),
    ("leader calls its records stored before the sync", RULES, "if (!waiting && durable_ < last()) flush(w);", "if (!waiting) durable_ = last();"),
    ("confirms records before storing them", RULES, "        put(w, h, data);\n        must_store_ = true;", "        put(w, h, data);"),
    ("copies onto a different past", RULES, " && log_.term_at(m.seq) == m.seq_term", ""),
    ("keeps its own record where the leader has another", RULES, "seq <= last() && log_.term_at(seq) == h.term", "seq <= last()"),
    ("follower calls records final that it lacks", RULES, "std::min(m.released, reply.seq)", "m.released"),
    ("counts a confirmation from an old term", RULES, "role_ == Leader && m.term == state_.term) confirmed", "role_ == Leader) confirmed"),
    ("takes a repeated record twice", RULES, "h.n != log_.newest_from(from) + 1", "h.n > log_.newest_from(from) + 1"),
    ("takes a record after a lost one", RULES, "h.n != log_.newest_from(from) + 1", "h.n <= log_.newest_from(from)"),
    ("a dropped record cannot come again", LOG, "newest_[log_.back().client] = log_.back().n - 1;", ""),
    ("does not sync at restart", RULES, "flush(w);  // Rule 1.", "must_store_ = false, durable_ = last();  // Rule 1."),
    ("synced mark written before the sync", RULES, "    w.flush();\n    w.append(stored_form(kSynced, {}));", "    w.append(stored_form(kSynced, {}));\n    w.flush();"),
    ("a blank disk may vote", RULES, "return !state_.blank && ", "return "),
    ("a blank disk may lead", RULES, "if (!state_.blank) poll(w);", "poll(w);"),
    ("a blank disk is let in by any note", RULES, "state_.blank && m.blank == state_.blank && m.note.only == kNobody", "state_.blank && m.note.only == kNobody"),
    ("a blank disk is let in half filled", RULES, "m.blank == state_.blank && m.note.only == kNobody", "m.blank == state_.blank"),
    ("a blank disk is let in without the witness", RULES, "here(w) && partner_counts() && match_", "here(w) && match_"),
    ("what a blank disk stores counts at once", RULES, "partner_counts() ? std::min(durable_, match_) : 0", "std::min(durable_, match_)"),
    ("the lost disk's confirmations still count", RULES, "if (blank_) lose_place(), write_note(w, me_);", "if (blank_) write_note(w, me_);"),
]  # fmt: skip


def build(bug):
    name, file, right, wrong = bug
    box = Path(tempfile.mkdtemp(prefix="flux-bug-"))
    shutil.copytree(HERE.parent / "src", box / "src")
    text = (box / "src" / file).read_text()
    assert text.count(right) == 1, f"{name}: the text to replace is there {text.count(right)} times"
    (box / "src" / file).write_text(text.replace(right, wrong))
    for test in ("sim_pair", "pair_node"):
        command = ["c++", "-std=c++20", "-O2", "-pthread", "-march=native", "-I", box / "src", HERE / f"{test}.cpp", "-o", box / test]
        subprocess.run(command, check=True, stderr=subprocess.DEVNULL)
    return name, box


def runs_until_found(box, first):
    """How many runs were needed by the first part of sim_pair that found it, and what it said."""
    with subprocess.Popen([box / "sim_pair", "--first", str(first)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as p:
        for line in p.stdout:
            if found := re.search(r"^(.*): seed (\d+) FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return int(found[2]) - first + 1, f"{found[1]}: {found[3]}"
            if "crashed while" in line:
                return 1, "crashed"
    return None, "NOT FOUND"


def main():
    bugs = [b for b in BUGS if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    lines, missed = [], 0
    for name, box in map(build, bugs):
        tries = []
        while len(tries) < len(FIRST) and (not tries or tries[-1][0]):  # No need to miss it three times.
            tries.append(runs_until_found(box, FIRST[len(tries)]))
        node = subprocess.run([box / "pair_node", "1", "300"], capture_output=True, text=True, timeout=600)
        said = re.search(r"^FAIL (.*)", node.stdout, re.M)
        shutil.rmtree(box)
        missed += any(runs is None for runs, _ in tries)
        counts = " / ".join("never" if runs is None else f"{runs:,}" for runs, _ in tries)
        lines.append(f"{name}\n    sim_pair, runs: {counts}. {tries[0][1]}\n    pair_node: {said[1] if said else 'not found'}")
        print(lines[-1], flush=True)
    if len(bugs) == len(BUGS):
        head = f"Written by tests/pair_bugs.py. {len(bugs)} bugs, one line each. Runs sim_pair needed to find it,\nstarting at seeds {', '.join(f'{f:,}' for f in FIRST)}, and what it said the first time.\n\n"
        (HERE / "pair_bugs.txt").write_text(head + "\n".join(lines) + "\n")
    print(f"{len(bugs) - missed} of {len(bugs)} found from every first seed")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
