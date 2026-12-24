"""Plays log A of a recorder's folder again, in the place of the fake exchange.

    python3 live/replay.py --dir DIR --port 7000

Every connection gets the recording from its beginning, on one shared schedule that
starts when both recorders are there. A recording has no fresh list to give to a
recorder that joins late, so the live page does not bring a killed one back.
"""

import argparse
import socket
import struct
import sys
import threading
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "demo"))
from programs import FRAME, HEAD, MARKETS, NEXT_FILE, NOT_YET, SNAPSHOT, now_ns  # noqa: E402

WIRE = struct.Struct("<IHBBqQI")  # Wire in src/wire.hpp, without the checksum of these 28 bytes at its end.


def messages(folder):
    """When each message came, which market it is for, its format and its bytes."""
    for path in sorted(folder.glob("A-*.log")):
        with open(path, "rb", buffering=1 << 20) as f:
            while len(head := f.read(HEAD.size)) == HEAD.size:
                if int.from_bytes(head[:8], "little") in (NOT_YET, NEXT_FILE):
                    break
                length, _, _, t, _, _, market, kind, form, _ = HEAD.unpack(head)
                payload = f.read(length + 7 & ~7)[:length]
                if kind in (FRAME, SNAPSHOT) and market < MARKETS:
                    yield t, market, form, payload


def wrap(market, form, number, payload):
    """It says that it was sent now. This program may be a little late, and that is not the engine's delay."""
    head = WIRE.pack(len(payload), market, FRAME, form, now_ns(), number, zlib.crc32(payload))
    return head + struct.pack("<I", zlib.crc32(head)) + payload


def play(connection, folder, both):
    connection.recv(1)  # Its name.
    connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    both.wait()
    began, first, number = time.monotonic(), None, [0] * MARKETS
    for t, market, form, payload in messages(folder):
        first = first or t
        if (early := began + (t - first) / 1e9 - time.monotonic()) > 0:
            time.sleep(early)
        number[market] += 1
        try:
            connection.sendall(wrap(market, form, number[market], payload))
        except OSError:
            return  # That recorder is gone.


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dir", type=Path, required=True)
    parser.add_argument("--port", type=int, required=True)
    options = parser.parse_args()
    both, players = threading.Barrier(2), []
    with socket.create_server(("127.0.0.1", options.port)) as door:
        while len(players) < 2:
            players.append(threading.Thread(target=play, args=(door.accept()[0], options.dir, both), daemon=True))
            players[-1].start()
        for p in players:  # One ends early if its recorder is killed. The other goes on.
            p.join()


if __name__ == "__main__":
    main()
