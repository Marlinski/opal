#!/usr/bin/env python3
"""Build a benchmark report from raw data.

    tools/bench_report.py collect bench/YYYY-MM-DD     # write meta.json (host, toolchain, git state)
    tools/bench_report.py report  bench/YYYY-MM-DD     # write report.html and summary.json

Inputs, all inside the run directory:
    setup.json        hand-written: placement, antennas, RF environment (what no script can know)
    meta.json         written by `collect`
    raw/*.csv         written by tests/host/bench_opal and tools/hw_bench.py
    raw/hw_env*.json  what the boards reported (chip, firmware version, build options, neighbours)

The report is a single self-contained HTML file (inline SVG, no external resources). Every chart has a
table view with the same numbers. summary.json holds the headline numbers; the report compares them
with every earlier run that has one.
"""
import csv
import html
import json
import math
import os
import platform
import re
import statistics
import subprocess
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


# ---------------------------------------------------------------- data helpers

def rows(d, name):
    p = os.path.join(d, "raw", name)
    if not os.path.exists(p):
        return []
    with open(p) as f:
        return list(csv.DictReader(f))


def num(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return None


def q(xs, p):
    """Percentile with linear interpolation (numpy's default)."""
    xs = sorted(xs)
    if not xs:
        return None
    k = (len(xs) - 1) * p
    lo, hi = math.floor(k), math.ceil(k)
    return xs[lo] + (xs[hi] - xs[lo]) * (k - lo)


def stats(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return {"n": 0}
    return {"n": len(xs), "min": min(xs), "p10": q(xs, .1), "median": q(xs, .5), "p90": q(xs, .9),
            "max": max(xs), "mean": statistics.fmean(xs)}


def fmt(x, unit="", dec=None):
    if x is None:
        return "–"
    if dec is None:
        dec = 0 if abs(x) >= 100 else (1 if abs(x) >= 10 else 2)
    s = f"{x:,.{dec}f}".replace(",", "\u202f")
    return s + (f"\u202f{unit}" if unit else "")


def sh(cmd):
    try:
        return subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=20).stdout.strip()
    except Exception:
        return ""


# ---------------------------------------------------------------- collect

def collect(d):
    meta = {
        "git": {
            "commit": sh(f"git -C {ROOT} rev-parse HEAD"),
            "describe": sh(f"git -C {ROOT} describe --always --dirty --exclude '*'"),
            "dirty_files": [l for l in sh(f"git -C {ROOT} status --porcelain --untracked-files=no").splitlines()],
        },
        "host": {
            "os": f"{platform.system()} {platform.release()}",
            "cpu": sh("lscpu | sed -n 's/^Model name: *//p'"),
            "python": platform.python_version(),
            "gcc": sh("gcc --version | head -1"),
            "cmake": sh("cmake --version | head -1"),
            "openssl": sh("openssl version"),
        },
        "esp_idf": sh(f"git -C {os.environ.get('IDF_PATH', os.path.expanduser('~/esp/esp-idf-v6.1.1'))} describe --tags"),
        "wifi_scan_2g4": sh("nmcli -t -f CHAN,SIGNAL dev wifi list 2>/dev/null"),
    }
    json.dump(meta, open(os.path.join(d, "meta.json"), "w"), indent=2)
    print("wrote", os.path.join(d, "meta.json"))


# ---------------------------------------------------------------- SVG charts

W, H = 640, 300
ML, MR, MT, MB = 58, 150, 18, 46  # right margin holds direct labels


class Scale:
    def __init__(self, d0, d1, r0, r1, log=False):
        self.d0, self.d1, self.r0, self.r1, self.log = d0, d1, r0, r1, log

    def __call__(self, v):
        if self.log:
            v, a, b = math.log10(max(v, 1e-9)), math.log10(self.d0), math.log10(self.d1)
        else:
            a, b = self.d0, self.d1
        return self.r0 + (v - a) / (b - a) * (self.r1 - self.r0)


def nice_ticks(lo, hi, n=5):
    span = hi - lo
    raw = span / n
    mag = 10 ** math.floor(math.log10(raw))
    step = min((s * mag for s in (1, 2, 2.5, 5, 10) if s * mag >= raw), default=mag * 10)
    t0 = math.ceil(lo / step) * step
    out, t = [], t0
    while t <= hi + 1e-9:
        out.append(round(t, 10))
        t += step
    return out


def tick_label(v):
    if abs(v) >= 10000:
        return f"{v / 1000:g}K"
    if v == int(v):
        return f"{int(v):,}".replace(",", "\u202f")
    return f"{v:g}"


def esc(s):
    return html.escape(str(s), quote=True)


class Chart:
    def __init__(self, xlab, ylab, x0, x1, y0, y1, xlog=False, ylog=False, xticks=None, yticks=None, h=H):
        self.h = h
        self.x = Scale(x0, x1, ML, W - MR, xlog)
        self.y = Scale(y0, y1, h - MB, MT, ylog)
        self.parts, self.hits = [], []
        self.xticks = nice_ticks(x0, x1) if xticks is None else xticks
        self.yticks = nice_ticks(y0, y1) if yticks is None else yticks
        self.xlab, self.ylab = xlab, ylab

    def axes(self):
        p = []
        for t in self.yticks:
            y = self.y(t)
            p.append(f'<line class="grid" x1="{ML}" x2="{W - MR}" y1="{y:.1f}" y2="{y:.1f}"/>')
            p.append(f'<text class="tick" x="{ML - 8}" y="{y + 4:.1f}" text-anchor="end">{tick_label(t)}</text>')
        p.append(f'<line class="axis" x1="{ML}" x2="{W - MR}" y1="{self.h - MB}" y2="{self.h - MB}"/>')
        for t in self.xticks:
            x = self.x(t)
            p.append(f'<text class="tick" x="{x:.1f}" y="{self.h - MB + 18}" text-anchor="middle">{tick_label(t)}</text>')
        p.append(f'<text class="axlab" x="{(ML + W - MR) / 2:.0f}" y="{self.h - 8}" text-anchor="middle">{esc(self.xlab)}</text>')
        p.append(f'<text class="axlab" x="14" y="{(MT + self.h - MB) / 2:.0f}" text-anchor="middle" '
                 f'transform="rotate(-90 14 {(MT + self.h - MB) / 2:.0f})">{esc(self.ylab)}</text>')
        return p

    def line(self, pts, cls, dashed=False):
        d = " ".join(f"{'M' if i == 0 else 'L'}{self.x(x):.1f},{self.y(y):.1f}" for i, (x, y) in enumerate(pts))
        self.parts.append(f'<path class="{cls}{" ref" if dashed else ""}" d="{d}" fill="none"/>')

    def band(self, lo_pts, hi_pts, cls):
        pts = [(self.x(x), self.y(y)) for x, y in hi_pts] + [(self.x(x), self.y(y)) for x, y in reversed(lo_pts)]
        d = "M" + " L".join(f"{a:.1f},{b:.1f}" for a, b in pts) + " Z"
        self.parts.append(f'<path class="{cls} wash" d="{d}"/>')

    def dot(self, x, y, cls, tip=None, r=4):
        cx, cy = self.x(x), self.y(y)
        self.parts.append(f'<circle class="{cls} dot" cx="{cx:.1f}" cy="{cy:.1f}" r="{r}"/>')
        if tip:
            self.hits.append(f'<circle class="hit" cx="{cx:.1f}" cy="{cy:.1f}" r="12" tabindex="0" data-tip="{esc(tip)}"/>')

    def label(self, x, y, text, anchor="start", cls="dlabel", dx=8, dy=4):
        self.parts.append(f'<text class="{cls}" x="{self.x(x) + dx:.1f}" y="{self.y(y) + dy:.1f}" text-anchor="{anchor}">{esc(text)}</text>')

    def hline(self, y, text):
        yy = self.y(y)
        self.parts.append(f'<line class="refline" x1="{ML}" x2="{W - MR}" y1="{yy:.1f}" y2="{yy:.1f}"/>')
        self.parts.append(f'<text class="dlabel sec" x="{W - MR + 8}" y="{yy + 4:.1f}">{esc(text)}</text>')

    def vline(self, x, text):
        xx = self.x(x)
        self.parts.append(f'<line class="refline" x1="{xx:.1f}" x2="{xx:.1f}" y1="{MT}" y2="{self.h - MB}"/>')
        self.parts.append(f'<text class="dlabel sec" x="{xx + 6:.1f}" y="{MT + 10}">{esc(text)}</text>')

    def crosshair(self, xs, tips):
        """Vertical hit bands centred on each x, each with a tooltip listing every series."""
        px = [self.x(v) for v in xs]
        for i, (cx, tip) in enumerate(zip(px, tips)):
            l = ML if i == 0 else (px[i - 1] + cx) / 2
            r = W - MR if i == len(px) - 1 else (cx + px[i + 1]) / 2
            self.hits.append(f'<rect class="hit band" x="{l:.1f}" y="{MT}" width="{r - l:.1f}" height="{self.h - MB - MT}" '
                             f'tabindex="0" data-x="{cx:.1f}" data-tip="{esc(tip)}"/>')

    def svg(self, title):
        body = "\n".join(self.axes() + self.parts)
        return (f'<svg viewBox="0 0 {W} {self.h}" role="img" aria-label="{esc(title)}">'
                f'<line class="cross" x1="0" x2="0" y1="{MT}" y2="{self.h - MB}" visibility="hidden"/>'
                f'{body}{"".join(self.hits)}</svg>')


def table(head, body):
    h = "".join(f"<th>{esc(c)}</th>" for c in head)
    b = "".join("<tr>" + "".join(f"<td>{esc(c)}</td>" for c in r) + "</tr>" for r in body)
    return f'<table><thead><tr>{h}</tr></thead><tbody>{b}</tbody></table>'


def figure(fid, title, sub, svg, legend, tbl, note=""):
    leg = ""
    if legend:
        leg = '<div class="legend">' + "".join(
            f'<span><i class="key {c}"></i>{esc(t)}</span>' for c, t in legend) + "</div>"
    return f'''<figure id="{fid}">
<figcaption><b>{esc(title)}</b><span>{esc(sub)}</span></figcaption>
{leg}<div class="plot">{svg}</div>
{f'<p class="note">{note}</p>' if note else ''}
<details><summary>Table</summary>{tbl}</details>
</figure>'''


# ---------------------------------------------------------------- 802.11g airtime model

def ofdm_us(nbytes):
    """ERP-OFDM 6 Mb/s: 20 us preamble+SIGNAL, 24 data bits per 4 us symbol (16 service + 6 tail bits),
    plus the 6 us signal extension of 2.4 GHz OFDM."""
    return 20 + 4 * math.ceil((16 + 8 * nbytes + 6) / 24) + 6


def frame_bytes(payload):
    # OPAL data frame: 5 header + 4 link id + 4 seq + 1 inner type + payload + 8 CCM tag
    # 802.11: 24 MAC header + 15 action/vendor framing (ESP-NOW) + 4 FCS
    return payload + 22 + 24 + 15 + 4


def exchange_us(payload):
    # DIFS (28) + mean backoff (CWmin 15 / 2 x 9 us slot) + DATA + SIFS (10) + ACK (14 bytes)
    return 28 + 7.5 * 9 + ofdm_us(frame_bytes(payload)) + 10 + ofdm_us(14)


def ceiling_mbps(payload):
    return 8 * payload / exchange_us(payload)


# ---------------------------------------------------------------- report

def report(d):
    meta = json.load(open(os.path.join(d, "meta.json")))
    setup = json.load(open(os.path.join(d, "setup.json")))
    env = json.load(open(os.path.join(d, "raw", "hw_env.json"))) if os.path.exists(os.path.join(d, "raw", "hw_env.json")) else {}
    envp = json.load(open(os.path.join(d, "raw", "hw_env_post.json"))) if os.path.exists(os.path.join(d, "raw", "hw_env_post.json")) else {}
    run = os.path.basename(os.path.normpath(d))
    figs, findings_tables, summary = [], [], {}

    # ---- hardware: reboot discovery
    rb = [num(r["latency_ms"]) for r in rows(d, "hw_reboot.csv")]
    rbs = stats(rb)
    summary["hw_reboot_discovery_ms_median"] = rbs.get("median")
    if rbs["n"]:
        xs = sorted(x for x in rb if x is not None)
        hi = max(40, math.ceil(rbs["max"] / 10) * 10)
        stack = max(sum(1 for x in xs if x == v) for v in set(xs))
        c = Chart("ms from B's radio coming up to B listing A", "", 0, hi, 0, stack + 1, yticks=[], h=60 + 14 * (stack + 1) + MT + MB)
        # beeswarm-ish: stack equal values
        seen = defaultdict(int)
        for i, r in enumerate(rows(d, "hw_reboot.csv")):
            v = num(r["latency_ms"])
            if v is None:
                continue
            k = seen[v]
            seen[v] += 1
            c.dot(v, 0.6 + k, "s1", f"run {r['run']}: {v:.0f} ms")
        c.vline(rbs["median"], f"median {rbs['median']:.0f} ms")
        fails = sum(1 for x in rb if x is None)
        figs.append(("hw", figure(
            "f-reboot", "Discovery after a reboot", f"Hardware · board B restarts next to A · n = {rbs['n']}"
            + (f", {fails} runs without discovery" if fails else ""),
            c.svg("Discovery latency after reboot"), None,
            table(["run", "radio up (ms since boot)", "A listed (ms since boot)", "latency (ms)"],
                  [[r["run"], r["radio_up_ms"], r["new_ms"], r["latency_ms"]] for r in rows(d, "hw_reboot.csv")]),
            f"p10 {fmt(rbs['p10'], 'ms')} · median {fmt(rbs['median'], 'ms')} · p90 {fmt(rbs['p90'], 'ms')} · "
            f"max {fmt(rbs['max'], 'ms')}. Both timestamps on B's clock (esp_log_timestamp, 1 ms).")))

    # ---- hardware: unicast ACK latency
    uni = rows(d, "hw_unicast.csv")
    if uni:
        groups = defaultdict(list)
        first = {}
        for r in uni:
            v = num(r["latency_us"])
            if v is None:
                continue
            if r["first_frame"] == "1":
                first[r["direction"]] = v / 1000
                continue
            groups[(r["direction"], int(r["payload_bytes"]))].append(v / 1000)
        sizes = sorted({k[1] for k in groups})
        dirs = ["A->B", "B->A"]
        allv = [x for v in groups.values() for x in v]
        hi = math.ceil(q(allv, .99) + 0.5)
        rowsH = 40 * len(sizes) + 30
        c = Chart("ms from opal_send() to the 802.11 ACK confirm (sender's clock)", "", 0, hi, 0, len(sizes), yticks=[],
                  h=rowsH + MT + MB)
        tb = []
        for i, s in enumerate(sizes):
            yc = len(sizes) - i - 0.5
            c.parts.append(f'<text class="tick" x="{ML - 8}" y="{c.y(yc) + 4:.1f}" text-anchor="end">{s} B</text>')
            for j, dname in enumerate(dirs):
                st = stats(groups.get((dname, s), []))
                if not st["n"]:
                    continue
                y = yc + (0.14 if j == 0 else -0.14)
                cls = "s1" if j == 0 else "s2"
                c.parts.append(f'<line class="{cls} range" x1="{c.x(st["p10"]):.1f}" x2="{c.x(st["p90"]):.1f}" '
                               f'y1="{c.y(y):.1f}" y2="{c.y(y):.1f}"/>')
                c.dot(st["median"], y, cls, f"{dname}, {s} B: median {st['median']:.2f} ms, p10–p90 "
                      f"{st['p10']:.2f}–{st['p90']:.2f} ms, n = {st['n']}")
                tb.append([dname, s, st["n"], fmt(st["p10"]), fmt(st["median"]), fmt(st["p90"]), fmt(st["max"])])
                summary.setdefault("hw_unicast_ack_ms_median", {})[f"{dname} {s}B"] = st["median"]
        fnote = " · ".join(f"{k}: {v:.0f} ms" for k, v in first.items())
        names = {"A->B": "A → B", "B->A": "B → A"}
        figs.append(("hw", figure(
            "f-unicast", "Unicast latency to the link-layer ACK", "Hardware · one frame at a time · dot = median, bar = p10–p90",
            c.svg("Unicast ACK latency"), [("s1", names["A->B"] + " (S3 sends)"), ("s2", names["B->A"] + " (C6 sends)")],
            table(["direction", "payload (B)", "n", "p10 (ms)", "median (ms)", "p90 (ms)", "max (ms)"], tb),
            f"The first frame to a new neighbour also derives the link key (X25519, HKDF) and is left out of the "
            f"chart: {fnote}. B's first frame is fast because B had already derived the key when it decrypted A's.")))
        summary["hw_first_frame_ms"] = first

    # ---- hardware: goodput
    fl = rows(d, "hw_flood.csv")
    if fl:
        g = defaultdict(list)
        for r in fl:
            g[(r["direction"], int(r["payload_bytes"]))].append(num(r["goodput_kbps"]) / 1000)
        sizes = sorted({k[1] for k in g})
        c = Chart("payload bytes per frame", "goodput (Mb/s)", 0, 1500, 0, 6, xticks=[0, 250, 500, 750, 1000, 1250, 1500])
        model = [(p, ceiling_mbps(p)) for p in range(16, 1441, 8)]
        c.line(model, "refcurve", dashed=True)
        c.label(1440, ceiling_mbps(1440), "single-frame ceiling (model)", cls="dlabel sec")
        tips = []
        tb = []
        for j, dname in enumerate(["A->B", "B->A"]):
            cls = "s1" if j == 0 else "s2"
            pts = [(s, statistics.median(g[(dname, s)])) for s in sizes if g.get((dname, s))]
            c.line(pts, cls + " ln")
            for s, v in pts:
                c.dot(s, v, cls)
            c.label(pts[-1][0], pts[-1][1], ("A → B" if j == 0 else "B → A") + f"  {pts[-1][1]:.1f} Mb/s")
        for s in sizes:
            ab = statistics.median(g[("A->B", s)]) if g.get(("A->B", s)) else None
            ba = statistics.median(g[("B->A", s)]) if g.get(("B->A", s)) else None
            tips.append(f"{s} B · A → B {fmt(ab, 'Mb/s', 2)} · B → A {fmt(ba, 'Mb/s', 2)} · model {ceiling_mbps(s):.2f} Mb/s")
        c.crosshair(sizes, tips)
        for r in fl:
            tb.append([r["direction"], r["payload_bytes"], r["rep"], r["sent"], r["acked"], r["failed"], r["rx_frames"],
                       fmt(int(r["time_us"]) / 1000, dec=1), fmt(num(r["goodput_kbps"]) / 1000, dec=2)])
        best = max(statistics.median(v) for v in g.values())
        summary["hw_goodput_mbps_max"] = best
        acked = sum(int(r["acked"]) for r in fl)
        sent = sum(int(r["sent"]) for r in fl)
        per = {}
        for dname in ("A->B", "B->A"):
            s = 16
            if g.get((dname, s)):
                per_frame = 8 * s / statistics.median(g[(dname, s)])  # us per frame
                per[dname] = per_frame - exchange_us(s)
        figs.append(("hw", figure(
            "f-goodput", "Unicast goodput", f"Hardware · bursts of {fl[0]['count']} acknowledged frames · median of "
            f"{len(g[(fl[0]['direction'], int(fl[0]['payload_bytes']))])} bursts per point",
            c.svg("Goodput against payload size"), [("s1", "A → B (S3 sends)"), ("s2", "B → A (C6 sends)"), ("ref", "model ceiling")],
            table(["direction", "payload (B)", "burst", "sent", "acked", "failed", "received", "time (ms)", "goodput (Mb/s)"], tb),
            f"{acked} of {sent} frames acknowledged. Goodput counts user payload only. The model is one DATA/ACK exchange "
            f"at 6 Mb/s ERP-OFDM with the mean backoff and no contention; its gap to the measurements is per-frame "
            f"software overhead, about {fmt(per.get('B->A'), 'µs', 0)} on the C6 and {fmt(per.get('A->B'), 'µs', 0)} on "
            f"the S3 (port sends one frame at a time and waits for its confirm).")))

    # ---- hardware: small results table
    sm = []
    st_rows = rows(d, "hw_selftest.csv")
    for bname in ("A", "B"):
        rr = [r for r in st_rows if r["board"] == bname]
        if rr:
            x = stats([num(r["x25519_ms"]) for r in rr])
            ok = all(r["all_ok"] == "1" for r in rr)
            chip = env.get("boards", {}).get(bname, {}).get("chip", "")
            sm.append([f"Crypto self-test, board {bname} ({chip})", "pass" if ok else "FAIL", f"{len(rr)} runs"])
            sm.append([f"X25519 scalar multiplication, board {bname}", fmt(x["median"], "ms", 1),
                       f"median of {x['n']}, range {fmt(x['min'], dec=1)}–{fmt(x['max'], dec=1)}"])
            summary[f"hw_x25519_ms_{bname}"] = x["median"]
    for r in rows(d, "hw_group.csv"):
        sent, rec = int(r["frames_sent"]), int(r["frames_received"] or 0)
        sm.append([f"Public group frames, {r['direction'].replace('->', ' → ')}", f"{rec}/{sent} received",
                   f"no ACK, no retransmission, one every {r['spacing_ms']} ms"])
        summary.setdefault("hw_group_delivery", {})[r["direction"]] = rec / sent
    at = stats([num(r["host_ms"]) for r in rows(d, "hw_attr.csv")])
    if at["n"]:
        sm.append(["Attribute change, A publishes → B reports", fmt(at["median"], "ms"),
                   f"median of {at['n']}, p90 {fmt(at['p90'], 'ms')}; host clock, includes two USB serial links"])
    hw_table = table(["measurement", "result", "detail"], sm) if sm else ""

    # ---- simulation: encounter
    enc = rows(d, "sim_encounter.csv")
    if enc:
        g = defaultdict(list)
        for r in enc:
            g[int(r["imax_ms"])].append(num(r["latency_ms"]))
        im = sorted(g)
        hi = max(max(v) for v in g.values())
        hi = math.ceil(hi / 500) * 500
        c = Chart("ms until both settled nodes list each other", "", 0, hi, 0, len(im), yticks=[], h=40 * len(im) + 30 + MT + MB)
        tb = []
        for i, v in enumerate(im):
            st = stats(g[v])
            yc = len(im) - i - 0.5
            c.parts.append(f'<text class="tick" x="{ML - 8}" y="{c.y(yc) + 4:.1f}" text-anchor="end">Imax {v}</text>')
            c.parts.append(f'<line class="s1 range" x1="{c.x(st["p10"]):.1f}" x2="{c.x(st["p90"]):.1f}" '
                           f'y1="{c.y(yc):.1f}" y2="{c.y(yc):.1f}"/>')
            c.parts.append(f'<line class="maxtick" x1="{c.x(st["max"]):.1f}" x2="{c.x(st["max"]):.1f}" '
                           f'y1="{c.y(yc) - 7:.1f}" y2="{c.y(yc) + 7:.1f}"/>')
            b = 1.5 * v
            c.parts.append(f'<line class="boundtick" x1="{c.x(b):.1f}" x2="{c.x(b):.1f}" y1="{c.y(yc) - 11:.1f}" y2="{c.y(yc) + 11:.1f}"/>')
            c.dot(st["median"], yc, "s1", f"Imax {v} ms: median {st['median']:.0f} ms, p10–p90 {st['p10']:.0f}–{st['p90']:.0f}, "
                  f"max {st['max']:.0f}, bound 1.5·Imax = {b:.0f} ms, n = {st['n']}")
            tb.append([v, st["n"], fmt(st["p10"]), fmt(st["median"]), fmt(st["p90"]), fmt(st["max"]), fmt(b),
                       sum(1 for x in g[v] if x > b)])
        summary["sim_encounter_ms_median_imax1000"] = stats(g.get(1000, [])).get("median")
        figs.append(("sim", figure(
            "f-encounter", "Two settled nodes come into range", "Simulation · dot = median, bar = p10–p90, "
            "short tick = max, tall dashed tick = 1.5·Imax · 300 encounters per setting",
            c.svg("Encounter latency by Imax"), None,
            table(["Imax (ms)", "n", "p10 (ms)", "median (ms)", "p90 (ms)", "max (ms)", "1.5·Imax (ms)", "runs above"], tb),
            "Neither node is new to the other's Trickle timer, so discovery waits for the next beacon: latency scales with "
            "Imax. The default is Imax = 1000 ms.")))

    # ---- simulation: join
    jn = rows(d, "sim_join.csv")
    if jn:
        g = defaultdict(list)
        for r in jn:
            g[int(r["group_size"])].append(num(r["latency_ms"]))
        ns = sorted(g)
        sts = {n: stats(g[n]) for n in ns}
        c = Chart("nodes already settled", "ms to a full mesh", 0, max(ns) + 1, 0, 40, xticks=[0, 4, 8, 12, 16, 20, 24])
        c.band([(n, sts[n]["p10"]) for n in ns], [(n, sts[n]["p90"]) for n in ns], "s1")
        c.line([(n, sts[n]["median"]) for n in ns], "s1 ln")
        for n in ns:
            c.dot(n, sts[n]["median"], "s1")
        last = ns[-1]
        c.label(last, sts[last]["median"], f"median {sts[last]['median']:.0f} ms")
        c.crosshair(ns, [f"{n} settled + 1 newcomer: median {sts[n]['median']:.0f} ms, p10–p90 {sts[n]['p10']:.0f}–"
                         f"{sts[n]['p90']:.0f} ms, max {sts[n]['max']:.0f}, n = {sts[n]['n']}" for n in ns])
        summary["sim_join_ms_median_n23"] = sts[last]["median"]
        figs.append(("sim", figure(
            "f-join", "A newcomer joins a settled group", "Simulation · line = median, band = p10–p90 · 30 runs per size",
            c.svg("Join latency against group size"), None,
            table(["settled nodes", "n", "p10 (ms)", "median (ms)", "p90 (ms)", "max (ms)"],
                  [[n, sts[n]["n"], fmt(sts[n]["p10"]), fmt(sts[n]["median"]), fmt(sts[n]["p90"]), fmt(sts[n]["max"])] for n in ns]),
            "The newcomer beacons within 10 ms of starting; everyone who does not know it answers within 2–20 ms. "
            "Latency does not grow with the group.")))

    # ---- simulation: density
    de = rows(d, "sim_density.csv")
    if de:
        g = defaultdict(list)
        air = defaultdict(list)
        for r in de:
            g[(int(r["k"]), int(r["nodes"]))].append(num(r["beacons_per_node_s"]))
            air[(int(r["k"]), int(r["nodes"]))].append(num(r["airtime_pct"]))
        ns = sorted({k[1] for k in g})
        c = Chart("nodes in range of each other", "beacons per node per second", 0, 26, 0, 1.2,
                  xticks=[0, 4, 8, 12, 16, 20, 24], yticks=[0, 0.25, 0.5, 0.75, 1.0])
        c.hline(0.5, "liveness floor, 1 / (2·Imax)")
        for k, cls, name in ((0, "s2", "k = 0 (no suppression)"), (2, "s1", "k = 2 (default)")):
            pts = [(n, statistics.mean(g[(k, n)])) for n in ns]
            c.line(pts, cls + " ln")
            for n, v in pts:
                c.dot(n, v, cls)
        c.crosshair(ns, [f"{n} nodes · k = 2: {statistics.mean(g[(2, n)]):.2f} beacons/node/s, airtime "
                         f"{statistics.mean(air[(2, n)]):.3f} % · k = 0: {statistics.mean(g[(0, n)]):.2f}, airtime "
                         f"{statistics.mean(air[(0, n)]):.3f} %" for n in ns])
        tb = [[n, k, fmt(statistics.mean(g[(k, n)]), dec=3), fmt(statistics.mean(air[(k, n)]), dec=3)]
              for n in ns for k in (0, 2)]
        lost = sum(int(r["spurious_lost"]) for r in de)
        summary["sim_beacons_per_node_s_n24_k2"] = statistics.mean(g[(2, ns[-1])])
        figs.append(("sim", figure(
            "f-density", "Beacon load against density", f"Simulation · steady state over 60 s after 20 s settling · "
            f"mean of 3 runs · {lost} spurious LOST events",
            c.svg("Beacon rate against density"), [("s1", "k = 2 (default)"), ("s2", "k = 0, no suppression"), ("ref", "liveness floor")],
            table(["nodes", "k", "beacons / node / s", "channel airtime (%)"], tb),
            "Trickle suppression halves the beacon rate from 8 nodes up, and then stops: every node still beacons at least "
            "every 2·Imax so that its neighbours do not time it out. Airtime counts 802.11 frames at 6 Mb/s.")))

    # ---- simulation: loss, seen filter on/off
    lo = rows(d, "sim_loss_default.csv") + rows(d, "sim_loss_noseen.csv")
    if lo:
        g = defaultdict(list)
        lostc = defaultdict(int)
        for r in lo:
            g[(r["variant"], int(r["loss_pct"]))].append(num(r["mesh_ms"]))
            lostc[(r["variant"], int(r["loss_pct"]))] += int(r["spurious_lost_per_min"])
        ls = sorted({k[1] for k in g})
        c = Chart("frame loss per receiver (%)", "ms to a full mesh (log scale)", 0, 52, 5, 20000, ylog=True,
                  xticks=[0, 10, 20, 30, 40, 50], yticks=[10, 100, 1000, 10000])
        tips = []
        for v, cls, name in (("noseen", "s2", "without seen filter"), ("default", "s1", "with seen filter")):
            sts = {l: stats(g[(v, l)]) for l in ls}
            c.band([(l, max(sts[l]["p10"], 5)) for l in ls], [(l, sts[l]["p90"]) for l in ls], cls)
            c.line([(l, max(sts[l]["median"], 5)) for l in ls], cls + " ln")
            for l in ls:
                c.dot(l, max(sts[l]["median"], 5), cls)
            c.label(ls[-1], sts[ls[-1]]["median"], f"{name}  {sts[ls[-1]]['median']:.0f} ms")
        for l in ls:
            a, b = stats(g[("default", l)]), stats(g[("noseen", l)])
            tips.append(f"{l} % loss · with seen filter: median {a['median']:.0f} ms, p90 {a['p90']:.0f} · without: "
                        f"median {b['median']:.0f} ms, p90 {b['p90']:.0f}")
        c.crosshair(ls, tips)
        tb = []
        for l in ls:
            for v in ("default", "noseen"):
                st = stats(g[(v, l)])
                tb.append([l, "on" if v == "default" else "off", st["n"], fmt(st["p10"]), fmt(st["median"]), fmt(st["p90"]),
                           fmt(st["max"]), lostc[(v, l)]])
        summary["sim_mesh_ms_median_loss30"] = stats(g[("default", 30)]).get("median")
        figs.append(("sim", figure(
            "f-loss", "Six nodes start together under frame loss", f"Simulation · line = median, band = p10–p90 · {stats(g[('default', ls[0])])['n']} runs per point",
            c.svg("Mesh formation time against loss"), [("s1", "with seen filter (default)"), ("s2", "without seen filter")],
            table(["loss (%)", "seen filter", "n", "p10 (ms)", "median (ms)", "p90 (ms)", "max (ms)", "spurious LOST in 60 s (all runs)"], tb),
            "Loss is independent per receiver and per frame. Without the filter, a node whose first beacons were lost "
            "waits for Trickle to fire again. Spurious LOST events (last column) are rare below 30 % loss and then grow "
            "fast: the timeout (10·Imax + 1 s) spans about five liveness beacons.")))

    lt = rows(d, "sim_lost.csv")
    sim_rows = []
    for mode, text in (("silent", "Neighbour goes silent → LOST (timeout)"), ("traffic", "Neighbour vanishes during unicast traffic → LOST")):
        st = stats([num(r["latency_ms"]) for r in lt if r["mode"] == mode])
        if st["n"]:
            sim_rows.append([text, fmt(st["median"], "ms"), f"median of {st['n']}, range {fmt(st['min'])}–{fmt(st['max'])} ms"])
    sim_table = table(["measurement", "result", "detail"], sim_rows) if sim_rows else ""

    # ---- comparison with earlier runs
    json.dump(summary, open(os.path.join(d, "summary.json"), "w"), indent=2)
    bench_root = os.path.dirname(os.path.abspath(d))
    runs = sorted(x for x in os.listdir(bench_root) if os.path.exists(os.path.join(bench_root, x, "summary.json")))
    cmp_keys = [("hw_reboot_discovery_ms_median", "Discovery after reboot, median (ms, hardware)"),
                ("hw_goodput_mbps_max", "Best unicast goodput (Mb/s, hardware)"),
                ("hw_x25519_ms_A", "X25519 on board A (ms)"),
                ("sim_encounter_ms_median_imax1000", "Encounter, Imax 1 s, median (ms, sim)"),
                ("sim_join_ms_median_n23", "Join a group of 23, median (ms, sim)"),
                ("sim_mesh_ms_median_loss30", "Mesh at 30 % loss, median (ms, sim)"),
                ("sim_beacons_per_node_s_n24_k2", "Beacons per node per s at 24 nodes (sim)")]
    cmp_rows = []
    for k, label in cmp_keys:
        r = [label]
        for x in runs:
            v = json.load(open(os.path.join(bench_root, x, "summary.json"))).get(k)
            r.append(fmt(v) if isinstance(v, (int, float)) else "–")
        cmp_rows.append(r)
    cmp_table = table(["headline"] + runs, cmp_rows)

    # ---- methods
    b = env.get("boards", {})

    def board_row(name):
        x = b.get(name, {})
        s = setup.get("boards", {}).get(name, {})
        return [name, s.get("board", "–"), x.get("chip", "–"), s.get("usb_id", "–"), x.get("address", "–").split()[0] if x.get("address") else "–",
                s.get("antenna", "–")]

    nb_lines = []
    snap = envp.get("boards") or env.get("after") or {}
    other = {"A": "B", "B": "A"}
    for name, x in snap.items():
        for l in x.get("nbrs", []):
            p = l.split()
            if len(p) >= 3:
                nb_lines.append(f"{name} hears {other.get(name, p[1])} at {p[2]} dBm")
    git = meta.get("git", {})
    sw = [["Repository at report time", git.get("describe", "–") + (" (uncommitted: " + ", ".join(f.split()[-1] for f in git["dirty_files"]) + ")" if git.get("dirty_files") else "")],
          ["Firmware as reported by the boards", "; ".join(f"{k}: {v.get('firmware', '–')}" for k, v in b.items())],
          ["Build options as reported", "; ".join(f"{k}: {v.get('build', '–')}" for k, v in b.items())],
          ["Build preset", setup.get("preset", "–")],
          ["ESP-IDF", meta.get("esp_idf", "–")],
          ["Host", f"{meta['host'].get('os')} · {meta['host'].get('cpu')}"],
          ["Host toolchain", f"{meta['host'].get('gcc')} · {meta['host'].get('cmake')} · {meta['host'].get('openssl')} · "
                             f"Python {meta['host'].get('python')}"],
          ["Simulator build", "tests/host bench_opal_default and bench_opal_noseen, -O2"]]
    envr = [["Placement", setup.get("placement", "–")],
            ["Channel", setup.get("channel", "–")],
            ["RF environment", setup.get("rf_environment", "–")],
            ["Received signal (after the run)", "; ".join(nb_lines) if nb_lines else "–"],
            ["Run started / finished (UTC)", f"{env.get('started_utc', '–')} / {env.get('finished_utc', '–')}"]]
    if meta.get("wifi_scan_2g4"):
        ch = defaultdict(int)
        for l in meta["wifi_scan_2g4"].splitlines():
            p = l.split(":")
            if p and p[0].isdigit() and int(p[0]) <= 14:
                ch[int(p[0])] += 1
        envr.append(["Other 2.4 GHz networks seen by the host", ", ".join(f"ch {k}: {v}" for k, v in sorted(ch.items())) or "none"])

    hw_figs = "\n".join(f for kind, f in figs if kind == "hw")
    sim_figs = "\n".join(f for kind, f in figs if kind == "sim")

    def tile(label, value, sub):
        return f'<div class="tile"><span class="tl">{esc(label)}</span><span class="tv">{esc(value)}</span><span class="ts">{esc(sub)}</span></div>'

    tiles = "".join([
        tile("Discovery after reboot", fmt(summary.get("hw_reboot_discovery_ms_median"), "ms", 0), "hardware, median"),
        tile("Unicast to ACK, 16 B", fmt((summary.get("hw_unicast_ack_ms_median") or {}).get("A->B 16B"), "ms"), "hardware, median, A → B"),
        tile("Best goodput", fmt(summary.get("hw_goodput_mbps_max"), "Mb/s", 1), "hardware, 1440 B frames"),
        tile("Encounter, Imax 1 s", fmt(summary.get("sim_encounter_ms_median_imax1000"), "ms"), "simulation, median"),
        tile("Join a group of 23", fmt(summary.get("sim_join_ms_median_n23"), "ms", 0), "simulation, median"),
    ])

    findings = setup.get("findings", [])
    procedure = setup.get("procedure", [])
    limitations = setup.get("limitations", [])

    fw = sorted({v.get("firmware", "").split()[0] for v in b.values() if v.get("firmware")})
    page = TEMPLATE.format(
        run=esc(run), commit=esc(", ".join(fw) or git.get("describe", "")), tiles=tiles,
        findings="".join(f"<li>{f}</li>" for f in findings),
        boards=table(["", "board", "chip (reported)", "USB id", "OPAL address", "antenna"], [board_row("A"), board_row("B")]),
        sw=table(["", ""], sw), env=table(["", ""], envr),
        procedure="".join(f"<li>{p}</li>" for p in procedure),
        limitations="".join(f"<li>{p}</li>" for p in limitations),
        hw_figs=hw_figs, hw_table=hw_table, sim_figs=sim_figs, sim_table=sim_table, cmp=cmp_table,
        rawfiles=" · ".join(f'<a href="raw/{esc(f)}">{esc(f)}</a>' for f in sorted(os.listdir(os.path.join(d, "raw")))),
        css=CSS, js=JS)
    open(os.path.join(d, "report.html"), "w").write(page)
    print("wrote", os.path.join(d, "report.html"))


CSS = """
:root{color-scheme:light;--page:#f9f9f9;--surface:#fff;--ink:#191919;--ink2:#666;--grid:#e7e7e7;--axis:#c2c2c2;
--s1:#257de0;--s2:#f47230;--ring:#fff;--border:rgba(11,11,11,.10)}
@media (prefers-color-scheme:dark){:root{color-scheme:dark;--page:#0b0b0b;--surface:#191919;--ink:#efefef;--ink2:#9c9c9c;
--grid:#303030;--axis:#474747;--s1:#338ced;--s2:#e76624;--ring:#191919;--border:rgba(255,255,255,.10)}}
*{box-sizing:border-box}
body{margin:0;background:var(--page);color:var(--ink);font:15px/1.55 system-ui,-apple-system,"Segoe UI",sans-serif}
main{max-width:880px;margin:0 auto;padding:40px 24px 80px}
header h1{font-size:26px;margin:0 0 4px;font-weight:650;letter-spacing:-.01em}
header p{margin:0;color:var(--ink2)}
h2{font-size:19px;margin:44px 0 6px;font-weight:620}
h2+p.lead{margin-top:0;color:var(--ink2)}
h3{font-size:15px;margin:22px 0 6px;font-weight:620}
a{color:var(--s1)}
.tiles{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px;margin:24px 0 8px}
.tile{background:var(--surface);border:1px solid var(--border);border-radius:10px;padding:12px 14px;display:flex;flex-direction:column}
.tl{font-size:12.5px;color:var(--ink2)}.tv{font-size:24px;font-weight:620;margin:2px 0}.ts{font-size:12px;color:var(--ink2)}
ul.findings li{margin:4px 0}
figure{margin:22px 0;background:var(--surface);border:1px solid var(--border);border-radius:12px;padding:16px 16px 10px}
figcaption{display:flex;flex-direction:column;margin-bottom:6px}
figcaption b{font-weight:620}figcaption span{font-size:13px;color:var(--ink2)}
.legend{display:flex;flex-wrap:wrap;gap:16px;font-size:13px;color:var(--ink2);margin:4px 0 2px}
.legend span{display:inline-flex;align-items:center;gap:6px}
.key{display:inline-block;width:14px;height:0;border-top:2px solid}
.key.s1{border-color:var(--s1)}.key.s2{border-color:var(--s2)}.key.ref{border-top:1.5px dashed var(--ink2)}
.plot{position:relative}
svg{width:100%;height:auto;display:block;overflow:visible}
.grid{stroke:var(--grid);stroke-width:1}.axis{stroke:var(--axis);stroke-width:1}
.tick{fill:var(--ink2);font-size:11.5px;font-variant-numeric:tabular-nums}
.axlab{fill:var(--ink2);font-size:12px}
.dlabel{fill:var(--ink);font-size:12px}.dlabel.sec{fill:var(--ink2)}
.ln{stroke-width:2;stroke-linejoin:round;stroke-linecap:round}
.s1.ln,.s1.range{stroke:var(--s1)}.s2.ln,.s2.range{stroke:var(--s2)}
.range{stroke-width:6;stroke-linecap:round;opacity:.35}
.dot{stroke:var(--ring);stroke-width:2}.s1.dot{fill:var(--s1)}.s2.dot{fill:var(--s2)}
.wash{stroke:none;opacity:.10}.s1.wash{fill:var(--s1)}.s2.wash{fill:var(--s2)}
.refline,.ref,.boundtick{stroke:var(--ink2);stroke-width:1.5;stroke-dasharray:6 4;fill:none}
.refcurve{stroke:var(--ink2);stroke-width:1.5}
.maxtick{stroke:var(--ink2);stroke-width:1.5}
.cross{stroke:var(--axis);stroke-width:1}
.hit{fill:transparent;cursor:default;outline:none}
.hit:focus-visible{stroke:var(--ink2);stroke-width:1}
.tip{position:absolute;pointer-events:none;background:var(--surface);color:var(--ink);border:1px solid var(--border);
border-radius:8px;padding:6px 9px;font-size:12.5px;box-shadow:0 4px 14px rgba(0,0,0,.12);max-width:300px;z-index:5;display:none}
p.note{font-size:13px;color:var(--ink2);margin:6px 2px}
details{margin:4px 2px 4px}summary{cursor:pointer;font-size:13px;color:var(--ink2)}
table{border-collapse:collapse;width:100%;font-size:13px;margin:8px 0}
th,td{text-align:left;padding:5px 8px;border-bottom:1px solid var(--grid);vertical-align:top}
th{font-weight:600;color:var(--ink2)}td{font-variant-numeric:tabular-nums}
.methods table td:first-child{color:var(--ink2);width:30%}
ol li,ul li{margin:3px 0}
pre{overflow-x:auto;background:var(--surface);border:1px solid var(--border);border-radius:8px;padding:10px 12px;font-size:12.5px}
footer{margin-top:48px;font-size:13px;color:var(--ink2)}
"""

JS = """
document.querySelectorAll('.plot').forEach(function(plot){
  var tip=document.createElement('div');tip.className='tip';plot.appendChild(tip);
  var svg=plot.querySelector('svg'),cross=svg.querySelector('.cross');
  function show(el,ev){
    tip.textContent=el.getAttribute('data-tip');tip.style.display='block';
    var pr=plot.getBoundingClientRect(),x,y;
    if(ev&&ev.clientX!==undefined){x=ev.clientX-pr.left;y=ev.clientY-pr.top;}
    else{var r=el.getBoundingClientRect();x=r.left-pr.left+r.width/2;y=r.top-pr.top;}
    var tw=tip.offsetWidth;tip.style.left=Math.max(0,Math.min(pr.width-tw,x+14))+'px';tip.style.top=Math.max(0,y-40)+'px';
    var dx=el.getAttribute('data-x');
    if(dx&&cross){cross.setAttribute('x1',dx);cross.setAttribute('x2',dx);cross.setAttribute('visibility','visible');}
  }
  function hide(){tip.style.display='none';if(cross)cross.setAttribute('visibility','hidden');}
  svg.querySelectorAll('.hit').forEach(function(el){
    el.addEventListener('pointermove',function(e){show(el,e);});
    el.addEventListener('focus',function(){show(el);});
    el.addEventListener('pointerleave',hide);el.addEventListener('blur',hide);
  });
});
"""

TEMPLATE = """<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OPAL benchmark {run}</title><style>{css}</style></head>
<body><main>
<header><h1>OPAL benchmark · {run}</h1>
<p>Firmware {commit} · one ESP32-S3 and one ESP32-C6 on the stock Wi-Fi PHY, plus the host simulator</p></header>
<div class="tiles">{tiles}</div>

<h2>Findings</h2>
<ul class="findings">{findings}</ul>

<h2>Hardware</h2>
<p class="lead">Two boards, A and B, each driven over its USB console by <code>tools/hw_bench.py</code>.</p>
{hw_figs}
<h3>Other measurements</h3>
{hw_table}

<h2>Simulation</h2>
<p class="lead">The same protocol core, compiled for the host and run in <code>tests/host/sim.c</code>: ideal MAC (1 ms per frame,
no collisions, no backoff), independent per-receiver loss, simulated 1 ms clock.</p>
{sim_figs}
<h3>Neighbour loss detection</h3>
{sim_table}

<h2>Compared with earlier runs</h2>
<p class="lead">Headline numbers from every run in <code>bench/</code> that has a <code>summary.json</code>.</p>
{cmp}

<section class="methods">
<h2>Method</h2>
<h3>Hardware</h3>
{boards}
<h3>Software</h3>
{sw}
<h3>Environment</h3>
{env}
<h3>Procedure</h3>
<ol>{procedure}</ol>
<h3>Limitations</h3>
<ul>{limitations}</ul>
<h3>Reproduce</h3>
<pre>git checkout {commit}
cd firmware/opal_node &amp;&amp; idf.py --preset s3 -p PORT_A flash &amp;&amp; idf.py --preset c6 -p PORT_B flash &amp;&amp; cd ../..
cmake -S tests/host -B tests/host/build -DCMAKE_BUILD_TYPE=Release &amp;&amp; cmake --build tests/host/build
mkdir -p bench/NEW/raw
tests/host/build/bench_opal_noseen bench/NEW/raw noseen &amp;&amp; tests/host/build/bench_opal_default bench/NEW/raw default
. $IDF_PATH/export.sh &amp;&amp; python3 tools/hw_bench.py bench/NEW/raw PORT_A PORT_B
cp bench/{run}/setup.json bench/NEW/   # then edit it
python3 tools/bench_report.py collect bench/NEW &amp;&amp; python3 tools/bench_report.py report bench/NEW</pre>
<h3>Raw data</h3>
<p>{rawfiles} · <a href="meta.json">meta.json</a> · <a href="setup.json">setup.json</a> · <a href="summary.json">summary.json</a></p>
</section>
<footer>Generated by tools/bench_report.py from the files above. Percentiles use linear interpolation.</footer>
</main><script>{js}</script></body></html>
"""

if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("collect", "report"):
        sys.exit(__doc__)
    (collect if sys.argv[1] == "collect" else report)(sys.argv[2])
