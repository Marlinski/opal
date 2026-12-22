# Notes for AI coding agents

- **Commits and pull requests:** do not add any `Co-Authored-By` trailer or other AI attribution line
  (no "Generated with ..." footer either). Commit messages contain only the change description.

## Benchmarks and experiments

Every benchmark or experiment must be reproducible by someone else from what is committed. A result
without its method is not a result.

- **Where:** one directory per run, `bench/YYYY-MM-DD[-label]/`, holding:
  - `raw/`: the raw measurements (CSV, one row per sample), never only aggregates;
  - `meta.json`: the machine-readable description of the run (below);
  - `report.html`: the formatted report, generated from `raw/` and `meta.json` by a committed script
    (`tools/bench_report.py`), never edited by hand.
- **Describe the experimental protocol in every report**, in a methods section:
  - hardware: boards, chip type and revision, USB ids, antennas, placement and distance between nodes;
  - firmware: commit (and whether the tree was dirty), build preset and the Kconfig options that matter
    (features, PHY rate, TX power, Trickle parameters);
  - software: ESP-IDF version, host compiler and OS, versions of the tools used;
  - environment: channel, RF surroundings (other Wi-Fi networks, office or shielded), date;
  - procedure, step by step, as run by the script;
  - number of runs, random seeds, warm-up and settle times;
  - for each quantity: what is measured, between which two events, and on which clock (chip timer,
    host clock, simulated time) with its resolution;
  - known limitations and biases of the measurement.
- **Simulation and hardware are reported separately** and labelled as such. Simulated numbers never stand
  in for measurements.
- **Report distributions, not just means:** medians and percentiles, with n.
- **Prefer charts that carry the information clearly**, with a table view of the same data. No padding
  in the text.
- **Compare with earlier runs** when the same measurement exists, so the protocol's evolution can be
  followed.
