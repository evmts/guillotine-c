"""Synthetic EEST admission checks. No fixture bundle required."""
from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

build = Path(os.getenv("BUILD_DIR", "build"))
vectors = subprocess.run([build / "eest_vectors"], capture_output=True,
                         text=True, check=True)
assert "missing: cannot stat" in vectors.stderr
assert "unreadable: cannot read directory" in vectors.stderr
raw, sender, state, logs = vectors.stdout.splitlines()
assert raw.startswith("0x") and bytes.fromhex(raw[2:])
sender = "0x" + sender[-40:]
case = {"env": {"currentGasLimit": 100000}, "pre": {sender: {"balance": 1}},
        "transaction": {"sender": sender, "to": "0x111", "nonce": 0,
                        "gasPrice": 0, "data": ["0x"], "value": [1], "gasLimit": [30000]},
        "post": {"Prague": [{"txbytes": raw, "hash": state, "logs": logs,
                             "indexes": {"data": 0, "gas": 0, "value": 0}}]}}

with TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "valid.json").write_text(json.dumps({"transfer": case}))
    other = root / "other.json"
    binary = build / "guillotine-c-eest"

    def check(extra, error=None, selection=""):
        other.write_text(json.dumps(extra))
        p = subprocess.run([binary, "--dir", root, "--threads", "2", "--filter", selection],
                           capture_output=True, text=True)
        if error:
            assert p.returncode and error in p.stderr, (extra, p)
        else:
            assert not p.returncode and "passed=1 failed=0 total=1" in p.stdout, p

    check({"excluded": {"post": {"Amsterdam": []}}})
    check({"invalid": {}}, selection="transfer")
    check([], selection="transfer")
    for bad in ([], {}, "not an object"):
        check(bad, "nonempty fixture object")
    for bad in ({}, {"post": []}, {"post": {}}):
        check({"bad": bad}, "nonempty post object")
    for bad in ({}, [], None, [None]):
        check({"bad": {**case, "post": {"Prague": bad}}}, "invalid Prague")
    for key in ("gas", "data", "value"):
        for invalid in (None, 1, -1, "0", 0.5, False):
            copy = deepcopy(case)
            indexes = copy["post"]["Prague"][0]["indexes"]
            if invalid is None:
                del indexes[key]
            else:
                indexes[key] = invalid
            check({"bad": copy}, "invalid indexes")
    for key in ("gasLimit", "data", "value"):
        copy = deepcopy(case)
        copy["transaction"][key] = {}
        check({"bad": copy}, "invalid indexes")
    for key, value in (("gasLimit", [30001]), ("value", [0]), ("data", ["0x01"]),
                       ("gasPrice", 1), ("nonce", 1), ("to", "0x112")):
        copy = deepcopy(case)
        copy["transaction"][key] = value
        check({"bad": copy}, "txbytes field mismatch")

    # Run unprivileged even when the container starts as root.
    other.unlink()
    root.chmod(0o755)
    exe = root / "runner"
    shutil.copyfile(binary, exe)
    exe.chmod(0o755)
    hidden = root / "hidden"
    hidden.mkdir(mode=0)
    try:
        options = {"user": 65534} if os.geteuid() == 0 else {}
        p = subprocess.run([exe, "--dir", root], capture_output=True, text=True, **options)
        assert p.returncode and str(hidden) in p.stderr, p
    finally:
        hidden.chmod(0o700)
    print("EEST admission checks passed")
