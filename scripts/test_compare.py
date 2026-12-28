"""Offline replay of C, Zig and optional baseline JSON from the comparison CLI."""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import unittest
from unittest.mock import patch

import compare


class Comparison(unittest.TestCase):
    def replay(self, **changes):
        def result(args):
            engine = args[args.index("--engine") + 1]
            role = "zig" if engine == "guillotine" else "baseline" if args[0] == "base" else "current"
            row = dict(engine=engine, mode="warm", workload="counter", status="ok", success=True,
                       gas_used=21000, output_hex="0x", median_ns=10, samples=3, sample_count=3)
            row.update(changes.get(role, {}))
            return json.dumps(row)

        output = io.StringIO()
        with patch.dict(compare.os.environ, BASELINE="base", SAMPLES="3"), redirect_stdout(output), \
                patch.object(compare.subprocess, "check_output", result):
            failed = compare.compare([Path("counter.json")], "warm")
        return failed, output.getvalue()

    def test_reverted_call_must_agree_on_all_three_runners(self):
        revert = dict(success=False, output_hex="0xdead")
        failed, output = self.replay(zig=revert, baseline=revert, current=revert)
        self.assertEqual(failed, 0)
        self.assertIn("median speedup over baseline", output)
        failed, output = self.replay(zig=revert, current=revert)
        self.assertEqual(failed, 1)
        self.assertIn("baseline_success", output)
        self.assertNotIn("median speed", output)

    def test_invalid_evidence_is_not_a_match(self):
        for role in ("current", "baseline", "zig"):
            for invalid in [dict(success=1), dict(gas_used=21000.0), dict(median_ns=True),
                            dict(output_hex="0x0"), dict(median_ns=-1), dict(sample_count=2, samples=2)]:
                with self.subTest(role=role, invalid=invalid), self.assertRaises(ValueError):
                    self.replay(**{role: invalid})


if __name__ == "__main__":
    unittest.main()
