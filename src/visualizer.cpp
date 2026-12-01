#include "visualizer.hpp"

#include "evidence_graph.hpp"
#include "formalization.hpp"
#include "inspector.hpp"
#include "lean_indexer.hpp"
#include "process.hpp"
#include "snapshot.hpp"

#include <array>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
fs::path runtime_dir()
{
#ifdef PROOF_OBSERVATORY_RUNTIME_DIR
    return PROOF_OBSERVATORY_RUNTIME_DIR;
#else
    return fs::current_path();
#endif
}

fs::path current_executable(const fs::path& fallback)
{
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size > 0 && size < buffer.size()) { buffer.resize(size); return fs::path(buffer); }
#else
    std::array<char, 4096> buffer{};
    const auto size = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (size > 0) return fs::path(std::string(buffer.data(), static_cast<std::size_t>(size)));
#endif
    return fs::absolute(fallback);
}
}

int run_visualizer(const fs::path& artifact_root,
                   const std::vector<fs::path>& reports,
                   const fs::path& simulation_dir,
                   const fs::path& requested_workdir,
                   const fs::path& application,
                   unsigned short port,
                   bool open_browser)
{
    const fs::path root = fs::absolute(artifact_root);
    const fs::path workdir = fs::absolute(requested_workdir);
    fs::create_directories(workdir);
    const fs::path snapshot_path = workdir / "snapshot.json";
    fs::path base_dir = runtime_dir();
    if (!fs::exists(base_dir / "web" / "index.html"))
        base_dir = fs::absolute(application).parent_path().parent_path() / "share" / "proof-observatory";
    const fs::path asset_dir = base_dir / "web";
    const fs::path server_script = base_dir / "visualize_server.py";
    if (!fs::exists(asset_dir / "index.html") || !fs::exists(server_script))
        throw std::runtime_error("Workbench assets are missing next to the application. Reinstall Proof Observatory with its web assets.");

    const ArtifactInfo artifact = inspect_artifact(root);
    Formalization formalization;
    if (artifact.has_formalization)
        formalization = parse_formalization(root / "formalization.yaml");
    EvidenceGraph graph;
    const bool has_graph = fs::exists(root / "observatory-evidence.yaml");
    if (has_graph) graph = parse_evidence_graph(root / "observatory-evidence.yaml");
    const LeanIndex index = build_lean_index(root);
    write_snapshot_json(snapshot_path, artifact, formalization, index, has_graph ? &graph : nullptr);

#ifdef _WIN32
    const std::string python = "python";
#else
    const std::string python = "python3";
#endif
    std::vector<std::string> arguments{server_script.string(), "--root", root.string(),
        "--snapshot", snapshot_path.string(), "--assets", asset_dir.string(),
        "--application", current_executable(application).string(), "--workdir", workdir.string(),
        "--port", std::to_string(port)};
    if (!open_browser) arguments.push_back("--no-open");
    if (!simulation_dir.empty())
    {
        arguments.push_back("--simulation-dir");
        arguments.push_back(fs::absolute(simulation_dir).string());
    }
    for (const auto& report : reports)
    {
        arguments.push_back("--report");
        arguments.push_back(fs::absolute(report).string());
    }

    std::cout << "Indexing " << index.files.size() << " Lean modules for the workbench.\n"
              << "Workbench URL: http://127.0.0.1:" << port << "/\n"
              << "Press Ctrl+C in this terminal to stop the local server.\n" << std::flush;
    const ProcessResult result = run_program(python, arguments, "", std::chrono::milliseconds::zero());
    if (result.exit_code != 0)
        std::cerr << result.error_output << result.output;
    if (result.interrupted) return 130;
    return result.exit_code;
}
