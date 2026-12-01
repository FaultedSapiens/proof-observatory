import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
import importlib.util

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "build_unified_report.py"
spec = importlib.util.spec_from_file_location("build_unified_report", SCRIPT)
report_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report_module)

class UnifiedReportTest(unittest.TestCase):
    def test_statuses_do_not_promote_unrun_checks(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            standalone = root / "ns"
            (standalone / "certificates").mkdir(parents=True)
            manifest = {
                "source": {"commit": "f9e8bc5b38b6e212696e8a30e3e91517af887bbd"},
                "certificates": {"challenge": {"file": "certificates/challenge.ndjson.gz", "sha256": "x"},
                                 "solution": {"file": "certificates/solution.ndjson.gz", "sha256": "y"}},
            }
            expected_hashes = {}
            for name in ("challenge.ndjson.gz", "solution.ndjson.gz"):
                data = name.encode()
                (standalone / "certificates" / name).write_bytes(data)
                checksum = hashlib.sha256(data).hexdigest()
                expected_hashes[name] = checksum
                manifest["certificates"]["challenge" if name.startswith("challenge") else "solution"]["sha256"] = checksum
            (standalone / "manifest.json").write_text(json.dumps(manifest))
            self.assertTrue(report_module.validate_certificate_bundle(standalone, expected_hashes))
            verified_log = ("PASS: Lean kernel replayed 94719 declarations.\n"
                            "VERIFIED against supplied challenge: NavierStokes.Comparator.navier_stokes_breakdown_R3\n"
                            "VERIFIED against supplied challenge: NavierStokes.Comparator.navier_stokes_breakdown_periodic\n")
            self.assertEqual(report_module.status_from_verifier(verified_log, 0, standalone, expected_hashes), "PASS_STANDALONE_KERNEL")
            self.assertEqual(report_module.status_from_verifier("exit zero without checker output", 0, standalone, expected_hashes), "INCOMPLETE_LOG_EVIDENCE")
            self.assertEqual(report_module.status_from_verifier("", -1, standalone, expected_hashes), "NOT_RUN")
            self.assertEqual(report_module.status_from_verifier("", 124, standalone, expected_hashes), "TIMEOUT")
            self.assertEqual(report_module.status_from_verifier("", 130, standalone, expected_hashes), "INTERRUPTED")
            self.assertEqual(report_module.status_from_verifier("", 127, standalone, expected_hashes), "UNAVAILABLE")
            log = root / "verify.log"
            log.write_text("\n")
            out = root / "report.json"
            subprocess.run([sys.executable, str(SCRIPT), "--output", str(out), "--standalone-root", str(standalone)], check=True, capture_output=True)
            report = json.loads(out.read_text())
            self.assertEqual(report["verification"]["navier_stokes_standalone_certificates"]["status"], "NOT_RUN")
            self.assertEqual(report["verification"]["euler_standalone_certificates"]["status"], "NOT_AVAILABLE_IN_PINNED_STANDALONE_BUNDLE")
            self.assertEqual(report["verification"]["full_lake"]["status"], "NOT_RUN_RESOURCE_LIMIT")
            self.assertEqual(report["verification"]["comparator"]["status"], "NOT_RUN_RESOURCE_LIMIT")

    def test_report_preserves_failed_comparator_and_restart_evidence(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "continuous.json").write_text(json.dumps({"schema": "proof-observatory.simulation.v2", "complete": True}))
            (root / "resumed.json").write_text(json.dumps({"schema": "proof-observatory.simulation.v2", "complete": True, "resumed": True}))
            (root / "comparator.json").write_text(json.dumps({"mode": "comparator", "comparator_status": "failed", "action_exit_code": 127}))
            (root / "cpp.json").write_text(json.dumps({"status": "PASS", "debug_exit_code": 0, "release_exit_code": 0}))
            (root / "continuous.csv").write_text("step,energy\n1,0.5\n")
            (root / "resumed.csv").write_text("step,energy\n1,0.5\n")
            out = root / "report.json"
            subprocess.run([sys.executable, str(SCRIPT), "--output", str(out),
                            "--numerical-report", str(root / "continuous.json"),
                            "--restart-report", str(root / "resumed.json"),
                            "--numerical-diagnostics", str(root / "continuous.csv"),
                            "--restart-diagnostics", str(root / "resumed.csv"),
                            "--comparator-report", str(root / "comparator.json"),
                            "--cpp-report", str(root / "cpp.json")], check=True, capture_output=True)
            report = json.loads(out.read_text())
            self.assertEqual(report["verification"]["comparator"]["status"], "FAIL")
            self.assertEqual(report["cpp_build_and_tests"]["status"], "PASS")
            self.assertEqual(report["numerical_restart"]["restart_equivalence"]["status"], "PASS_RESTART_DETERMINISTIC")

    def test_bad_certificate_hash_is_not_success(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "certificates").mkdir()
            (root / "manifest.json").write_text(json.dumps({
                "source": {"commit": "f9e8bc5b38b6e212696e8a30e3e91517af887bbd"},
                "certificates": {"challenge": {"file": "certificates/challenge.ndjson.gz", "sha256": "bad"},
                                 "solution": {"file": "certificates/solution.ndjson.gz", "sha256": "bad"}}}))
            (root / "certificates/challenge.ndjson.gz").write_bytes(b"challenge")
            (root / "certificates/solution.ndjson.gz").write_bytes(b"solution")
            log = root / "verify.log"; log.write_text("claimed pass")
            out = root / "report.json"
            subprocess.run([sys.executable, str(SCRIPT), "--output", str(out), "--standalone-root", str(root),
                            "--standalone-log", str(log), "--standalone-exit", "0"], check=True, capture_output=True)
            report = json.loads(out.read_text())
            self.assertEqual(report["verification"]["navier_stokes_standalone_certificates"]["status"], "FAIL_CERTIFICATE_HASH")

    def test_targeted_and_axiom_stage_statuses_remain_distinct(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "target-a.json").write_text(json.dumps({"run_status": "UNAVAILABLE", "target": "A.lean"}))
            (root / "target-b.json").write_text(json.dumps({"run_status": "FAIL", "target": "B.lean"}))
            (root / "axioms.json").write_text(json.dumps({"run_status": "TIMEOUT", "mode": "axioms"}))
            out = root / "unified.json"
            subprocess.run([sys.executable, str(SCRIPT), "--output", str(out),
                            "--targeted-lean-report", str(root / "target-a.json"),
                            "--targeted-lean-report", str(root / "target-b.json"),
                            "--axioms-report", str(root / "axioms.json")],
                           check=True, capture_output=True)
            report = json.loads(out.read_text())
            self.assertEqual([x["status"] for x in report["verification"]["targeted_lean"]],
                             ["UNAVAILABLE", "FAIL"])
            self.assertEqual(report["verification"]["theorem_axiom_audit"][0]["status"], "TIMEOUT")

if __name__ == "__main__":
    unittest.main()
