#!/usr/bin/env python3
"""Run the resource-bounded end-to-end evidence workflow against an artifact."""
import argparse
import datetime as dt
import json
import os
from pathlib import Path
import subprocess
import sys


def invoke(app, work, name, arguments, report=None):
    log = work / f"{name}.log"
    exit_path = work / f"{name}.exit-code"
    command = [str(app), *map(str, arguments)]
    try:
        result = subprocess.run(command, cwd=work, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, errors="replace")
        log.write_text(result.stdout, encoding="utf-8")
        exit_path.write_text(str(result.returncode) + "\n", encoding="ascii")
        if report and not report.exists():
            rc = result.returncode
            status = "ERROR" if rc == 0 else "UNAVAILABLE" if rc == 127 else "TIMEOUT" if rc == 124 else "INTERRUPTED" if rc in (130, 137, 143) or rc < 0 else "FAIL"
            write_status_report(report, name, status,
                                "CLI exited without producing its requested evidence report",
                                command, rc)
        return result.returncode
    except OSError as error:
        log.write_text(f"{type(error).__name__}: {error}\n", encoding="utf-8")
        exit_path.write_text("127\n", encoding="ascii")
        if report:
            write_status_report(report, name, "UNAVAILABLE", str(error), command, 127)
        return 127


def write_status_report(path, mode, status, reason, command=None, exit_code=None):
    log = path.with_name(mode + ".log")
    if not log.exists():
        log.write_text(reason + "\n", encoding="utf-8")
    exit_path = path.with_name(mode + ".exit-code")
    if not exit_path.exists():
        exit_path.write_text((str(exit_code) if exit_code is not None else "NOT_RUN") + "\n", encoding="ascii")
    path.write_text(json.dumps({"schema": "proof-observatory.workflow-stage.v1",
        "mode": mode, "run_status": status, "reason": reason,
        "command": command, "action_exit_code": exit_code,
        "observed_at_utc": dt.datetime.now(dt.timezone.utc).isoformat()}, indent=2) + "\n",
        encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--application", required=True)
    parser.add_argument("--artifact", required=True)
    parser.add_argument("--workdir", required=True)
    parser.add_argument("--allow-full-lake", action="store_true",
                        help="explicitly permit the resource-intensive full Lake build")
    parser.add_argument("--allow-comparator", action="store_true",
                        help="explicitly permit resource-intensive Comparator execution")
    args = parser.parse_args()
    app, artifact, work = Path(args.application).resolve(), Path(args.artifact).resolve(), Path(args.workdir).resolve()
    run_id = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
    work = work / run_id
    work.mkdir(parents=True, exist_ok=False)

    reports = {}
    for mode in ("metadata", "structural"):
        reports[mode] = work / f"{mode}.json"
        invoke(app, work, mode, ["verify", artifact, "--mode", mode, "--report", reports[mode]], reports[mode])

    structural = {}
    try:
        structural = json.loads(reports["structural"].read_text(encoding="utf-8"))
    except (OSError, ValueError):
        pass
    targeted_reports = []
    for index, claim in enumerate(structural.get("claims", [])):
        target = claim.get("file")
        if not target:
            continue
        report = work / f"targeted-lean-{index + 1}.json"
        targeted_reports.append(report)
        invoke(app, work, f"targeted-lean-{index + 1}",
               ["verify", artifact, "--mode", "file", "--target", target, "--report", report], report)

    axioms_report = work / "axioms.json"
    invoke(app, work, "axioms", ["verify", artifact, "--mode", "axioms", "--report", axioms_report], axioms_report)
    preflight_report = work / "comparator-preflight.json"
    invoke(app, work, "comparator-preflight",
           ["verify", artifact, "--mode", "comparator-preflight", "--report", preflight_report], preflight_report)

    lake_report = work / "full-lake.json"
    if args.allow_full_lake:
        invoke(app, work, "full-lake", ["verify", artifact, "--mode", "full", "--report", lake_report], lake_report)
    else:
        write_status_report(lake_report, "full", "NOT_RUN_RESOURCE_LIMIT",
            "Full Lake is opt-in because the recorded clean build exceeds this workstation's memory budget.")
    comparator_report = work / "comparator.json"
    if args.allow_comparator:
        invoke(app, work, "comparator", ["verify", artifact, "--mode", "comparator", "--report", comparator_report], comparator_report)
    else:
        write_status_report(comparator_report, "comparator", "NOT_RUN_RESOURCE_LIMIT",
            "Comparator is opt-in because it rebuilds and exports large target modules.")

    continuous = work / "numerical-continuous"
    resumed = work / "numerical-restarted"
    euler_2d = work / "numerical-euler-2d"
    common = ["--nx", "32", "--ny", "32", "--steps", "40", "--dt", "0.0001",
              "--viscosity", "0.01", "--output-every", "10", "--checkpoint-every", "10"]
    invoke(app, work, "numerical-continuous", ["simulate", continuous, *common])
    invoke(app, work, "numerical-checkpoint", ["simulate", resumed, *common, "--stop-after", "20"])
    checkpoint = resumed / "checkpoint.json"
    invoke(app, work, "numerical-resume", ["simulate", resumed, *common, "--restart", checkpoint])
    euler_config = ["--nx", "32", "--ny", "32", "--steps", "40", "--dt", "0.0001",
                    "--viscosity", "0", "--forcing", "0", "--initial", "dipole",
                    "--output-every", "10", "--checkpoint-every", "10"]
    invoke(app, work, "numerical-euler-2d", ["simulate", euler_2d, *euler_config])

    unified = work / "unified-evidence.json"
    builder = Path(__file__).with_name("build_unified_report.py")
    command = [sys.executable, str(builder), "--output", str(unified),
        "--provenance-report", str(reports["metadata"]),
        "--structural-report", str(reports["structural"]),
        "--numerical-report", str(continuous / "run.json"),
        "--restart-report", str(resumed / "run.json"),
        "--euler-numerical-report", str(euler_2d / "run.json"),
        "--numerical-diagnostics", str(continuous / "diagnostics.csv"),
        "--restart-diagnostics", str(resumed / "diagnostics.csv"),
        "--lake-report", str(lake_report), "--comparator-report", str(comparator_report),
        "--comparator-preflight-report", str(preflight_report), "--axioms-report", str(axioms_report)]
    for report in targeted_reports:
        command.extend(["--targeted-lean-report", str(report)])
    try:
        result = subprocess.run(command, cwd=work, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, errors="replace")
        (work / "unified-report.log").write_text(result.stdout, encoding="utf-8")
        (work / "unified-report.exit-code").write_text(str(result.returncode) + "\n", encoding="ascii")
        if result.returncode != 0 or not unified.exists():
            raise RuntimeError("unified report builder failed: " + result.stdout)
        report_data = json.loads(unified.read_text(encoding="utf-8"))
        def observed(path):
            try:
                data = json.loads(Path(path).read_text(encoding="utf-8"))
                return data.get("run_status", data.get("status", "PASS" if data.get("complete") else "UNKNOWN"))
            except (OSError, ValueError):
                return "ERROR"
        report_data["workflow"] = {
            "orchestration_status": "COMPLETED",
            "interpretation": "COMPLETED means orchestration and report assembly finished; it does not mean every verification stage passed.",
            "stages": {"metadata": observed(reports["metadata"]), "structural": observed(reports["structural"]),
                       "targeted_lean": [observed(p) for p in targeted_reports],
                       "theorem_axiom_audit": observed(axioms_report),
                       "comparator_preflight": observed(preflight_report),
                       "full_lake": observed(lake_report), "comparator": observed(comparator_report),
                       "numerical": observed(continuous / "run.json"),
                       "numerical_checkpoint_restart": observed(resumed / "run.json"),
                       "numerical_inviscid_euler_2d": observed(euler_2d / "run.json")}}
        unified.write_text(json.dumps(report_data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    except (OSError, RuntimeError) as error:
        write_status_report(unified, "unified-report", "ERROR", str(error))

    print(json.dumps({"run_directory": str(work), "unified_report": str(unified), "orchestration_status": "COMPLETED",
        "resource_intensive_stages": {"full_lake": "executed" if args.allow_full_lake else "NOT_RUN_RESOURCE_LIMIT",
                                      "comparator": "executed" if args.allow_comparator else "NOT_RUN_RESOURCE_LIMIT"}}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
