"""Breaks the pair's rules one line at a time, and checks that a test notices.

    python3 tests/pair_bugs.py             every bug
    python3 tests/pair_bugs.py vote note   only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. For the rules, sim_pair must
fail within its own default number of runs. It is tried from three far apart first
seeds, because one lucky seed proves little. pair_node, the second simulation with
its fixed stories, is run once as well. One of the two must notice every time. If neither
does, late_release is asked: one exact story that random runs are too unlikely to meet.
For the program around the rules, one test of pair.py or closely.py must fail. They work on
real processes, sockets and files.

tests/pair_bugs.txt is what tests/run_bugs.py wrote down. Runs needed by sim_pair are given there for
first seeds 1, 1,000,001 and 2,000,001, with what it said the first time.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).parent
FIRST = (1, 1_000_001, 2_000_001)
RULES, LOG, FORMAT, FILES, PROGRAM = "pair.hpp", "pair_log.hpp", "pair_msg.hpp", "pair_files.hpp", "pair.cpp"
SOCKETS = "pair_net.hpp"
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
    ("releases alone before the witness agrees", RULES, "alone() && agreed_ && !nearly", "alone() && !nearly"),
    ("an old agreement counts for a new note", RULES, "agreed_ = m.note == state_.note;", "agreed_ = true;"),
    ("releases before the partner confirms", RULES, "std::min(durable_, match_));", "durable_);"),
    ("leader calls its records stored before the sync", RULES, "if (!waiting && durable_ < last()) flush(w);", "if (!waiting) durable_ = last();"),
    ("confirms records before storing them", RULES, "        put(w, h, data);\n        must_store_ = true;", "        put(w, h, data);"),
    ("copies onto a different past", RULES, "me_ == kWitness || log_.had(m.seq, m.seq_term);", "me_ == kWitness || m.seq <= last();"),
    ("keeps its own record where the leader has another", RULES, "if (log_.had(seq, h.term)) {", "if (seq <= last()) {"),
    ("follower calls records final that it lacks", RULES, "std::min(m.released, reply.seq)", "m.released"),
    ("counts a confirmation from an old term", RULES, "role_ == Leader && m.term == state_.term) confirmed", "role_ == Leader) confirmed"),
    ("takes a repeated record twice", RULES, "n != newest_from(client) + 1", "n > newest_from(client) + 1"),
    ("takes a record after a lost one", RULES, "n != newest_from(client) + 1", "n <= newest_from(client)"),
    ("a dropped record cannot come again", LOG, "newest_[log_.back().client] = log_.back().n - 1;", ";"),
    ("does not sync at restart", RULES, "flush(w);  // Rule 1.", "must_store_ = false, durable_ = last();  // Rule 1."),
    ("synced mark written before the sync", RULES, "    w.flush();\n    store(w, stored_form(kSynced, {}));", "    store(w, stored_form(kSynced, {}));\n    w.flush();"),
    ("a blank disk may vote", RULES, "return !state_.blank && ", "return "),
    ("a blank disk may lead", RULES, "if (!state_.blank) poll(w);", "poll(w);"),
    ("a blank disk is let in by any note", RULES, "state_.blank && m.blank == state_.blank && m.note.only == kNobody", "state_.blank && m.note.only == kNobody"),
    ("a blank disk is let in half filled", RULES, "m.blank == state_.blank && m.note.only == kNobody", "m.blank == state_.blank"),
    ("a blank disk is let in without the witness", RULES, "!either && partner_counts() && match_", "!either && match_"),
    ("what a blank disk stores counts at once", RULES, "if (partner_counts()) released_", "released_"),
    ("the lost disk's confirmations still count", RULES, "      lose_place();\n      if (blank_) write_note(w, me_);", "      if (blank_) write_note(w, me_);"),
    ("all new disks get the same name", RULES, "state_.blank = config_.blank, save(w)", "state_.blank = config_.blank != 0, save(w)"),
    ("does not notice that a new disk was replaced again", RULES, "if (m.blank != blank_) {", "if (!m.blank != !blank_) {"),
    ("does not store that the disk was refilled", RULES, "state_.blank = 0, save(w);", "state_.blank = 0;"),
    ("helps to replace a leader it can hear", RULES, "idle && may_lead(from, m.note)", "may_lead(from, m.note)"),
    ("what a silent copy confirmed before still counts", RULES, "lose_place();\n      if (either) write_note(w, me_);", "if (either) lose_place(), write_note(w, me_);"),
    ("says only me though it hears nobody", RULES, "      if (either && w.now() - heard_[kWitness] >= config_.quiet / 2) return;\n", ""),
    ("does not listen again after a silence of both", RULES, "      if (heard_[other_] > before - half) heard_[other_] = std::max(heard_[other_], now - half);\n", ""),
    ("excuses a dead copy after each silence of the witness", RULES, "if (heard_[other_] > before - half) heard_", "if (w.now() - before >= half) heard_"),
    ("releases alone while it hears nobody", RULES, "if (alone() && agreed_ && !nearly)", "if ((alone() && agreed_ && !nearly) || (!here(w) && w.now() - heard_[kWitness] >= config_.quiet / 2))"),
    ("takes its own sleep for the silence of the others", RULES, " && now >= listen_) return follow", ") return follow"),
    ("excuses each of its own sleeps", RULES, "now - looked > half && looked - heard_[kWitness] < config_.quiet", "now - looked > half"),
    ("releases alone while it listens after a sleep", RULES, "if (alone() && agreed_ && !nearly)", "if ((alone() && agreed_ && !nearly) || w.now() < listen_)"),
    ("its patience for the votes begins before its own is stored", RULES, "    ask_both(w, Say::Ask, state_.term);\n    be_patient(w);", "    be_patient(w);\n    ask_both(w, Say::Ask, state_.term);"),
    ("takes any answer for a sign that a batch was lost", RULES, "    answered_ = std::max(answered_, m.asked);\n    if (m.yes", "    answered_ = asked_;\n    if (m.yes"),
    ("never notices that a batch was lost", RULES, "sent_ > probe_ && answered_ < batch_", "sent_ > probe_"),
    ("waits for a batch from an earlier lead", RULES, "blank_ = sent_ = 0;", "blank_ = 0;"),
    ("a follower takes records too", RULES, "role_ != Leader || n != newest_from", "n != newest_from"),
    ("logs that differ under one term are taken for the same", RULES, "if (m.seq >= log_.begin() && log_.sum_at(m.seq) != m.sum) throw", "if (false) throw"),
]  # fmt: skip

# In rules 8 and 9: how records are forgotten, and a snapshot takes their place. Only those parts of sim_pair and
# every_order know of that. Seven more were tried and turned out to be harmless:
#   A copy that has the last record of a snapshot does not compare the checksum of the log: the next message
#   of the leader has it too.
#   A reader that is sent past what is forgotten counts as far behind: only the bare pair has readers, and it never forgets.
#   A copy does not look at the checksum of the whole snapshot when it is all there: each message had one on the line.
#   A snapshot goes on being sent after the lead was lost and won again: the other copy says that it has it.
#   A copy goes on collecting under the name of an older snapshot: the checksum of the whole is wrong, and it begins again.
#   The journal is not synced before a new part begins: the World does that by itself.
#   A copy does not look whether its log has the last record of a snapshot: the World would have deleted that one.
FORGETS = [
    ("forgets what no snapshot covers", RULES, "u64 end = seals_.back().seq;", "u64 end = released_;"),
    ("never sends a snapshot", RULES, "if (match_ < log_.begin()) begin_to_give();", ";"),
    ("old storage goes with the newest snapshot, not the one before", RULES, "parts_[1] <= seals_[0].seq", "parts_[1] <= seals_.back().seq"),
    ("old storage goes before the disk has the note of the snapshot", RULES, "bytes_of(seals_.back())));\n    flush(w);", "bytes_of(seals_.back())));"),
    ("takes a snapshot that is older than what it has", RULES, "const bool have = log_.had(m.seq, m.seq_term);", "const bool have = false;"),
    ("takes half a snapshot for all of it", RULES, "if (!whole) return;", "if (have) return;"),
    ("begins with a snapshot that has gone bad", RULES, "if (size == s.size && sum == s.sum) break;", "break;"),
    ("says that it has a snapshot before it is stored", RULES, "    w.keep(m.seq, coming_.bytes);\n    log_.begin_at", "    log_.begin_at"),
    ("a new part of the storage lacks the clients' last numbers", RULES, "    const auto clients = log_.newest_at(seq);\n    const auto reigns", "    const std::vector<Newest> clients;\n    const auto reigns"),
    ("a snapshot comes with the clients' numbers at the end of the log", LOG, "then[at(i).client] = at(i).n - 1;", ";"),
    ("a blank disk counts as full once it has a snapshot", RULES, "    seals_ = {p.seal};\n", "    seals_ = {p.seal}, state_.blank = 0;\n"),
    ("the leader takes a snapshot that arrived for a confirmation", RULES, "if (giving_.from >= giving_.seal.size) giving_ = {};", "if (giving_.from >= giving_.seal.size) match_ = std::max(match_, m.seq), giving_ = {};"),
    ("keeps its own records after a snapshot that says otherwise", RULES, "if (!log_.has(p.seq, p.term)) log_.begin_at", "if (p.seq > last()) log_.begin_at"),
    ("does not know the term of the last record it forgot", LOG, "begin_term_ = e.term, ", ""),
    ("a new part of the storage lacks votes and notes", RULES, "Part{state_, seq,", "Part{State{0, {}, kNobody, me_, 0}, seq,"),
    ("the records in a new part of the storage are left out", RULES, "for (u64 i = seq + 1; i <= last(); i++) log_.add_to(all, i);", ""),
    ("still counts on a snapshot that has gone bad", RULES, "if (!all_good) new_part(w, released_), flush(w);", ""),
    ("does not know that what a snapshot covers was released", RULES, "    released_ = std::max(released_, seals_.back().seq);\n", ""),
    ("says that it lacks what it has forgotten", RULES, "me_ == kWitness || log_.had(", "me_ == kWitness || log_.has("),
    ("stores a record again that it has forgotten", RULES, "if (log_.had(seq, h.term)) {", "if (log_.has(seq, h.term)) {"),
    ("begins after a snapshot without the checksum of the log", RULES, "log_.begin_at(m.seq, m.seq_term, p.seal.log, clients, reigns);", "log_.begin_at(m.seq, m.seq_term, 0, clients, reigns);"),
    ("forgets the checksum of the log together with the records", LOG, "begin_sum_ = e.sum, ", ""),
    ("holds more for a copy that is away than fits in the log", RULES, "std::min(config_.keep_bytes, config_.max_bytes - config_.max_bytes / 8)", "config_.keep_bytes"),
    ("holds only half a log for a copy that is away", RULES, "config_.max_bytes - config_.max_bytes / 8)", "config_.max_bytes / 2)"),
    ("a full log has room only after the next message", RULES, "    tidy(w);  // A full log has room", "    // A full log has room"),
    ("holds on to a snapshot that was half sent", RULES, "      if (giving_.seal.seq < log_.begin()) giving_ = {};", "      "),
    ("sends a bad snapshot again and again", RULES, "    if (!giving_.from) giving_ = {};", "    "),
    ("begins no new part of the storage while much is waiting", RULES, "std::clamp<size_t>(part_size_ / 4, 2 * kBatch, 1 << 30)", "2 * kBatch"),
    ("begins with the older snapshot, and says it was the newest", RULES, "log_.forget(seals_.back().seq);  // So the program", "log_.forget(seals_.front().seq);  // So the program"),
    ("forgets the clients' numbers together with the records", LOG, ", begin_newest_[e.client] = e.n;", ";"),
    ("a snapshot may replace what was released", RULES, "if (!log_.same_to(std::min(released_, m.seq), reigns)) throw", "if (false) throw"),
    ("a snapshot does not say who led before it", RULES, "log_.newest_at(seq), log_.reigns_to(seq), 0, 0}", "log_.newest_at(seq), {}, 0, 0}"),
    ("two leaders of one term look the same", LOG, "last(), sum_at(last()), 0}", "last(), 0, 0}"),
    ("a new part of the storage does not say who led before it", RULES, "    const auto reigns = log_.reigns_to(seq);\n    std::string all", "    const std::vector<Reign> reigns;\n    std::string all"),
    ("a leader whose records were dropped still counts", LOG, "    while (!reigns_.empty() && reigns_.back().first > last()) reigns_.pop_back();\n", ""),
    ("a leader whose first record is dropped still counts", LOG, "reigns_.back().first > last()) reigns_.pop_back();", "reigns_.back().first > last() + 1) reigns_.pop_back();"),
    ("of the leaders whose records were dropped only one goes", LOG, "    while (!reigns_.empty() && reigns_.back().first > last())", "    if (!reigns_.empty() && reigns_.back().first > last())"),
    ("a leader goes whose last record stays", LOG, "reigns_.back().first > last()) reigns_.pop_back();", "reigns_.back().first >= last()) reigns_.pop_back();"),
    ("a leader is known by the record before its first", LOG, "last(), sum_at(last()), 0}", "last(), sum_at(last() - 1), 0}"),
    ("a new part of the storage names leaders that came later", RULES, "    const auto reigns = log_.reigns_to(seq);\n    std::string all", "    const auto reigns = log_.reigns_to(last());\n    std::string all"),
    ("a snapshot is compared with what was not released", RULES, "log_.same_to(std::min(released_, m.seq), reigns)", "log_.same_to(std::min(last(), m.seq), reigns)"),
    ("the last released record is not compared with a snapshot", RULES, "log_.same_to(std::min(released_, m.seq), reigns)", "log_.same_to(std::min(released_ - !!released_, m.seq), reigns)"),
    ("does not know that what a part of the storage begins with was released", RULES, "    released_ = p.seq;  // A part never", "    // A part never"),
    ("the clients' numbers at a snapshot are one record too old", LOG, "for (u64 i = begin_ + 1; i <= seq; i++) then", "for (u64 i = begin_ + 1; i < seq; i++) then"),
    ("the clients' numbers at a snapshot are one record too new", LOG, "for (u64 i = last(); i > seq; i--) then", "for (u64 i = last(); i > seq + 1; i--) then"),
    ("after a snapshot the clients' numbers at its end are not known", LOG, "    begin_newest_ = newest_;\n", ""),
    ("does not say that other records are in the place of forgotten ones", RULES, "    if (!reply.yes && m.seq < log_.begin()) throw", "    if (false) throw"),
]  # fmt: skip


# The same, and the test of pair.py that must fail.
REAL = [
    ("starts on a journal with damaged synced bytes", FILES, "if (damaged(stored) || (ends", "if ((ends", "torn"),
    ("calls every bad place in the journal damage", FORMAT, "return stored.find(stored_form(kSynced, {}), whole(stored)) != std::string_view::npos;", "return whole(stored) < stored.size();", "torn"),
    ("does not sync at restart", RULES, "flush(w);  // Rule 1.", "must_store_ = false, durable_ = last();  // Rule 1.", "unsynced"),
    ("does not say that the witness is gone", SOCKETS, "now - node.heard_witness() < 2 * quiet", "true", "witness"),
    ("forgets that the disk is blank", PROGRAM, "while (rejoin && !config.blank)", "while (false)", "blank"),
    ("does not check R at the start", PROGRAM, "    pair::mend_released_log(args.str(\"dir\"), node, file_bytes);\n", "", "holes"),
    ("checks R only against itself", FILES, "if (!in_journal(node, r)) return", "if (false) return", "old_files"),
    ("keeps nothing of an old R", FILES, "std::filesystem::create_hard_link(", "if (false) std::filesystem::create_hard_link(", "old_files"),
    ("throws a damaged R away instead of writing it again", FILES, "log.seq() < end;", "end = 0, false;", "readers"),
    ("a message that is still arriving is no sign of life", SOCKETS, "    if (peer) peer_[l.id].heard", "    if (peer && l.in.size() < 100'000) peer_[l.id].heard", "slow_line"),
    ("does not say that a message is arriving", SOCKETS, "if (peer && !l.in.empty()) send(l.id, {});", "", "slow_line"),
    ("uses a message with a wrong checksum", FORMAT, "if (crc32(m.data(), m.size()) != f.crc) return", "if (false) return", "refusals"),
    ("waits for as much as a wrong length says", FORMAT, "if (crc32(&f, 8) != f.head) return", "if (false) return", "altered"),
    ("two programs may own one journal", "pair_tail.hpp", "if (!flock(file->fd, LOCK_EX | LOCK_NB)) return file;", "return file;", "refusals"),
    ("a witness that lost its votes may vote again", PROGRAM, "if (rejoin && me == pair::kWitness)", "if (false)", "refusals"),
    ("does not say that a disk is blank", SOCKETS, "return p.blank() ? \"following with", "return false ? \"following with", "refusals"),
    ("does not say that nothing is released", SOCKETS, "return p.agreed() ? \"leading ALONE", "return true ? \"leading ALONE", "refusals"),
    ("one name for the new disks of all starts", PROGRAM, "config.blank = u64(random()) << 32 | random()", "config.blank = 1", "blank"),
    ("refuses without a word", SOCKETS, "    fprintf(stderr, \"pair %u: refused", "    if (false) fprintf(stderr, \"pair %u: refused", "big"),
    ("says every time that it refused something", SOCKETS, "if (now() - complained_ < 1'000'000'000) return void(unsaid_++);", "", "big"),
    ("forgets at a restart what it had released", PROGRAM, "    node.known_released(log->seq());\n", "", "lied_pair"),
    ("does not look at the version", SOCKETS, "if (hello.version != kVersion) return", "if (false) return", "refusals"),
    ("answers the life before", SOCKETS, "peer_[l.id].life != hello.life || ", "", "answers"),
    ("hangs up and does not dial again at once", SOCKETS, "          dial(l.id);\n", "", "answers"),
    ("hangs up each time the other one dials", SOCKETS, " && (peer_[l.id].life != hello.life || now() - peer_[l.id].dialed > 500'000'000)", "", "answers"),
    ("no message over 4 MB", FORMAT, "kMaxMessage = kBatch + kMaxRecord + 1024", "kMaxMessage = 4 << 20", "over_4_mb"),
]  # fmt: skip


def plant(name, file, right, wrong):
    """A copy of the engine with one bug in it."""
    box = Path(tempfile.mkdtemp(prefix="flux-bug-"))
    for part in ("src", "tests"):
        shutil.copytree(HERE.parent / part, box / part)
    shutil.copy(HERE.parent / "Makefile", box)
    text = (box / "src" / file).read_text()
    assert text.count(right) == 1, f"{name}: the text to replace is there {text.count(right)} times"
    (box / "src" / file).write_text(text.replace(right, wrong))
    return box


def make(box, *programs):
    # Without -Werror: a planted bug often leaves something unused.
    subprocess.run(
        ["make", "-s", "-j4", "FLAGS=-std=c++20 -O2 -pthread -march=native", *(f"build/{p}" for p in programs)],
        cwd=box,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def last_words(ran):
    """Of a program that ended by itself."""
    return "crashed: " + (ran.stderr.split("what():")[1].splitlines()[0].strip() if "what():" in ran.stderr else f"exit {ran.returncode}")


def runs_until_found(box, first, *options):
    """How many runs were needed by the first part of sim_pair that found it, and what it said."""
    with subprocess.Popen(
        [box / "build/sim_pair", "--first", str(first), *options], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    ) as p:
        said = ""  # The last words of a program that ends by itself.
        for line in p.stdout:
            said = line.split("what():")[1].strip() if "what():" in line else said
            if found := re.search(r"^(.*): seed (\d+) FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return int(found[2]) - first + 1, f"{found[1]}: {found[3]}"
            if "crashed while" in line:
                return 1, f"crashed: {said}"
    return None, "NOT FOUND"


def simulated(box):
    make(box, "sim_pair", "pair_node", "late_release")
    tries = []
    while len(tries) < len(FIRST) and (not tries or tries[-1][0]):  # No need to miss it three times.
        tries.append(runs_until_found(box, FIRST[len(tries)]))
    node = subprocess.run([box / "build/pair_node"], capture_output=True, text=True, timeout=600)
    said = re.search(r"^FAIL (.*)", node.stdout, re.M)
    counts = " / ".join("never" if runs is None else f"{runs:,}" for runs, _ in tries)
    text = f"sim_pair, runs: {counts}. {tries[0][1]}\n    pair_node: {said[1] if said else 'not found'}"
    if tries[-1][0] or said:
        return True, text
    late = subprocess.run([box / "build/late_release"], capture_output=True, text=True, timeout=60)  # A story too rare for both.
    said = re.search(r"^FAIL (.*)", late.stdout, re.M)
    return bool(late.returncode), f"{text}\n    late_release: {said[1] if said else last_words(late) if late.returncode else 'not found'}"


def forgets(box):
    """A program that only crashes says nothing, so then the next one is asked. One of them must say what is wrong."""
    make(box, "sim_pair", "pair_node", "every_order", "forget")
    ran = subprocess.run([box / "build/forget"], capture_output=True, text=True, timeout=300)  # What stays for ever costs no record.
    said = re.search(r"^FAIL (.*)", ran.stdout, re.M)
    if said:
        return True, f"forget: {said[1]}"
    text = f"forget: {last_words(ran)}. " if ran.returncode else ""
    tries = [runs_until_found(box, first, "--from", "19", "--runs", "20000", "--threads", "2") for first in FIRST[:2]]
    text += f"sim_pair, runs: {' / '.join('never' if runs is None else f'{runs:,}' for runs, _ in tries)}. "
    if all(runs and not said.startswith("crashed") for runs, said in tries):
        return True, text + tries[0][1]
    text += "It crashed. " if any(said.startswith("crashed") for _, said in tries) else ""
    for other in (["pair_node"], ["every_order", "7"]):
        ran = subprocess.run([box / "build" / other[0], *other[1:]], capture_output=True, text=True, timeout=900)
        said = re.search(r"^FAIL (.*)", ran.stdout, re.M) or re.search(r"^7[^:]*: (?!nothing wrong)(.*)", ran.stdout, re.M)
        if ran.returncode and said:
            return True, f"{text}{' '.join(other)}: {said[1]}"
        text += f"{' '.join(other)}: {last_words(ran)}. " if ran.returncode else ""
    return False, text + "NOT FOUND"


def for_real(box, test):
    make(box, "pair", "pair_load", "pair_reader")
    script = "power_linux.py" if test in ("unsynced", "torn") and sys.platform == "linux" else "closely.py" if test in ("lied_pair", "over_4_mb") else "pair.py"
    ran = subprocess.run([sys.executable, "-B", box / "tests" / script, test], capture_output=True, text=True)
    why = json.loads(ran.stdout.splitlines()[0]).get("why", "NOT FOUND").replace("\n", " ")
    for kept in re.findall(r"^  kept (.*)", ran.stdout, re.M):
        shutil.rmtree(kept)
    return ran.returncode, f"{script} {test}: {why[:300]}"


def main():
    bugs = [b for b in BUGS + FORGETS + REAL if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for name, file, right, wrong, *test in bugs:
        box = plant(name, file, right, wrong)
        found, said = for_real(box, *test) if test else forgets(box) if (name, file, right, wrong) in FORGETS else simulated(box)
        shutil.rmtree(box)
        missed += not found
        print(f"{name}\n    {said}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
