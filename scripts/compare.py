"""Run the canonical suite inside cf_run.sh with NEED_BENCH=1.

Set BASELINE to an earlier guillotine-c-bench binary to time it in the same
container. Each row then ends with the baseline median, and the baseline must
return the same gas and output.
"""

import json
import math
import os
import re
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
    count = "sample_count" if engine == "guillotine" else "samples"
    if (not isinstance(row, dict) or row.get("engine") != engine or row.get("mode") != mode
            or row.get("status") != "ok" or type(row.get(count)) is not int
            or row[count] != int(samples) or row[count] <= 0
            or not isinstance(row.get("workload"), str) or not row["workload"]
            or type(row.get("success")) is not bool
            or type(row.get("gas_used")) is not int or row["gas_used"] < 0
            or not isinstance(row.get("output_hex"), str)
            or not re.fullmatch(r"0x(?:[a-fA-F0-9]{2})*", row["output_hex"])
            or type(row.get("median_ns")) not in (int, float)
            or not 0 < row["median_ns"] < math.inf):
        raise ValueError(f"invalid {engine} result for {path.name} {mode}: {row}")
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
    if failed:
        return failed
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
