"""Synthetic observations only: never launch a benchmark from correctness CI."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "benchmarks"))
import pressure
import run


class BenchmarkTooling(unittest.TestCase):
    def test_batch_only_preserves_matched_samples(self):
        binary = Path(__file__).resolve()
        before = Path(pressure.__file__).resolve()
        with (tempfile.TemporaryDirectory() as root,
              patch.object(pressure, "ROOT", Path(root)),
              patch.object(sys, "argv", ["pressure", str(binary), "--before", str(before), "--batch-only"]),
              patch.object(pressure.platform, "platform", return_value="synthetic"),
              patch.object(subprocess, "check_output", return_value="synthetic"),
              patch.object(pressure, "trial", return_value={"cpus": [0, 2, 4]}) as trial,
              patch.object(pressure, "summarize") as summarize,
              patch("builtins.print")):
            self.assertEqual(pressure.main(), 0)
            rows = summarize.call_args.args[0]
            for block in range(pressure.REPETITIONS):
                samples = [row for row in rows if row["block"] == block]
                self.assertEqual(len(samples), 9)
                for target in {r["target"] for r in samples}:
                    self.assertCountEqual([r["backend"] for r in samples if r["target"] == target],
                                          ["before_weave", "weave", "asio"])
            for row, call in zip(rows, trial.call_args_list, strict=True):
                expected = before if row["backend"] == "before_weave" else binary
                self.assertEqual(call.args, (expected, row["backend"].removeprefix("before_"),
                                             row["target"], False, False))

    def observe(self, mixed=False, **changes):
        row = dict(cpus=[0, 2, 4], seconds=0.4, sent=400, received=300, server_ns=300000,
                   cycles=600000, p50_us=3, p99_us=12)
        row.update(changes)
        result = subprocess.CompletedProcess([], 0, json.dumps(row), "")
        with patch.object(subprocess, "run", return_value=result) as launch:
            sample = pressure.trial("synthetic", "weave", 1000, False, mixed)
            expected = ["synthetic", "weave", "1000"] + (["mixed"] if mixed else [])
            self.assertEqual(launch.call_args.args[0], expected)
            return sample

    def test_mixed_requires_matching_sizes_and_per_peer_totals(self):
        row = dict(clients=32, sizes=[64, 128, 256, 512, 1024], server_replies=320,
                   per_client=[10] * 12 + [9] * 20)
        self.assertEqual(self.observe(True, **row)["goodput"], 750)
        self.assertIn("failure", self.observe(**row))
        self.assertIn("failure", self.observe(True))
        for change in (dict(clients=1), dict(sizes=[64]), dict(per_client=[10] * 30),
                       dict(per_client=[10] * 32), dict(per_client=[9] * 27 + [11] * 4 + [13])):
            with self.subTest(change=change):
                self.assertIn("failure", self.observe(True, **(row | change)))

    def test_packet_loss_is_not_a_failure_or_successful_delivery(self):
        sample = self.observe()
        self.assertEqual(sample["loss_pct"], 25)
        self.assertEqual(sample["offered"], 1000)
        self.assertEqual(sample["goodput"], 750)
        self.assertEqual(sample["cycles_per_echo"], 2000)
        self.assertIsNone(self.observe(cycles=0)["cycles_per_echo"])
        self.assertNotIn("reply_loss_pct", sample)

    def test_server_count_splits_loss_without_changing_denominator(self):
        sample = self.observe(server_replies=360)
        self.assertEqual(sample["request_loss_pct"], 10)
        self.assertEqual(sample["reply_loss_pct"], 15)
        self.assertEqual(sample["loss_pct"], 25)
        for replies in (299, 401, 310.5):
            with self.subTest(replies=replies):
                self.assertIn("failure", self.observe(server_replies=replies))

    def test_invalid_samples_and_instrumented_timings_are_rejected(self):
        for change in (dict(cpus=[2, 2, 4]), dict(seconds=1), dict(received=401),
                       dict(received=0), dict(p99_us=1), dict(frames=1)):
            with self.subTest(change=change):
                self.assertIn("failure", self.observe(**change))

    def test_timeout_is_recorded_without_retry(self):
        for driver, args in ((pressure.trial, ("synthetic", "weave", 1000, False)),
                             (run.trial, ("synthetic", "weave", 64, "serial"))):
            with patch.object(subprocess, "run", side_effect=subprocess.TimeoutExpired([], 5)) as call:
                self.assertIn("failure", driver(*args))
                call.assert_called_once()


if __name__ == "__main__":
    unittest.main()
