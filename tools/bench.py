#!/usr/bin/env python3
"""Drive several opal_node consoles at once.

    bench.py PORT [PORT...]            interactive: lines typed as "N: command" go to node N
    import bench; b = bench.Bench(ports); b.cmd(0, "nbrs"); b.wait(1, r"\\[rx\\]")

Ports are opened without toggling DTR/RTS, so the boards are not reset.
"""
import re
import sys
import threading
import time

import serial


class Node:
    def __init__(self, idx, port, log):
        self.idx, self.port, self.log = idx, port, log
        self.lines = []  # (t, text)
        self.lock = threading.Lock()
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = port, 115200, 0.05
        s.dtr = False
        s.rts = False
        s.open()
        self.ser = s
        self.buf = b""
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                d = self.ser.read(4096)
            except serial.SerialException:
                time.sleep(0.2)
                continue
            if not d:
                continue
            self.buf += d
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                text = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", line.decode(errors="replace")).rstrip("\r")
                t = time.monotonic()
                with self.lock:
                    self.lines.append((t, text))
                if self.log:
                    print(f"{t % 1000:8.3f} [{self.idx}] {text}", flush=True)

    def write(self, cmd):
        self.ser.write(cmd.encode() + b"\r\n")


class Bench:
    def __init__(self, ports, log=True):
        self.nodes = [Node(i, p, log) for i, p in enumerate(ports)]

    def cmd(self, i, command, settle=0.3):
        n = self.nodes[i]
        with n.lock:
            start = len(n.lines)
        n.write(command)
        time.sleep(settle)
        with n.lock:
            return [l for _, l in n.lines[start:]]

    def mark(self, i):
        with self.nodes[i].lock:
            return len(self.nodes[i].lines)

    def wait(self, i, pattern, timeout=5.0, since=0):
        """Wait for a line matching pattern on node i (from line index `since`). Returns (t, line) or None."""
        rx = re.compile(pattern)
        end = time.monotonic() + timeout
        n = self.nodes[i]
        while time.monotonic() < end:
            with n.lock:
                for t, l in n.lines[since:]:
                    if rx.search(l):
                        return t, l
            time.sleep(0.01)
        return None


if __name__ == "__main__":
    b = Bench(sys.argv[1:])
    print("type 'N: command' (N = node index), Ctrl-D to quit")
    for line in sys.stdin:
        m = re.match(r"\s*(\d+)\s*:\s*(.*)", line)
        if m:
            b.nodes[int(m.group(1))].write(m.group(2))
