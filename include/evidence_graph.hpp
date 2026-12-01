#pragma once

#include <filesystem>
#include <string>
#include <vector>

struct EvidenceNode
{
    std::string id;
    std::string kind;
    std::string title;
    std::string description;
    std::string uri;
    std::string declaration;
    std::string status;
};

struct EvidenceEdge
{
    std::string from;
    std::string relation;
    std::string to;
};

struct EvidenceGraph
{
    std::string schema;
    std::vector<EvidenceNode> nodes;
    std::vector<EvidenceEdge> edges;
};

// Optional artifact-side manifest: observatory-evidence.yaml. References are
// validated so a report cannot silently lose a criticism/source relationship.
EvidenceGraph parse_evidence_graph(const std::filesystem::path& file);
