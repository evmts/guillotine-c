"""Run the canonical suite inside cf_run.sh with NEED_BENCH=1.

Set BASELINE to an earlier guillotine-c-bench binary to time it in the same
container. Each row then ends with the baseline median, and the baseline must
return the same gas and output.
"""

import json
import os
from pathlib import Path
import statistics
import subprocess
import sys


def run(binary, engine, path, mode):
    samples = os.getenv("SAMPLES", "3")
    args = [binary, "--workload", path, "--engine", engine, "--mode", mode,
            "--warmup", os.getenv("WARMUP", "1"), "--min-samples", samples,
            "--max-samples", samples, "--target-ms", "0"]
    row = json.loads(subprocess.check_output(args))
    if row["engine"] != engine or row["mode"] != mode or row["status"] != "ok":
        raise ValueError(row)
    if engine == "guillotine-c" and row["samples"] != int(samples):
        raise ValueError("unexpected sample count")
    return row


KEYS = ("workload", "success", "gas_used", "output_hex")


def compare(files, mode):
    baseline = os.getenv("BASELINE")
    ratios, gains = [], []
    failed = 0
    for path in files:
        a = run("/tmp/bins/guillotine-compare", "guillotine", path, mode)
        old = run(baseline, "guillotine-c", path, mode) if baseline else None
        b = run("./build/guillotine-c-bench", "guillotine-c", path, mode)
        diff = [k for k in KEYS if a[k] != b[k]]
        if old:
            diff += ["baseline_" + k for k in KEYS if old[k] != b[k]]
            gains.append(old["median_ns"] / b["median_ns"])
        failed += bool(diff)
        ratios.append(a["median_ns"] / b["median_ns"])
        print(mode, b["workload"], a["gas_used"], b["gas_used"],
              int(a["median_ns"]), int(b["median_ns"]),
              ",".join(diff) or "PASS",
              int(old["median_ns"]) if old else "", flush=True)
    print(mode, "median speed ratio", statistics.median(ratios))
    if gains:
        print(mode, "median speedup over baseline", statistics.median(gains))
    return failed


if __name__ == "__main__":
    files = [f for f in sorted(Path("/tmp/workloads").glob("[!.]*.json"))
             if "tx" in json.loads(f.read_bytes())]
    if len(files) != 45:
        sys.exit(f"expected 45 workloads, found {len(files)}")
    modes = sys.argv[1:] or ["warm", "cold"]
    failed = sum(compare(files, mode) for mode in modes)
    print("mismatches", failed)
    sys.exit(bool(failed))
