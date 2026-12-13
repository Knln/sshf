#!/usr/bin/env python3
"""Measure software key-to-paint latency through local PTYs."""
import math
import os
import re
import select
import statistics
import sys
import tempfile
import time
from collections import deque
from dataclasses import dataclass

from session_pty import start_session, write_all


ROWS, COLS = 60, 200
KEY_INTERVAL = 0.1
ECHO_DELAY = 0.02
PROMPT = b"AUDIT> "
COMMAND_ROW = 2
# The screen painter emits absolute cursor positions, SGR and private modes.
CSI = re.compile(rb"\x1b\[([0-?]*)([ -/]*)([@-~])")


class Paint:
    def __init__(self):
        self.pending = bytearray()
        self.row = self.col = 1
        self.visible = True
        self.underline = False
        self.cells = {}

    def feed(self, data):
        self.pending.extend(data)
        offset = 0
        writes = []
        while offset < len(self.pending):
            byte = self.pending[offset]
            if byte == 27:
                if offset + 1 == len(self.pending):
                    break
                if self.pending[offset + 1] == ord("["):
                    match = CSI.match(self.pending, offset)
                    if match is None:
                        break
                    args, _, op = match.groups()
                    if op == b"H":
                        self.row, self.col = (int(n or 1) for n in (args.split(b";") + [b"1"])[:2])
                    elif op == b"m":
                        for n in args.split(b";"):
                            if n in (b"", b"0", b"24"):
                                self.underline = False
                            elif n in (b"4", b"21"):
                                self.underline = True
                    elif op == b"J" and args == b"2":
                        self.cells.clear()
                    elif args == b"?25" and op in (b"h", b"l"):
                        self.visible = op == b"h"
                    offset = match.end()
                    continue
                if self.pending[offset + 1] == ord("]"):
                    end = self.pending.find(b"\x07", offset + 2)
                    if end == -1:
                        break
                    offset = end + 1
                    continue
                offset += 2
                continue
            if 32 <= byte < 127:
                if self.row == COMMAND_ROW:
                    self.cells[self.col] = (byte, self.underline)
                    writes.append((self.col, byte, self.underline))
                self.col += 1
            offset += 1
        del self.pending[:offset]
        return writes

    def shows(self, text, underlined=False):
        return self.visible and self.row == COMMAND_ROW and self.col == len(text) + 1 and all(
            self.cells.get(col, (32, False)) == (byte, underlined)
            for col, byte in enumerate(text, 1)
        )


@dataclass
class EditSample:
    key: int
    injected: float
    painted: float = None
    optimistic: float = None


def measure_line(peer, display, paint):
    prompt = b"\x1b[H\x1b[2J\x1b[2;1H" + PROMPT + b"\x1b]133;B;sshf=1\x07"
    peer.sendall(prompt)
    deadline = time.monotonic() + 4
    while not paint.shows(PROMPT):
        if not select.select([display], [], [], max(0, deadline - time.monotonic()))[0]:
            raise RuntimeError("prompt paint timed out")
        paint.feed(os.read(display, 65536))

    keys = b"qvxzbkjwmg"
    samples = []
    echoes = deque()
    received = 0
    wrong = 0
    next_key = time.monotonic()
    deadline = next_key + 4
    while time.monotonic() < deadline:
        now = time.monotonic()
        if len(samples) < len(keys) and now >= next_key:
            key = keys[len(samples)]
            samples.append(EditSample(key, time.monotonic()))
            write_all(display, bytes([key]))
            next_key += KEY_INTERVAL
        while echoes and echoes[0][0] <= time.monotonic():
            _, key = echoes.popleft()
            peer.sendall(bytes([key]))
        until = min(deadline, next_key if len(samples) < len(keys) else deadline,
                    echoes[0][0] if echoes else deadline)
        ready = select.select([peer, display], [], [], max(0, until - time.monotonic()))[0]
        if peer in ready:
            data = peer.recv(4096)
            if not data:
                raise RuntimeError("synthetic SSH peer exited")
            for key in data:
                if received >= len(samples) or key != samples[received].key:
                    raise RuntimeError("unexpected remote input")
                echoes.append((time.monotonic() + ECHO_DELAY, key))
                received += 1
        if display in ready:
            data = os.read(display, 65536)
            observed = time.monotonic()
            for col, key, underlined in paint.feed(data):
                index = col - len(PROMPT) - 1
                if underlined and (not 0 <= index < len(samples) or key != samples[index].key):
                    wrong += 1
                if 0 <= index < len(samples) and key == samples[index].key:
                    sample = samples[index]
                    if sample.painted is None:
                        sample.painted = observed
                    if underlined and sample.optimistic is None:
                        sample.optimistic = observed
        if received == len(keys) and not echoes and paint.shows(PROMPT + keys):
            return samples, wrong, 0
    return samples, wrong, 1


def report(label, values):
    if not values:
        print(f"  {label}: 0 samples")
        return
    values.sort()
    p95, p99 = (values[math.ceil(len(values) * p) - 1] for p in (.95, .99))
    print(f"  {label}: n={len(values)} median={statistics.median(values):.2f} ms "
          f"p95={p95:.2f} ms p99={p99:.2f} ms max={values[-1]:.2f} ms "
          f"over_100ms={sum(value > 100 for value in values)}")


def benchmark(binary, directory):
    samples = []
    wrong = timeouts = 0
    with start_session(binary, directory, size=(ROWS, COLS)) as (peer, display):
        paint = Paint()
        for line in range(11):
            batch, wrong_paints, timed_out = measure_line(peer, display, paint)
            if line or wrong_paints or timed_out:
                samples.extend(batch)
                wrong += wrong_paints
                timeouts += timed_out
            if timed_out:
                break
    print("Normal typing")
    report("first correct paint", [(s.painted - s.injected) * 1000 for s in samples if s.painted is not None])
    report("optimistic paint", [(s.optimistic - s.injected) * 1000 for s in samples if s.optimistic is not None])
    missing = sum(s.painted is None for s in samples)
    confirmed_first = sum(s.painted is not None and (s.optimistic is None or s.painted < s.optimistic)
                          for s in samples)
    print(f"  missed={missing} confirmed_before_optimistic={confirmed_first} wrong={wrong} timeouts={timeouts}")
    return len(samples) == 100 and not (missing or wrong or timeouts)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        passed = benchmark(os.path.abspath(sys.argv[1]), directory)
    sys.exit(0 if passed else 1)
