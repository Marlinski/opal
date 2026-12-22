#!/usr/bin/env python3
"""Keep one OPAL node's console open and drive it through its JSON interface (`j` requests).

    tools/opal_host.py PORT LOGFILE CMD_FIFO [--name NAME]

Every line from the node is appended to LOGFILE with a host timestamp. Lines written into CMD_FIFO are
requests without the `j <id>` prefix, e.g. `send ce:49:c0:b0:0c:82 "hello"`, `bcast "hi all"`, `nbrs`,
`ping ADDR 10`. A double-quoted argument is sent as UTF-8 hex. Received text and ping/pong follow the
Android app's conventions (android/.../MeshModel.kt), so a PC node can talk to a phone.

Opening the port resets the board (USB-Serial-JTAG), so keep this process running for a whole session.
"""
import json
import os
import re
import shlex
import sys
import threading
import time

import serial

if len(sys.argv) < 4:
    sys.exit(__doc__)
PORT, LOG, FIFO = sys.argv[1:4]
NAME = sys.argv[sys.argv.index("--name") + 1] if "--name" in sys.argv else "pc"

log = open(LOG, "a", buffering=1)
ser = serial.Serial()
ser.port, ser.baudrate, ser.timeout = PORT, 115200, 0.05
ser.dtr = ser.rts = False
ser.open()
lock = threading.Lock()
ids = iter(range(1, 1 << 30))
pings = {}


def note(kind, text):
    log.write(f"{time.strftime('%H:%M:%S')}.{int(time.time() * 1000) % 1000:03d} {kind} {text}\n")


def write(req):
    rid = next(ids)
    with lock:
        ser.write(f"j {rid} {req}\r\n".encode())
    note(">", f"j {rid} {req[:160]}")
    return rid


def on_json(o):
    if o.get("ev") == "rx":
        d = bytes.fromhex(o["hex"])
        if len(d) == 5 and d[0] == 1:  # ping: answer like the app does
            write(f"send {o['src']} {(bytes([2]) + d[1:]).hex()}")
            note("*", f"ping from {o['src']}, answered")
        elif len(d) == 5 and d[0] == 2:
            seq = int.from_bytes(d[1:], "big")
            t0 = pings.pop(seq, None)
            if t0:
                note("*", f"pong #{seq} from {o['src']}: {(time.monotonic() - t0) * 1000:.1f} ms round trip (host clock)")
        else:
            note("*", f"MESSAGE from {o['src']} ({o['rssi']} dBm): {d.decode(errors='replace')!r}")
    elif o.get("ev") == "group":
        note("*", f"GROUP from {o['src']}: {bytes.fromhex(o['hex']).decode(errors='replace')!r}")
    elif o.get("ev") == "attr":
        note("*", f"ATTR {o['type']} from {o['src']}: {bytes.fromhex(o['hex']).decode(errors='replace')!r}")


def reader():
    buf = b""
    while True:
        d = ser.read(4096)
        if not d:
            continue
        buf += d
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            s = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", line.decode(errors="replace")).rstrip("\r")
            note("<", s)
            k = s.find("{")
            if k >= 0:
                try:
                    on_json(json.loads(s[k:]))
                except ValueError:
                    pass


threading.Thread(target=reader, daemon=True).start()
time.sleep(3)  # the board resets when the port opens
write("hello")
write(f"time {int(time.time())}")
write(f"attr 1 {NAME.encode().hex()}")

if not os.path.exists(FIFO):
    os.mkfifo(FIFO)
while True:
    with open(FIFO) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                parts = shlex.split(line, posix=False)
            except ValueError:
                note("!", f"cannot parse: {line}")
                continue
            if parts[0] == "ping" and len(parts) >= 2:
                for _ in range(int(parts[2]) if len(parts) > 2 else 10):
                    seq = int(time.monotonic() * 1000) & 0x7FFFFFFF
                    pings[seq] = time.monotonic()
                    write(f"send {parts[1]} {(bytes([1]) + seq.to_bytes(4, 'big')).hex()}")
                    time.sleep(0.3)
                continue
            args = [p[1:-1].encode().hex() if len(p) >= 2 and p[0] == p[-1] == '"' else p for p in parts]
            write(" ".join(args))
