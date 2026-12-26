#!/usr/bin/env python3
"""Report for an IP over OPAL run (tools/ip_netns_test.sh).

  python3 tools/ip_report.py bench/DIR      reads DIR/raw and DIR/setup.json, writes DIR/summary.json and DIR/report.html
"""
import html, json, os, re, statistics, sys

D = sys.argv[1]
R = os.path.join(D, "raw")
meta = json.load(open(os.path.join(R, "meta.json")))
setup = json.load(open(os.path.join(D, "setup.json")))
esc = html.escape


def pct(v, q):
    v = sorted(v)
    k = (len(v) - 1) * q
    f = int(k)
    return v[f] + (v[min(f + 1, len(v) - 1)] - v[f]) * (k - f)


def ping(name):
    t = open(os.path.join(R, name)).read()
    rtt = {int(m.group(1)): float(m.group(2)) for m in re.finditer(r"icmp_seq=(\d+) .*time=([\d.]+) ms", t)}
    m = re.search(r"(\d+) packets transmitted, (\d+) received", t)
    return {"rtt": rtt, "sent": int(m.group(1)), "recv": int(m.group(2))}


P = {k: ping(f) for k, f in [("v6_56", "ping6_56.txt"), ("v6_1392", "ping6_1392.txt"), ("v4_56", "ping4_56.txt"),
                             ("v4_1412", "ping4_1412.txt"), ("ll_56", "ping6_linklocal.txt")]}


def iperf(name, reverse):
    d = json.load(open(os.path.join(R, name)))
    if d.get("error"):
        return {"error": d["error"]}
    # the receiver's view: the server for A->B, the client for -R
    if reverse:
        per_s = [i["sum"]["bits_per_second"] / 1e6 for i in d["intervals"]]
    else:  # iperf3 3.21 gives the server's side as text
        per_s = []
        for m in re.finditer(r"\]\s+([\d.]+)-([\d.]+)\s+sec\s+[\d.]+ \w?Bytes\s+([\d.]+) (\w)bits/sec\s*$",
                             d.get("server_output_text", ""), re.M):
            a, b = float(m.group(1)), float(m.group(2))
            if b - a > 0.9 and b - a < 1.1:
                per_s.append(float(m.group(3)) * {"K": 1e-3, "M": 1, "G": 1e3}.get(m.group(4), 1e-6))
    e = d["end"]
    return {"mbps": e["sum_received"]["bits_per_second"] / 1e6, "retrans": e["sum_sent"].get("retransmits"),
            "per_s": per_s, "stalled_s": sum(1 for x in per_s if x < 0.05)}


T = {}
for r in (1, 2, 3):
    T[f"A→B run {r}"] = iperf(f"iperf_tcp_AtoB_run{r}.json", False)
    T[f"B→A run {r}"] = iperf(f"iperf_tcp_BtoA_run{r}.json", True)
T["A→B IPv4"] = iperf("iperf_tcp4_AtoB.json", False)
summ = open(os.path.join(R, "summary.txt")).read()
nc = re.search(r"nc_1MiB_s ([\d.]+) sha_match (\w+)", summ)
resolved = float(re.search(r"neighbour_resolved_s ([\d.]+)", summ).group(1))
stats = {}
for n in ("A", "B"):
    try:
        stats[n] = dict(zip(*[iter(open(os.path.join(R, f"stats_{n}.txt")).read().split())] * 2))
    except OSError:
        pass

tcp = [v["mbps"] for k, v in T.items() if "mbps" in v and "IPv4" not in k]
summary = {
    "ip_ping6_rtt_ms_median": {"56B": round(statistics.median(P["v6_56"]["rtt"].values()), 2),
                              "1392B": round(statistics.median(P["v6_1392"]["rtt"].values()), 2)},
    "ip_ping_loss": {k: 1 - v["recv"] / v["sent"] for k, v in P.items()},
    "ip_tcp_mbps_median": round(statistics.median(tcp), 3),
    "ip_tcp_mbps_range": [round(min(tcp), 3), round(max(tcp), 3)],
    "ip_nc_1MiB_s": float(nc.group(1)),
    "ip_nc_sha_match": nc.group(2) == "yes",
}
json.dump(summary, open(os.path.join(D, "summary.json"), "w"), indent=2)

CSS = '\n:root{color-scheme:light;--page:#f9f9f9;--surface:#fff;--ink:#191919;--ink2:#666;--grid:#e7e7e7;--axis:#c2c2c2;\n--s1:#257de0;--s2:#f47230;--ring:#fff;--border:rgba(11,11,11,.10)}\n@media (prefers-color-scheme:dark){:root{color-scheme:dark;--page:#0b0b0b;--surface:#191919;--ink:#efefef;--ink2:#9c9c9c;\n--grid:#303030;--axis:#474747;--s1:#338ced;--s2:#e76624;--ring:#191919;--border:rgba(255,255,255,.10)}}\n*{box-sizing:border-box}\nbody{margin:0;background:var(--page);color:var(--ink);font:15px/1.55 system-ui,-apple-system,"Segoe UI",sans-serif}\nmain{max-width:880px;margin:0 auto;padding:40px 24px 80px}\nheader h1{font-size:26px;margin:0 0 4px;font-weight:650;letter-spacing:-.01em}\nheader p{margin:0;color:var(--ink2)}\nh2{font-size:19px;margin:44px 0 6px;font-weight:620}\nh2+p.lead{margin-top:0;color:var(--ink2)}\nh3{font-size:15px;margin:22px 0 6px;font-weight:620}\na{color:var(--s1)}\n.tiles{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px;margin:24px 0 8px}\n.tile{background:var(--surface);border:1px solid var(--border);border-radius:10px;padding:12px 14px;display:flex;flex-direction:column}\n.tl{font-size:12.5px;color:var(--ink2)}.tv{font-size:24px;font-weight:620;margin:2px 0}.ts{font-size:12px;color:var(--ink2)}\nul.findings li{margin:4px 0}\nfigure{margin:22px 0;background:var(--surface);border:1px solid var(--border);border-radius:12px;padding:16px 16px 10px}\nfigcaption{display:flex;flex-direction:column;margin-bottom:6px}\nfigcaption b{font-weight:620}figcaption span{font-size:13px;color:var(--ink2)}\n.legend{display:flex;flex-wrap:wrap;gap:16px;font-size:13px;color:var(--ink2);margin:4px 0 2px}\n.legend span{display:inline-flex;align-items:center;gap:6px}\n.key{display:inline-block;width:14px;height:0;border-top:2px solid}\n.key.s1{border-color:var(--s1)}.key.s2{border-color:var(--s2)}.key.ref{border-top:1.5px dashed var(--ink2)}\n.plot{position:relative}\nsvg{width:100%;height:auto;display:block;overflow:visible}\n.grid{stroke:var(--grid);stroke-width:1}.axis{stroke:var(--axis);stroke-width:1}\n.tick{fill:var(--ink2);font-size:11.5px;font-variant-numeric:tabular-nums}\n.axlab{fill:var(--ink2);font-size:12px}\n.dlabel{fill:var(--ink);font-size:12px}.dlabel.sec{fill:var(--ink2)}\n.ln{stroke-width:2;stroke-linejoin:round;stroke-linecap:round}\n.s1.ln,.s1.range{stroke:var(--s1)}.s2.ln,.s2.range{stroke:var(--s2)}\n.range{stroke-width:6;stroke-linecap:round;opacity:.35}\n.dot{stroke:var(--ring);stroke-width:2}.s1.dot{fill:var(--s1)}.s2.dot{fill:var(--s2)}\n.wash{stroke:none;opacity:.10}.s1.wash{fill:var(--s1)}.s2.wash{fill:var(--s2)}\n.refline,.ref,.boundtick{stroke:var(--ink2);stroke-width:1.5;stroke-dasharray:6 4;fill:none}\n.refcurve{stroke:var(--ink2);stroke-width:1.5}\n.maxtick{stroke:var(--ink2);stroke-width:1.5}\n.cross{stroke:var(--axis);stroke-width:1}\n.hit{fill:transparent;cursor:default;outline:none}\n.hit:focus-visible{stroke:var(--ink2);stroke-width:1}\n.tip{position:absolute;pointer-events:none;background:var(--surface);color:var(--ink);border:1px solid var(--border);\nborder-radius:8px;padding:6px 9px;font-size:12.5px;box-shadow:0 4px 14px rgba(0,0,0,.12);max-width:300px;z-index:5;display:none}\np.note{font-size:13px;color:var(--ink2);margin:6px 2px}\ndetails{margin:4px 2px 4px}summary{cursor:pointer;font-size:13px;color:var(--ink2)}\ntable{border-collapse:collapse;width:100%;font-size:13px;margin:8px 0}\nth,td{text-align:left;padding:5px 8px;border-bottom:1px solid var(--grid);vertical-align:top}\nth{font-weight:600;color:var(--ink2)}td{font-variant-numeric:tabular-nums}\n.methods table td:first-child{color:var(--ink2);width:30%}\nol li,ul li{margin:3px 0}\npre{overflow-x:auto;background:var(--surface);border:1px solid var(--border);border-radius:8px;padding:10px 12px;font-size:12.5px}\nfooter{margin-top:48px;font-size:13px;color:var(--ink2)}\n'
JS = "\ndocument.querySelectorAll('.plot').forEach(function(plot){\n  var tip=document.createElement('div');tip.className='tip';plot.appendChild(tip);\n  var svg=plot.querySelector('svg'),cross=svg.querySelector('.cross');\n  function show(el,ev){\n    tip.textContent=el.getAttribute('data-tip');tip.style.display='block';\n    var pr=plot.getBoundingClientRect(),x,y;\n    if(ev&&ev.clientX!==undefined){x=ev.clientX-pr.left;y=ev.clientY-pr.top;}\n    else{var r=el.getBoundingClientRect();x=r.left-pr.left+r.width/2;y=r.top-pr.top;}\n    var tw=tip.offsetWidth;tip.style.left=Math.max(0,Math.min(pr.width-tw,x+14))+'px';tip.style.top=Math.max(0,y-40)+'px';\n    var dx=el.getAttribute('data-x');\n    if(dx&&cross){cross.setAttribute('x1',dx);cross.setAttribute('x2',dx);cross.setAttribute('visibility','visible');}\n  }\n  function hide(){tip.style.display='none';if(cross)cross.setAttribute('visibility','hidden');}\n  svg.querySelectorAll('.hit').forEach(function(el){\n    el.addEventListener('pointermove',function(e){show(el,e);});\n    el.addEventListener('focus',function(){show(el);});\n    el.addEventListener('pointerleave',hide);el.addEventListener('blur',hide);\n  });\n});\n"

# ------------------------------------------------------------------ charts (inline SVG)
W, H, L, Rm, Tm, B = 820, 260, 52, 16, 14, 36


def axes(xmax, ymax, ystep, xlab, ylab, xstep):
    o = []
    for y in frange(0, ymax, ystep):
        py = Tm + (H - Tm - B) * (1 - y / ymax)
        o.append(f'<line class="grid" x1="{L}" x2="{W-Rm}" y1="{py:.1f}" y2="{py:.1f}"/>'
                 f'<text class="tick" x="{L-8}" y="{py+4:.1f}" text-anchor="end">{y:g}</text>')
    for x in frange(0, xmax, xstep):
        px = L + (W - L - Rm) * x / xmax
        o.append(f'<text class="tick" x="{px:.1f}" y="{H-B+18}" text-anchor="middle">{x:g}</text>')
    o.append(f'<line class="axis" x1="{L}" x2="{W-Rm}" y1="{H-B}" y2="{H-B}"/>')
    o.append(f'<text class="axlab" x="{(L+W-Rm)/2}" y="{H-4}" text-anchor="middle">{xlab}</text>')
    o.append(f'<text class="axlab" x="14" y="{(Tm+H-B)/2}" transform="rotate(-90 14 {(Tm+H-B)/2})" text-anchor="middle">{ylab}</text>')
    return o


def frange(a, b, s):
    v = a
    while v <= b + 1e-9:
        yield round(v, 6)
        v += s


def xy(x, y, xmax, ymax):
    return L + (W - L - Rm) * x / xmax, Tm + (H - Tm - B) * (1 - min(y, ymax) / ymax)


def chart_rtt():
    ymax, xmax = 30, 100
    o = axes(xmax, ymax, 5, "ping sequence number (one every 200 ms)", "round-trip time (ms)", 10)
    for key, cls, lab in (("v6_56", "s1", "56 B"), ("v6_1392", "s2", "1392 B (full 1440 B packet)")):
        r = P[key]["rtt"]
        pts = " ".join(f"{xy(s, r[s], xmax, ymax)[0]:.1f},{xy(s, r[s], xmax, ymax)[1]:.1f}" for s in sorted(r))
        o.append(f'<polyline class="{cls} ln" fill="none" points="{pts}"/>')
        px, py = xy(2, max(r[s] for s in sorted(r)[:8]), xmax, ymax)
        o.append(f'<text class="dlabel" x="{px:.1f}" y="{py-9:.1f}">{lab}</text>')
    o.append(f'<line class="cross" y1="{Tm}" y2="{H-B}" visibility="hidden"/>')
    for s in range(1, 101):
        px = xy(s, 0, xmax, ymax)[0]
        a, b = P["v6_56"]["rtt"].get(s), P["v6_1392"]["rtt"].get(s)
        tip = f"ping {s}: 56 B {a} ms · 1392 B {b} ms"
        o.append(f'<rect class="hit" x="{px-4:.1f}" y="{Tm}" width="8" height="{H-Tm-B}" data-x="{px:.1f}" data-tip="{esc(tip)}" tabindex="0"/>')
    return "".join(o)


def chart_tcp():
    ymax, xmax = 5, 15
    o = axes(xmax, ymax, 1, "seconds since the start of the run", "data received (MB, cumulative)", 1)
    for k, v in T.items():
        if "per_s" not in v or "IPv4" in k:
            continue
        cls = "s1" if k.startswith("A→B") else "s2"
        cum, pts = 0.0, [(0, 0.0)]
        for i, y in enumerate(v["per_s"]):
            cum += y / 8
            pts.append((i + 1, cum))
        o.append(f'<polyline class="{cls} ln" fill="none" points="' +
                 " ".join(f"{xy(x, y, xmax, ymax)[0]:.1f},{xy(x, y, xmax, ymax)[1]:.1f}" for x, y in pts) + '"/>')
        for x, y in pts[1:]:
            px, py = xy(x, y, xmax, ymax)
            o.append(f'<circle class="hit" cx="{px:.1f}" cy="{py:.1f}" r="7" data-tip="{esc(k)}, {x} s: {y:.2f} MB received" tabindex="0"/>')
    return "".join(o)


def fig(title, sub, legend, svg):
    lg = "".join(f'<span><i class="key {c}"></i>{esc(t)}</span>' for c, t in legend)
    return (f'<figure><figcaption><b>{title}</b><span>{sub}</span></figcaption>'
            f'<div class="legend">{lg}</div><div class="plot"><svg viewBox="0 0 {W} {H}" role="img" aria-label="{esc(title)}">{svg}</svg></div></figure>')


def table(head, rows):
    h = "".join(f"<th>{esc(x)}</th>" for x in head)
    b = "".join("<tr>" + "".join(f"<td>{x}</td>" for x in r) + "</tr>" for r in rows)
    return f"<table><thead><tr>{h}</tr></thead><tbody>{b}</tbody></table>"


def tile(l, v, s):
    return f'<div class="tile"><span class="tl">{l}</span><span class="tv">{v}</span><span class="ts">{s}</span></div>'


ping_rows = []
for k, lab in (("v6_56", "IPv6 ULA, 56 B"), ("v6_1392", "IPv6 ULA, 1392 B"), ("v4_56", "IPv4, 56 B"),
               ("v4_1412", "IPv4, 1412 B, DF set"), ("ll_56", "IPv6 link-local, 56 B")):
    v = list(P[k]["rtt"].values())
    ping_rows.append([lab, f'{P[k]["recv"]}/{P[k]["sent"]}', f"{statistics.median(v):.2f}", f"{pct(v, .9):.2f}",
                      f"{min(v):.2f}", f"{max(v):.2f}"])
tcp_rows = []
for k, v in T.items():
    if "error" in v:
        tcp_rows.append([k, "error: " + esc(v["error"]), "", ""])
    else:
        tcp_rows.append([k, f'{v["mbps"]:.2f}', str(v["retrans"]), str(v["stalled_s"])])

m = meta
hw = setup["boards"]
board_rows = [[n, esc(hw[n]["board"]), f'{m["board_"+n]["chip"]} rev {m["board_"+n]["rev"]}', hw[n]["usb_id"],
               m["board_" + n]["addr"], esc(hw[n]["antenna"])] for n in ("A", "B")]
sw_rows = [["Repository", f'{esc(m["git"])} (diff from HEAD, SHA-256 prefix {m["git_diff_sha256"]})'],
           ["Firmware reported by the boards", f'A: {esc(m["board_A"]["firmware"])}, {m["board_A"]["partition"]}, HCI api {m["board_A"]["api"]}, {m["board_A"]["credits"]} data credits; B: {esc(m["board_B"]["firmware"])}, {m["board_B"]["partition"]}'],
           ["Host", f'{esc(m["kernel"])}, {esc(m["cpu"])}'],
           ["Tools", f'{esc(m["rustc"])}; {esc(m["iperf3"])}; {esc(m["ncat"])}; {esc(m["ping"])}'],
           ["Build", esc(setup["preset"])]]
env_rows = [["Placement", esc(setup["placement"])], ["Channel", esc(setup["channel"])], ["Radio environment", esc(setup["rf_environment"])]]
st_rows = [[n] + [s.get(k, "") for k in ("tx_unicast", "tx_group", "rx", "drop_no_route", "drop_spoofed", "drop_filtered")]
           for n, s in stats.items()]
raw = " · ".join(f'<a href="raw/{f}">{f}</a>' for f in sorted(os.listdir(R)))

s6 = summary["ip_ping6_rtt_ms_median"]
page = f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OPAL benchmark {esc(setup['date'])}: IP over OPAL</title><style>@@CSS@@</style></head>
<body><main>
<header><h1>IP over OPAL · {esc(setup['date'])}</h1>
<p>{esc(setup['subtitle'])}</p></header>
<div class="tiles">{tile("Ping RTT, 56 B", f"{s6['56B']:.1f} ms", "IPv6, median of 100")}{tile("Ping RTT, full packet", f"{s6['1392B']:.1f} ms", "1440 B IPv6, median of 100")}{tile("Ping loss", f"{sum(v['sent']-v['recv'] for v in P.values())}", f"of {sum(v['sent'] for v in P.values())} pings")}{tile("TCP goodput", f"{summary['ip_tcp_mbps_median']:.2f} Mb/s", f"median of 6 runs, {summary['ip_tcp_mbps_range'][0]:.2f}–{summary['ip_tcp_mbps_range'][1]:.2f}")}{tile("1 MiB with netcat", f"{summary['ip_nc_1MiB_s']:.2f} s", "checksum " + ("matches" if summary['ip_nc_sha_match'] else "differs"))}</div>

<h2>Findings</h2>
<ul class="findings">{''.join(f'<li>{x}</li>' for x in setup['findings'])}</ul>

<h2>Latency</h2>
<p class="lead">ping from A's namespace to B's addresses, 100 echo requests at 5 per second for each size.</p>
{fig("Round-trip time of every ping, IPv6", "Each round trip crosses USB and the radio twice: host → A → radio → B → host and back.", [("s1", "56 B payload"), ("s2", "1392 B payload, a full 1440 B packet")], chart_rtt())}
{table(["test", "received", "median (ms)", "p90 (ms)", "min", "max"], ping_rows)}

<h2>TCP</h2>
<p class="lead">iperf3, one TCP connection, 15 s per run, three runs in each direction over IPv6 and one over IPv4. Goodput as the receiver counts it.</p>
{fig("Data received over time, every run", "A flat stretch is a stall: TCP waits for a retransmission timeout after losing a burst. Steps are iperf's 128 KB reads.", [("s1", "A → B, runs 1–3"), ("s2", "B → A, runs 1–3")], chart_tcp())}
{table(["run", "goodput (Mb/s)", "TCP retransmissions", "seconds below 50 kb/s"], tcp_rows)}
<p class="note">Neighbour resolved {resolved*1000:.0f} ms after the two opald started (both dongles were already beaconing).</p>

<h2>opald counters</h2>
{table(["node", "tx unicast", "tx group", "rx", "dropped: no route", "dropped: source not the sender's", "dropped: filtered"], st_rows)}

<section class="methods">
<h2>Method</h2>
<h3>Hardware</h3>
{table(["", "board", "chip (reported)", "USB id", "OPAL address", "antenna"], board_rows)}
<h3>Software</h3>
{table(["", ""], sw_rows)}
<h3>Environment</h3>
{table(["", ""], env_rows)}
<h3>Procedure</h3>
<ol>{''.join(f'<li>{x}</li>' for x in setup['procedure'])}</ol>
<h3>Limitations</h3>
<ul>{''.join(f'<li>{x}</li>' for x in setup['limitations'])}</ul>
<h3>Reproduce</h3>
<pre>{esc(setup['reproduce'])}</pre>
<h3>Raw data</h3>
<p>{raw}</p>
</section>
<footer>Generated by tools/ip_report.py from the files above. Percentiles use linear interpolation.</footer>
</main><script>@@JS@@</script></body></html>
"""
page = page.replace("@@CSS@@", CSS).replace("@@JS@@", JS)
open(os.path.join(D, "report.html"), "w").write(page)
print("wrote", os.path.join(D, "report.html"))
