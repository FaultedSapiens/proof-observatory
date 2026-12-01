"""Exercise the offline workbench against a real Proof Observatory executable."""
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request


def request(url, data=None):
    body = None if data is None else json.dumps(data).encode()
    req = urllib.request.Request(url, data=body,
                                 headers={"Content-Type": "application/json"} if body else {})
    with urllib.request.urlopen(req, timeout=5) as response:
        content_type = response.headers.get("Content-Type", "")
        payload = response.read()
        return (json.loads(payload) if "json" in content_type else payload.decode())


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: visualize_integration_test.py PATH_TO_PROOF_OBSERVATORY")
    app = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="proof-observatory-workbench-") as temp:
        root = Path(temp)
        artifact = root / "artifact"
        workdir = root / "work"
        artifact.mkdir()
        (artifact / "Demo.lean").write_text(
            "namespace Demo\ntheorem truth : True := True.intro\nend Demo\n", encoding="utf-8")
        (artifact / "formalization.yaml").write_text("""version: v1
project:
  name: WorkbenchFixture
status:
  main_results:
    - description: truth
      declaration: Demo.truth
      file: Demo.lean
alignment:
  statements:
    - source: fixture truth
      lean: Demo.truth
      module: Demo
      status: proved
""".replace("\n+", "\n"), encoding="utf-8")
        (artifact / "observatory-evidence.yaml").write_text("""schema: proof-observatory.evidence.v1
nodes:
  - id: claim.truth
    kind: claim
    title: Fixture truth
    declaration: Demo.truth
    status: open
  - id: source.demo
    kind: source
    title: Demo source
    uri: Demo.lean
edges:
  - from: claim.truth
    relation: supported_by
    to: source.demo
""".replace("\n+", "\n"), encoding="utf-8")
        supplied_report = root / "prior-report.json"
        supplied_report.write_text(json.dumps({"schema": "test.report.v1", "run_status": "NOT_RUN"}), encoding="utf-8")
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            port = listener.getsockname()[1]

        command = [app, "visualize", str(artifact), "--workdir", str(workdir),
                   "--report", str(supplied_report), "--port", str(port), "--no-open"]
        creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   text=True, creationflags=creationflags,
                                   start_new_session=(os.name != "nt"))
        base = f"http://127.0.0.1:{port}"
        try:
            last_error = None
            for _ in range(300):
                if process.poll() is not None:
                    raise AssertionError("visualize command exited early: " + (process.stdout.read() or ""))
                try:
                    page = request(base + "/")
                    break
                except (OSError, urllib.error.URLError) as error:
                    last_error = error
                    time.sleep(0.1)
            else:
                raise AssertionError(f"workbench did not start: {last_error}")
            assert "Proof Observatory" in page and "evidence-graph" in page and "simulation" in page
            assets = request(base + "/assets/app.js")
            assert "runSimulation" in assets and "loadSource" in assets and "/api/cancel/" in assets

            overview = request(base + "/api/overview")
            snapshot = overview["snapshot"]
            assert snapshot["evidence_graph"]["status"] == "loaded"
            assert any(item.get("path") == "Demo.lean" for item in snapshot["files"])
            assert overview["reports"][0]["status"] == "NOT_RUN"
            source = request(base + "/api/source?path=Demo.lean")
            assert "theorem truth" in source["text"]
            try:
                request(base + "/api/source?path=..%2Foutside.lean")
                raise AssertionError("source endpoint allowed traversal")
            except urllib.error.HTTPError as error:
                assert error.code == 404

            verification = request(base + "/api/verification", {"mode": "structural"})
            assert verification["kind"] == "verification"
            simulation = request(base + "/api/simulate", {
                "nx": 8, "ny": 8, "steps": 2, "dt": 0.0001,
                "viscosity": 0.01, "output_every": 1, "checkpoint_every": 1,
                "initial": "shear", "advection": "upwind", "time_scheme": "rk2"})
            assert simulation["kind"] == "simulation"
            pending = {verification["id"], simulation["id"]}
            finished = {}
            for _ in range(200):
                jobs = request(base + "/api/jobs")
                for job in jobs:
                    if job["id"] in pending and job["status"] not in {"QUEUED", "RUNNING"}:
                        finished[job["id"]] = job
                if len(finished) == len(pending):
                    break
                time.sleep(0.1)
            assert len(finished) == 2, finished
            assert finished[verification["id"]]["status"] == "PASS", finished[verification["id"]]
            assert finished[simulation["id"]]["status"] == "PASS", finished[simulation["id"]]
            verification_report = json.loads(Path(finished[verification["id"]]["report"]).read_text())
            assert verification_report["run_status"] == "PASS"
            sim = request(base + "/api/simulation?id=" + urllib.parse.quote(simulation["id"]))
            assert sim["run"]["complete"] is True and len(sim["frames"]) >= 2
            frame = request(base + "/api/frame?id=" + urllib.parse.quote(simulation["id"]) +
                            "&name=vorticity_2.svg")
            assert "<svg" in frame
            history = request(base + "/api/history")
            assert {entry["kind"] for entry in history} >= {"verification", "simulation"}

            unavailable = request(base + "/api/verification", {"mode": "file", "target": "Missing.lean"})
            for _ in range(300):
                jobs = request(base + "/api/jobs")
                outcome = next((job for job in jobs if job["id"] == unavailable["id"]), None)
                if outcome and outcome["status"] not in {"QUEUED", "RUNNING"}:
                    break
                time.sleep(0.1)
            unavailable_report = json.loads(Path(outcome["report"]).read_text())
            assert outcome["status"] == "UNAVAILABLE", {"job": outcome, "report_status": unavailable_report.get("run_status")}
            assert unavailable_report["run_status"] == "UNAVAILABLE"

            long_run = request(base + "/api/simulate", {
                "nx": 64, "ny": 64, "steps": 100000, "dt": 0.00001,
                "viscosity": 0.01, "output_every": 1000, "checkpoint_every": 1000,
                "initial": "shear", "advection": "upwind", "time_scheme": "rk2"})
            for _ in range(100):
                jobs = request(base + "/api/jobs")
                outcome = next((job for job in jobs if job["id"] == long_run["id"]), None)
                if outcome and outcome["status"] == "RUNNING":
                    break
                time.sleep(0.02)
            assert outcome and outcome["status"] == "RUNNING", outcome
            request(base + "/api/cancel/" + urllib.parse.quote(long_run["id"]), {"cancel": True})
            for _ in range(100):
                jobs = request(base + "/api/jobs")
                outcome = next((job for job in jobs if job["id"] == long_run["id"]), None)
                if outcome and outcome["status"] not in {"QUEUED", "RUNNING"}:
                    break
                time.sleep(0.05)
            assert outcome["status"] == "INTERRUPTED", outcome
            print("workbench integration: dashboard, source confinement, evidence graph, reports, structural run, numerical output, unavailable tool status, process interruption, and history passed")
        finally:
            if process.poll() is None:
                if os.name == "nt":
                    subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
                else:
                    import signal
                    os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            if process.stdout:
                process.stdout.close()

        workflow_root = root / "workflow-runs"
        result = subprocess.run([app, "workflow", str(artifact), "--workdir", str(workflow_root)],
                                cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=120)
        assert result.returncode == 0, result.stdout
        run_dir = Path(json.loads(result.stdout)["run_directory"])
        unified = json.loads((run_dir / "unified-evidence.json").read_text(encoding="utf-8"))
        assert unified["schema"] == "proof-observatory.unified-evidence.v1"
        assert unified["workflow"]["orchestration_status"] == "COMPLETED"
        assert unified["numerical"]["status"] == "PASS"
        assert unified["numerical_inviscid_euler_2d"]["status"] == "PASS"
        assert unified["numerical_restart"]["restart_equivalence"]["status"] == "PASS_RESTART_DETERMINISTIC"
        assert unified["verification"]["full_lake"]["status"] == "NOT_RUN_RESOURCE_LIMIT"
        assert unified["verification"]["comparator"]["status"] == "NOT_RUN_RESOURCE_LIMIT"
        assert unified["verification"]["targeted_lean"][0]["status"] == "UNAVAILABLE"
        assert unified["verification"]["theorem_axiom_audit"][0]["status"] == "UNAVAILABLE"
        print("workflow integration: all stages executed or distinctly reported, numerical restart validated, unified report consistent")


if __name__ == "__main__":
    main()
