"""Canonical CLI checks. Run in cf_run.sh after building the benchmark."""
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

BENCH = "./build/guillotine-c-bench"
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
        for k in ("top_opcodes", "top_fusions", "top_trigrams"):
            rows = profile[k]
            assert all(isinstance(n, str) and type(v) is int and v > 0 for n, v in rows)
            assert rows == sorted(rows, key=lambda pair: -pair[1])
        assert dict(profile["top_opcodes"]) == ops
        assert isinstance(profile["precompile_calls"], dict)
    return steps, profile


with TemporaryDirectory() as tmp:
    root = Path(tmp)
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
    assert p["tier1_ops"] and p["top_fusions"]
    _, p = check(root, "60015f555f545f5d5f5c00")
    assert all(p[k + "_count"] == 1 for k in ("sstore", "sload", "tstore", "tload"))
    _, p = check(root, "7f80" + "00"*31 + "5f525f5160c01d5f5260205ff3")
    assert p["output_hex"] == "0x" + "ff"*24 + "80" + "00"*7
    assert ["MLOAD_PUSH_SAR", 1] in p["top_fusions"]
    # A failed block guard still has a logical opcode stream.
    steps, p = check(root, "600101")
    assert len(steps) == 2 and not p["success"]
    steps, p = check(root, "6003600690045f5260205ff3")
    assert int(p["output_hex"], 16) == 0
    assert ["PUSH_SWAP1_DIV", 1] in p["top_fusions"]
    steps, p = check(root, "60016002808210600b57fe5b00")
    assert p["success"] and ["DUP_DUP_LT_PUSH_JUMPI", 1] in p["top_fusions"]
    steps, p = check(root, "60035f5b60010190600190038091906003575f5260205ff3")
    assert int(p["output_hex"], 16) == 3
    assert any(name.startswith("SWAP_PUSH_SWAP1_SUB") and n == 3
               for name, n in p["top_fusions"])
    _, p = check(root, "602a602052601060108101515f5260205ff3")
    assert int(p["output_hex"], 16) == 42
    assert ["DUP_ADD_MLOAD", 1] in p["top_fusions"]
    print("canonical trace and profile checks passed")
