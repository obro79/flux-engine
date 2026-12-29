"""Breaks the exchange on two machines one line at a time, and checks that sim_safe notices.

    python3 tests/safe_bugs.py             every bug
    python3 tests/safe_bugs.py login time  only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. sim_safe must fail within 5,000
runs of one of its parts, or 20,000 for how a machine forgets. Prints how many runs that took and which check it was.
The same for the exchange on one machine and sim_feed.
For the program around the Node, one test of safe.py or closely.py must fail.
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
RUNS = "5000"  # Of each part of sim_safe.
SAFE, VENUE, FEED, PAIR = "safe.hpp", "venue.hpp", "feed.hpp", "pair.hpp"
BUGS = [
    ("tells what is not released yet", SAFE, "std::min(pair_.released(), applied_ + at_once_)", "std::min(speaks() ? pair_.last() : pair_.released(), applied_ + at_once_)"),
    ("counts only what has happened, not what is on its way", SAFE, "return pair_.newest_from(trader); }", "return VenueNode::newest(trader); }"),
    ("stops when it has caught up only in part", SAFE, "return w.wake_at(w.now());  // More to do", "return w.wake_at(INT64_MAX);  // More to do"),
    ("speaks as soon as it won", SAFE, "return mine_ && session() == mine_;", "return mine_;"),
    ("an old leader tells a trader that the log lost a report", SAFE, "if (speaks() && !knows_more)", "if (speaks())"),
    ("prices carry the time now", SAFE, "const i64 sure = pair_.sure_at(w.now());", "const i64 sure = w.now();"),
    ("sure while alone, before the witness agreed", PAIR, "return alone() && agreed_ ? now", "return alone() ? now"),
    ("time from its own clock only", VENUE, "std::max({w.now(), newest_t_ + 1, after + 1})", "w.now()"),
    ("time not after what is still on its way", SAFE, "pair_.last() > pair_.begin() ? command(pair_.last()).t : 0", "0"),
    ("welcome before the login is released", VENUE, "        if (!put_forward(w, c)) t.asks = 0;  //", "        put_forward(w, c), t.asks = 0;  //"),
    ("takes orders while a new program's login is on its way", VENUE, "if (t.asks || c.id <= newest(c.trader)) return;", "if (c.id <= newest(c.trader)) return;"),
    ("a login that is in the log twice replaces itself", VENUE, "    if (login.program == t.program || t.replaced.contains(login.program)) return;\n", ""),
    ("the first of two logins on their way lets in the second", VENUE, "if (t.asks && c.t == t.login)", "if (t.asks && c.act == Act::Login)"),
    ("a trader stays with one machine", FEED, "    if (asked_) next_machine();", ""),
    ("a trader with nothing to do does not notice a dead machine", FEED, "    if (asked_) next_machine();  // Asked here, and was not let in.\n    login(w, asked_ || busy());", "    if (lost_) next_machine();\n    login(w, lost_ || busy());"),
    ("a follower goes back to an older session", FEED, "    if (h.session < session_.name) return see_age(w.now());", "    if (h.session == session_.previous && h.session) return see_age(w.now());"),
    ("a follower keeps the old machine's clock", FEED, "    timed_ = false;  //", "    //"),
    ("a machine answers for a session that is not its own", VENUE, "      live_ = !old;", "      if (!old) live_ = true;"),
    ("a machine that follows answers questions", VENUE, "      live_ = !old;", "      live_ = true;"),
    ("a machine without syncs trusts its disk after a restart", "../tests/sim_safe.cpp", "if (i < 2 && set.memory && std::exchange(restarted[kExchange + i], false)) return disks++, 0;", ""),
    ("a blank disk vouches for a leader it had replaced", PAIR, "if (!m.blank) asked_at_ =", "asked_at_ ="),
    ("a trader with a newer report of the same session is told that the log lost it", SAFE, "i64(c.target) >= session()", "i64(c.target) > session()"),
    ("sure while the note says either", PAIR, "return alone() && agreed_ ? now", "return agreed_ ? now"),
    ("sure while it listens after a sleep", PAIR, "return alone() && agreed_ ? now", "return (alone() && agreed_) || now < listen_ ? now"),
    ("a machine that lost the lead goes on welcoming traders", SAFE, "      mine_ = 0;\n", ""),
    ("forgets at a restart what it had released", PAIR, "released_ = std::max(released_, std::min(seq, last()));", ""),
    ("an order that was dropped can not come again", "pair_log.hpp", "newest_[log_.back().client] = log_.back().n - 1;", ";"),
    ("without syncs, confirms what is still inside the program", "pair_files.hpp", "    write_out();\n    if (!disk_) return;", "    if (!disk_) return;\n    write_out();"),
]  # fmt: skip

# How a machine forgets. Only the last parts of sim_safe know of that.
FORGETS = [
    ("begins with a snapshot, and then does all of the log again", SAFE, "      applied_ = seq;\n", ""),
    ("the exchange does not take what is in the snapshot", SAFE, "      snapshot::put_into(static_cast<VenueNode&>(*this), saved_->venue);\n", ""),
    ("a snapshot leaves out who was replaced", VENUE, "io(t.program), io.list(t.replaced), t.", "io(t.program), t."),
    ("a snapshot leaves out the session", VENUE, "    io(session_), io(md_first_), io(newest_t_);\n    book_", "    io(md_first_), io(newest_t_);\n    book_"),
    ("takes a snapshot of what it does not know to be released yet", SAFE, "    if (seq > applied_) return false;\n", ""),
    ("a follower goes on from the last part of a snapshot", FEED, "next_ = first_part_ + 1;", "next_ = h.first + 1;"),
    ("a follower calls the books good before they have caught up", FEED, "newest_ = std::max(newest_, h.first);  // The books", "// The books"),
    ("forgets what has not happened here yet", PAIR, "u64 end = seals_.back().seq;", "u64 end = last();"),
]  # fmt: skip
PROGRAM, DOOR, SHELF, SNAP = "safe.cpp", "venue_net.hpp", "safe_files.hpp", "venue_snapshot.hpp"

# One more is not here, because no test finds it: a file of the released log is deleted while the repair service
# of the same program still reads it (`world.shelf.reads = ~u64(0)`). It is never that far behind in a test.

# Of the exchange on one machine. sim_feed must fail. The last word is the fault without which it does not.
ONE = [
    ("a session may get the name of one that the disk forgot", VENUE, "session_mark(new_name(w))", "session_mark(next_time(w))", "a disk that lies or goes bad"),
    ("a pile of old messages keeps old prices good", FEED, "return see_age(w.now());  // A straggler", "return;  // A straggler", "a disk that lies or goes bad"),
    ("uses prices with a wrong checksum", "venue_proto.hpp", " && crc32(body.data(), body.size()) == h.crc;", ";", "altered messages"),
    ("waits for as many prices as a wrong count says", "venue_proto.hpp", " && crc32(&h, offsetof(Packet, head)) == h.head;", ";", "altered messages"),
    ("keeps what only a later part of a snapshot had, though the log lost it", FEED, " && last_part_ < h.since;", ";", "a lost machine"),
    ("goes on when a command could not be stored", VENUE, "    w.append(whole.empty() ? bytes(c) : whole);\n", "    try {\n      w.append(whole.empty() ? bytes(c) : whole);\n    } catch (const std::runtime_error&) {\n    }\n", "a full disk"),
]  # fmt: skip
REAL = [
    ("a kept released log keeps the files made ahead too", PROGRAM, "  drop_spares(dir, 'R');", "  //", "forget"),
    ("answers before the disk has it", PROGRAM, "blank_ok, !memory, memory ?", "blank_ok, false, memory ?", "power"),
    ("after a restart, uses a journal that was not synced", PROGRAM, "lost = text != now && !pair::journal_parts(journal).empty();", "", "no_power"),
    ("answers about prices for any session", PROGRAM, "return c.t == mine;", "return true;", "cut"),
    ("hangs up on a trader whose login is on its way", PROGRAM, "if (!venue.keeps(from_whom, c))", "if (!venue.logged_in(from_whom, c))", "cut"),
    ("hangs up without saying why", SAFE, "tell(w, from, c.trader, What::Refused, Why::NotLoggedIn);", "return;", "cut"),
    ("prices carry the time now, for real", SAFE, "const i64 sure = pair_.sure_at(w.now());", "const i64 sure = w.now();", "cut"),
    ("the released log starts again from nothing", PROGRAM, "    while (log.seq() < venue.applied())", "    while (false)", "cut"),
    ("keeps a connection that is not logged in", PROGRAM, "    if (!venue.keeps(from_whom, c)) throw std::invalid_argument(\"not logged in\");\n", "", "cut"),
    ("prices on one line only", PROGRAM, "    if (to == kLineA) door.flush();", "    if (to == kLineB) return;\n    if (to == kLineA) door.flush();", "cut"),
    ("a synced journal still counts as not synced", PROGRAM, "    std::filesystem::remove(note);\n", "", "synced"),
    ("counts what was not forced as synced", PROGRAM, "    sync_all(dir);", "", "synced"),
    ("asks the drive to empty its cache without need", PROGRAM, "  forced = !memory;\n", "", "synced"),
    ("the note that the journal is not synced is not forced either", PROGRAM, "  const bool lost = lost_its_end(", "  forced = !memory;\n  const bool lost = lost_its_end(", "synced"),
    ("nasdaq_gate is not told that something is in the log", PROGRAM, "    venue.tell_gate(world);\n", "", "cut"),
    ("what was written through a mapping is not saved", "disk.hpp", "    Map(fd, size_t(s.st_size), false).save(0, size_t(s.st_size), fd);", "    sync_disk(fd), close(fd);", "shelf"),
    ("what was not forced is forced without the names", "disk.hpp", "  sync_disk(File(dir, O_RDONLY).fd);\n}", "}", "shelf"),
    ("old files stay in front of a snapshot that they do not lead to", "pair_files.hpp", "bool leads = false;", "bool leads = true;", "shelf"),
    ("a second start changes the folder before it is refused", PROGRAM, "  const Lock only(dir, \"safe\", \"another program runs in \" + dir);  // Before anything in there is changed.\n  auto journal = pair::lock_of(dir + \"/journal\"); ", "  std::unique_ptr<File> journal;", "synced"),
    ("a start changes the folder before it asks for the journal", PROGRAM, "  auto journal = pair::lock_of(dir + \"/journal\"); ", "  std::unique_ptr<File> journal;", "second"),
    ("a new leader can not begin when the log is full", SAFE, "stored(c, whole), is_session_mark(c));", "stored(c, whole));", "full"),
    ("does not mind the journal of another machine", PAIR, "if (state_.whose != me_) throw", "if (false) throw", "other_folder"),
    ("no snapshot counts", PROGRAM, "    for (auto& w : finished.take()) offered.push_back(w);", "", "forget"),
    ("the journal goes on in one file for ever", PROGRAM, "config.part_bytes = size_t(args.num(\"file-mb\")) << 20;", "", "parts"),
    ("deletes nothing of the released log", SNAP, "if (bytes <= keep) return;", "return;", "shelf"),
    ("deletes what the older snapshot needs of the released log", SHELF, "std::min(file, reads.load()), most_", "std::max(file, reads.load()), most_", "shelf"),
    ("reads the snapshot that was under that name before", SHELF, "if (open_ != seq || !from)", "if (open_ != seq)", "shelf"),
    ("half a snapshot stays", SHELF, "for (auto& h : halves) std::filesystem::remove(h);", "", "shelf"),
    ("every old released log stays", "pair_files.hpp", "for (u64 k : before) std::filesystem::remove_all", "for (u64 k : before) if (false) std::filesystem::remove_all", "shelf"),
    ("cuts a journal that was spoiled in the middle", "pair_files.hpp", " || (ends.size() > 1 && whole(stored) < ends[ends.size() - 2])", "", "shelf"),
    ("a snapshot counts before it is on the disk", SHELF, "      sync_disk(f.fd);\n", "", "shelf"),
    ("a new part of the journal begins before the old one is on the disk", "pair_files.hpp", "  void add_part(std::string_view first) {\n    flush();", "  void add_part(std::string_view first) {\n    write_out();", "shelf"),
    ("nobody does what a killed program left in the tail of its journal", "pair_files.hpp", "if (!lost) Tail::finish(path);", "if (!lost) {}", "shelf"),
    ("an old tail comes back over what was synced since", "pair_files.hpp", "const bool gone = !tail && Tail::remove(path);", "const bool gone = false;", "shelf"),
    ("the old tail is still there when the new one needs its room", "pair_tail.hpp", "    remove(path_);  // Its room may be needed.\n", "", "shelf"),
    ("each start makes a new tail, and that takes long", "pair_tail.hpp", "if (!use_again(part, size)) make(part, size);", "make(part, size);", "shelf"),
    ("a tail that serves again goes on where the one before began", "pair_tail.hpp", "    store(head().which, other);\n    // So", "    // So", "shelf"),
    ("a second program takes the journal of a machine that runs", "pair_tail.hpp", "if (!flock(file->fd, LOCK_EX | LOCK_NB)) return file;", "return file;", "second"),
    ("the journal has no lock but those of its parts", "pair_tail.hpp", "return held(path + \".lock\"); }", "return std::make_unique<File>(path + \".lock\", O_RDWR | O_CREAT); }", "shelf"),
    ("an older program does not see that a new part of the journal is in use", "pair_tail.hpp", "holds_ ? held(part, how) : ", "", "shelf"),
    ("does what is left in the tail while an older program has the journal", "pair_files.hpp", "    open(parts_.back(), 0);  // An older program has only the newest part.\n", "    if (!lost) Tail::finish(path);\n    open(parts_.back(), 0);\n", "shelf"),
    ("a tail without its journal stops every start", "pair_files.hpp", "const bool lost = !bytes && (parts_.empty() || !Tail::has_all(path));", "const bool lost = false;", "shelf"),
    ("throws away a tail that still has all of the journal", "pair_files.hpp", "(parts_.empty() || !Tail::has_all(path))", "true", "shelf"),
    ("half a tail stays", "pair_tail.hpp", "std::filesystem::remove(name(path) + \".new\"), ", "", "shelf"),
    ("an old part of the journal goes while a start still needs it", "pair_tail.hpp", "old_.push_back({head().end, path});", "std::filesystem::remove(path);", "shelf"),
    ("the tail takes more than it can hold", "pair_tail.hpp", "std::min<u64>(text.size(), room_ - (end - load(filed_)));", "std::min<u64>(text.size(), room_);", "shelf"),
    ("the journal waits for the disk although nothing is synced", PROGRAM, "memory ? u64(args.num(\"tail-mb\")) << 20 : 0);", "0);", "stuck"),
    ("a full tail has room again only when all of it is written", "pair_tail.hpp", "kAtOnce = 1 << 20;", "kAtOnce = ~u64(0);", "shelf"),
    ("there is room in the tail, and nobody wrote down how far the files are", "pair_tail.hpp", "      store(head().which, other);\n", "", "shelf"),
    ("the released log waits for the disk although nothing is synced", PROGRAM, "u64(memory ? args.num(\"tail-mb\") : 0) << 20", "0", "stuck_files"),
    ("a new file of the released log waits until the last one is saved", "log.hpp", "behind_ ? finish_some() : finish_all();", "finish_all();", "stuck_files"),
    ("three files of the released log are ready, however small they are", "log.hpp", "    if (behind) ahead_ = ", "    if (false) ahead_ = ", "shelf"),
    ("what waits of the released log has no limit", "log.hpp", "if (waiting <= ahead_ * bytes_) return;", "return;", "shelf"),
    ("a log that promises something goes on before the last file is saved", "log.hpp", "behind_ ? finish_some() : finish_all();", "finish_some();", "shelf"),
    ("the spare file where the released log goes on goes too", "log.hpp", "files[i] > files[used - 1] + 1;)", "files[i] > files[used - 1];)", "shelf"),
    ("after a power cut the spare files stay for good", "log.hpp", "return m ? blank(m) : !std::filesystem::file_size(path);", "return m && blank(m);", "shelf"),
    ("nobody saves what a killed program left of the released log", "log.hpp", "    if (behind) finish_all();", "", "shelf"),
    ("the name of a new part of the journal is not synced", "pair_files.hpp", "    if (std::exchange(unnamed_, false)) sync_folder();\n", "", "shelf"),
    ("deletes a snapshot that the pair has not heard of", SHELF, "if (seq < newest) bin_.take", "bin_.take", "shelf"),
    ("after a snapshot, the released log begins with nothing before it", "pair_files.hpp", "  if (from.seq) {\n    std::string front(", "  if (false) {\n    std::string front(", "forget"),
    ("the repair service does not begin with the snapshot", PROGRAM, "return c.t == mine; }, saved, changes);", "return c.t == mine; }, nullptr, changes);", "forget"),
    ("starts again as a machine with a new disk", PROGRAM, "blank_ok = false, config.blank = 0)", ")", "forget"),
    ("a new session is ahead of the clock", VENUE, "now >= least ? now : least +", "now >= least && now == w.now() ? now : std::max(now, least) +", "feed"),
    ("prices in the first of two packets count as new", VENUE, "end < md_.size() ? std::min(sure, md_[end].t) : sure;", "sure;", "feed"),
    ("a login lost with the lead is waited for", VENUE, "    for (auto& t : trader_) t.asks = 0;\n", "", "feed"),  # In sim_safe a program always comes back, and then it does no harm.
    ("waits for a login that was not taken", VENUE, "        if (!put_forward(w, c)) t.asks = 0;  //", "        put_forward(w, c);  //", "feed"),
    ("the program does not say what it had released", PROGRAM, "  venue.known_released(log.seq());\n", "", "lied_safe"),
    ("a snapshot may replace what was released", PAIR, "if (!log_.same_to(std::min(released_, m.seq), reigns)) throw", "if (false) throw", "by_snapshot"),
    ("a snapshot from the other machine is put together in malloc", PAIR, "    Bytes bytes;\n  } coming_{};", "    std::string bytes;\n  } coming_{};", "takeovers"),
    ("a start reads its snapshot as one piece", SAFE, "w.kept(seq, whole.size(), snapshot::kPiece)", "w.kept(seq, whole.size(), ~size_t(0))", "takeovers"),
    ("what was mapped is never given back", "mapped.hpp", "    else munmap(p, n * sizeof(T));\n", "", "takeovers"),
    ("remembers a number for each order for ever", VENUE, "    if (is_order(c)) trader_[c.trader].taken = c.id;", "    static thread_local std::vector<u64> all;\n    all.push_back(c.id);\n    if (is_order(c)) trader_[c.trader].taken = c.id;", "steady"),
    ("keeps every report", VENUE, "    for (; kept_.size() > keep; forgotten_++) kept_.pop_front();", "", "steady"),
    ("puts a snapshot together in memory", SNAP, "    if (file >= 0 && out.size() >= kPiece) write_out();\n", "", "snapshot_files"),
    ("goes on when its journal can not be written", "pair_files.hpp", "  void write_out() { tail_ ? tail_->add(waiting_) : write_all(file_->fd, waiting_, \"journal\"), waiting_.clear(); }", "  void write_out() {\n    try {\n      write_all(file_->fd, waiting_, \"journal\");\n    } catch (const std::exception&) {\n    }\n    waiting_.clear();\n  }", "disk_full"),
    ("lets in one trader for each round", DOOR, "n < kAtOnce && (fd =", "n < 1 && (fd =", "feed"),
]  # fmt: skip


def plant(name, file, right, wrong, *programs, box=None):
    """A copy of the engine with one bug in it. With `box`, one that has another bug already."""
    if not box:
        box = Path(tempfile.mkdtemp(prefix="flux-safe-bug-"))
        for part in ("src", "tests"):
            shutil.copytree(HERE.parent / part, box / part)
        shutil.copy(HERE.parent / "Makefile", box)
    text = (box / "src" / file).read_text()
    assert text.count(right) == 1, f"{name}: the text to replace is there {text.count(right)} times"
    (box / "src" / file).write_text(text.replace(right, wrong))
    # Without -Werror: a planted bug often leaves something unused.
    flags = "FLAGS=-std=c++20 -O2 -pthread -march=native -w"
    subprocess.run(["make", "-s", "-j4", flags, *(f"build/{p}" for p in programs)], cwd=box, check=True)
    return box


def found(box, program="sim_safe", *options):
    """What failed first, and after how many runs of that part."""
    with subprocess.Popen(
        [box / "build" / program, "--runs", RUNS, *options], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    ) as p:
        said = ""  # The last words of a program that ends by itself.
        for line in p.stdout:
            said = line.split("what():")[1].strip() if "what():" in line else said
            if hit := re.search(r"^(.*?)(?:: seed (\d+))? FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return f"{hit[1]}, run {int(hit[2] or 1):,}: {hit[3]}"
            if "crashed while" in line:
                return f"crashed: {said}"
    return None


def found_for_real(box, test):
    if test in ("shelf", "feed", "snapshot_files", "takeovers"):  # What is deleted has a test of its own, and so has the exchange on one machine.
        ran = subprocess.run([box / "build" / test], capture_output=True, text=True)
        said = re.search(r"^(?:FAIL |tests/)(.*)", ran.stdout + ran.stderr, re.M)
        return ran.returncode and f"{test}: {said[1] if said else 'crashed'}"
    script = "power_linux.py" if test == "power" and sys.platform == "linux" else "closely.py" if test in ("lied_safe", "by_snapshot", "other_folder", "parts") else "safe.py"
    ran = subprocess.run([sys.executable, "-B", box / "tests" / script, test], capture_output=True, text=True)
    for kept in re.findall(r"^  kept (.*)", ran.stdout, re.M):
        shutil.rmtree(kept)
    why = json.loads(ran.stdout.splitlines()[0]).get("why", "") if ran.stdout else "it did not run"
    return ran.returncode and f"{script} {test}: {why[:300]}"


def check(bug):
    """What noticed the bug, or nothing."""
    name, file, right, wrong, *test = bug
    one = "sim_feed" if bug in ONE else "sim_safe"
    programs = test if test in (["shelf"], ["feed"], ["snapshot_files"], ["takeovers"]) else ("safe", "pair", "venue", "venue_client") if bug in REAL else (one,)
    box = plant(name, file, right, wrong, *programs)
    forgets = ["--from", "18", "--runs", "20000"] if bug in FORGETS else []  # One needs up to 12,000.
    said = found_for_real(box, *test) if bug in REAL else found(box, one, *forgets)
    shutil.rmtree(box)
    return said


def main():
    bugs = [b for b in BUGS + FORGETS + ONE + REAL if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for bug in bugs:
        said = check(bug)
        missed += not said
        print(f"{bug[0]}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
