"""Turns raw recorded exchange messages into one flux log, in arrival order.

    python3 tests/import_frames.py FRAMES_DIR OUT_DIR

FRAMES_DIR holds {venue}.bin and {venue}.bin.json from the raw recorder. The
recordings stay on this machine. Exchange terms do not allow sharing them.
"""

import heapq
import json
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from reference import ASSETS, HEADER

VENUES = ["coinbase", "kraken", "bitstamp", "bitfinex"]
FRAME = struct.Struct("<qqHI")


def read(directory, v):
    streams = {
        c["id"]: v * 12 + ASSETS.index(c["asset"])
        for c in json.loads((directory / f"{VENUES[v]}.bin.json").read_text())["conns"]
        if c["kind"] == "book"
    }
    with open(directory / f"{VENUES[v]}.bin", "rb", buffering=1 << 20) as f:
        while len(head := f.read(FRAME.size)) == FRAME.size:
            _, mono, conn, length = FRAME.unpack(head)
            payload = f.read(length)
            if len(payload) == length and conn in streams:
                yield mono, streams[conn], v, payload


def main(source, out):
    out.mkdir(parents=True, exist_ok=True)
    total = 0
    with open(out / f"A-{1:08}.log", "wb", buffering=1 << 20) as f:
        merged = heapq.merge(*(read(source, v) for v in range(4)), key=lambda m: m[0])
        for total, (mono, stream, v, payload) in enumerate(merged, 1):
            head = bytearray(HEADER.pack(len(payload), 0, total, mono, 0, 0, stream, 1, v, 0))
            crc = zlib.crc32(payload, zlib.crc32(head[8:], zlib.crc32(head[:4])))
            head[4:8] = crc.to_bytes(4, "little")
            f.write(head + payload + b"\0" * (-len(payload) % 8))
    print(f"{total} messages")


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
