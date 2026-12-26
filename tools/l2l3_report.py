#!/usr/bin/env python3
"""Report for an L2 versus L3 run: python3 tools/l2l3_report.py bench/DIR
Reads setup.json and every raw/*/runs.jsonl; writes report.html and summary.json."""
import ast, glob, html, json, os, statistics, sys

D = sys.argv[1]
setup = json.load(open(os.path.join(D, "setup.json")))
here = os.path.dirname(os.path.abspath(__file__))
src = ast.parse(open(os.path.join(here, "ip_report.py")).read())
consts = {t.id: ast.literal_eval(n.value) for n in src.body if isinstance(n, ast.Assign)
          for t in n.targets if isinstance(t, ast.Name) and t.id in ("CSS", "JS")}
# a third series (validated slot 3, aqua), and a diamond marker for TCP
CSS = consts["CSS"].replace("--s2:#f47230;", "--s2:#f47230;--s3:#00b894;").replace(
    "--s2:#e76624;", "--s2:#e76624;--s3:#00a888;") + """
.key.s3{border-color:var(--s3)}.s3.ln,.s3.range{stroke:var(--s3)}.s3.dot{fill:var(--s3)}
.panel-title{fill:var(--ink);font-size:13px;font-weight:600}
.bar{stroke:none}.s1.bar{fill:var(--s1)}.s2.bar{fill:var(--s2)}.s3.bar{fill:var(--s3)}
.vlabel{fill:var(--ink);font-size:11.5px;font-variant-numeric:tabular-nums}
"""
JS = consts["JS"]
esc = html.escape

recs = []
for f in sorted(glob.glob(os.path.join(D, "raw", "*", "runs.jsonl"))):
    recs += [json.loads(l) for l in open(f) if l.strip()]
LINKS = setup["links"]  # [{"key": "A->B", "name": "...", "dir": "raw subdir"}]


def link_of(r, f=None):
    return r["link"]


def vals(link, layer, size):
    return [r["kbps"] / 1000 for r in recs if r["link"] == link and r["layer"] == layer and r["size"] == size]


def med(v):
    return statistics.median(v) if v else None


SIZES = sorted({r["size"] for r in recs if r["layer"] in ("L2", "UDP")})
LAYERS = [("L2", "s1", "L2 unicast (no IP)"), ("UDP", "s2", "UDP over IPv6"), ("TCP", "s3", "TCP over IPv6")]

# ---------------------------------------------------------------- figure 1: goodput vs frame size, one panel per link
panels = [l for l in LINKS if sum(1 for s in SIZES if vals(l["key"], "L2", s)) > 1]  # links measured across sizes
PW, PH, PL, PR, PT, PB = 820, 250, 58, 24, 34, 46
ymax = max(max(vals(l["key"], ly, s) or [0]) for l in panels for ly, _, _ in LAYERS for s in SIZES + [1440]) * 1.12
ymax = max(1.0, round(ymax + 0.25, 1))
ticks = [i * 0.5 for i in range(int(ymax / 0.5) + 1)]
fig1 = []
for li, l in enumerate(panels):
    last = li == len(panels) - 1
    H = PH if last else PH - 22
    x = lambda s: PL + (PW - PL - PR) * (s - 0) / 1500
    y = lambda v: PT + (PH - PT - PB) * (1 - v / ymax)
    g = [f'<svg viewBox="0 0 {PW} {H}" role="img" aria-label="Goodput against frame size, {esc(l["name"])}">']
    g.append(f'<text class="panel-title" x="{PL}" y="16">{esc(l["name"])}</text>')
    for t in ticks:
        g.append(f'<line class="grid" x1="{PL}" x2="{PW-PR}" y1="{y(t):.1f}" y2="{y(t):.1f}"/>'
                 f'<text class="tick" x="{PL-8}" y="{y(t)+4:.1f}" text-anchor="end">{t:g}</text>')
    for s in SIZES:
        g.append(f'<text class="tick" x="{x(s):.1f}" y="{PH-PB+18}" text-anchor="middle">{s}</text>')
    g.append(f'<line class="axis" x1="{PL}" x2="{PW-PR}" y1="{y(0):.1f}" y2="{y(0):.1f}"/>')
    if last:
        g.append(f'<text class="axlab" x="{(PL+PW-PR)/2:.0f}" y="{H-8}" text-anchor="middle">frame size, bytes of OPAL payload (L2 data, or the whole IPv6 packet)</text>')
    g.append(f'<text class="axlab" transform="translate(14,{(PT+H-PB)/2:.0f}) rotate(-90)" text-anchor="middle">goodput, Mb/s</text>')
    g.append(f'<line class="cross" x1="0" x2="0" y1="{PT}" y2="{PH-PB}" visibility="hidden"/>')
    for layer, cls, nm in LAYERS[:2]:
        pts = [(s, med(vals(l["key"], layer, s)), vals(l["key"], layer, s)) for s in SIZES if vals(l["key"], layer, s)]
        if len(pts) > 1:
            g.append(f'<polyline class="{cls} ln" fill="none" points="' + " ".join(f"{x(s):.1f},{y(m):.1f}" for s, m, _ in pts) + '"/>')
        for s, m, v in pts:
            if max(v) - min(v) > 0.01:
                g.append(f'<line class="{cls} range" x1="{x(s):.1f}" x2="{x(s):.1f}" y1="{y(min(v)):.1f}" y2="{y(max(v)):.1f}"/>')
            g.append(f'<circle class="{cls} dot" cx="{x(s):.1f}" cy="{y(m):.1f}" r="4.5"/>')
            pl = s if layer == "L2" else s - 48
            tip = f"{nm}, {s} B frame ({pl} B payload): {m:.2f} Mb/s median of {len(v)} (range {min(v):.2f}–{max(v):.2f})"
            g.append(f'<rect class="hit" tabindex="0" x="{x(s)-14:.1f}" y="{y(m)-14:.1f}" width="28" height="28" data-x="{x(s):.1f}" data-tip="{esc(tip)}"/>')
    tv = vals(l["key"], "TCP", 1440)
    if tv:
        m = med(tv)
        cx, cy = x(1440) + 16, y(m)
        g.append(f'<line class="s3 range" x1="{cx:.1f}" x2="{cx:.1f}" y1="{y(min(tv)):.1f}" y2="{y(max(tv)):.1f}"/>')
        g.append(f'<rect class="s3 dot" x="{cx-5:.1f}" y="{cy-5:.1f}" width="10" height="10" transform="rotate(45 {cx:.1f} {cy:.1f})"/>')
        tip = f"TCP over IPv6 (1440 B packets, MSS chosen by the kernel): {m:.2f} Mb/s median of {len(tv)} (range {min(tv):.2f}–{max(tv):.2f})"
        g.append(f'<rect class="hit" tabindex="0" x="{cx-14:.1f}" y="{cy-14:.1f}" width="28" height="28" data-tip="{esc(tip)}"/>')
    g.append('</svg>')
    fig1.append('<div class="plot">' + "".join(g) + '</div>')
legend1 = ('<div class="legend">' + "".join(
    f'<span><i class="key {c}" style="border-top-width:{"3" if c != "s3" else "6"}px"></i>{esc(n)}</span>' for _, c, n in LAYERS) + '</div>')

# ---------------------------------------------------------------- figure 2: share of L2 kept by UDP and TCP, full frames
rows2 = []
for l in LINKS:
    l2 = med(vals(l["key"], "L2", 1440))
    if not l2:
        continue
    u, t = med(vals(l["key"], "UDP", 1440)), med(vals(l["key"], "TCP", 1440))
    rows2.append((l, l2, u, t))
W2, RH, L2X, R2, T2 = 820, 58, 210, 60, 18
H2 = T2 + RH * len(rows2) + 40
x2 = lambda p: L2X + (W2 - L2X - R2) * p / 110
fig2 = [f'<svg viewBox="0 0 {W2} {H2}" role="img" aria-label="Share of L2 goodput kept by UDP and TCP, per link">']
for p in range(0, 101, 20):
    fig2.append(f'<line class="grid" x1="{x2(p):.1f}" x2="{x2(p):.1f}" y1="{T2-6}" y2="{H2-34}"/>'
                f'<text class="tick" x="{x2(p):.1f}" y="{H2-18}" text-anchor="middle">{p}%</text>')
hdr = 1392 / 1440 * 100
fig2.append(f'<line class="refline" x1="{x2(hdr):.1f}" x2="{x2(hdr):.1f}" y1="{T2-10}" y2="{H2-34}"/>'
            f'<text class="tick" x="{x2(hdr)+6:.1f}" y="{T2-2}">headers alone: {hdr:.1f}%</text>')
fig2.append(f'<text class="axlab" x="{x2(50):.1f}" y="{H2}" text-anchor="middle">goodput as a share of L2 goodput on the same link, full frames</text>')
for i, (l, l2, u, t) in enumerate(rows2):
    yc = T2 + RH * i + RH / 2
    fig2.append(f'<text class="tick" x="{L2X-12}" y="{yc+4:.1f}" text-anchor="end">{esc(l["name"])}</text>')
    for k, (v, cls, nm) in enumerate(((u, "s2", "UDP"), (t, "s3", "TCP"))):
        if v is None:
            continue
        p = v / l2 * 100
        yy = yc - 9 + k * 18
        fig2.append(f'<rect class="{cls} bar" x="{L2X}" y="{yy-6:.1f}" width="{max(0, x2(p)-L2X-2):.1f}" height="12" rx="4"/>'
                    f'<text class="vlabel" x="{max(x2(p), x2(hdr) if abs(p-hdr) < 4 else 0)+6:.1f}" y="{yy+4:.1f}">{p:.0f}%</text>')
        tip = f"{l['name']}: {nm} {v:.2f} Mb/s against L2 {l2:.2f} Mb/s, {p:.1f}%"
        fig2.append(f'<rect class="hit" tabindex="0" x="{L2X}" y="{yy-9:.1f}" width="{x2(p)-L2X+40:.1f}" height="18" data-tip="{esc(tip)}"/>')
fig2.append('</svg>')
legend2 = ('<div class="legend"><span><i class="key s2" style="border-top-width:8px;border-radius:3px"></i>UDP / L2</span>'
           '<span><i class="key s3" style="border-top-width:8px;border-radius:3px"></i>TCP / L2</span>'
           '<span><i class="key ref"></i>limit set by the 48 header bytes (IPv6 + UDP)</span></div>')


W3, H3, L3, R3, T3, B3 = 820, 300, 58, 150, 20, 46
x3 = lambda sz: L3 + (W3 - L3 - R3) * sz / 1500
y3 = lambda p: T3 + (H3 - T3 - B3) * (1 - p / 100)
fig3 = [f'<svg viewBox="0 0 {W3} {H3}" role="img" aria-label="UDP goodput as a share of L2, against frame size, with the limit set by headers">']
for p in range(0, 101, 20):
    fig3.append(f'<line class="grid" x1="{L3}" x2="{W3-R3}" y1="{y3(p):.1f}" y2="{y3(p):.1f}"/>'
                f'<text class="tick" x="{L3-8}" y="{y3(p)+4:.1f}" text-anchor="end">{p}%</text>')
for sz in SIZES:
    fig3.append(f'<text class="tick" x="{x3(sz):.1f}" y="{H3-B3+18}" text-anchor="middle">{sz}</text>')
fig3.append(f'<line class="axis" x1="{L3}" x2="{W3-R3}" y1="{y3(0):.1f}" y2="{y3(0):.1f}"/>')
curve = " ".join(f"{x3(sz):.1f},{y3((sz-48)/sz*100):.1f}" for sz in range(120, 1441, 10))
fig3.append(f'<polyline class="refline" points="{curve}"/>')
fig3.append(f'<text class="tick" x="{x3(700):.1f}" y="{y3(84):.1f}">headers only: (S − 48) / S</text>')
fig3.append(f'<text class="axlab" x="{(L3+W3-R3)/2:.0f}" y="{H3-8}" text-anchor="middle">frame size S, bytes</text>')
fig3.append(f'<text class="axlab" transform="translate(14,{(T3+H3-B3)/2:.0f}) rotate(-90)" text-anchor="middle">UDP goodput / L2 goodput</text>')
sweep = [l for l in panels]
for k, l in enumerate(sweep):
    for sz in SIZES:
        a, u = med(vals(l["key"], "L2", sz)), med(vals(l["key"], "UDP", sz))
        if not (a and u):
            continue
        p = u / a * 100
        cx = x3(sz) + (k - (len(sweep) - 1) / 2) * 9
        fig3.append(f'<circle class="s2 dot" cx="{cx:.1f}" cy="{y3(p):.1f}" r="4.5"/>')
        tip = f"{l['name']}, {sz} B: UDP {u:.2f} / L2 {a:.2f} Mb/s = {p:.1f}% (headers alone allow {(sz-48)/sz*100:.1f}%)"
        fig3.append(f'<rect class="hit" tabindex="0" x="{cx-7:.1f}" y="{y3(p)-12:.1f}" width="14" height="24" data-tip="{esc(tip)}"/>')
fig3.append('</svg>')
legend3 = ('<div class="legend"><span><i class="key s2" style="border-top-width:8px;border-radius:4px;width:8px"></i>UDP / L2, one dot per link (hover for which)</span>'
           '<span><i class="key ref"></i>what the 48 header bytes alone would leave</span></div>')


def table(head, rows):
    h = "".join(f"<th>{esc(c)}</th>" for c in head)
    b = "".join("<tr>" + "".join(f"<td>{c}</td>" for c in row) + "</tr>" for row in rows)
    return f"<table><thead><tr>{h}</tr></thead><tbody>{b}</tbody></table>"


def fmt(v):
    if not v:
        return "—"
    return f"{med(v):.2f} <span class='ts'>({min(v):.2f}–{max(v):.2f})</span>"


tab1 = table(["Link", "Layer"] + [f"{s} B" for s in SIZES],
             [[esc(l["name"]), ly] + [fmt(vals(l["key"], ly, s)) for s in SIZES]
              for l in LINKS for ly in ("L2", "UDP") if any(vals(l["key"], ly, s) for s in SIZES)])
tab2 = table(["Link", "L2 1440 B", "UDP 1392 B", "TCP", "UDP / L2", "TCP / L2"],
             [[esc(l["name"]), f"{l2:.2f}", f"{u:.2f}" if u else "—", f"{t:.2f}" if t else "—",
               f"{u/l2*100:.0f}%" if u else "—", f"{t/l2*100:.0f}%" if t else "—"] for l, l2, u, t in rows2])

summary = {"date": setup["date"], "kind": "l2l3",
           "full_frame_mbps": {l["key"]: {"L2": round(l2, 3), "UDP": round(u, 3) if u else None,
                                          "TCP": round(t, 3) if t else None} for l, l2, u, t in rows2},
           "by_size_mbps": {l["key"]: {ly: {str(s): round(med(vals(l["key"], ly, s)), 3) for s in SIZES if vals(l["key"], ly, s)}
                                       for ly in ("L2", "UDP")} for l in LINKS}}
json.dump(summary, open(os.path.join(D, "summary.json"), "w"), indent=1)

tiles = "".join(f'<div class="tile"><span class="tl">{esc(a)}</span><span class="tv">{esc(b)}</span><span class="ts">{esc(c)}</span></div>'
                for a, b, c in setup["tiles"])
li = lambda xs: "".join(f"<li>{x}</li>" for x in xs)
boards = table(["Label", "Board", "USB serial", "Role"], [[k, esc(v["board"]), v["usb_id"], esc(v["role"])] for k, v in setup["boards"].items()])
page = f"""<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OPAL benchmark {esc(setup['date'])}: L2 against L3</title><style>@@CSS@@</style></head><body><main>
<header><h1>{esc(setup['title'])}</h1><p>{esc(setup['date'])} · {esc(setup['subtitle'])}</p></header>
<div class="tiles">{tiles}</div>
<h2>Question</h2><p>{esc(setup['question'])}</p>
<h2>Findings</h2><ul class="findings">{li(setup['findings'])}</ul>
<figure><figcaption><b>Goodput against frame size, per link</b><span>Application bytes per second. Dots: median of {setup['runs_per_point']} runs; bars: their range. A frame of S bytes carries S bytes of L2 data, or a UDP datagram of S − 48 bytes. TCP (diamond) uses full-size packets.</span></figcaption>
{legend1}{''.join(fig1)}
<details><summary>Table view: goodput in Mb/s, median (range)</summary>{tab1}</details></figure>
<figure><figcaption><b>The IP cost is the header, and it shrinks with the frame</b><span>Each dot is one link's median UDP goodput divided by its median L2 goodput at that frame size.</span></figcaption>
{legend3}<div class="plot">{''.join(fig3)}</div></figure>
<figure><figcaption><b>What IP keeps of the link</b><span>Full-size frames. The dashed line is what UDP would keep if the header bytes were the only cost.</span></figcaption>
{legend2}<div class="plot">{''.join(fig2)}</div>
<details><summary>Table view</summary>{tab2}</details></figure>
<h2>Setup</h2><div class="methods">{table(["", ""], [[esc(k), esc(v)] for k, v in setup['setup'].items()])}</div>
{boards}
<h2>Method</h2><ol>{li(setup['method'])}</ol>
<h2>Limitations</h2><ul>{li(setup['limitations'])}</ul>
<h2>Reproduce</h2><pre>{esc(setup['reproduce'])}</pre>
<footer>Raw data in <code>raw/</code> (one JSON line per run in each link's <code>runs.jsonl</code>, iperf3 output alongside); summary in <code>summary.json</code>; generated by <code>tools/l2l3_report.py</code>.</footer>
</main><script>@@JS@@</script></body></html>"""
open(os.path.join(D, "report.html"), "w").write(page.replace("@@CSS@@", CSS).replace("@@JS@@", JS))
print("wrote", os.path.join(D, "report.html"))
