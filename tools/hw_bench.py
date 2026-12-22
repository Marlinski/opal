#!/usr/bin/env python3
"""OPAL hardware benchmark: two opal_node boards on USB, driven through their consoles.

    . ~/esp/esp-idf-v6.1.1/export.sh          # pyserial
    tools/hw_bench.py OUTDIR PORT_A PORT_B [--quick | --env-only]

Writes raw CSV files into OUTDIR (one row per sample) and hw_env.json (what the boards report
about themselves). Every latency is taken from the chips' own clocks (esp_timer, 1 us), never
from the host, except where a CSV column says host_ms.

Procedure (see bench/README.md for the reasoning):
  1. selftest   crypto test vectors and X25519 timing, 5 runs per board
  2. reboot     board B restarts; time from its radio coming up to its NEW event for A, on B's clock
  3. unicast    A sends one frame to B and waits; time from opal_send() to the ACK confirm, on A's clock
                (the first frame to a new neighbour includes the X25519 link derivation)
  4. flood      A sends N frames back to back; goodput = acked bytes / time to the last confirm
  5. group      A sends public group frames; B counts what it receives (no ACK for groups)
  6. attr       A publishes an attribute; time until B reports it, host clock (two serial links)
"""
import json
import os
import re
import statistics
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench  # noqa: E402

QUICK = "--quick" in sys.argv
ENV_ONLY = "--env-only" in sys.argv  # only record what the boards report (hw_env_post.json), no measurement
args = [a for a in sys.argv[1:] if not a.startswith("--")]
if len(args) != 3:
    sys.exit(__doc__)
OUT, PA, PB = args
os.makedirs(OUT, exist_ok=True)
A, B = 0, 1


def csv(name, header):
    f = open(os.path.join(OUT, name), "w")
    f.write(header + "\n")
    return f


def lines_since(i, m):
    with b.nodes[i].lock:
        return [l for _, l in b.nodes[i].lines[m:]]


def info(i):
    out = "\n".join(b.cmd(i, "info", 0.6))
    d = {}
    for k in ("chip", "firmware", "address", "channel", "privacy", "build"):
        m = re.search(rf"^{k}\s+(.*)$", out, re.M)
        if m:
            d[k] = m.group(1).strip()
    d["raw"] = out
    return d


def addr_of(i):
    m = re.search(r"([0-9a-f]{2}(?::[0-9a-f]{2}){5})", info(i).get("address", ""))
    return m.group(1)


def wait_neighbours(timeout=10):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if any(l.startswith("#") for l in b.cmd(A, "nbrs", 0.3)) and any(
            l.startswith("#") for l in b.cmd(B, "nbrs", 0.3)
        ):
            return True
        time.sleep(0.5)
    return False


b = bench.Bench([PA, PB], log=False)
time.sleep(4)  # opening the port resets the boards: let them boot
for i in (A, B):
    b.cmd(i, "privacy off", 0.3)
    b.cmd(i, "quiet off", 0.2)
env = {"started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "boards": {}}
for name, i, port in (("A", A, PA), ("B", B, PB)):
    env["boards"][name] = {"port": port, **info(i)}
addr = {A: addr_of(A), B: addr_of(B)}
print("A", addr[A], " B", addr[B], flush=True)
if not wait_neighbours():
    sys.exit("the boards do not see each other")


def snapshot():
    """What each board reports, including its neighbour table (RSSI as seen by that board)."""
    out = {}
    for name, i in (("A", A), ("B", B)):
        out[name] = {**info(i), "nbrs": [l for l in b.cmd(i, "nbrs", 0.5) if l.startswith("#")]}
    return out


if ENV_ONLY:
    json.dump({"taken_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "boards": snapshot()},
              open(os.path.join(OUT, "hw_env_post.json"), "w"), indent=2)
    sys.exit(0)

# 1. self-test
f = csv("hw_selftest.csv", "board,run,all_ok,x25519_ms")
for name, i in (("A", A), ("B", B)):
    for r in range(5):
        out = "\n".join(b.cmd(i, "selftest", 2.5))
        ms = re.search(r"X25519 takes ([\d.]+) ms", out)
        f.write(f"{name},{r},{int('FAIL' not in out)},{ms.group(1) if ms else ''}\n")
f.close()
print("selftest done", flush=True)

# 2. reboot discovery, on B's clock
f = csv("hw_reboot.csv", "run,radio_up_ms,new_ms,latency_ms")
runs = 8 if QUICK else 30
for r in range(runs):
    m = b.mark(B)
    b.nodes[B].write("restart")
    up = b.wait(B, r"I \((\d+)\) ESPNOW", 10, m)
    nb = b.wait(B, r"\[nbr\] NEW .* t=(\d+)ms", 6, m)
    if up and nb:
        t_up = int(re.search(r"I \((\d+)\) ESPNOW", up[1]).group(1))
        t_nb = int(re.search(r"t=(\d+)ms", nb[1]).group(1))
        f.write(f"{r},{t_up},{t_nb},{t_nb - t_up}\n")
    else:
        f.write(f"{r},,,\n")
    f.flush()
    time.sleep(1.5 + 0.173 * (r % 7))  # de-correlate from A's Trickle phase
f.close()
b.cmd(B, "privacy off", 0.3)
wait_neighbours()
print("reboot done", flush=True)

# 3. unicast ACK latency, on A's clock. B rebooted just before, so the first frame derives the link.
f = csv("hw_unicast.csv", "direction,payload_bytes,run,first_frame,latency_us,delivered")
n_per = 20 if QUICK else 100
for src, dst, dname in ((A, B, "A->B"), (B, A, "B->A")):
    first = True
    for size in (16, 64, 160):
        text = ("opal" * 64)[:size]
        for r in range(n_per):
            m = b.mark(src)
            b.nodes[src].write(f"send {addr[dst]} {text}")
            q = b.wait(src, r"queued t=(\d+)us #(\d+)", 3, m)
            if not q:
                f.write(f"{dname},{size},{r},{int(first)},,0\n")
                continue
            t0, h = map(int, re.search(r"queued t=(\d+)us #(\d+)", q[1]).groups())
            a = b.wait(src, rf"\[ack\] t=(\d+)us #{h} ", 3, m)
            if a:
                t1 = int(re.search(r"t=(\d+)us", a[1]).group(1))
                f.write(f"{dname},{size},{r},{int(first)},{t1 - t0},{int('delivered' in a[1])}\n")
            else:
                f.write(f"{dname},{size},{r},{int(first)},,0\n")
            first = False
            time.sleep(0.02)
f.close()
print("unicast done", flush=True)

# 4. flood goodput
f = csv("hw_flood.csv", "direction,payload_bytes,rep,count,sent,acked,failed,time_us,goodput_kbps,rx_frames")
count = 100 if QUICK else 300
for src, dst, dname in ((A, B, "A->B"), (B, A, "B->A")):
    for size in (16, 128, 512, 1024, 1440):
        for rep in range(1 if QUICK else 3):
            b.cmd(dst, "quiet on", 0.2)
            b.cmd(dst, "rxcount reset", 0.2)
            m = b.mark(src)
            b.nodes[src].write(f"flood {addr[dst]} {count} {size}")
            r = b.wait(src, r"^flood count=", 20, m)
            time.sleep(0.3)
            rx = re.search(r"frames=(\d+)", "\n".join(b.cmd(dst, "rxcount", 0.3)))
            b.cmd(dst, "quiet off", 0.2)
            if not r:
                continue
            kv = dict(re.findall(r"(\w+)=([\d.]+)", r[1]))
            f.write(
                f"{dname},{size},{rep},{kv['count']},{kv['sent']},{kv['acked']},{kv['failed']},{kv['time_us']},"
                f"{kv['goodput_kbps']},{rx.group(1) if rx else ''}\n"
            )
            f.flush()
f.close()
print("flood done", flush=True)

# 5. public group delivery (no ACK, no retransmission)
f = csv("hw_group.csv", "direction,frames_sent,frames_received,spacing_ms")
n = 100 if QUICK else 300
for src, dst, dname in ((A, B, "A->B"), (B, A, "B->A")):
    b.cmd(dst, "quiet on", 0.2)
    b.cmd(dst, "rxcount reset", 0.2)
    b.cmd(src, "quiet on", 0.2)
    for k in range(n):
        b.nodes[src].write(f"bcast g{k:04d}")
        time.sleep(0.02)
    time.sleep(0.5)
    rx = re.search(r"frames=(\d+)", "\n".join(b.cmd(dst, "rxcount", 0.3)))
    f.write(f"{dname},{n},{rx.group(1) if rx else ''},20\n")
    b.cmd(dst, "quiet off", 0.2)
    b.cmd(src, "quiet off", 0.2)
f.close()
print("group done", flush=True)

# 6. attribute propagation (host clock: includes two USB serial links)
f = csv("hw_attr.csv", "run,host_ms")
for r in range(10 if QUICK else 30):
    m = b.mark(B)
    t0 = time.monotonic()
    b.nodes[A].write(f"attr 7 v{r}")
    w = b.wait(B, rf"\[attr\] .* type 7: .*v{r}\b", 5, m)
    f.write(f"{r},{(w[0] - t0) * 1000:.1f}\n" if w else f"{r},\n")
    time.sleep(0.4 + 0.05 * (r % 5))
f.close()
b.cmd(A, "attr 7", 0.3)

env["finished_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
env["after"] = snapshot()
json.dump(env, open(os.path.join(OUT, "hw_env.json"), "w"), indent=2)
print("all done", flush=True)
