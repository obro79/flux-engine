"""Holds the two readings of Nasdaq's documents against each other: the C++ in src/nasdaq, and
nasdaq_reference.py, which was written without seeing it.

    python3 tests/nasdaq_mirror.py [build/nasdaq_mirror] [--messages 100000] [--seed 1] [--all]

Four rounds. All 60 types are in each of them:
    messages  made up here. C++ has to write the same bytes from the fields, and read the same fields from the bytes
    broken    each breaks one rule that the documents state. Both have to refuse it, and for the same kind of reason
    values    numbers on both sides of every power of two and of every limit, in every field and option;
              all 256 bytes in every field and option of one byte, all option numbers, all reject reasons. The lists have to be equal
    noise     bytes changed at random. Both have to take it and read the same, or both have to refuse it

A difference stops the test. --all prints one example of each instead.
"""

import argparse
import random
import subprocess
import sys

import nasdaq_reference as ref


def shown(text):
    return "".join(c if " " <= c <= "~" else f"\\x{ord(c):02x}" for c in text)


MOST = 2**63 - 1  # As far as the C++ code counts messages of SoupBinTCP. The field has room for 20 digits.


def as_line(name, fields):
    """The fields the way build/nasdaq_mirror writes them. Lengths are left out: they are in the bytes."""
    parts = [name]
    if "requested_sequence_number" in fields:
        fields = {**fields, "requested_sequence_number": min(fields["requested_sequence_number"], MOST)}
    for key, value in fields.items():
        if key in ("packet_length", "appendage_length"):
            continue
        if key == "appendage":
            parts.append("appendage")
            parts += [f"+{option}={shown(str(v))}" for option, v in value]
        elif key == "messages":
            parts += [f"messages={m}" for m in value]
        elif key == "text":
            parts.append("text=" + value.encode("latin-1").hex())
        else:
            parts.append(f"{key}={shown(str(value))}")
    return "\t".join(parts)


def ours(program, lines):
    done = subprocess.run([program], input="".join(line + "\n" for line in lines), capture_output=True, text=True, encoding="latin-1")
    answers = done.stdout.split("\n")[:-1]
    if done.returncode or len(answers) != len(lines):
        sys.exit(f"{program} stopped with {done.returncode} after {len(answers)} of {len(lines)} lines: {done.stderr[-3000:]}")
    return answers


class Compare:
    def __init__(self, program, keep_going):
        self.program, self.keep_going = program, keep_going
        self.differences = {}
        self.waiting = []  # (line for C++, what it should answer, group of the difference, what it is about)

    def ask(self, line, expected, group, about):
        self.waiting.append((line, expected, group, about))
        if len(self.waiting) >= 20_000:
            self.flush()

    def flush(self):
        waiting, self.waiting = self.waiting, []
        for (line, expected, group, about), got in zip(waiting, ours(self.program, [w[0] for w in waiting])):
            if got == expected or got.startswith(expected + "\t") and expected.startswith("no"):
                continue
            if got.startswith("no\t") and expected == "no":
                continue
            found = self.differences.setdefault((*group, got.split("\t")[0], expected.split("\t")[0]), [0, about, line, expected, got])
            found[0] += 1
            if not self.keep_going:
                self.report()
                sys.exit(1)

    def read(self, format, name, data, group, kind=False):
        """Both read it. With kind=True they also have to agree on what kind of mistake it has."""
        try:
            got = ref.decode(format, data, name if format == "mold" else None)
            expected = "ok\t" + as_line(*got) + "\todd" * bool(ref.odd(format, *got))
            if got[0] == "Login Accepted Packet" and got[1]["sequence_number"] >= MOST:
                expected = "no"  # The one thing that is right and that C++ refuses: it could not count on from there.
        except ref.Bad as bad:
            got, expected = None, f"no\t{bad.kind}" if kind else "no"
            group = (*group, str(bad).split(":")[0][:60])
        self.ask(f"read\t{format}\t{name}\t{data.hex()}", expected, group, f"{format} {name}")
        return got

    def report(self):
        for count, about, line, expected, got in self.differences.values():
            print(f"\nDIFFERENT, {count} times. {about}\n  asked:     {line}\n  reference: {expected}\n  C++:       {got}")


def messages(compare, seed, count):
    too_big = 0
    for line in ref.made_up(seed, count, ref.random_message):
        format, name, data, fields = line["format"], line["message"], bytes.fromhex(line["hex"]), line["fields"]
        if format == "soup" and max(fields.get("sequence_number", 0), fields.get("requested_sequence_number", 0)) > MOST:
            too_big += 1
        else:
            compare.ask(f"write\t{format}\t{as_line(name, fields)}", "ok\t" + line["hex"], ("write", format, name), f"{format} {name}")
        compare.read(format, name, data, ("read", format, name))
    return count, too_big


def broken(compare, seed, count):
    for line in ref.made_up(seed, count, ref.random_bad):
        format, name, data = line["format"], line["message"], bytes.fromhex(line["hex"])
        if compare.read(format, name, data, ("bad", format, name), kind=True):
            compare.differences[("the reference reads a broken one", name)] = [1, line["reason"], line["hex"], "", ""]
    return count


LIMITS = [0, 1_000_000, 0x7735939C, 2_000_000_000, 86_400, 86_400 * 10**9] + [2**k for k in range(65)]
EDGES = sorted({n + d for n in LIMITS for d in (-1, 0, 1) if n + d >= 0})


def values_of(f):
    """Every value of a byte. For a longer number those at the edges. Nothing for text."""
    if f.length == 1:
        return [bytes([c]) for c in range(256)]
    if f.kind in ref.NUMBERS:
        return [n.to_bytes(f.length, "big") for n in EDGES if n < 256**f.length]
    return []


def values(compare, seed):
    rng, tried = random.Random(seed), 0

    def bare(m):  # A message whose options have their length and nothing else, so that ours can take its place.
        return ref.encode(m.format, m.name, {**ref.random_fields(rng, m), **({"appendage": []} if m.options else {})})

    def try_one(m, data, what):
        nonlocal tried
        tried += 1
        compare.read(m.format, m.name, data, ("code", m.format, m.name, what))

    for m in ref.ALL:
        data = bare(m)
        for f in m.fields:
            for value in values_of(f):
                try_one(m, data[: f.offset] + value + data[f.offset + f.length :], f.name)
        for tag in range(256) if m.options else ():
            f = ref.OPTIONS[ref.TAGS[tag]][1] if tag in ref.TAGS else None
            for value in [b"Y"] if not f else values_of(f) or [ref.write_field(f, ref.random_value(rng, f))]:
                try_one(m, data[:-2] + bytes([0, len(value) + 2, len(value) + 1, tag]) + value, tag)
    m = ref.FORMATS["ouch_out"]["Rejected"]
    data = bare(m)
    for reason in range(65536):
        try_one(m, data[:13] + reason.to_bytes(2, "big") + data[15:], "reason")
    packet = ref.encode("mold", "Downstream Packet", dict(session="SESSION001", sequence_number=1, message_count=2, messages=["", "00"]))
    for number in (n for n in EDGES if n < 2**64):  # Two messages need two numbers.
        try_one(ref.FORMATS["mold"]["Downstream Packet"], packet[:10] + number.to_bytes(8, "big") + packet[18:], "two messages")
    return tried


def noise(compare, seed, count):
    rng, read = random.Random(seed), 0
    for i in range(count):
        m = ref.ALL[i % len(ref.ALL)]
        data = bytearray(ref.encode(m.format, m.name, ref.random_fields(rng, m)))
        for _ in range(rng.randint(1, 3)):
            at = rng.randrange(len(data) + 1)
            byte = bytes([rng.choice([0, 1, 32, 48, 65, 255, rng.randrange(256)])])
            what = rng.random()
            data[at : at + (what < 0.9)] = b"" if what > 0.95 else byte
        read += compare.read(m.format, m.name, bytes(data), ("noise", m.format, m.name)) is not None
    return count, read


def main():
    args = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    args.add_argument("program", nargs="?", default="build/nasdaq_mirror")
    args.add_argument("--messages", type=int, default=100_000)
    args.add_argument("--seed", type=int, default=1)
    args.add_argument("--all", action="store_true")
    args = args.parse_args()
    compare = Compare(args.program, args.all)
    made, too_big = messages(compare, args.seed, args.messages)
    bad = broken(compare, args.seed + 1, args.messages // 5)
    tried = values(compare, args.seed + 2)
    noisy, read = noise(compare, args.seed + 3, args.messages // 5)
    compare.flush()
    compare.report()
    print(f"{made} messages of {len(ref.ALL)} types: the same bytes written, the same fields read")
    print(f"  except {too_big} logins with a number above 2^63 - 1, which C++ does not write and reads as one past the end")
    print(f"{bad} broken ones refused by both, {tried} values tried, {noisy} changed at random ({read} could still be read)")
    print(f"{len(compare.differences)} differences")
    return bool(compare.differences)


if __name__ == "__main__":
    sys.exit(main())
