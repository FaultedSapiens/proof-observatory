#!/usr/bin/env python3
"""Local-only, standard-library server for the Proof Observatory workbench."""
import argparse
import datetime as dt
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import threading
import urllib.parse
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def utc_now():
    return dt.datetime.now(dt.timezone.utc).isoformat()


class Workbench:
    def __init__(self, args):
        self.root = Path(args.root).resolve()
        self.snapshot = Path(args.snapshot).resolve()
        self.assets = Path(args.assets).resolve()
        self.application = Path(args.application).resolve()
        self.workdir = Path(args.workdir).resolve()
        self.workdir.mkdir(parents=True, exist_ok=True)
        self.experiment_root = self.workdir / "experiments"
        self.experiment_root.mkdir(parents=True, exist_ok=True)
        self.simulation_dir = Path(args.simulation_dir).resolve() if args.simulation_dir else None
        self.reports = [Path(p).resolve() for p in args.report]
        self.lock = threading.RLock()
        self.jobs = {}
        self.processes = {}
        self._load_history()

    def _load_history(self):
        path = self.workdir / "history.json"
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
            self.history = data if isinstance(data, list) else []
        except (OSError, ValueError):
            self.history = []

    def _save_history(self):
        path = self.workdir / "history.json"
        tmp = path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(self.history, indent=2) + "\n", encoding="utf-8")
        tmp.replace(path)

    def record(self, entry):
        with self.lock:
            self.history.append(entry)
            self._save_history()

    @staticmethod
    def read_json(path):
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return None

    def report_list(self):
        values = []
        for path in self.reports:
            data = self.read_json(path)
            if data is not None:
                values.append({"path": str(path), "mode": data.get("mode", data.get("schema", "report")),
                               "status": data.get("run_status", data.get("status", data.get("comparator_status", "UNKNOWN"))),
                               "started_at_utc": data.get("started_at_utc"), "report": data})
        for pattern in ("verify-*.json", "verification-*.json"):
            for path in sorted(self.workdir.glob(pattern)):
                data = self.read_json(path)
                if data is not None and all(item["path"] != str(path) for item in values):
                    values.append({"path": str(path), "mode": data.get("mode", "report"),
                                   "status": data.get("run_status", "UNKNOWN"),
                                   "started_at_utc": data.get("started_at_utc", data.get("observed_at_utc")), "report": data})
        return values

    def simulation_list(self):
        dirs = list(self.experiment_root.iterdir())
        if self.simulation_dir and self.simulation_dir.is_dir():
            dirs.insert(0, self.simulation_dir)
        values = []
        for directory in dirs:
            run = self.read_json(directory / "run.json")
            if run is not None:
                values.append({"id": directory.name, "label": directory.name,
                               "run": run, "path": str(directory)})
        return values

    def resolve_simulation(self, run_id):
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", run_id):
            return None
        candidates = [self.experiment_root / run_id]
        if self.simulation_dir and self.simulation_dir.name == run_id:
            candidates.append(self.simulation_dir)
        for path in candidates:
            if path.is_dir():
                return path.resolve()
        return None

    def run_job(self, job_id, command, log_path, report_path=None, timeout=None):
        started = utc_now()
        with self.lock:
            item = self.jobs.get(job_id, {}).copy()
            item.update(id=job_id, status="QUEUED", command=command, started_at_utc=started,
                        log=str(log_path), report=str(report_path) if report_path else None, exit_code=None)
            self.jobs[job_id] = item
        creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        try:
            with log_path.open("wb") as log:
                process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                    cwd=self.workdir, start_new_session=(os.name != "nt"), creationflags=creationflags)
                with self.lock:
                    self.processes[job_id] = process
                    self.jobs[job_id]["status"] = "RUNNING"
                try:
                    rc = process.wait(timeout=timeout)
                    was_cancelled = bool(self.jobs.get(job_id, {}).get("cancel_requested"))
                    status = "PASS" if rc == 0 else ("INTERRUPTED" if rc < 0 or was_cancelled else "FAIL")
                    if report_path and not was_cancelled:
                        report = self.read_json(report_path)
                        recorded = report.get("run_status") if report else None
                        if recorded in {"PASS", "FAIL", "ERROR", "TIMEOUT", "INTERRUPTED", "UNAVAILABLE", "NOT_RUN"}:
                            status = recorded
                except subprocess.TimeoutExpired:
                    self._terminate(process)
                    rc = 124
                    status = "TIMEOUT"
                except BaseException:
                    self._terminate(process)
                    rc = 130
                    status = "INTERRUPTED"
                    raise
        except FileNotFoundError as error:
            rc, status = 127, "UNAVAILABLE"
            log_path.write_text(str(error) + "\n", encoding="utf-8")
        except Exception as error:
            rc, status = -1, "ERROR"
            with log_path.open("a", encoding="utf-8") as log:
                log.write(f"\n{type(error).__name__}: {error}\n")
        finally:
            finished = utc_now()
            if report_path and not Path(report_path).exists():
                payload = {"schema": "proof-observatory.workbench-process.v1", "mode": item.get("kind"),
                           "run_status": status, "command": command, "action_exit_code": rc,
                           "started_at_utc": started, "finished_at_utc": finished,
                           "log_path": str(log_path), "reason": "The subprocess did not produce its own verification report."}
                temporary = Path(str(report_path) + ".tmp")
                temporary.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
                temporary.replace(report_path)
            with self.lock:
                self.processes.pop(job_id, None)
                item = self.jobs.get(job_id, {})
                item.update(status=status, exit_code=rc, finished_at_utc=finished)
                self.jobs[job_id] = item
            entry = {"id": job_id, "kind": item.get("kind"), "status": status,
                     "command": command, "exit_code": rc, "started_at_utc": started,
                     "finished_at_utc": finished, "log": str(log_path),
                     "report": str(report_path) if report_path else None}
            self.record(entry)

    @staticmethod
    def _terminate(process):
        if process.poll() is not None:
            return
        if os.name == "nt":
            subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
        else:
            try:
                os.killpg(process.pid, signal.SIGTERM)
                process.wait(timeout=2)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass

    def start_verification(self, mode, target):
        allowed = {"metadata", "structural", "file", "module", "axioms", "full", "comparator-preflight", "comparator"}
        if mode not in allowed:
            raise ValueError("unsupported verification mode")
        if mode in {"file", "module"} and not target:
            raise ValueError("target is required for file/module verification")
        job_id = "verify-" + dt.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
        report = self.workdir / (job_id + ".json")
        log = self.workdir / (job_id + ".log")
        command = [str(self.application), "verify", str(self.root), "--mode", mode, "--report", str(report)]
        if target:
            command += ["--target", target]
        with self.lock:
            self.jobs[job_id] = {"id": job_id, "kind": "verification", "status": "QUEUED",
                                 "command": command, "report": str(report), "log": str(log)}
        timeout = 6 * 60 * 60 if mode in {"full", "comparator"} else 30 * 60
        thread = threading.Thread(target=self.run_job, args=(job_id, command, log, report, timeout), daemon=True)
        thread.start()
        return self.jobs[job_id]

    def start_simulation(self, data):
        config = {"nx": int(data.get("nx", 64)), "ny": int(data.get("ny", 64)),
                  "steps": int(data.get("steps", 100)), "dt": float(data.get("dt", 0.001)),
                  "viscosity": float(data.get("viscosity", 0.01)),
                  "forcing": float(data.get("forcing", 0.0)),
                  "initial": str(data.get("initial", "gaussian")),
                  "advection": str(data.get("advection", "upwind")),
                  "time_scheme": str(data.get("time_scheme", "rk2")),
                  "output_every": int(data.get("output_every", 10)),
                  "checkpoint_every": int(data.get("checkpoint_every", 10))}
        if not (8 <= config["nx"] <= 512 and 8 <= config["ny"] <= 512 and 1 <= config["steps"] <= 100000):
            raise ValueError("grid must be 8..512 and steps 1..100000")
        if config["initial"] not in {"gaussian", "dipole", "shear"} or config["advection"] not in {"upwind", "central"} or config["time_scheme"] not in {"rk2", "euler"}:
            raise ValueError("invalid solver selection")
        if config["dt"] <= 0 or config["viscosity"] < 0 or config["output_every"] < 1 or config["checkpoint_every"] < 0:
            raise ValueError("invalid numerical parameters")
        run_id = "sim-" + dt.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
        output = self.experiment_root / run_id
        command = [str(self.application), "simulate", str(output)]
        for key, flag in (("nx", "--nx"), ("ny", "--ny"), ("steps", "--steps"), ("dt", "--dt"),
                          ("viscosity", "--viscosity"), ("forcing", "--forcing"),
                          ("initial", "--initial"), ("advection", "--advection"),
                          ("time_scheme", "--time-scheme"), ("output_every", "--output-every"),
                          ("checkpoint_every", "--checkpoint-every")):
            command.extend([flag, str(config[key])])
        job_id = run_id
        log = output.with_suffix(".log")
        with self.lock:
            self.jobs[job_id] = {"id": job_id, "kind": "simulation", "status": "QUEUED",
                                 "config": config, "command": command, "output": str(output), "log": str(log)}
        thread = threading.Thread(target=self.run_job, args=(job_id, command, log, None, 2 * 60 * 60), daemon=True)
        thread.start()
        return self.jobs[job_id]


def make_handler(state):
    class Handler(BaseHTTPRequestHandler):
        server_version = "ProofObservatory/1"

        def log_message(self, fmt, *args):
            print("[workbench] " + fmt % args)

        def send_bytes(self, body, content_type="application/json; charset=utf-8", status=200):
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.end_headers()
            self.wfile.write(body)

        def send_json(self, value, status=200):
            self.send_bytes(json.dumps(value, ensure_ascii=False).encode("utf-8"), status=status)

        def do_GET(self):
            parsed = urllib.parse.urlparse(self.path)
            query = urllib.parse.parse_qs(parsed.query)
            if parsed.path == "/":
                self._asset("index.html", "text/html; charset=utf-8")
            elif parsed.path == "/assets/app.js":
                self._asset("app.js", "text/javascript; charset=utf-8")
            elif parsed.path == "/assets/style.css":
                self._asset("style.css", "text/css; charset=utf-8")
            elif parsed.path == "/api/overview":
                snapshot = state.read_json(state.snapshot) or {}
                self.send_json({"snapshot": snapshot, "reports": state.report_list(),
                                "history": state.history, "simulations": state.simulation_list()})
            elif parsed.path == "/api/source":
                relative = query.get("path", [""])[0]
                try:
                    candidate = (state.root / relative).resolve(strict=True)
                    candidate.relative_to(state.root)
                    if candidate.suffix != ".lean" or not candidate.is_file():
                        raise ValueError("source path must be a Lean file")
                    self.send_json({"path": relative, "text": candidate.read_text(encoding="utf-8", errors="replace")})
                except (OSError, ValueError):
                    self.send_json({"error": "Lean source is unavailable or outside the artifact"}, 404)
            elif parsed.path == "/api/simulation":
                run_id = query.get("id", [""])[0]
                directory = state.resolve_simulation(run_id)
                if not directory:
                    self.send_json({"error": "simulation not found"}, 404)
                else:
                    run = state.read_json(directory / "run.json") or {}
                    try:
                        csv = (directory / "diagnostics.csv").read_text(encoding="utf-8")
                    except OSError:
                        csv = ""
                    frames = sorted(int(m.group(1)) for p in directory.glob("vorticity_*.svg")
                                    if (m := re.fullmatch(r"vorticity_(\d+)\.svg", p.name)))
                    self.send_json({"id": run_id, "run": run, "diagnostics_csv": csv, "frames": frames})
            elif parsed.path == "/api/frame":
                run_id = query.get("id", [""])[0]
                name = query.get("name", [""])[0]
                directory = state.resolve_simulation(run_id)
                if not directory or not re.fullmatch(r"(?:vorticity_\d+\.svg|field_\d+\.vtk)", name):
                    self.send_json({"error": "frame not found"}, 404)
                else:
                    mime = "image/svg+xml" if name.endswith(".svg") else "text/plain; charset=utf-8"
                    try:
                        body = (directory / name).read_bytes()
                        self.send_bytes(body, mime)
                    except OSError:
                        self.send_json({"error": "frame not found"}, 404)
            elif parsed.path == "/api/jobs":
                with state.lock:
                    self.send_json(list(state.jobs.values()))
            elif parsed.path == "/api/history":
                self.send_json(state.history)
            elif parsed.path == "/api/report":
                try:
                    i = int(query.get("index", ["-1"])[0])
                    reports = state.report_list()
                    self.send_json(reports[i]["report"] if 0 <= i < len(reports) else {"error": "report not found"}, status=200 if 0 <= i < len(reports) else 404)
                except ValueError:
                    self.send_json({"error": "invalid report index"}, 400)
            else:
                self.send_json({"error": "not found"}, 404)

        def _asset(self, name, mime):
            try:
                body = (state.assets / name).read_bytes()
                self.send_bytes(body, mime)
            except OSError:
                self.send_json({"error": "workbench asset unavailable"}, 404)

        def do_POST(self):
            parsed = urllib.parse.urlparse(self.path)
            try:
                length = int(self.headers.get("Content-Length", "0"))
                if length > 1024 * 1024:
                    self.send_json({"error": "request too large"}, 413)
                    return
                data = json.loads(self.rfile.read(length) or b"{}")
                if parsed.path == "/api/verification":
                    job = state.start_verification(str(data.get("mode", "structural")), str(data.get("target", "")))
                elif parsed.path == "/api/simulate":
                    job = state.start_simulation(data)
                elif parsed.path.startswith("/api/cancel/"):
                    job_id = parsed.path.rsplit("/", 1)[-1]
                    with state.lock:
                        process = state.processes.get(job_id)
                    if not process:
                        self.send_json({"error": "job is not running"}, 409)
                        return
                    with state.lock:
                        state.jobs[job_id]["cancel_requested"] = True
                    state._terminate(process)
                    self.send_json({"id": job_id, "status": "INTERRUPTED"})
                    return
                else:
                    self.send_json({"error": "not found"}, 404)
                    return
                self.send_json(job, 202)
            except (ValueError, TypeError, json.JSONDecodeError) as error:
                self.send_json({"error": str(error)}, 400)

    return Handler


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True)
    parser.add_argument("--snapshot", required=True)
    parser.add_argument("--assets", required=True)
    parser.add_argument("--application", required=True)
    parser.add_argument("--workdir", required=True)
    parser.add_argument("--simulation-dir", action="append", default=[])
    parser.add_argument("--report", action="append", default=[])
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--no-open", action="store_true")
    args = parser.parse_args()
    args.simulation_dir = args.simulation_dir[0] if args.simulation_dir else None
    state = Workbench(args)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(state))
    server.daemon_threads = True
    url = f"http://127.0.0.1:{server.server_address[1]}/"
    print(f"Proof Observatory workbench: {url}", flush=True)
    if not args.no_open:
        try:
            webbrowser.open(url)
        except Exception:
            pass
    try:
        server.serve_forever(poll_interval=0.25)
    except KeyboardInterrupt:
        pass
    finally:
        with state.lock:
            running = list(state.processes.values())
        for process in running:
            state._terminate(process)
        server.server_close()


if __name__ == "__main__":
    main()
