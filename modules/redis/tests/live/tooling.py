"""Synthetic validation of the disposable Redis qualification runner; no vendor server required."""

import io
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch
import run


class RunnerTests(unittest.TestCase):
    def test_source_pins_are_versioned_primary_https_archives(self):
        pins = json.loads(Path(run.__file__).with_name("sources.json").read_text(encoding="utf-8"))
        self.assertEqual(set(pins), {"redis", "valkey"})
        for pin in pins.values():
            self.assertRegex(pin["version"], r"^\d+\.\d+\.\d+$")
            self.assertTrue(pin["url"].startswith("https://"))
            self.assertRegex(pin["sha256"], r"^[0-9a-f]{64}$")

    def test_private_unique_port_reservations_and_config_quoting(self):
        ports = run.reserve_ports(8)
        self.assertEqual(len(set(ports)), 8)
        self.assertTrue(all(0 < port < 65536 for port in ports))
        value = 'caf\u00e9 / "quoted" \\ path'
        self.assertEqual(json.loads(run.quote(value)), value)
        self.assertNotIn("\\u", run.quote(value))

    def test_ambient_client_credentials_are_not_inherited(self):
        with patch.dict(os.environ, {"REDISCLI_AUTH": "ambient", "VALKEYCLI_AUTH": "ambient", "PATH": "retained"}, clear=True):
            self.assertEqual(run.environment(), {"PATH": "retained"})
            configured = run.environment("fixture")
            self.assertEqual(configured["REDISCLI_AUTH"], "fixture")
            self.assertEqual(configured["VALKEYCLI_AUTH"], "fixture")

    def test_client_reports_must_prove_the_selected_case(self):
        valid = {"mode": "standalone", "checks": 417, "driver": "context"}
        self.assertEqual(run.validate_report(json.dumps(valid), "standalone", "context"), valid)
        invalid = [[], {}, {**valid, "checks": True}, {**valid, "checks": 0}, {**valid, "mode": "cluster"},
                   {**valid, "driver": "stealing"}]
        for report in invalid:
            with self.subTest(report=report), self.assertRaises(RuntimeError):
                run.validate_report(json.dumps(report), "standalone", "context")

    def test_cleanup_drains_every_server_even_when_one_force_kill_wait_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            evidence = root / "evidence"
            evidence.mkdir()
            fleet = run.Fleet(root, evidence, Path("server"), Path("cli"), "openssl")
            for index in range(2):
                process = Mock(pid=100 + index)
                process.wait.side_effect = [subprocess.TimeoutExpired("fixture", 5),
                                            subprocess.TimeoutExpired("fixture", 5)] if index else [0]
                log = root / f"{index}.log"
                log.write_text("fixture", encoding="utf-8")
                fleet.instances.append(run.Instance(str(index), 1, process, log, io.BytesIO(), None, False))
            with patch.object(run.os, "killpg", create=True) as kill, \
                    patch.object(run.signal, "SIGKILL", 9, create=True), self.assertRaises(RuntimeError):
                fleet.close()
            self.assertEqual(fleet.instances[0].process.wait.call_count, 1)
            self.assertEqual(fleet.instances[1].process.wait.call_count, 2)
            self.assertTrue(all(instance.output.closed for instance in fleet.instances))
            self.assertEqual(kill.call_args_list[0].args, (101, signal.SIGTERM))
            self.assertEqual(kill.call_args_list[-1].args, (101, 9))
            self.assertEqual(len(list(evidence.glob("*.log"))), 2)

    @unittest.skipUnless(os.name == "posix", "POSIX-owned process runner")
    def test_a_port_race_cannot_retarget_an_unrelated_server(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fleet = run.Fleet(root, root, Path("server"), Path("cli"), "openssl")
            process = Mock(pid=100)
            process.poll.return_value = None
            with patch.object(run.subprocess, "Popen", return_value=process), \
                    patch.object(fleet, "cli", return_value="process_id:999\r\n"):
                with self.assertRaisesRegex(RuntimeError, "not the owned server"):
                    fleet.start("private", 12345)
            self.assertEqual(len(fleet.instances), 1)
            fleet.instances[0].output.close()

    @unittest.skipUnless(os.name == "posix", "POSIX-owned process runner")
    def test_cleanup_failure_cannot_publish_passed_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binary = root / "binary"
            binary.write_bytes(b"fixture")
            output = root / "evidence"
            arguments = ["run.py", "--server", str(binary), "--cli", str(binary), "--test", str(binary),
                         "--output", str(output), "--mode", "standalone"]
            fleet = Mock(instances=[])
            fleet.standalone.return_value = []
            fleet.close.side_effect = RuntimeError("cleanup failed")
            version = subprocess.CompletedProcess([], 0, "Redis server v=8.10.2", "")
            report = subprocess.CompletedProcess([], 0, '{"mode":"standalone","checks":417,"driver":"context"}', "")
            with patch.object(run, "Fleet", return_value=fleet), patch.object(run.shutil, "which", return_value="openssl"), \
                    patch.object(run.subprocess, "run", side_effect=[version, report]), patch("sys.argv", arguments), \
                    patch("sys.stdout", new_callable=io.StringIO), \
                    self.assertRaisesRegex(RuntimeError, "cleanup failed"):
                run.main()
            result = json.loads(next(output.rglob("result.json")).read_text(encoding="utf-8"))
            self.assertEqual(result["status"], "failed")
            self.assertEqual(fleet.close.call_count, 1)


if __name__ == "__main__":
    unittest.main()
