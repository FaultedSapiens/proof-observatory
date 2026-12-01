# Offline workbench

`proof-observatory visualize ARTIFACT` builds a fresh structural snapshot and
starts a local Python standard-library HTTP server. The server binds to the
IPv4 loopback interface only. It serves the checked-in HTML/CSS/JavaScript and
reads source/report/simulation data from configured local paths.

## Data and evidence boundaries

The overview snapshot is produced by the C++ artifact inspector, Lean source
indexer, formalization parser, and evidence graph parser. Declaration and
dependency information is source-text analysis; dependency edges are candidate
heuristics. Formalization claims and alignments are metadata. The workbench
labels these boundaries and does not interpret a metadata `proved` value as a
verification result. Evidence edges are loaded only from a valid
`observatory-evidence.yaml` graph whose endpoints exist.

Verification reports retain the command, environment, tool observations,
stdout/stderr, exit code, status and evidence classification. The reports view
does not collapse Lean, Comparator, structural, standalone-kernel, and
numerical evidence into a single pass. New commands are launched through the
same C++ executable used by the CLI. Each process receives a log file; the
report and history paths are shown in the jobs and history views. Cancellation
terminates the child process tree and records an interrupted status.

Numerical runs invoke the actual C++ Navier–Stokes solver with user-selected
grid, step, timestep, viscosity, forcing, initial condition, advection scheme,
time scheme, output interval, and checkpoint interval. The interface consumes
the solver's `run.json`, CSV diagnostics, and SVG frames. Frame playback and
zoom change the displayed solver output; diagnostic plots use the recorded CSV
series. Run comparison reports recorded final diagnostic deltas and does not
claim proof evidence.

The end-to-end workflow also runs a separate unforced, inviscid 2D Euler
experiment (`viscosity = 0`) so this numerical configuration is distinguishable
in the unified report. It is not a numerical test of the artifact's 3D Euler
theorem.

## Work directory

The default directory is `.proof-observatory` under the current working
directory. It contains `snapshot.json`, `history.json`, verification JSON/log
files, and `experiments/` with one directory per numerical run. Supply
`--workdir` to place this generated state elsewhere. Existing report paths can
be loaded with repeated `--report FILE`; `run.json` and `target-build.json` in
the artifact root are discovered automatically.

The application requires Python 3 at runtime for the local HTTP server. No
Python packages are required. `--no-open` supports headless use and automated
integration tests. The server has no authentication because it accepts
connections only on loopback; do not modify its bind address to expose it to a
network without adding an authentication and access-control design.

## Validation

`tests/visualize_integration_test.py PATH_TO_EXECUTABLE` starts the real
workbench with an isolated Lean fixture and exercises HTTP assets, overview,
source path confinement, graph ingestion, reports, structural verification,
numerical execution, SVG frames, and persisted history. Both Windows and Linux
CI run this integration check in Debug and Release builds.
