#!/usr/bin/env python3
"""Combine observed stage reports without upgrading evidence classes."""
import argparse
import datetime as dt
import hashlib
import json
from pathlib import Path

PINS = {
    "artifact_commit": "f9e8bc5b38b6e212696e8a30e3e91517af887bbd",
    "lean_toolchain": "leanprover/lean4:v4.34.0-rc2",
    "mathlib_commit": "85e3a25e006c35636f0e53b0e9296caca2685bc0",
    "comparator_commit": "19e111e2141cf333c7daff0f64c5f24acc91dd2e",
}
NS_SOURCE_COMMIT = "3b01518b6e33ab99b36a582219aa5c605be5268a"
CERT_HASHES = {
    "challenge.ndjson.gz": "f6d930e6d4e70b28375cd090f1e411608f9877dd6ded2532a097f9b4c7467c1d",
    "solution.ndjson.gz": "e95f870ccbe587d7587fe66cd896e3a7ad171d6b7b673bf533662af4fb04b671",
}

def read_json(path):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None

def digest(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()

def status_from_verifier(log, exit_code, standalone_root, expected_hashes=CERT_HASHES):
    if exit_code is None or exit_code < 0:
        return "NOT_RUN"
    if exit_code == 124:
        return "TIMEOUT"
    if exit_code in (130, 137, 143) or exit_code >= 128:
        return "INTERRUPTED"
    if exit_code == 127:
        return "UNAVAILABLE"
    if exit_code != 0:
        return "FAIL"
    manifest = read_json(Path(standalone_root) / "manifest.json")
    if not manifest or manifest.get("source", {}).get("commit") != PINS["artifact_commit"]:
        return "FAIL_PIN_MISMATCH"
    if not validate_certificate_bundle(standalone_root, expected_hashes):
        return "FAIL_CERTIFICATE_HASH"
    if not log:
        return "INCOMPLETE_NO_LOG"
    required_evidence = (
        "PASS: Lean kernel replayed ",
        "VERIFIED against supplied challenge: NavierStokes.Comparator.navier_stokes_breakdown_R3",
        "VERIFIED against supplied challenge: NavierStokes.Comparator.navier_stokes_breakdown_periodic",
    )
    if not all(marker in log for marker in required_evidence):
        return "INCOMPLETE_LOG_EVIDENCE"
    return "PASS_STANDALONE_KERNEL"

def validate_certificate_bundle(standalone_root, expected_hashes):
    cert_dir = Path(standalone_root) / "certificates"
    return all((cert_dir / filename).is_file() and digest(cert_dir / filename) == expected
               for filename, expected in expected_hashes.items())

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--output", required=True)
    ap.add_argument("--artifact-commit")
    ap.add_argument("--standalone-root")
    ap.add_argument("--standalone-log")
    ap.add_argument("--standalone-exit", type=int)
    ap.add_argument("--provenance-report")
    ap.add_argument("--structural-report")
    ap.add_argument("--numerical-report")
    ap.add_argument("--euler-numerical-report")
    ap.add_argument("--restart-report")
    ap.add_argument("--numerical-diagnostics")
    ap.add_argument("--restart-diagnostics")
    ap.add_argument("--cpp-report")
    ap.add_argument("--targeted-lean-report", dest="targeted_lean_reports", action="append")
    ap.add_argument("--axioms-report", dest="axiom_reports", action="append")
    ap.add_argument("--lake-report")
    ap.add_argument("--comparator-report")
    ap.add_argument("--comparator-preflight-report")
    args = ap.parse_args()
    def stage(path, field="run_status"):
        data = read_json(path) if path else None
        if not data:
            return {"status": "NOT_RUN", "report": path}
        status = data.get(field)
        if status is None and field == "run_status":
            status = data.get("status")
        if status is None and data.get("comparator_status") is not None:
            status = "PASS" if data["comparator_status"] == "verified" else "FAIL"
        if status is None and data.get("action_exit_code") is not None:
            status = "PASS" if data["action_exit_code"] == 0 else "FAIL"
        if status is None and data.get("schema", "").startswith("proof-observatory.simulation."):
            status = "PASS" if data.get("complete") is True else "PARTIAL"
        return {"status": status or "UNKNOWN", "report": path,
                "observed_at_utc": data.get("started_at_utc", data.get("observed_at_utc")), "evidence": data}
    log = ""
    if args.standalone_log and Path(args.standalone_log).is_file():
        raw_log = Path(args.standalone_log).read_bytes()
        encoding = "utf-16" if raw_log.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
        log = raw_log.decode(encoding, errors="replace")
    structural_data = read_json(args.structural_report) if args.structural_report else None
    provenance_data = read_json(args.provenance_report) if args.provenance_report else None
    numerical = stage(args.numerical_report)
    restart = stage(args.restart_report)
    if args.restart_report:
        continuous_data = numerical.get("evidence") or {}
        restart_data = restart.get("evidence") or {}
        if not continuous_data or not restart_data:
            restart_status = "INCOMPLETE_REPORTS"
        elif not (continuous_data.get("complete") is True and restart_data.get("complete") is True
                  and restart_data.get("resumed") is True):
            restart_status = "FAIL_INCOMPLETE_OR_NOT_RESUMED"
        elif not args.numerical_diagnostics or not args.restart_diagnostics:
            restart_status = "INCOMPLETE_DIAGNOSTIC_PATHS"
        elif not (Path(args.numerical_diagnostics).is_file() and Path(args.restart_diagnostics).is_file()):
            restart_status = "FAIL_DIAGNOSTICS_MISSING"
        elif digest(args.numerical_diagnostics) != digest(args.restart_diagnostics):
            restart_status = "FAIL_DIAGNOSTICS_DIFFER"
        else:
            restart_status = "PASS_RESTART_DETERMINISTIC"
        restart["restart_equivalence"] = {"status": restart_status,
            "continuous_diagnostics_sha256": digest(args.numerical_diagnostics) if args.numerical_diagnostics and Path(args.numerical_diagnostics).is_file() else None,
            "resumed_diagnostics_sha256": digest(args.restart_diagnostics) if args.restart_diagnostics and Path(args.restart_diagnostics).is_file() else None,
            "continuous_diagnostics": args.numerical_diagnostics,
            "resumed_diagnostics": args.restart_diagnostics}
    observed_artifact_commit = args.artifact_commit or (structural_data or {}).get("artifact", {}).get("git_commit")
    lake = stage(args.lake_report)
    comparator = stage(args.comparator_report)
    targeted = [stage(path) for path in (args.targeted_lean_reports or [])]
    axiom_audits = [stage(path) for path in (args.axiom_reports or [])]
    if lake["status"] == "NOT_RUN": lake["status"] = "NOT_RUN_RESOURCE_LIMIT"
    if comparator["status"] == "NOT_RUN": comparator["status"] = "NOT_RUN_RESOURCE_LIMIT"
    result = {
        "schema": "proof-observatory.unified-evidence.v1",
        "generated_at_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "pins": {**PINS, "artifact_commit_observed": observed_artifact_commit,
                 "standalone_verifier_commit": NS_SOURCE_COMMIT},
        "provenance": {"artifact_commit_match": observed_artifact_commit == PINS["artifact_commit"],
                       "evidence_source": "workflow/runtime observations",
                       "artifact": (provenance_data or structural_data or {}).get("artifact"),
                       "metadata_report": stage(args.provenance_report) if args.provenance_report else {"status": "NOT_RUN"}},
        "structural": stage(args.structural_report),
        "formalization": {"source": "artifact formalization.yaml",
                          "claims": stage(args.structural_report).get("evidence", {}).get("claims", []),
                          "alignments": stage(args.structural_report).get("evidence", {}).get("alignments", []),
                          "alignment_evidence": "authoritative metadata; not proof evidence"},
        "claim_evidence_graph": ((structural_data or {}).get("evidence_graph") or
                                  {"status": "NOT_PROVIDED_BY_UPSTREAM_ARTIFACT", "nodes": [], "edges": []}),
        "verification": {
            "navier_stokes_standalone_certificates": {
                "status": status_from_verifier(log, args.standalone_exit, args.standalone_root or "."),
                "evidence_class": "standalone_kernel_certificate_verification",
                "verifier": "mary-octavia/navier-stokes-proof",
                "verifier_commit": NS_SOURCE_COMMIT,
                "exit_code": args.standalone_exit,
                "log_path": args.standalone_log,
                "theorems": ["NavierStokes.Comparator.navier_stokes_breakdown_R3",
                             "NavierStokes.Comparator.navier_stokes_breakdown_periodic"]},
            "euler_standalone_certificates": {"status": "NOT_AVAILABLE_IN_PINNED_STANDALONE_BUNDLE",
                "evidence_class": "standalone_kernel_certificate_verification"},
            "targeted_lean": targeted if targeted else {"status": "NOT_RUN"},
            "theorem_axiom_audit": axiom_audits if axiom_audits else {"status": "NOT_RUN"},
            "full_lake": lake,
            "comparator_preflight": stage(args.comparator_preflight_report),
            "comparator": comparator,
        },
        "numerical": numerical,
        "numerical_inviscid_euler_2d": stage(args.euler_numerical_report),
        "numerical_restart": restart if args.restart_report else {"status": "NOT_RUN"},
        "cpp_build_and_tests": stage(args.cpp_report),
        "interpretation": "Standalone Navier-Stokes kernel replay is not full Lake or Comparator evidence. Numerical and structural evidence do not establish theorem validity.",
        "resource_policy": {"full_lake_status": lake["status"], "comparator_status": comparator["status"],
                            "reason": "The resource-bounded workflow leaves full Lake and Comparator opt-in; their reports state explicitly when not run."},
    }
    Path(args.output).parent.mkdir(parents=True, exist_ok=True)
    Path(args.output).write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(json.dumps({"output": args.output,
        "navier_stokes_standalone": result["verification"]["navier_stokes_standalone_certificates"]["status"],
        "euler": result["verification"]["euler_standalone_certificates"]["status"],
        "lake": result["verification"]["full_lake"]["status"],
        "comparator": result["verification"]["comparator"]["status"]}, indent=2))

if __name__ == "__main__":
    main()
