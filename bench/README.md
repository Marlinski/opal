# Benchmarks

One directory per run, `YYYY-MM-DD[-label]/`, so the protocol's evolution can be followed run by run.
The rules every run follows are in `AGENTS.md` (section *Benchmarks and experiments*).

| File | What it is | Written by |
|---|---|---|
| `report.html` | The report: findings, figures with table views, method, comparison with earlier runs | `tools/bench_report.py report` (simulator and radio runs), `tools/ip_report.py` (IP), `tools/tx_report.py` (transmit power) |
| `raw/sim_*.csv` | Simulator measurements, one row per run | `tests/host/bench_opal_{default,noseen}` |
| `raw/hw_*.csv` | Hardware measurements, one row per sample | `tools/hw_bench.py` |
| `raw/hw_env*.json` | What the boards reported: chip, firmware commit, build options, neighbour table | `tools/hw_bench.py` |
| `meta.json` | Host, toolchain, ESP-IDF version, git state, Wi-Fi scan | `tools/bench_report.py collect` |
| `setup.json` | What no script knows: boards, placement, environment, procedure, limitations, findings | by hand |
| `summary.json` | Headline numbers, compared across runs by every later report | `tools/bench_report.py report` |

## New run

```sh
git status                      # commit first: the firmware embeds `git describe`
cd firmware/opal_node && idf.py --preset s3 -p PORT_A flash && idf.py --preset c6 -p PORT_B flash && cd ../..
cmake -S tests/host -B tests/host/build && cmake --build tests/host/build
D=bench/$(date +%F); mkdir -p $D/raw
tests/host/build/bench_opal_noseen $D/raw noseen && tests/host/build/bench_opal_default $D/raw default
. ~/esp/esp-idf-v6.1.1/export.sh && python3 tools/hw_bench.py $D/raw PORT_A PORT_B
cp bench/2026-12-22/setup.json $D/  # then update boards, placement, findings
python3 tools/bench_report.py collect $D && python3 tools/bench_report.py report $D
```

## Runs

| Run | Firmware | What changed |
|---|---|---|
| [2026-12-22](2026-12-22/report.html) | 41164d0 | First run: v1 on one ESP32-S3 and one ESP32-C6; found and fixed lost transmit confirms |
| [2026-12-23-ip](2026-12-23-ip/report.html) | aeabc3d + diff | IP over OPAL between two ESP32-C6, each behind its own opald: ping, TCP (iperf3), netcat; found and fixed the HCI overflow (data credits) |
| [2026-12-26-txpower](2026-12-26-txpower/report.html) | aeabc3d + diff | Three new ESP32-S3: delivery at 20, 14 and 10 dBm, side by side and 1 m apart; 20 dBm kept as the default; first-run losses not reproduced |
