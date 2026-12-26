#!/usr/bin/env python3
"""Report for a transmit-power run: python3 tools/tx_report.py bench/DIR (reads setup.json and raw/)."""
import ast, html, json, os, sys

D = sys.argv[1]
setup = json.load(open(os.path.join(D, "setup.json")))
here = os.path.dirname(os.path.abspath(__file__))
# same look as the IP report: take its stylesheet and hover script
src = ast.parse(open(os.path.join(here, "ip_report.py")).read())
consts = {t.id: ast.literal_eval(n.value) for n in src.body if isinstance(n, ast.Assign)
          for t in n.targets if isinstance(t, ast.Name) and t.id in ("CSS", "JS")}
CSS, JS = consts["CSS"], consts["JS"]
esc = html.escape
CLASSES = [("unicast_86dd_100", "unicast 100 B"), ("unicast_86dd_1440", "unicast 1440 B"),
           ("unicast_88b5_1440", "unicast 1440 B, 0x88B5"), ("group_0800_100", "group 100 B"),
           ("group_0800_1440", "group 1440 B")]

runs = []
for r in setup["runs"]:
    d = json.load(open(os.path.join(D, r["file"])))
    if "runs" in d:
        d = next(x for x in d["runs"] if x["run"] == r["run"])
    runs.append((r, d))


def label(r):
    return f"{r['run']} · {r['dbm']} dBm · {r['placement']} · {r['tx']}→{r['rx']}"


# ---- dot plot: delivered out of 50, per run, for the two full-size classes
W, ROW, L, R, T = 820, 34, 300, 40, 26
H = T + ROW * len(runs) + 34
x = lambda v: L + (W - L - R) * v / 50
svg = [f'<svg viewBox="0 0 {W} {H}" role="img" aria-label="Frames delivered out of 50, per run">']
for v in range(0, 51, 10):
    svg.append(f'<line class="grid" x1="{x(v):.1f}" x2="{x(v):.1f}" y1="{T-10}" y2="{H-30}"/>'
               f'<text class="tick" x="{x(v):.1f}" y="{H-14}" text-anchor="middle">{v}</text>')
svg.append(f'<text class="axlab" x="{x(25):.1f}" y="{H}" text-anchor="middle">frames delivered out of 50</text>')
for i, (r, d) in enumerate(runs):
    y = T + ROW * i + ROW / 2
    svg.append(f'<text class="tick" x="{L-12}" y="{y+4:.1f}" text-anchor="end">{esc(label(r))}</text>')
    u, g = d["unicast_86dd_1440"]["delivered"], d["group_0800_1440"]["delivered"]
    svg.append(f'<line class="axis" x1="{x(min(u,g)):.1f}" x2="{x(max(u,g)):.1f}" y1="{y:.1f}" y2="{y:.1f}"/>')
    for cls, v, name, key, dy in (("s1", u, "unicast 1440 B (retransmitted)", "unicast_86dd_1440", -5),
                                  ("s2", g, "group 1440 B (sent once)", "group_0800_1440", 5)):
        ms = d[key].get("ms_median")
        yy = y + (dy if u == g else 0)  # equal values: one above the other, not hidden
        tip = f"Run {r['run']}, {name}: {v}/50" + (f", median {ms} ms" if ms else "")
        svg.append(f'<circle class="{cls} dot" cx="{x(v):.1f}" cy="{yy:.1f}" r="6"/>'
                   f'<rect class="hit" tabindex="0" x="{x(v)-11:.1f}" y="{yy-11:.1f}" width="22" height="22" data-tip="{esc(tip)}"/>')
svg.append('</svg>')
legend = ('<div class="legend"><span><i class="key s1" style="border-top-width:6px;border-radius:3px"></i>unicast 1440 B, '
          'acknowledged and retransmitted</span><span><i class="key s2" style="border-top-width:6px;border-radius:3px">'
          '</i>group 1440 B, sent once</span></div>')


def table(head, rows):
    h = "".join(f"<th>{esc(c)}</th>" for c in head)
    b = "".join("<tr>" + "".join(f"<td>{c}</td>" for c in row) + "</tr>" for row in rows)
    return f"<table><thead><tr>{h}</tr></thead><tbody>{b}</tbody></table>"


deliv = table(["Run", "Power", "Placement", "Pair"] + [c[1] for c in CLASSES],
              [[str(r["run"]), f"{r['dbm']} dBm", esc(r["placement"]), f"{r['tx']}→{r['rx']}"] +
               [f"{d[k]['delivered']}/50" for k, _ in CLASSES] for r, d in runs])
lat = table(["Run"] + [c[1] for c in CLASSES],
            [[str(r["run"])] + [("—" if d[k].get("ms_median") is None else f"{d[k]['ms_median']:.1f}"
                                 + (f" <span class='ts'>(p90 {d[k]['ms_p90']:.0f})</span>" if d[k].get("ms_p90") else ""))
                                for k, _ in CLASSES] for r, d in runs])

summary = {"date": setup["date"], "kind": "txpower",
           "runs": [{"run": r["run"], "dbm": r["dbm"], "placement": r["placement"], "pair": f"{r['tx']}-{r['rx']}",
                     **{k: d[k]["delivered"] for k, _ in CLASSES}} for r, d in runs],
           "default_tx_power_dbm": 20}
json.dump(summary, open(os.path.join(D, "summary.json"), "w"), indent=1)

tiles = "".join(f'<div class="tile"><span class="tl">{esc(a)}</span><span class="tv">{esc(b)}</span><span class="ts">{esc(c)}</span></div>'
                for a, b, c in [("Default power", "20 dBm", "100 mW, kept"),
                                ("Unicast 1440 B, saved runs", "200/200", "runs 4 to 7"),
                                ("Group 1440 B at 20 dBm", "46 and 50/50", "close, and 1 m"),
                                ("Run 1 (side by side)", "0/50", "unicast 1440 B; not reproduced")])
li = lambda xs: "".join(f"<li>{x}</li>" for x in xs)
b = setup["boards"]
boards = table(["Label", "Board", "USB serial", "Antenna"], [[k, esc(v["board"]), v["usb_id"], esc(v["antenna"])] for k, v in b.items()])
page = f"""<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OPAL benchmark {esc(setup['date'])}: transmit power</title><style>@@CSS@@</style></head><body><main>
<header><h1>Transmit power on the new ESP32-S3 boards</h1><p>{esc(setup['date'])} · {esc(setup['subtitle'])}</p></header>
<div class="tiles">{tiles}</div>
<h2>Question</h2><p>{esc(setup['question'])}</p>
<h2>Findings</h2><ul class="findings">{li(setup['findings'])}</ul>
<figure><figcaption><b>Full-size frames delivered, per run</b><span>50 sent per class and run. Unicast is retransmitted by the radio until acknowledged; group frames are sent once, so they show the raw frame loss.</span></figcaption>
{legend}<div class="plot">{''.join(svg)}</div>
<details><summary>Table view: every class</summary>{deliv}</details></figure>
<h2>Latency</h2><p class="lead">Median host-to-host latency in ms (90th percentile in brackets where recorded), through both USB links.</p>{lat}
<h2>Setup</h2><div class="methods">{table(["", ""], [["Firmware", esc(setup['firmware'])], ["Configuration", esc(setup['preset'])], ["Tools", esc(setup['tools'])], ["Placement", esc(setup['placement'])], ["Channel", esc(setup['channel'])], ["RF environment", esc(setup['rf_environment'])]])}</div>
{boards}
<h2>Method</h2><ol>{li(setup['method'])}</ol>
<h2>Limitations</h2><ul>{li(setup['limitations'])}</ul>
<h2>Reproduce</h2><pre>{esc(setup['reproduce'])}</pre>
<footer>Raw data in <code>raw/</code>; summary in <code>summary.json</code>; generated by <code>tools/tx_report.py</code>.</footer>
</main><script>@@JS@@</script></body></html>"""
open(os.path.join(D, "report.html"), "w").write(page.replace("@@CSS@@", CSS).replace("@@JS@@", JS))
print("wrote", os.path.join(D, "report.html"))
