#!/usr/bin/env python3
"""L2 throughput over OPAL: raw link-layer data units, no IP, through opald's HCI socket.

The counterpart of iperf3 for the link layer. Unicast data requests
(UNITDATA.req with protocol 0x88B5, IEEE 802 local experimental) to one neighbour.

  l2_perf.py SEND_SOCK [RECV_SOCK] --dst ADDR --size BYTES [--warmup S] [--secs S] [--json]

Units go out like IP packets (no confirmation), except one in --confirm-every, whose confirmation paces
the sender (--window of them outstanding): a confirmation per unit would cost the controller a USB write
per frame and slow the radio. The rate is measured in a steady-state window after a warm-up, from the
sender's STATS counters (data frames sent less frames never acknowledged), and, with RECV_SOCK, from the
arrival times at the receiver.

ADDR defaults to RECV_SOCK's node. Prints one JSON line with --json.
"""
import argparse, json, os, socket, struct, sys, threading, time

PROTO = 0x88B5


def cobs_enc(b):
    out, blk = bytearray(), bytearray()
    for x in b:
        if x == 0:
            out.append(len(blk) + 1); out += blk; blk = bytearray()
        else:
            blk.append(x)
            if len(blk) == 254:
                out.append(255); out += blk; blk = bytearray()
    out.append(len(blk) + 1); out += blk
    return bytes(out)


def cobs_dec(b):
    out, i = bytearray(), 0
    while i < len(b):
        c = b[i]
        out += b[i + 1:i + c]
        i += c
        if c < 255 and i < len(b):
            out.append(0)
    return bytes(out)


class Hci:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.buf = b""
        self.seq = 0
        self.wlock = threading.Lock()

    def send(self, p):
        with self.wlock:
            # blocking: opald pushes back by not reading while the controller has no room
            self.s.settimeout(None)
            self.s.sendall(b"\0" + cobs_enc(p) + b"\0")

    def packets(self, timeout=0.2):
        self.s.settimeout(timeout)
        try:
            d = self.s.recv(65536)
        except socket.timeout:
            return []
        if not d:
            raise EOFError
        self.buf += d
        out = []
        while b"\0" in self.buf:
            f, self.buf = self.buf.split(b"\0", 1)
            if f:
                out.append(cobs_dec(f))
        return out

    def cmd(self, op, params=b""):
        self.seq = (self.seq + 1) & 0xFF
        self.send(bytes([op, self.seq]) + params)
        end = time.time() + 3
        while time.time() < end:
            for p in self.packets():
                if p[0] == 0x80 and p[1] == op and p[2] == self.seq:
                    return struct.unpack("b", p[3:4])[0], p[4:]
        raise TimeoutError(f"no answer to op {op:#x}")


def node_addr(h):
    st, r = h.cmd(0x01)
    i = 1
    for _ in range(1):  # chip
        i += 1 + r[i]
    i += 2  # rev
    i += 1 + r[i]  # firmware
    i += 1 + r[i]  # name
    return r[i:i + 6]


STATS = ["tx_beacon", "tx_data", "tx_group", "tx_fail", "tx_bytes", "rx_beacon", "rx_data", "rx_group",
         "rx_bad", "rx_auth_fail", "rx_replay", "rx_unknown", "rx_foreign", "suppressed", "rotations"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("send_sock")
    ap.add_argument("recv_sock", nargs="?")
    ap.add_argument("--dst")
    ap.add_argument("--size", type=int, default=1440)
    ap.add_argument("--warmup", type=float, default=3)
    ap.add_argument("--secs", type=float, default=8, help="measurement window, after the warm-up")
    ap.add_argument("--confirm-every", type=int, default=8,
                    help="ask a confirmation for one unit in N (flow control); the others go like IP packets")
    ap.add_argument("--window", type=int, default=4, help="confirmations outstanding")
    ap.add_argument("--proto", type=lambda v: int(v, 0), default=PROTO,
                    help="0x88B6: the receiving dongle counts the units itself (no USB at the receiver)")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    tx = Hci(a.send_sock)
    tx.cmd(0x02)
    rx = None
    if a.recv_sock:
        rx = Hci(a.recv_sock)
        rx.cmd(0x02)
    dst = bytes.fromhex(a.dst.replace(":", "")) if a.dst else node_addr(rx)

    arrivals = []  # (time, bytes) at the receiver
    stop = threading.Event()

    def receiver():
        while not stop.is_set():
            for p in rx.packets(0.1):
                if p[0] == 0x82 and len(p) >= 10 and struct.unpack(">H", p[8:10])[0] == PROTO:
                    arrivals.append((time.time(), len(p) - 10))

    if rx:
        threading.Thread(target=receiver, daemon=True).start()

    payload = os.urandom(a.size)
    outstanding = set()
    tag = 0
    n = sent = confirmed_ok = confirmed_fail = 0
    stats = {}  # "start"/"end" -> (time, counters)
    pending_stats = {}
    seq = 0
    t0 = time.time()
    t_start, t_end = t0 + a.warmup, t0 + a.warmup + a.secs
    asked = set()
    while time.time() < t_end + 0.5 or pending_stats or len(asked) < 2:  # both edges asked, even if a send ran late
        now = time.time()
        for name, at in (("start", t_start), ("end", t_end)):
            if now >= at and name not in asked:
                asked.add(name)
                seq = (seq + 1) & 0xFF
                pending_stats[seq] = (name, now)
                tx.send(bytes([0x0F, seq]))
        for sq, (name, at) in list(pending_stats.items()):
            if now - at > 1.0 and name not in stats:  # reply lost: ask again (the window edge moves by the delay)
                del pending_stats[sq]
                seq = (seq + 1) & 0xFF
                pending_stats[seq] = (name, now)
                tx.send(bytes([0x0F, seq]))
        if now > t_end + 15:
            sys.exit(f"no STATS reply for {sorted(n for n, _ in pending_stats.values())}")
        if now < t_end:
            while len(outstanding) < a.window:
                n += 1
                if n % a.confirm_every == 0:
                    tag = tag % 65535 + 1
                    outstanding.add(tag)
                    t = tag
                else:
                    t = 0
                tx.send(struct.pack("<BH", 0x40, t) + dst + struct.pack(">H", a.proto) + payload)
                sent += 1
        elif not pending_stats and len(asked) == 2 and time.time() > t_end + 0.5:
            break
        for p in tx.packets(0.02):
            if p[0] == 0x81 and len(p) >= 4:
                tg, ok = struct.unpack("<H", p[1:3])[0], p[3]
                if tg in outstanding:
                    outstanding.discard(tg)
                    confirmed_ok += ok
                    confirmed_fail += not ok
            elif p[0] == 0x80 and len(p) >= 4 and p[1] == 0x0F and p[2] in pending_stats:
                name, asked_at = pending_stats.pop(p[2])
                vals = struct.unpack("<15I", p[4:64])
                stats[name] = ((asked_at + time.time()) / 2, dict(zip(STATS, vals)))
    stop.set()
    (ta, a0), (tb, b0) = stats["start"], stats["end"]
    dt = tb - ta
    d = {k: b0[k] - a0[k] for k in ("tx_data", "tx_fail", "tx_beacon", "tx_bytes")}
    res = {
        "size": a.size, "warmup": a.warmup, "secs": round(dt, 3), "confirm_every": a.confirm_every, "window": a.window,
        "units_queued": sent, "sample_confirmed_ok": confirmed_ok, "sample_confirmed_fail": confirmed_fail,
        "stats_delta": d,
        # frames the controller sent in the window, less those never acknowledged: what reached the receiver's MAC
        "kbps": round((d["tx_data"] - d["tx_fail"]) * a.size * 8 / dt / 1000, 1),
        "fps": round((d["tx_data"] - d["tx_fail"]) / dt, 1),
    }
    if rx:
        got = sum(b for t, b in arrivals if ta <= t < tb)
        res["rx_kbps"] = round(got * 8 / dt / 1000, 1)
        res["rx_units"] = sum(1 for t, b in arrivals if ta <= t < tb)
    print(json.dumps(res) if a.json else res)


if __name__ == "__main__":
    main()
