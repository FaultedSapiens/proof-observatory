#include "evidence_graph.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

int main()
{
    namespace fs = std::filesystem;
    const auto path = fs::temp_directory_path() / "proof_observatory_evidence_test.yaml";
    {
        std::ofstream out(path);
        out << "schema: proof-observatory.evidence.v1\n"
               "nodes:\n"
               "  - {id: claim-1, kind: claim, title: Main result}\n"
               "  - {id: criticism-1, kind: criticism, title: Scope concern, status: open, declaration: Demo.result}\n"
               "  - {id: source-1, kind: source, title: Paper, uri: https://example.org/paper}\n"
               "edges:\n"
               "  - {from: criticism-1, relation: challenges, to: claim-1}\n"
               "  - {from: source-1, relation: supports, to: criticism-1}\n";
    }
    const auto graph = parse_evidence_graph(path);
    if (graph.nodes.size() != 3 || graph.edges.size() != 2 ||
        graph.nodes[1].status != "open" || graph.nodes[1].declaration != "Demo.result")
        return 1;
    {
        std::ofstream out(path);
        out << "schema: proof-observatory.evidence.v1\n"
               "nodes: [{id: only, kind: source}]\n"
               "edges: [{from: only, relation: supports, to: missing}]\n";
    }
    bool rejected = false;
    try { (void)parse_evidence_graph(path); }
    catch (const std::runtime_error&) { rejected = true; }
    fs::remove(path);
    return rejected ? 0 : 2;
}
