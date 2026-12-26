#!/usr/bin/env python3
"""OPAL HCI host in Python (docs/hci.md): a reference implementation, and the hardware tests.

  opal_hci.py info PORT                  controller information
  opal_hci.py nbrs PORT                  neighbour table
  opal_hci.py test PORT_A PORT_B         data, protocol identifiers, services, confirmations
  opal_hci.py ota PORT IMAGE.bin         firmware update over USB, then reboot and check the slot

Needs pyserial. Test commands print one JSON line of results.
"""
import hashlib, json, struct, sys, time

import serial

PROTO_IPV4, PROTO_IPV6, PROTO_LOCAL1 = 0x0800, 0x86DD, 0x88B5
EVENTS = {0: "new", 1: "updated", 2: "away", 3: "back", 4: "lost", 0xFF: "present"}


def cobs_enc(b):
    out, blk = bytearray(), bytearray()
    for x in b:
        if x == 0:
            out += bytes([len(blk) + 1]) + blk
            blk = bytearray()
        else:
            blk.append(x)
            if len(blk) == 254:
                out += b"\xff" + blk
                blk = bytearray()
    out += bytes([len(blk) + 1]) + blk
    return bytes(out)


def cobs_dec(b):
    out, i = bytearray(), 0
    while i < len(b):
        c = b[i]
        if c == 0:
            raise ValueError("zero in COBS data")
        i += 1
        out += b[i:i + c - 1]
        i += c - 1
        if c != 0xFF and i < len(b):
            out.append(0)
    return bytes(out)


def svc_id(name):
    return int.from_bytes(hashlib.sha256(name.encode()).digest()[:4], "big")


class Reader:
    def __init__(self, b):
        self.b, self.i = b, 0

    def take(self, n):
        v = self.b[self.i:self.i + n]
        if len(v) != n:
            raise ValueError("short packet")
        self.i += n
        return v

    def u8(self): return self.take(1)[0]
    def i8(self): return struct.unpack("b", self.take(1))[0]
    def u16(self): return struct.unpack("<H", self.take(2))[0]
    def u16be(self): return struct.unpack(">H", self.take(2))[0]
    def u32(self): return struct.unpack("<I", self.take(4))[0]
    def u32be(self): return struct.unpack(">I", self.take(4))[0]
    def addr(self): return ":".join(f"{x:02x}" for x in self.take(6))
    def str(self): return self.take(self.u8()).decode(errors="replace")
    def rest(self):
        v = self.b[self.i:]
        self.i = len(self.b)
        return v


def addr_bytes(a):
    return bytes.fromhex(a.replace(":", ""))


def parse_event(p):
    r = Reader(p[1:])
    c = p[0]
    if c == 0x81:
        return {"ev": "conf", "tag": r.u16(), "delivered": bool(r.u8())}
    if c == 0x82:
        return {"ev": "unitdata", "src": r.addr(), "rssi": r.i8(), "proto": r.u16be(), "sdu": r.rest()}
    if c == 0x83:
        return {"ev": "group", "src": r.addr(), "rssi": r.i8(), "public": r.u8() == 0, "proto": r.u16be(),
                "sdu": r.rest()}
    if c == 0x84:
        e = {"ev": "nbr", "event": EVENTS.get(r.u8(), "?"), "slot": r.u8(), "addr": r.addr(), "pub": r.take(32).hex(),
             "rssi": r.i8(), "age_ms": r.u32(), "svc_ver": r.u16(), "away_ch": r.u8(), "away_ms": r.u32(),
             "contact": r.i8()}
        e["contact_name"] = r.str()
        if len(r.b) - r.i >= 2:
            e["ratio"], e["meshes"] = r.u8(), r.u8()
        return e
    if c == 0x85:
        e = {"ev": "svc", "addr": r.addr(), "services": {}}
        for _ in range(r.u8()):
            i = r.u32be()
            e["services"][i] = r.take(r.u8())
        return e
    if c == 0x86:
        return {"ev": "chan", "state": "rendezvous" if r.u8() else "social", "channel": r.u8(), "lease_ms": r.u32(),
                "peer": r.addr()}
    if c == 0x87:
        return {"ev": "contact", "index": r.u8(), "name": r.str(), "from": r.addr()}
    if c == 0x89:
        e = {"ev": "links", "src": r.addr(), "scope": r.u8()}
        n = r.u8()
        e["links"] = None if n == 0xFF else [
            {"addr": r.addr(), "rssi": r.i8(), "ratio": r.u8(), "age_ms": r.u32()} for _ in range(n)]
        return e
    if c == 0x8A:
        return {"ev": "boot", "reason": r.u8()}
    return {"ev": "unknown", "code": c}


class Hci:
    def __init__(self, port):
        self.s = serial.Serial(port, 115200, timeout=0)
        self.buf = bytearray()
        self.events, self.rsps = [], []
        self.seq = 0
        self.inflight, self.credits = 0, 1  # data credits: INFO gives the controller's number
        self.s.write(b"\x00\x00")

    def pump(self, t=0.0):
        end = time.time() + t
        while True:
            n = self.s.in_waiting
            if n:
                self.buf += self.s.read(n)
            while True:
                z = self.buf.find(b"\x00")
                if z < 0:
                    self.buf = self.buf[-4096:] if len(self.buf) > 4096 else self.buf
                    break
                del self.buf[:z]  # text before a packet is console output
                e = self.buf.find(b"\x00", 1)
                if e < 0:
                    break
                body = bytes(self.buf[1:e])
                del self.buf[:e]  # keep the closing zero: it may open the next packet
                if not body:
                    continue
                try:
                    p = cobs_dec(body)
                except ValueError:
                    continue
                if p and p[0] == 0x88 and len(p) >= 2:
                    self.inflight = max(0, self.inflight - p[1])
                elif p and p[0] == 0x80:
                    self.rsps.append(p)
                elif p:
                    self.events.append((time.time(), parse_event(p)))
            if time.time() >= end:
                return
            time.sleep(0.0005)

    def send(self, p):
        if p[0] in (0x40, 0x41):  # wait for a data credit (FLOW.ind)
            end = time.time() + 1
            while self.inflight >= self.credits and time.time() < end:
                self.pump(0.0005)
            self.inflight = self.inflight + 1 if self.inflight < self.credits else 1
        self.s.write(b"\x00" + cobs_enc(p) + b"\x00")

    def cmd(self, op, params=b"", timeout=3.0):
        self.seq = (self.seq + 1) & 0xFF
        seq = self.seq
        self.send(bytes([op, seq]) + params)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.002)
            for p in self.rsps:
                if p[1] == op and p[2] == seq:
                    self.rsps.remove(p)
                    st = struct.unpack("b", p[3:4])[0]
                    return st, Reader(p[4:])
        raise TimeoutError(f"op 0x{op:02x}")

    def ok(self, op, params=b"", timeout=3.0):
        st, r = self.cmd(op, params, timeout)
        if st:
            raise RuntimeError(f"op 0x{op:02x}: status {st}")
        return r

    def info(self):
        r = self.ok(0x01)
        i = {"api": r.u8(), "chip": r.str(), "rev": r.u16(), "firmware": r.str(), "name": r.str(), "addr": r.addr(),
                "pub": r.take(32).hex(), "channel": r.u8(), "privacy": bool(r.u8()), "epoch": r.u32(),
                "features": r.u8(), "ota": bool(r.u8()), "pending_verify": bool(r.u8()), "partition": r.str()}
        i["credits"] = r.u8() if r.i < len(r.b) else 1
        self.credits = i["credits"]
        return i

    def attach(self):
        self.ok(0x02)

    def nbrs(self):
        self.events.clear()
        n = self.ok(0x03).u8()
        self.pump(0.05)
        return [e for _, e in self.events if e["ev"] == "nbr" and e["event"] == "present"][:n]

    def unitdata(self, dst, proto, sdu, tag=0):
        self.send(b"\x40" + struct.pack("<H", tag) + addr_bytes(dst) + struct.pack(">H", proto) + sdu)

    def group(self, proto, sdu, keyed=False):
        self.send(b"\x41" + bytes([1 if keyed else 0]) + struct.pack(">H", proto) + sdu)

    def wait(self, pred, timeout):
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.001)
            for i, (t, e) in enumerate(self.events):
                if pred(e):
                    del self.events[i]
                    return t, e
        return None, None


def test(pa, pb):
    a, b = Hci(pa), Hci(pb)
    a.attach()
    b.attach()
    ia, ib = a.info(), b.info()
    res = {"a": ia["addr"], "b": ib["addr"], "api": ia["api"], "chip_a": ia["chip"], "chip_b": ib["chip"],
           "firmware": ia["firmware"]}
    t0 = time.time()
    while not any(n["addr"] == ib["addr"] for n in a.nbrs()):
        assert time.time() - t0 < 15, "B not found"
        time.sleep(0.2)
    peer = next(n for n in a.nbrs() if n["addr"] == ib["addr"])
    res["nbr_pub_matches_info"] = peer["pub"] == ib["pub"]

    # unicast and group, each protocol identifier comes back as sent; latency host->host
    for kind, proto, size in (("unicast", PROTO_IPV6, 100), ("unicast", PROTO_IPV6, 1440),
                              ("unicast", PROTO_LOCAL1, 1440), ("group", PROTO_IPV4, 100),
                              ("group", PROTO_IPV4, 1440)):
        ok, lat, conf = 0, [], 0
        for seq in range(50):
            sdu = struct.pack(">I", seq) + bytes((seq + i) & 0xFF for i in range(size - 4))
            b.events.clear()
            a.events.clear()
            t = time.time()
            if kind == "unicast":
                a.unitdata(ib["addr"], proto, sdu, tag=seq + 1)
            else:
                a.group(proto, sdu)
            want = "unitdata" if kind == "unicast" else "group"
            tr, e = b.wait(lambda e: e["ev"] == want and e["proto"] == proto and e["sdu"] == sdu, 0.5)
            if tr:
                ok += 1
                lat.append((tr - t) * 1e3)
            if kind == "unicast":
                _, c = a.wait(lambda e: e["ev"] == "conf" and e["tag"] == seq + 1, 0.5)
                conf += bool(c and c["delivered"])
            time.sleep(0.005)
        lat.sort()
        key = f"{kind}_{proto:04x}_{size}"
        res[key] = {"delivered": ok, "sent": 50, "ms_median": round(lat[len(lat) // 2], 2) if lat else None,
                    "ms_p90": round(lat[int(len(lat) * 0.9)], 2) if lat else None}
        if kind == "unicast":
            res[key]["confirmed"] = conf

    # service advertisement: B subscribes to "opal.chat", A registers it
    sid = svc_id("opal.chat")
    b.ok(0x06, struct.pack(">I", sid))
    b.events.clear()
    t = time.time()
    a.ok(0x04, struct.pack(">I", sid) + b"Alice")
    tr, e = b.wait(lambda e: e["ev"] == "svc" and e["addr"] == ia["addr"] and e["services"].get(sid) == b"Alice", 3)
    res["svc_ms"] = round((tr - t) * 1e3, 1) if tr else None
    # a service B did not subscribe to is not reported
    other = svc_id("opal.other")
    b.events.clear()
    a.ok(0x04, struct.pack(">I", other) + b"x")
    _, e = b.wait(lambda e: e["ev"] == "svc" and other in e["services"], 1.5)
    res["unsubscribed_service_hidden"] = e is None
    a.ok(0x05, struct.pack(">I", sid))
    a.ok(0x05, struct.pack(">I", other))
    # errors are reported as status codes
    st, _ = a.cmd(0x3E)
    res["unknown_op_status"] = st
    print(json.dumps(res))


def ota(port, image):
    data = open(image, "rb").read()
    sha = hashlib.sha256(data).digest()
    h = Hci(port)
    before = h.info()
    t0 = time.time()
    r = h.ok(0x30, struct.pack("<I", len(data)), timeout=30)
    t_erase = time.time() - t0
    off, CH, retries = 0, 1024, 0
    t1 = time.time()
    while off < len(data):
        st, r = h.cmd(0x31, struct.pack("<I", off) + data[off:off + CH], timeout=3)
        nxt = r.u32()
        if st:
            retries += 1
            assert retries < 20, st
        off = nxt
    t_write = time.time() - t1
    h.ok(0x32, sha, timeout=30)
    h.cmd(0x34)
    h.s.close()
    time.sleep(3)
    after = None
    for _ in range(40):
        try:
            h = Hci(port)
            after = h.info()
            break
        except Exception:
            time.sleep(0.5)
    print(json.dumps({"bytes": len(data), "sha256": sha.hex(), "erase_s": round(t_erase, 2),
                      "write_s": round(t_write, 2), "kbit_s": round(len(data) * 8 / t_write / 1e3),
                      "retries": retries, "before": before["partition"], "after": after and after["partition"],
                      "firmware_after": after and after["firmware"]}))


def _setting(r):
    return {"id": r.u8(), "value": struct.unpack("<i", r.take(4))[0], "min": struct.unpack("<i", r.take(4))[0],
            "max": struct.unpack("<i", r.take(4))[0], "default": struct.unpack("<i", r.take(4))[0],
            "flags": r.u8(), "name": r.str()}


def config(port, name=None, value=None):
    """config PORT: list; config PORT NAME: show; config PORT NAME VALUE|reset: set (or back to the default)."""
    h = Hci(port)
    st, r = h.cmd(0x12)
    if st:
        raise SystemExit(f"CONFIG.GET: status {st}")
    table = [_setting(r) for _ in range(r.u8())]
    if name is None:
        for t in table:
            note = "" if t["value"] == t["default"] else f"   (default {t['default']})"
            boot = "  [after reboot]" if t["flags"] & 1 else ""
            print(f"{t['id']:>2} {t['name']:<18} {t['value']:>6}   {t['min']}..{t['max']}{note}{boot}")
        return
    t = next((t for t in table if t["name"] == name or str(t["id"]) == name), None)
    if t is None:
        raise SystemExit(f"unknown setting {name}: " + ", ".join(t["name"] for t in table))
    if value is None:
        print(json.dumps(t))
    elif value == "reset":
        st, _ = h.cmd(0x14, bytes([t["id"]]))
        print("reset" if st == 0 else f"status {st}")
    else:
        st, r = h.cmd(0x13, struct.pack("<Bi", t["id"], int(value)))
        print(json.dumps(_setting(r)) if st == 0 else f"status {st}")


if __name__ == "__main__":
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "info":
        print(json.dumps(Hci(args[0]).info()))
    elif cmd == "nbrs":
        h = Hci(args[0])
        for n in h.nbrs():
            print(n["slot"], n["addr"], n["rssi"], "dBm", n["age_ms"], "ms", n["pub"][:16] + "…")
    elif cmd == "test":
        test(*args)
    elif cmd == "ota":
        ota(*args)
    elif cmd == "config":
        config(*args)
