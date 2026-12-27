#!/usr/bin/env python3
"""Report for an L2 rate run: python3 tools/l2rate_report.py bench/DIR
Reads setup.json and raw/runs.jsonl (written by tools/l2rate_bench.py); writes report.html and summary.json."""
import ast, html, json, os, statistics, sys

D = sys.argv[1]
setup = json.load(open(os.path.join(D, "setup.json")))
here = os.path.dirname(os.path.abspath(__file__))
src = ast.parse(open(os.path.join(here, "ip_report.py")).read())
consts = {t.id: ast.literal_eval(n.value) for n in src.body if isinstance(n, ast.Assign)
          for t in n.targets if isinstance(t, ast.Name) and t.id in ("CSS", "JS")}
CSS = consts["CSS"].replace("--s2:#f47230;", "--s2:#f47230;--s3:#00b894;").replace(
    "--s2:#e76624;", "--s2:#e76624;--s3:#00a888;") + """
.key.s3{border-color:var(--s3)}.s3.ln,.s3.range{stroke:var(--s3)}.s3.dot{fill:var(--s3)}
.bar{stroke:none}.s1.bar{fill:var(--s1)}.s2.bar{fill:var(--s2)}.s3.bar{fill:var(--s3)}
.vlabel{fill:var(--ink);font-size:11.5px;font-variant-numeric:tabular-nums}
.grp{fill:var(--ink);font-size:12.5px}.sub{fill:var(--muted,#777);font-size:11px}
"""
JS = consts["JS"]
esc = html.escape
R = [json.loads(l) for l in open(os.path.join(D, "raw", "runs.jsonl")) if l.strip()]
med = lambda v: statistics.median(v) if v else None


def sel(series, **kw):
    return [r for r in R if r["series"] == series and all(r.get(k) == v for k, v in kw.items())]


def mb(rs, key="rx_kbps"):
    return [r[key] / 1000 for r in rs]


def table(head, rows):
    h = "".join(f"<th>{esc(c)}</th>" for c in head)
    b = "".join("<tr>" + "".join(f"<td>{c}</td>" for c in row) + "</tr>" for row in rows)
    return f"<table><thead><tr>{h}</tr></thead><tbody>{b}</tbody></table>"


def fmt(v, d=2):
    return "—" if not v else f"{med(v):.{d}f} <span class='ts'>({min(v):.{d}f}–{max(v):.{d}f})</span>"


def hbars(rows, series, xmax, xlabel, aria, label_w=170, unit="Mb/s", ref=None):
    """rows: [(label, sublabel, {cls: [values]})]; series: [(cls, name)]. One bar per series and row, median, with a range."""
    W, R_, T, RH = 820, 70, 14, 16 * len(series) + 22
    H = T + RH * len(rows) + 42
    x = lambda v: label_w + (W - label_w - R_) * v / xmax
    step = 2 if xmax <= 16 else 5
    g = [f'<svg viewBox="0 0 {W} {H}" role="img" aria-label="{esc(aria)}">']
    for t in range(0, int(xmax) + 1, step):
        g.append(f'<line class="grid" x1="{x(t):.1f}" x2="{x(t):.1f}" y1="{T-4}" y2="{H-36}"/>'
                 f'<text class="tick" x="{x(t):.1f}" y="{H-20}" text-anchor="middle">{t}</text>')
    if ref:
        v, txt = ref
        g.append(f'<line class="refline" x1="{x(v):.1f}" x2="{x(v):.1f}" y1="{T-8}" y2="{H-36}"/>'
                 f'<text class="tick" x="{x(v)+6:.1f}" y="{T+2}">{esc(txt)}</text>')
    g.append(f'<text class="axlab" x="{(label_w+W-R_)/2:.0f}" y="{H-2}" text-anchor="middle">{esc(xlabel)}</text>')
    for i, (lab, sub, vals) in enumerate(rows):
        y0 = T + RH * i + 10
        yc = y0 + 8 * len(series)
        g.append(f'<text class="grp" x="{label_w-12}" y="{yc+(0 if sub else 4):.1f}" text-anchor="end">{esc(lab)}</text>')
        if sub:
            g.append(f'<text class="sub" x="{label_w-12}" y="{yc+14:.1f}" text-anchor="end">{esc(sub)}</text>')
        for k, (cls, nm) in enumerate(series):
            v = vals.get(cls)
            if not v:
                continue
            m = med(v)
            yy = y0 + 16 * k + 2
            g.append(f'<rect class="{cls} bar" x="{label_w}" y="{yy:.1f}" width="{max(1, x(m)-label_w-2):.1f}" height="12" rx="4"/>')
            if max(v) - min(v) > 0.005 * xmax:
                g.append(f'<line class="axis" x1="{x(min(v)):.1f}" x2="{x(max(v)):.1f}" y1="{yy+6:.1f}" y2="{yy+6:.1f}"/>')
            g.append(f'<text class="vlabel" x="{max(x(m), x(max(v)))+6:.1f}" y="{yy+10:.1f}">{m:.2f}</text>')
            tip = f"{lab}, {nm}: {m:.2f} {unit} median of {len(v)} (range {min(v):.2f}–{max(v):.2f})"
            g.append(f'<rect class="hit" tabindex="0" x="{label_w}" y="{yy-2:.1f}" width="{x(max(v))-label_w+40:.1f}" height="16" data-tip="{esc(tip)}"/>')
    g.append('</svg>')
    return '<div class="plot">' + "".join(g) + '</div>'


def legend(items):
    return '<div class="legend">' + "".join(
        f'<span><i class="key {c}" style="border-top-width:8px;border-radius:3px"></i>{esc(n)}</span>' for c, n in items) + '</div>'


# ---------------------------------------------------------------- figure 1: fixed rates, 1 and 2 frames in flight
NOMINAL = {"6M": "6 Mb/s OFDM", "12M": "12 Mb/s OFDM", "24M": "24 Mb/s OFDM", "36M": "36 Mb/s OFDM",
           **{f"MCS{i}": f"{[6.5, 13, 19.5, 26, 39, 52, 58.5, 65][i]} Mb/s HT20" for i in range(8)}}
rates = []
for r in sel("fixed", dir="A->B"):
    if r["rate_name"] not in rates:
        rates.append(r["rate_name"])
auto1 = mb(sel("auto", dir="A->B", window=1))
auto2 = mb(sel("auto", dir="A->B", window=2))
rows1 = [(n, NOMINAL.get(n, ""), {"s1": mb(sel("fixed", dir="A->B", rate_name=n, window=1)),
                                  "s2": mb(sel("fixed", dir="A->B", rate_name=n, window=2))}) for n in rates]
rows1.append(("automatic", "per neighbour", {"s1": mb(sel("auto", dir="A->B", window=1)), "s2": auto2}))
xmax1 = max(max(v) for _, _, d in rows1 for v in d.values() if v) * 1.12
fig1 = hbars(rows1, [("s1", "1 frame in flight"), ("s2", "2 frames in flight")], max(14, round(xmax1)),
             "goodput at the receiver, Mb/s (1440 B frames)", "Goodput per PHY rate with one and two frames in flight")
leg1 = legend([("s1", "1 frame in flight (the default)"), ("s2", "2 frames in flight (locks up: see below)")])
tab1 = table(["PHY rate", "nominal", "1 in flight", "2 in flight", "first-attempt success, 2 in flight"],
             [[esc(n), esc(s), fmt(d["s1"]), fmt(d["s2"]),
               (lambda rs: f"{sum(r['attempts_per_rate'].get(n, [0, 0])[1] for r in rs) / max(1, sum(r['attempts_per_rate'].get(n, [0, 0])[0] for r in rs)) * 100:.1f}%" if n in NOMINAL else "—")(
                   sel("fixed", dir="A->B", rate_name=n, window=2))] for n, s, d in rows1])

# ---------------------------------------------------------------- figure 2: frames in flight
wins = sorted({r["window"] for r in sel("window")})
aw = sorted({r["window"] for r in sel("auto", dir="A->B")})
rows2 = [(f"{w} in flight", "", {"s1": mb(sel("window", window=w)), "s3": mb(sel("auto", dir="A->B", window=w))}) for w in wins]
fig2 = hbars(rows2, [("s1", "MCS3"), ("s3", "automatic")], 14, "goodput at the receiver, Mb/s",
             "Goodput against the number of frames in flight", label_w=120)
leg2 = legend([("s1", "fixed MCS3"), ("s3", "automatic rate")])

# ---------------------------------------------------------------- figure 3: USB against the radio
radio = auto1
usb = [("radio alone", "on-chip generator to on-chip counter", {"s1": radio}),
       ("dongle → host", "receiver hands frames over USB", {"s1": mb(sel("usb", path="dongle->host"), "kbps")}),
       ("host → dongle", "USB alone, no radio", {"s1": mb(sel("usb", path="host->dongle"), "kbps")}),
       ("host → host", "USB, radio, USB", {"s1": mb(sel("usb", path="host->host"), "kbps")})]
fig3 = hbars(usb, [("s1", "goodput")], 10, "goodput, Mb/s (1440 B frames, automatic rate, 1 in flight)",
             "Throughput with and without USB in the path", label_w=230)
d2h = sel("usb", path="dongle->host")
d2h_share = [r["raw"]["host_units"] / max(1, r["raw"]["sent"]) * 100 for r in d2h]

# ---------------------------------------------------------------- lockups: 1 against 2 frames in flight
LK = [json.loads(l) for l in open(os.path.join(D, "raw", "lockup", "runs.jsonl")) if l.strip()]
lock_rows = []
for w in (1, 2):
    rs = [r for r in LK if r["window"] == w]
    n = sum(r["sent"] for r in rs)
    k = sum(1 for r in rs if r["failed"])
    lock_rows.append([f"{w}", len(rs), f"{n:,}", sum(r["watchdog"] for r in rs), k,
                      f"1 per {n // k:,} frames" if k else "none seen"])
tab_lock = table(["frames in flight", "measurements", "frames sent", "lost confirmations (watchdog)", "lockups (controller reset)", "rate"], lock_rows)
LK2 = [json.loads(l) for l in open(os.path.join(D, "raw", "lockup2", "runs.jsonl")) if l.strip()]
lock2_rows = []
for ret in ("on", "off"):
    for hold in ("off", "on"):
        rs = [r for r in LK2 if r["retries"] == ret and r["hold"] == hold]
        n = sum(r["sent"] for r in rs)
        k = sum(1 for r in rs if r["failed"])
        lock2_rows.append([ret, hold, len(rs), f"{n:,}", k, f"1 per {n // k:,} frames" if k else "none seen"])
tab_lock2 = table(["retries at a lower rate", "rate change waits for an empty pipe", "measurements", "frames sent",
                   "lockups", "rate"], lock2_rows)
lockups_bench = sum(1 for r in R if r.get("attempts_needed", 1) > 1)

# ---------------------------------------------------------------- figure 4: AES-CCM per frame size
cr = sel("crypto")
CW, CH, CL, CR_, CT, CB = 820, 280, 64, 150, 16, 46
cmax = max(r["psa_enc_us"] for r in cr) * 1.1
cx = lambda n: CL + (CW - CL - CR_) * n / 1500
cy = lambda v: CT + (CH - CT - CB) * (1 - v / cmax)
f4 = [f'<svg viewBox="0 0 {CW} {CH}" role="img" aria-label="AES-CCM time per frame against frame size">']
for t in range(0, int(cmax) + 1, 200):
    f4.append(f'<line class="grid" x1="{CL}" x2="{CW-CR_}" y1="{cy(t):.1f}" y2="{cy(t):.1f}"/>'
              f'<text class="tick" x="{CL-8}" y="{cy(t)+4:.1f}" text-anchor="end">{t}</text>')
for r in cr:
    f4.append(f'<text class="tick" x="{cx(r["size"]):.1f}" y="{CH-CB+18}" text-anchor="middle">{r["size"]}</text>')
f4.append(f'<line class="axis" x1="{CL}" x2="{CW-CR_}" y1="{cy(0):.1f}" y2="{cy(0):.1f}"/>')
f4.append(f'<text class="axlab" x="{(CL+CW-CR_)/2:.0f}" y="{CH-8}" text-anchor="middle">frame size, bytes</text>')
f4.append(f'<text class="axlab" transform="translate(14,{(CT+CH-CB)/2:.0f}) rotate(-90)" text-anchor="middle">µs per frame</text>')
for key, cls, nm in (("psa_enc_us", "s2", "generic code (PSA), encrypt"), ("fast_enc_us", "s1", "AES hardware with DMA, encrypt"),
                     ("fast_dec_us", "s3", "AES hardware with DMA, decrypt")):
    pts = [(r["size"], r[key]) for r in cr]
    f4.append(f'<polyline class="{cls} ln" fill="none" points="' + " ".join(f"{cx(n):.1f},{cy(v):.1f}" for n, v in pts) + '"/>')
    for n, v in pts:
        f4.append(f'<circle class="{cls} dot" cx="{cx(n):.1f}" cy="{cy(v):.1f}" r="4.5"/>'
                  f'<rect class="hit" tabindex="0" x="{cx(n)-12:.1f}" y="{cy(v)-12:.1f}" width="24" height="24" data-tip="{esc(f"{nm}, {n} B: {v} µs (mean of 200)")}"/>')
    n, v = pts[-1]
    f4.append(f'<text class="tick" x="{cx(n)+10:.1f}" y="{cy(v)+(4 if cls != "s3" else 16):.1f}">{esc(nm.split(",")[0] if cls == "s2" else nm.replace("AES hardware with DMA, ", "hardware, "))}</text>')
f4.append('</svg>')
fig4 = '<div class="plot">' + "".join(f4) + '</div>'
leg4 = legend([("s2", "generic PSA code, encrypt"), ("s1", "AES hardware, encrypt"), ("s3", "AES hardware, decrypt")])
tab4 = table(["Frame", "PSA encrypt µs", "hardware encrypt µs", "hardware decrypt µs", "speed-up", "mismatches", "self-test failures"],
             [[r["size"], r["psa_enc_us"], r["fast_enc_us"], r["fast_dec_us"], f'{r["psa_enc_us"]/max(1,r["fast_enc_us"]):.1f}×',
               r["mismatches"], r["selftest_failures"]] for r in cr])

tab3 = table(["Path", "goodput Mb/s, median (range)"], [[esc(a + " — " + b), fmt(d["s1"])] for a, b, d in usb])
summary = {"date": setup["date"], "kind": "l2rate",
           "fixed_mbps": {n: {"w1": med(d["s1"]), "w2": med(d["s2"])} for n, _, d in rows1},
           "window_mcs3_mbps": {str(w): med(mb(sel("window", window=w))) for w in wins},
           "auto_mbps": {f"A->B w{w}": med(mb(sel("auto", dir="A->B", window=w))) for w in aw} |
                        {"B->A w1": med(mb(sel("auto", dir="B->A", window=1)))},
           "usb_mbps": {a: med(d["s1"]) for a, _, d in usb}, "lockups": lock_rows, "lockups_by_cause": lock2_rows, "dongle_to_host_delivered_pct": med(d2h_share),
           "ccm_us": {str(r["size"]): {"psa_enc": r["psa_enc_us"], "enc": r["fast_enc_us"], "dec": r["fast_dec_us"]} for r in cr}}
json.dump(summary, open(os.path.join(D, "summary.json"), "w"), indent=1)

tiles = "".join(f'<div class="tile"><span class="tl">{esc(a)}</span><span class="tv">{esc(b)}</span><span class="ts">{esc(c)}</span></div>'
                for a, b, c in setup["tiles"])
li = lambda xs: "".join(f"<li>{x}</li>" for x in xs)
page = f"""<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OPAL benchmark {esc(setup['date'])}: L2 rate</title><style>@@CSS@@</style></head><body><main>
<header><h1>{esc(setup['title'])}</h1><p>{esc(setup['date'])} · {esc(setup['subtitle'])}</p></header>
<div class="tiles">{tiles}</div>
<h2>Question</h2><p>{esc(setup['question'])}</p>
<h2>Findings</h2><ul class="findings">{li(setup['findings'])}</ul>
<figure><figcaption><b>Goodput per PHY rate</b><span>Frames generated and counted on the chips: no USB in the path. Bars: median of {setup['runs_per_point']} runs of 2 s; thin line: their range.</span></figcaption>
{leg1}{fig1}<details><summary>Table view: Mb/s, median (range)</summary>{tab1}</details></figure>
<figure><figcaption><b>Frames in flight: two is fastest, and not safe</b><span>With two outstanding, the next frame is ready when the radio frees; more only adds driver work. Measurements that hit a lockup were retried after the recovery ({lockups_bench} in this run).</span></figcaption>
{leg2}{fig2}</figure>
<figure><figcaption><b>Lockups: one against two frames in flight</b><span>The same mixed sequence (every fixed rate, then automatic, 2 s each), alternating the window, three rounds each (<code>tools/lockup_test.py</code>, <code>raw/lockup/</code>). A lockup: the sender's driver stops confirming and refuses frames; a Wi-Fi restart does not clear it, a controller reset does.</span></figcaption>
{tab_lock}</figure>
<figure><figcaption><b>What triggers it: not retries, not rate changes</b><span>Two frames in flight at 24M, MCS3 and automatic, 20 rounds of each combination (<code>raw/lockup2/</code>). With retries off and a fixed rate nothing about a frame ever changes, and it still locks up: the second frame in flight is the trigger.</span></figcaption>
{tab_lock2}</figure>
<figure><figcaption><b>USB is now the limit</b><span>The same radio link, with USB at one end, the other, or both. Dongle → host delivered {med(d2h_share):.0f}% of the frames the radio carried: the rest were dropped for lack of room towards the host.</span></figcaption>
{fig3}<details><summary>Table view</summary>{tab3}</details></figure>
<figure><figcaption><b>Encryption: from the generic code to the AES hardware</b><span>AES-CCM-128 with an 8-byte tag, as OPAL uses it, mean of 200 frames per size. The hardware path agrees with the generic one bit for bit.</span></figcaption>
{leg4}{fig4}<details><summary>Table view</summary>{tab4}</details></figure>
<h2>Setup</h2><div class="methods">{table(["", ""], [[esc(k), esc(v)] for k, v in setup['setup'].items()])}</div>
<h2>Method</h2><ol>{li(setup['method'])}</ol>
<h2>Limitations</h2><ul>{li(setup['limitations'])}</ul>
<h2>Reproduce</h2><pre>{esc(setup['reproduce'])}</pre>
<footer>Raw data in <code>raw/runs.jsonl</code> (one JSON line per measurement, with per-rate attempt counts), <code>raw/meta.json</code> and <code>raw/bench.log</code>; summary in <code>summary.json</code>; generated by <code>tools/l2rate_report.py</code>.</footer>
</main><script>@@JS@@</script></body></html>"""
open(os.path.join(D, "report.html"), "w").write(page.replace("@@CSS@@", CSS).replace("@@JS@@", JS))
print("wrote", os.path.join(D, "report.html"))
