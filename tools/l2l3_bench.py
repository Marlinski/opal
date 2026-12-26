#!/usr/bin/env python3
"""L2 versus L3 throughput over OPAL, per link. From the repository root:

  # two dongles on this computer, each behind its own opald in its own network namespace (no root; the
  # systemd opald services for these ports must be stopped first)
  l2l3_bench.py pair PORT_A PORT_B OUT_DIR
  # this computer's dongle (opald service running) to the Android phone (app connected, VPN on), over adb
  l2l3_bench.py phone SOCK IFNAME PHONE_IPV6 PHONE_ADDR ADB_SERIAL OUT_DIR

Per link and run: L2 unicast (tools/l2_perf.py) and UDP at five frame sizes, then TCP. A frame of S bytes
carries S bytes of L2 payload, or S - 48 bytes of UDP payload (IPv6 40, UDP 8). Senders offer more than the
link carries and run WARMUP + SECS + 1 seconds; the rate is what crosses in the SECS window after the
warm-up, so neither slow start nor queues draining after the sender stops count:
  - L2: data frames the sending controller sent in the window less those never acknowledged (its STATS),
    and on the pair link also the arrival times at the receiving host;
  - UDP and TCP on the pair link: arrival times at a receiver in the other namespace;
  - UDP and TCP to the phone: growth of the file nc writes on the phone, read with adb at both ends of
    the window.
Every run is one JSON line in OUT_DIR/runs.jsonl.
"""
import json, os, socket, subprocess, sys, threading, time

SIZES = [128, 256, 512, 1024, 1440]
RUNS = 3
WARMUP, SECS = 3, 8
OFFER_BPS = 5_000_000  # above the ~3.4 Mb/s the link carries
HERE = os.path.dirname(os.path.abspath(__file__))
PY = "/usr/bin/python3"
# both dongles route the same /64, so the egress interface is forced, not left to the routing table
BIND = "s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b'{}')\n"


def log(out, rec):
    rec["t"] = time.strftime("%Y-%m-%dT%H:%M:%S")
    with open(os.path.join(out, "runs.jsonl"), "a") as f:
        f.write(json.dumps(rec) + "\n")
    print(json.dumps(rec), flush=True)


def l2(send_sock, recv_sock, dst, size):
    cmd = [PY, "-I", os.path.join(HERE, "l2_perf.py"), send_sock] + ([recv_sock] if recv_sock else []) + \
          ["--size", str(size), "--warmup", str(WARMUP), "--secs", str(SECS), "--confirm-every", "32", "--window", "8",
           "--json"] + (["--dst", dst] if dst else [])
    for attempt in (1, 2):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode == 0:
            res = json.loads(r.stdout.strip().splitlines()[-1])
            res["attempt"] = attempt
            return res
        print(f"l2_perf failed (attempt {attempt}): {r.stderr.strip()[-800:]}", file=sys.stderr, flush=True)
        time.sleep(2)
    raise RuntimeError("l2_perf failed twice")


def sender_code(proto, dst6, port, payload, secs, ifname):
    bind = BIND.format(ifname) if ifname else ""
    if proto == "udp":
        return f"""import socket,time
s=socket.socket(socket.AF_INET6,socket.SOCK_DGRAM)
{bind}p=b'\\xa5'*{payload}; n=0; t0=time.time(); per=0.01; k=max(1,int({OFFER_BPS}*per/8/{payload}))
while time.time()-t0<{secs}:
    t=time.time()
    for _ in range(k):
        try: s.sendto(p,('{dst6}',{port})); n+=1
        except OSError: pass
    d=per-(time.time()-t)
    if d>0: time.sleep(d)
print(n)
"""
    return f"""import socket,time,os
s=socket.socket(socket.AF_INET6,socket.SOCK_STREAM)
{bind}s.settimeout(30); s.connect(('{dst6}',{port}))
b=os.urandom(65536); n=0; t0=time.time()
while time.time()-t0<{secs}:
    s.sendall(b); n+=len(b)
s.close()
print(n)
"""


RECEIVER = """import socket,sys,time,json
proto,port,warm,secs=sys.argv[1],int(sys.argv[2]),float(sys.argv[3]),float(sys.argv[4])
if proto=='udp':
    s=socket.socket(socket.AF_INET6,socket.SOCK_DGRAM); s.bind(('::',port)); c=s
else:
    l=socket.socket(socket.AF_INET6,socket.SOCK_STREAM); l.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    l.bind(('::',port)); l.listen(1)
print('ready',flush=True)
if proto!='udp':
    c,_=l.accept()
c.settimeout(warm+secs+10)
first=None; got=0; total=0
while True:
    try: d=c.recv(65536)
    except socket.timeout: break
    if not d: break
    t=time.time()
    if first is None: first=t
    total+=len(d)
    if first+warm<=t<first+warm+secs: got+=len(d)
    if t>first+warm+secs+0.5 and proto=='udp': break
print(json.dumps({'window_bytes':got,'total_bytes':total}))
"""


# ---------------------------------------------------------------- phone link

def phone_l3(proto, adb, ip6, ifname, payload):
    """nc on the phone writes to a file; its size is read at both ends of the window."""
    A = ["adb", "-s", adb, "shell"]
    f = "/data/local/tmp/opal_bench.bin"
    subprocess.run(A + [f"rm -f {f}"], capture_output=True)
    port = 5002 if proto == "udp" else 5001
    rx = subprocess.Popen(A + [f"timeout {WARMUP + SECS + 8} nc {'-u ' if proto == 'udp' else ''}-l -p {port} > {f}"])
    time.sleep(1.5)
    tx = subprocess.Popen([PY, "-I", "-c", sender_code(proto, ip6, port, payload, WARMUP + SECS + 1, ifname)],
                          stdout=subprocess.PIPE, text=True)
    t0 = time.time()

    def size():
        a = time.time()
        r = subprocess.run(A + [f"stat -c %s {f} 2>/dev/null || echo 0"], capture_output=True, text=True)
        return (a + time.time()) / 2, int(r.stdout.strip() or 0)

    time.sleep(max(0, t0 + WARMUP - time.time()))
    ta, sa = size()
    time.sleep(max(0, t0 + WARMUP + SECS - time.time()))
    tb, sb = size()
    sent = tx.communicate()[0].strip()
    rx.wait()
    subprocess.run(A + [f"rm -f {f}"], capture_output=True)
    return {"kbps": round((sb - sa) * 8 / (tb - ta) / 1000, 1), "window_s": round(tb - ta, 3),
            "window_bytes": sb - sa, "sender_count": int(sent or 0)}


def phone(sock, ifname, ip6, addr, adb, out):
    os.makedirs(out, exist_ok=True)
    link = f"{ifname}->phone"
    for r in range(1, RUNS + 1):
        for s in SIZES:
            res = l2(sock, None, addr, s)
            log(out, {"link": link, "layer": "L2", "size": s, "run": r, "kbps": res["kbps"],
                      "measured_at": "sending controller: frames sent less frames unacknowledged", "raw": res})
            res = phone_l3("udp", adb, ip6, ifname, s - 48)
            log(out, {"link": link, "layer": "UDP", "size": s, "run": r, "kbps": res["kbps"],
                      "measured_at": "receiver (nc on the phone, file growth)", "raw": res})
        res = phone_l3("tcp", adb, ip6, ifname, 0)
        log(out, {"link": link, "layer": "TCP", "size": 1440, "run": r, "kbps": res["kbps"],
                  "measured_at": "receiver (nc on the phone, file growth)", "raw": res})


# ---------------------------------------------------------------- two local dongles

def pair(port_a, port_b, out):
    os.makedirs(out, exist_ok=True)
    opald = os.path.join(HERE, "opald/target/release/opald")
    run = subprocess.run(["mktemp", "-d"], capture_output=True, text=True).stdout.strip()
    ha = subprocess.Popen(["unshare", "-rn", "sleep", "infinity"])
    hb = subprocess.Popen(["unshare", "-rn", "sleep", "infinity"])
    time.sleep(0.3)
    NA = ["nsenter", "--preserve-credentials", "-t", str(ha.pid), "-U", "-n"]
    NB = ["nsenter", "--preserve-credentials", "-t", str(hb.pid), "-U", "-n"]
    procs = [ha, hb]
    try:
        for ns in (NA, NB):
            subprocess.run(ns + ["ip", "link", "set", "lo", "up"], check=True)
        os.makedirs(f"{run}/A")
        os.makedirs(f"{run}/B")
        pa = subprocess.Popen(NA + [opald, port_a, "--ifname", "opalA", "--run-dir", f"{run}/A"],
                              stdout=open(f"{out}/opald_A.log", "w"), stderr=subprocess.STDOUT)
        pb = subprocess.Popen(NB + [opald, port_b, "--ifname", "opalB", "--run-dir", f"{run}/B"],
                              stdout=open(f"{out}/opald_B.log", "w"), stderr=subprocess.STDOUT)
        procs += [pa, pb]
        for _ in range(300):
            try:
                if "fd4f" in open(f"{run}/A/opalA.hosts").read() and "fd4f" in open(f"{run}/B/opalB.hosts").read():
                    break
            except OSError:
                pass
            time.sleep(0.1)

        def addr6(f):
            for line in open(f):
                if "addresses " in line:
                    return line.split("addresses ")[1].split("/")[0]

        ip = {"A": addr6(f"{out}/opald_A.log"), "B": addr6(f"{out}/opald_B.log")}
        sock = {"A": f"{run}/A/opalA.sock", "B": f"{run}/B/opalB.sock"}
        ns = {"A": NA, "B": NB}

        def l3(proto, src, dst, payload):
            rx = subprocess.Popen(ns[dst] + [PY, "-I", "-c", RECEIVER, proto, "5003", str(WARMUP), str(SECS)],
                                  stdout=subprocess.PIPE, text=True)
            rx.stdout.readline()  # ready
            tx = subprocess.run(ns[src] + [PY, "-I", "-c", sender_code(proto, ip[dst], 5003, payload, WARMUP + SECS + 1, None)],
                                capture_output=True, text=True)
            res = json.loads(rx.communicate()[0].strip().splitlines()[-1])
            res["sender_count"] = int(tx.stdout.strip() or 0)
            res["kbps"] = round(res["window_bytes"] * 8 / SECS / 1000, 1)
            return res

        for r in range(int(os.environ.get("FIRST_RUN", "1")), RUNS + 1):  # FIRST_RUN: finish an interrupted series
            for src, dst in (("A", "B"), ("B", "A")):
                link = f"{src}->{dst}"
                for s in (SIZES if src == "A" else [1440]):
                    res = l2(sock[src], sock[dst], None, s)
                    log(out, {"link": link, "layer": "L2", "size": s, "run": r, "kbps": res["rx_kbps"],
                              "measured_at": "receiving host (UNITDATA.ind arrival times)", "raw": res})
                    res = l3("udp", src, dst, s - 48)
                    log(out, {"link": link, "layer": "UDP", "size": s, "run": r, "kbps": res["kbps"],
                              "measured_at": "receiving host (arrival times)", "raw": res})
                res = l3("tcp", src, dst, 0)
                log(out, {"link": link, "layer": "TCP", "size": 1440, "run": r, "kbps": res["kbps"],
                          "measured_at": "receiving host (arrival times)", "raw": res})
        for name in ("A", "B"):
            try:
                open(f"{out}/stats_{name}.txt", "w").write(open(f"{run}/{name}/opal{name}.stats").read())
            except OSError:
                pass
    finally:
        for p in reversed(procs):
            p.terminate()
        for p in procs:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        subprocess.run(["rm", "-rf", run])


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "phone":
        phone(*sys.argv[2:8])
    elif len(sys.argv) > 1 and sys.argv[1] == "pair":
        pair(*sys.argv[2:5])
    else:
        sys.exit(__doc__)
