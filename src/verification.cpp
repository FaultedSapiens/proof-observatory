#include "verification.hpp"

#include "artifact_stage.hpp"
#include "comparator_environment.hpp"
#include "evidence_graph.hpp"
#include "formalization.hpp"
#include "lean_indexer.hpp"
#include "process.hpp"

#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace
{
std::string json(const std::string& value)
{
    std::ostringstream out;
    out << '"';
    for (const unsigned char c : value)
    {
        switch (c)
        {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (c < 0x20) out << "\\u" << std::hex << std::setw(4)
                              << std::setfill('0') << static_cast<int>(c) << std::dec;
            else out << static_cast<char>(c);
        }
    }
    out << '"';
    return out.str();
}

std::string base64_encode(std::string_view value)
{
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve((value.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < value.size(); i += 3)
    {
        const unsigned a = static_cast<unsigned char>(value[i]);
        const unsigned b = i + 1 < value.size() ? static_cast<unsigned char>(value[i + 1]) : 0;
        const unsigned c = i + 2 < value.size() ? static_cast<unsigned char>(value[i + 2]) : 0;
        result += alphabet[a >> 2];
        result += alphabet[((a & 3) << 4) | (b >> 4)];
        result += i + 1 < value.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=';
        result += i + 2 < value.size() ? alphabet[c & 63] : '=';
    }
    return result;
}

std::string shell_quote(std::string_view value)
{
    std::string result = "'";
    for (const char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
    return result + "'";
}

bool is_wsl_unc_path(const fs::path& root)
{
    const std::string root_text = root.string();
    return root_text.rfind("\\\\wsl.localhost\\", 0) == 0 || root_text.rfind("\\\\wsl$\\", 0) == 0;
}

std::string quote_command_argument(std::string_view value, const fs::path& root)
{
#if !defined(_WIN32)
    (void)root;
    return shell_quote(value);
#else
    if (is_wsl_unc_path(root))
        return shell_quote(value);
    std::string quoted = "\"";
    for (const char c : value)
    {
        if (c == '"') quoted += "\\\"";
        else quoted += c;
    }
    return quoted + "\"";
#endif
}

std::string utc_now()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t value = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &value);
#else
    gmtime_r(&value, &tm);
#endif
    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

struct CommandEvidence
{
    std::string command;
    ProcessResult result;
    bool execution_error = false;
    long long elapsed_ms = 0;
};

std::string command_status(const CommandEvidence& item)
{
    if (item.execution_error) return "ERROR";
    if (item.result.timed_out) return "TIMEOUT";
    if (item.result.interrupted) return "INTERRUPTED";
    if (item.result.exit_code == 0) return "PASS";
    const std::string text = item.result.output + item.result.error_output;
    if (item.result.exit_code == 127 || text.find("command not found") != std::string::npos ||
        text.find("requires executable") != std::string::npos || text.find("not recognized as an internal") != std::string::npos)
        return "UNAVAILABLE";
    return "FAIL";
}

CommandEvidence execute(const std::string& command, const fs::path& root,
                       std::chrono::milliseconds timeout = std::chrono::minutes(30))
{
    CommandEvidence evidence;
    evidence.command = command;
    const auto started = std::chrono::steady_clock::now();
    try { evidence.result = run_command(command, root.string(), timeout); }
    catch (const std::exception& error)
    {
        evidence.result.exit_code = -1;
        evidence.execution_error = true;
        evidence.result.error_output = error.what();
    }
    evidence.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    return evidence;
}

std::string read_file(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string comparator_failure_from_commands(const std::vector<CommandEvidence>& commands)
{
    for (const auto& item : commands)
    {
        if (item.result.exit_code == 0) continue;
        if (item.command.find("lake exe comparator ") != std::string::npos)
            return std::string(classify_comparator_failure(item.result.output, item.result.error_output));
        if (item.command.find("ComparatorChallenges") != std::string::npos)
            return "configuration_listing_error";
    }
    return "none";
}

void write_report(const fs::path& report_path, const fs::path& root, const VerificationOptions& options,
                  const std::string& commit, const std::string& status, const std::string& toolchain,
                  const std::string& repository_url, const std::string& file_hashes,
                  const std::string& started_at, const std::string& environment,
                  const std::vector<CommandEvidence>& commands,
                  int action_exit, const std::string& action_status,
                  const LeanIndex* index, const Formalization* formalization,
                  const EvidenceGraph* evidence_graph)
{
    const std::string comparator_failure = comparator_failure_from_commands(commands);
    std::ofstream out(report_path, std::ios::binary);
    if (!out) throw std::runtime_error("Cannot create verification report: " + report_path.string());
    out << "{\n  \"schema\": \"proof-observatory.verification.v3\",\n"
        << "  \"started_at_utc\": " << json(started_at) << ",\n"
        << "  \"mode\": " << json(options.mode) << ",\n"
        << "  \"report_path\": " << json(fs::absolute(report_path).string()) << ",\n"
        << "  \"verification_class\": " << json(verification_class_for_mode(options.mode)) << ",\n"
        << "  \"evidence_type\": " << json(options.mode == "full" ? "full_lake_build" :
            options.mode == "module" || options.mode == "file" ? "targeted_lean_check" :
            options.mode == "axioms" ? "lean_kernel_axiom_audit" :
            options.mode == "comparator-preflight" ? "comparator_environment_preflight" :
            options.mode == "comparator" ? "comparator_run" :
            options.mode == "structural" ? "heuristic_structural_analysis" : "metadata_provenance") << ",\n"
        << "  \"comparator_status\": " << (options.mode == "comparator" ? json(action_status) : "null") << ",\n"
        << "  \"comparator_failure_class\": " << (options.mode == "comparator" ? json(comparator_failure) : "null") << ",\n"
        << "  \"comparator_export_cache_status\": " << (options.mode == "comparator" ? json("unsupported_by_pinned_comparator") : "null") << ",\n"
        << "  \"run_status\": " << json(action_status) << ",\n"
        << "  \"interpretation\": \"Compilation establishes Lean acceptance of the checked inputs under this environment; it does not independently establish mathematical correctness. Comparator results are evidence from the named Comparator configuration only.\",\n"
        << "  \"artifact\": {\n    \"root\": " << json(root.string()) << ",\n"
        << "    \"repository_identity\": " << json(repository_url.empty() ? "unavailable" : repository_url) << ",\n"
        << "    \"git_commit\": " << json(commit) << ",\n"
        << "    \"git_status_porcelain\": " << json(status) << ",\n"
        << "    \"git_clean\": " << (status.empty() && !commit.empty() ? "true" : "false") << ",\n"
        << "    \"git_identity\": " << json(commands.size() > 4 ? commands[4].result.output : "unavailable") << ",\n"
        << "    \"dependency_revisions\": " << json(commands.size() > 5 ? commands[5].result.output : "unavailable") << ",\n"
        << "    \"lean_toolchain_pin\": " << (toolchain.empty() ? "null" : json(toolchain)) << ",\n"
        << "    \"tracked_file_sha256_manifest\": " << (file_hashes.empty() ? "null" : json(file_hashes)) << "\n  },\n"
        << "  \"environment\": {\"description\": " << json(environment)
        << ", \"runtime\": " << json(commands.size() > 6 ? commands[6].result.output : "unavailable") << "},\n"
        << "  \"target\": " << (options.target.empty() ? "null" : json(options.target)) << ",\n"
        << "  \"commands\": [";
    for (std::size_t i = 0; i < commands.size(); ++i)
    {
        const auto& item = commands[i];
        if (i) out << ',';
        out << "\n    {\"command\": " << json(item.command)
            << ", \"exit_code\": " << item.result.exit_code
            << ", \"timed_out\": " << (item.result.timed_out ? "true" : "false")
            << ", \"interrupted\": " << (item.result.interrupted ? "true" : "false")
            << ", \"status\": " << json(command_status(item))
            << ", \"elapsed_ms\": " << item.elapsed_ms
            << ", \"stdout\": " << json(item.result.output)
            << ", \"stderr\": " << json(item.result.error_output) << '}';
    }
    if (!commands.empty()) out << '\n';
    out << "  ],\n  \"action_exit_code\": " << action_exit << ",\n"
        << "  \"claims\": [";
    if (formalization)
    {
        for (std::size_t i = 0; i < formalization->main_results.size(); ++i)
        {
            const auto& claim = formalization->main_results[i];
            if (i) out << ',';
            out << "{\"id\":" << json("formalization.main_results." + std::to_string(i))
                << ",\"description\":" << json(claim.description) << ",\"declaration\":" << json(claim.declaration)
                << ",\"file\":" << json(claim.file.generic_string()) << ",\"metadata_sorry_count\":" << claim.sorry_count
                << ",\"metadata_axioms\":[";
            for (std::size_t j = 0; j < claim.axioms.size(); ++j) { if (j) out << ','; out << json(claim.axioms[j]); }
            out << "],\"evidence_class\":\"formalization_yaml_metadata\"}";
        }
    }
    out << "],\n  \"alignments\": [";
    if (formalization)
    {
        for (std::size_t i = 0; i < formalization->alignments.size(); ++i)
        {
            const auto& item = formalization->alignments[i];
            if (i) out << ',';
            out << "{\"source_statement\":" << json(item.source) << ",\"lean_declaration\":" << json(item.lean)
                << ",\"module\":" << json(item.module) << ",\"status\":" << json(item.status)
                << ",\"evidence_class\":\"authoritative_alignment_metadata\"}";
        }
    }
    out << "],\n  \"evidence_status\": {\"metadata\":\"observed\",\"structural\":"
        << json(index ? "PASS" : "NOT_RUN") << ",\"lean\":"
        << json(options.mode == "file" || options.mode == "module" || options.mode == "full" || options.mode == "axioms" ?
                action_status : "NOT_RUN")
        << ",\"comparator\":" << json(options.mode == "comparator" ?
                action_status : "NOT_RUN")
        << ",\"numerical\":\"NOT_INCLUDED_IN_THIS_VERIFICATION_RUN\"},\n"
        << "  \"produced_outputs\": [" << json(fs::absolute(report_path).string()) << "],\n"
        << "  \"checked_scope\": " << json(options.mode == "full" ? "all Lake default targets" :
              options.mode == "module" || options.mode == "file" ? "one Lean source file; imports resolved by the pinned Lake environment" :
              options.mode == "axioms" ? "#print axioms for every declaration listed in formalization.yaml" :
              options.mode == "structural" ? "source-text structural index; no Lean compilation performed" :
              options.mode == "comparator" ? "Comparator configurations present in ComparatorChallenges" :
              options.mode == "comparator-preflight" ? "WSL Comparator helper resolution and Lake LEAN_PATH" : "repository metadata only") << ",\n"
        << "  \"limitations\": [\"Numerical simulation is not proof evidence.\", \"Lexical dependency candidates are not elaborated Lean dependencies.\"],\n"
        << "  \"evidence_graph\": {\"manifest\": " << json(evidence_graph ? "observatory-evidence.yaml" : "not_provided")
        << ", \"status\": " << json(evidence_graph ? "loaded" : "NOT_PROVIDED") << ", \"nodes\": [";
    if (evidence_graph)
    {
        for (std::size_t i = 0; i < evidence_graph->nodes.size(); ++i)
        {
            const auto& node = evidence_graph->nodes[i];
            if (i) out << ',';
            out << "{\"id\":" << json(node.id) << ",\"kind\":" << json(node.kind)
                << ",\"title\":" << json(node.title) << ",\"description\":" << json(node.description)
                << ",\"uri\":" << json(node.uri) << ",\"declaration\":" << json(node.declaration)
                << ",\"status\":" << json(node.status) << '}';
        }
    }
    out << "], \"edges\": [";
    if (evidence_graph)
    {
        for (std::size_t i = 0; i < evidence_graph->edges.size(); ++i)
        {
            const auto& edge = evidence_graph->edges[i];
            if (i) out << ',';
            out << "{\"from\":" << json(edge.from) << ",\"relation\":" << json(edge.relation)
                << ",\"to\":" << json(edge.to) << '}';
        }
    }
    out << "]}";
    if (index)
    {
        out << ",\n  \"structural\": {\"evidence_level\": \"lexical_heuristic\", \"lean_files\": " << index->files.size()
            << ", \"declarations\": " << index->declarations.size()
            << ", \"lexical_dependency_candidates\": " << index->dependencies.size()
            << ", \"lexical_sorry_token_occurrences_including_comments_and_strings\": " << index->lexical_sorry_occurrences
            << ", \"lexical_axiom_token_occurrences_including_comments_and_strings\": " << index->lexical_axiom_occurrences
            << ", \"file_fingerprint\": \"FNV-1a-64 (non-cryptographic)\", \"alignments\": [";
        if (formalization)
        {
            for (std::size_t i = 0; i < formalization->alignments.size(); ++i)
            {
                const auto& a = formalization->alignments[i];
                if (i) out << ',';
                const auto final_dot = a.lean.find_last_of('.');
                const std::string leaf = final_dot == std::string::npos ? a.lean : a.lean.substr(final_dot + 1);
                const bool candidate_found = index->symbols.find(leaf) != index->symbols.end();
                out << "{\"source\": " << json(a.source) << ", \"lean\": " << json(a.lean)
                    << ", \"module\": " << json(a.module) << ", \"status\": " << json(a.status)
                    << ", \"declaration_name_candidate_found\": " << (candidate_found ? "true" : "false")
                    << ", \"alignment_evidence\": \"lexical_name_match_only\"}";
            }
        }
        out << "]}";
    }
    out << "\n}\n";
    if (!out) throw std::runtime_error("Failed while writing verification report: " + report_path.string());
}
} // namespace

int run_verification(const fs::path& artifact_root, const VerificationOptions& options)
{
    const std::string started_at = utc_now();
    const fs::path root = fs::absolute(normalize_wsl_unc_path(artifact_root));
    if (options.mode != "metadata" && options.mode != "structural" && options.mode != "file" &&
        options.mode != "module" && options.mode != "axioms" && options.mode != "full" && options.mode != "comparator" &&
        options.mode != "comparator-preflight")
        throw std::invalid_argument("verify mode must be metadata, structural, file, module, axioms, full, comparator-preflight, or comparator");
    if ((options.mode == "file" || options.mode == "module") && options.target.empty())
        throw std::invalid_argument("verify mode " + options.mode + " requires --target");
    const bool has_lakefile = fs::exists(root / "lakefile.toml");
    const bool lake_required = options.mode == "file" || options.mode == "module" || options.mode == "axioms" || options.mode == "full" ||
        options.mode == "comparator" || options.mode == "comparator-preflight";

    std::vector<CommandEvidence> commands;
    const auto run = [&](const std::string& command,
                         std::chrono::milliseconds timeout = std::chrono::minutes(30)) -> const CommandEvidence& {
        std::cerr << "[verify] running: " << command << '\n';
        commands.push_back(execute(command, root, timeout));
        std::cerr << "[verify] finished: status=" << command_status(commands.back()) << " exit=" << commands.back().result.exit_code
                  << " timeout=" << (commands.back().result.timed_out ? "yes" : "no")
                  << " elapsed_ms=" << commands.back().elapsed_ms << '\n';
        return commands.back();
    };
    const auto& git = run("git rev-parse HEAD");
    std::string commit = git.result.exit_code == 0 ? git.result.output : "";
    while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
    const auto& git_status = run("git status --porcelain");
    std::string status = git_status.result.exit_code == 0 ? git_status.result.output : "git status unavailable";
    while (!status.empty() && (status.back() == '\n' || status.back() == '\r')) status.pop_back();
    const auto& remote = run("git remote get-url origin");
    std::string repository_url = remote.result.exit_code == 0 ? remote.result.output : "";
    while (!repository_url.empty() && (repository_url.back() == '\n' || repository_url.back() == '\r')) repository_url.pop_back();
#ifdef _WIN32
    const auto& identity = run(is_wsl_unc_path(root) ? "git config user.name && git config user.email" : "git config user.name & git config user.email", std::chrono::seconds(10));
#else
    const auto& identity = run("git config user.name && git config user.email", std::chrono::seconds(10));
#endif
    (void)identity;
    const auto& dependencies = run("git submodule status", std::chrono::seconds(10));
    (void)dependencies;
#ifdef _WIN32
    const auto& hashes = run(is_wsl_unc_path(root) ? "git ls-files -z | xargs -0 -r sha256sum" :
        "powershell -NoProfile -Command \"git ls-files | ForEach-Object { (Get-FileHash -Algorithm SHA256 $_).Hash + '  ' + $_ }\"");
#else
    const auto& hashes = run("git ls-files -z | xargs -0 -r sha256sum");
#endif
    const std::string file_hashes = hashes.result.exit_code == 0 ? hashes.result.output : "";
    std::string toolchain = read_file(root / "lean-toolchain");
    while (!toolchain.empty() && (toolchain.back() == '\n' || toolchain.back() == '\r')) toolchain.pop_back();
#ifdef _WIN32
    const auto& runtime = run(is_wsl_unc_path(root) ?
        "printf 'host='; uname -srm; printf 'lean='; command -v lean; lean --version; printf 'lake='; command -v lake; lake --version" :
        "cmd /c ver & where.exe lean & lean --version & where.exe lake & lake --version", std::chrono::seconds(12));
#else
    const auto& runtime = run("printf 'host='; uname -srm; printf 'lean='; command -v lean; lean --version; printf 'lake='; command -v lake; lake --version", std::chrono::seconds(12));
#endif
    (void)runtime;
#ifdef _WIN32
    const auto& environment_result = run(is_wsl_unc_path(root) ? "cat lean-toolchain; test -f lake-manifest.json && sha256sum lake-manifest.json" : "type lean-toolchain & if exist lake-manifest.json certutil -hashfile lake-manifest.json SHA256", std::chrono::seconds(10));
#else
    const auto& environment_result = run("cat lean-toolchain; test -f lake-manifest.json && sha256sum lake-manifest.json", std::chrono::seconds(10));
#endif
    const std::string environment = environment_result.result.output;

    int action_exit = 0;
    std::string action_status = "PASS";
    LeanIndex index;
    Formalization formalization;
    bool has_index = false;
    bool has_formalization = false;
    EvidenceGraph evidence_graph;
    bool has_evidence_graph = false;
    try
    {
    if (fs::exists(root / "formalization.yaml"))
    {
        formalization = parse_formalization(root / "formalization.yaml");
        has_formalization = true;
    }
    if (fs::exists(root / "observatory-evidence.yaml"))
    {
        evidence_graph = parse_evidence_graph(root / "observatory-evidence.yaml");
        has_evidence_graph = true;
    }
    if (lake_required && !has_lakefile)
    {
        CommandEvidence missing;
        missing.command = "lakefile.toml required by verification mode";
        missing.result.exit_code = 127;
        missing.result.error_output = "No lakefile.toml found in artifact: " + root.string();
        commands.push_back(std::move(missing));
        action_exit = 127;
        action_status = "UNAVAILABLE";
    }
    else if (options.mode == "structural")
    {
        std::cerr << "[verify] structural: beginning artifact staging\n";
        auto staged = stage_artifact_for_analysis(root);
        std::cerr << "[verify] structural: staging complete; indexing local source tree\n";
        index = build_lean_index(staged.root);
        std::cerr << "[verify] structural: source index complete\n";
        const auto metadata = staged.root / "formalization.yaml";
        if (fs::exists(metadata) && !has_formalization) { formalization = parse_formalization(metadata); has_formalization = true; }
        has_index = true;
    }
    else if (options.mode == "full")
    {
        const auto& result = run("lake build");
        action_exit = result.result.exit_code;
        action_status = command_status(result);
    }
    else if (options.mode == "module" || options.mode == "file")
    {
        std::string target = options.target;
        std::replace(target.begin(), target.end(), '\\', '/');
        if (options.mode == "module")
        {
            std::replace(target.begin(), target.end(), '.', '/');
            target += ".lean";
        }
        const fs::path relative(target);
        if (relative.is_absolute() || target.find("..") != std::string::npos)
            throw std::invalid_argument("target must be a path or module inside the artifact");
        if (!fs::exists(root / relative))
        {
            CommandEvidence missing;
            missing.command = "Lean target " + target;
            missing.result.exit_code = 127;
            missing.result.error_output = "Lean target does not exist: " + target;
            commands.push_back(std::move(missing));
            action_exit = 127;
            action_status = "UNAVAILABLE";
        }
        else
        {
            const auto& result = run("lake env lean " + quote_command_argument(target, root));
            action_exit = result.result.exit_code;
            action_status = command_status(result);
        }
    }
    else if (options.mode == "axioms")
    {
        if (!has_formalization || formalization.main_results.empty())
        {
            CommandEvidence missing;
            missing.command = "formalization.yaml theorem declarations required for axiom audit";
            missing.result.exit_code = 127;
            missing.result.error_output = "No formalization main_results declarations are available to audit.";
            commands.push_back(std::move(missing));
            action_exit = 127;
            action_status = "UNAVAILABLE";
        }
        else
        {
            const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
            const fs::path audit_file = fs::temp_directory_path() /
                ("proof-observatory-axioms-" + std::to_string(token) + ".lean");
            std::ostringstream audit_contents;
            std::set<std::string> modules;
            for (const auto& claim : formalization.main_results)
            {
                std::string module = claim.file.generic_string();
                std::replace(module.begin(), module.end(), '\\', '/');
                if (module.size() > 5 && module.substr(module.size() - 5) == ".lean") module.resize(module.size() - 5);
                std::replace(module.begin(), module.end(), '/', '.');
                if (!module.empty()) modules.insert(std::move(module));
            }
            for (const auto& module : modules) audit_contents << "import " << module << '\n';
            audit_contents << '\n';
            for (const auto& claim : formalization.main_results)
                audit_contents << "#print axioms " << claim.declaration << '\n';
            const std::string contents = audit_contents.str();
            const CommandEvidence* result = nullptr;
            if (is_wsl_unc_path(root))
            {
                const std::string command = "audit_file=$(mktemp /tmp/proof-observatory-axioms.XXXXXX.lean) || exit $?; "
                    "trap 'rm -f \"$audit_file\"' EXIT; printf '%s' '" + base64_encode(contents) +
                    "' | base64 -d > \"$audit_file\" || exit $?; lake env lean \"$audit_file\"";
                result = &run(command);
            }
            else
            {
                std::ofstream audit(audit_file, std::ios::binary | std::ios::trunc);
                if (!audit) throw std::runtime_error("Cannot create temporary axiom audit input: " + audit_file.string());
                audit << contents;
                audit.close();
                if (!audit) throw std::runtime_error("Failed writing temporary axiom audit input");
                result = &run("lake env lean " + quote_command_argument(audit_file.string(), root));
                std::error_code cleanup_error;
                fs::remove(audit_file, cleanup_error);
            }
            action_exit = result->result.exit_code;
            action_status = command_status(*result);
        }
    }
    else if (options.mode == "comparator-preflight")
    {
        if (!is_wsl_unc_path(root))
        {
#ifdef _WIN32
            CommandEvidence unsupported;
            unsupported.command = "Comparator preflight on native Windows";
            unsupported.result.exit_code = 127;
            unsupported.result.error_output = "Comparator preflight requires WSL or Linux.";
            commands.push_back(std::move(unsupported));
            action_exit = 127;
            action_status = "UNAVAILABLE";
#else
            const std::string command = std::string(comparator_tool_environment_setup) + "\n" +
                "lake_path=\"$(lake env printenv LEAN_PATH)\" || exit $?; "
                "case \":$lake_path:\" in *\":$PWD/.lake/build/lib/lean:\"*) "
                "printf 'Lake LEAN_PATH contains the artifact build library.\\n';; "
                "*) printf 'COMPARATOR_ENVIRONMENT_ERROR: Lake LEAN_PATH lacks the artifact build library.\\n' >&2; exit 125;; esac";
            const auto& result = run(command);
            action_exit = result.result.exit_code;
            action_status = command_status(result);
#endif
        }
        else
        {
        const std::string lake_path_check =
            "lake_path=\"$(lake env printenv LEAN_PATH)\" || exit $?; "
            "case \":$lake_path:\" in *\":$PWD/.lake/build/lib/lean:\"*) "
            "printf 'Lake LEAN_PATH contains the artifact build library.\\n';; "
            "*) printf 'COMPARATOR_ENVIRONMENT_ERROR: Lake LEAN_PATH lacks the artifact build library.\\n' >&2; exit 125;; esac";
        const std::string command = (is_wsl_unc_path(root) ?
            std::string(comparator_tool_environment_setup) + "\n" : std::string{}) + lake_path_check;
        const auto& result = run(command);
        action_exit = result.result.exit_code;
        action_status = command_status(result);
        }
    }
    else if (options.mode == "comparator")
    {
        // `lake exe` is intentional: Comparator's sandbox forwards LEAN_PATH
        // from its parent process to lean4export. Invoking its binary directly
        // loses Lake's package search path and can fail with an unknown module
        // prefix before export begins.
        const auto listing = run("find ComparatorChallenges -maxdepth 1 -type f -name '*.json' -print 2>/dev/null | sort");
        if (listing.result.exit_code != 0)
        {
            action_exit = listing.result.exit_code;
            action_status = command_status(listing);
        }
        else
        {
            std::istringstream paths(listing.result.output);
            std::string config;
            bool found = false;
            while (std::getline(paths, config))
            {
                if (config.empty()) continue;
                found = true;
                const std::string command = (is_wsl_unc_path(root) ?
                    std::string(comparator_tool_environment_setup) + "\n" : std::string{}) +
                    "lake exe comparator " + quote_command_argument(config, root);
                const auto& result = run(command);
                if (result.result.exit_code != 0)
                {
                    action_exit = result.result.exit_code;
                    action_status = command_status(result);
                }
            }
            if (!found)
            {
                CommandEvidence missing;
                missing.command = "ComparatorChallenges configuration discovery";
                missing.result.exit_code = 127;
                missing.result.error_output = "No Comparator JSON configurations found.";
                commands.push_back(std::move(missing));
                action_exit = 127;
                action_status = "UNAVAILABLE";
            }
        }
    }
    }
    catch (const std::exception& error)
    {
        action_exit = 2;
        action_status = "ERROR";
        CommandEvidence diagnostic;
        diagnostic.command = "Proof Observatory verification orchestration";
        diagnostic.result.exit_code = 2;
        diagnostic.execution_error = true;
        diagnostic.result.error_output = error.what();
        commands.push_back(std::move(diagnostic));
    }

    write_report(options.report_path, root, options, commit, status, toolchain, repository_url,
                 file_hashes, started_at, environment, commands,
                 action_exit, action_status, has_index ? &index : nullptr, has_formalization ? &formalization : nullptr,
                 has_evidence_graph ? &evidence_graph : nullptr);
    std::cout << "Verification mode " << options.mode << " completed (" << action_status << ", exit " << action_exit << ").\n"
              << "Report: " << fs::absolute(options.report_path).string() << '\n';
    if (action_exit != 0) return 3;
    return 0;
}
