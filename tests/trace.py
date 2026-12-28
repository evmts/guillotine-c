"""Canonical CLI checks. Run in cf_run.sh after building the benchmark."""
from collections import Counter
import json
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

BUILD = Path(os.getenv("BUILD_DIR", "build"))
BENCH = BUILD / "guillotine-c-bench"
CACHE = (BUILD / "CMakeCache.txt").read_text().splitlines()
TIER0 = "FORCE_TIER0:BOOL=ON" in CACHE
TIER1 = "FORCE_TIER1:BOOL=ON" in CACHE
COUNTERS = """wall_ns total_evm_ops total_dispatches tier0_ops tier1_ops
tier_promotions blocks_compiled compile_ns jumpdest_proofs sload_count sstore_count
tload_count tstore_count keccak_count call_count create_count log_count""".split()


def check(folder, code, child=None, *, file=False):
    workload = {"name": 'trace "test"', "hardfork": "OSAKA",
                "accounts": [{"address": "0x111", "code": "0x" + code}],
                "tx": {"caller": "0x123", "to": "0x111", "gas_limit": 1000000}}
    if child:
        workload["accounts"].append({"address": "0x222", "code": "0x" + child})
    path = folder / "work.json"
    path.write_text(json.dumps(workload))
    args = [BENCH, "--workload", path, "--engine", "guillotine-c"]

    def run(flag, mode):
        dest = folder / "out" if file else "-"
        out = subprocess.check_output([*args, "--mode", mode, flag, dest])
        if file:
            assert not out
            out = dest.read_bytes()
        return [json.loads(line) for line in out.splitlines()]

    *steps, summary = run("--trace", "warm")
    assert summary["summary"] and summary["steps"] == len(steps)
    assert summary["workload"] == workload["name"]
    assert summary["engine"] == "guillotine-c"
    assert re.fullmatch("0x([0-9a-f]{2})*", summary["output_hex"])
    for i, row in enumerate(steps):
        assert row["step"] == i and row["tier"] == 0 and row["depth"] >= 1
        assert 0 <= row["op"] <= 255 and row["opName"].isupper()
        for key in ("gas", "gasCost", "memSize", "pc", "refund"):
            assert type(row[key]) is int and row[key] >= 0
        for word in row["stack"]:
            assert re.fullmatch("0x(0|[1-9a-f][0-9a-f]*)", word)
    ops = Counter(step["opName"] for step in steps)
    for mode in ("cold", "warm"):
        profile, = run("--trace-profile", mode)
        assert profile["schema_version"] == 1 and profile["mode"] == mode
        for k in ("engine", "workload", "success", "gas_used", "output_hex"):
            assert profile[k] == summary[k], (k, profile, summary)
        for k in COUNTERS:
            assert type(profile[k]) is int and profile[k] >= 0
        assert profile["tier0_ops"] + profile["tier1_ops"] == len(steps)
        assert profile["total_evm_ops"] == len(steps)
        if TIER0 or len(code) > 2 * 49152:
            assert profile["tier0_ops"] == len(steps)
            assert not profile["blocks_compiled"] and not profile["top_fusions"]
        elif TIER1:
            assert profile["tier1_ops"] == len(steps)
        assert len(dict(profile["top_fusions"])) == len(profile["top_fusions"])
        for k in ("top_opcodes", "top_fusions", "top_trigrams"):
            rows = profile[k]
            assert all(isinstance(n, str) and type(v) is int and v > 0 for n, v in rows)
            assert rows == sorted(rows, key=lambda pair: -pair[1])
        assert dict(profile["top_opcodes"]) == ops
        assert isinstance(profile["precompile_calls"], dict)
    return steps, profile


def check_options():
    for args, expected in [
        (["--trace", "-", "--trace-profile", "-"], ["--trace and --trace-profile", "mutually exclusive"]),
        (["--trace", "-", "--trace", "-"], ["--trace", "only once"]),
        (["--mode"], ["--mode", "Missing value"]),
        (["--mode", "--warmup", "1"], ["--mode", "Missing value"]),
        (["--mode", "cool"], ["--mode", "cool", "cold or warm"]),
        (["--min-samples", "0"], ["--min-samples", "0"]),
        (["--max-samples", "2"], ["--min-samples 15", "--max-samples 2"]),
        (["--target-ms", "2O"], ["--target-ms", "2O"]),
        (["--trcae", "-"], ["--trcae", "Unknown option"]),
        (["--trcae"], ["--trcae", "Unknown option"]),
    ]:
        p = subprocess.run([BENCH, "--workload", "counter.json", *args],
                           capture_output=True, text=True)
        assert p.returncode == 2 and not p.stdout, p
        assert all(s in p.stderr.splitlines()[0] for s in expected), p.stderr
        assert "guillotine-c-bench --workload" in p.stderr, p.stderr


def admission(folder):
    work = {"name": "admission", "hardfork": "PRAGUE",
            "accounts": [{"address": "0x111", "code": "0x00"}],
            "tx": {"caller": "0x123", "to": "0x111", "input": "0x01"}}
    path = folder / "admission.json"
    tx = work["tx"]

    def run(mode="warm", flag=None, invalid=False):
        path.write_text(json.dumps(work))
        args = [BENCH, "--workload", path, "--mode", mode, "--warmup", "0",
                "--min-samples", "1", "--max-samples", "1", "--target-ms", "0"]
        if flag:
            args.extend([flag, "-"])
        p = subprocess.run(args, capture_output=True)
        if invalid:
            assert p.returncode == 2 and b"invalid workload" in p.stderr and not p.stdout
            return
        assert p.returncode == 0, p.stderr
        return json.loads(p.stdout.splitlines()[-1])

    for fork in ("PRAGUE", "OSAKA"):
        work["hardfork"] = fork
        for limit in (21015, 21016, 21039, 21040):
            tx["gas_limit"] = limit
            for flag in (None, "--trace", "--trace-profile"):
                row = run(flag=flag)
                assert row["success"] == (limit >= 21040) and row["gas_used"] == limit
                if flag:
                    assert row.get("steps", row.get("total_evm_ops")) == int(limit >= 21040)
    work["hardfork"] = "CANCUN"
    tx["gas_limit"] = 21016
    assert run()["success"]
    tx.pop("input")
    for limit in (0, 21000, (1 << 63) - 1, "0x7fffffffffffffff"):
        tx["gas_limit"] = limit
        row = run()
        assert row["success"] == bool(limit) and row["gas_used"] == (21000 if limit else 0)
    for bad in (-1, 1.5, True, None, {}, 1 << 63, (1 << 64) - 1,
                "0xffffffffffffffff", "0x1" + "0"*64, "0x", "bad gas"):
        tx["gas_limit"] = bad
        run(invalid=True)
    tx["gas_limit"] = 30000
    work["block"] = {"coinbase": "0x0"}
    tx["access_list"] = [{"address": "0x222"}]
    for obj, key in ((tx, "caller"), (tx, "to"), (work["accounts"][0], "address"),
                     (tx["access_list"][0], "address"),
                     (work["block"], "coinbase")):
        old = obj[key]
        obj[key] = hex(1 << 160)
        run(invalid=True)
        for good in (hex((1 << 160) - 1), "0x" + old[2:].zfill(64)):
            obj[key] = good
            assert run()["success"]
        obj[key] = old
    del work["block"], tx["access_list"]
    for obj, key, bad in ((work, "accounts", {}), (work, "tx", []),
                          (tx, "to", None), (tx, "caller", None),
                          (tx, "gas_limit", None), (work["accounts"][0], "code", 7)):
        old = obj.pop(key)
        if bad is not None:
            obj[key] = bad
        run(invalid=True)
        obj[key] = old
    work["hardfork"] = "PRAGUE"
    work["accounts"][0]["code"] = "0xef0100" + "222".zfill(40)
    work["accounts"].append({"address": "0x222", "code": "0x610222315000"})
    for mode in ("cold", "warm"):
        for flag in (None, "--trace", "--trace-profile"):
            row = run(mode, flag)
            assert row["success"] and row["gas_used"] == 21105


with TemporaryDirectory() as tmp:
    root = Path(tmp)
    check_options()
    admission(root)
    steps, p = check(root, "00" * 49153)
    assert p["success"] and p["tier0_ops"] == len(steps) == 1
    steps, p = check(root, "60026003015f5260205ff3")
    assert steps[0]["gas"] == 979000 and steps[0]["stack"] == []
    assert steps[2]["stack"] == ["0x2", "0x3"] and steps[2]["pc"] == 4
    assert steps[2]["gasCost"] == 3 and steps[2]["gas"] == 978994
    assert steps[4]["stack"] == ["0x5", "0x0"] and steps[5]["memSize"] == 32
    assert p["output_hex"] == "0x" + "0"*63 + "5"
    assert ["PUSH1,PUSH1,ADD", 1] in p["top_trigrams"]
    steps, p = check(root, "5f5f5f5f61022261fffffa00", "5f5f205000", file=True)
    assert steps[7]["depth"] == 2 and steps[-1]["depth"] == 1
    assert p["keccak_count"] == p["call_count"] == 1
    _, p = check(root, "5f5f5f5f600461fffffa00")
    assert p["precompile_calls"]["0x04"] == 1
    _, p = check(root, "60005b600101806064116002575f5260205ff3")
    if not TIER0:
        assert p["tier1_ops"] and p["top_fusions"]
    _, p = check(root, "60015f555f545f5d5f5c00")
    assert all(p[k + "_count"] == 1 for k in ("sstore", "sload", "tstore", "tload"))
    _, p = check(root, "7f80" + "00"*31 + "5f525f5160c01d5f5260205ff3")
    assert p["output_hex"] == "0x" + "ff"*24 + "80" + "00"*7
    if not TIER0:
        assert ["MLOAD_PUSH_SAR", 1] in p["top_fusions"]
    # A failed block guard still has a logical opcode stream.
    steps, p = check(root, "600101")
    assert len(steps) == 2 and not p["success"]
    steps, p = check(root, "6003600690045f5260205ff3")
    assert int(p["output_hex"], 16) == 0
    if not TIER0:
        assert ["PUSH_SWAP1_DIV", 1] in p["top_fusions"]
    _, p = check(root, "6006600290045f900400")
    if not TIER0:
        assert ["PUSH_SWAP1_DIV", 2] in p["top_fusions"]
    # Deploy STOP from four bytes of initcode and STATICCALL the new address.
    steps, p = check(root, "6360015ff35f526004601c5ff05f5f5f5f8461fffffa00")
    assert p["success"] and p["create_count"] == p["call_count"] == 1
    assert sum(s["depth"] == 2 for s in steps) == 4
    if TIER1:
        assert p["blocks_compiled"] >= 2
    elif not TIER0:
        assert p["tier0_ops"] == 4 and p["blocks_compiled"] == 0
    steps, p = check(root, "60016002808210600b57fe5b00")
    assert p["success"]
    if not TIER0:
        assert ["DUP_DUP_LT_PUSH_JUMPI", 1] in p["top_fusions"]
    steps, p = check(root, "60035f5b60010190600190038091906003575f5260205ff3")
    assert int(p["output_hex"], 16) == 3
    if not TIER0:
        assert any(name.startswith("SWAP_PUSH_SWAP1_SUB") and n == 3
                   for name, n in p["top_fusions"])
    _, p = check(root, "602a602052601060108101515f5260205ff3")
    assert int(p["output_hex"], 16) == 42
    if not TIER0:
        assert ["DUP_ADD_MLOAD", 1] in p["top_fusions"]
    print("canonical trace and profile checks passed")
