#include "evidence_graph.hpp"

#include <yaml-cpp/yaml.h>

#include <stdexcept>
#include <unordered_set>

namespace
{
std::string scalar(const YAML::Node& node, const char* key)
{
    return node[key] ? node[key].as<std::string>() : std::string{};
}
}

EvidenceGraph parse_evidence_graph(const std::filesystem::path& file)
{
    const YAML::Node root = YAML::LoadFile(file.string());
    EvidenceGraph graph;
    graph.schema = scalar(root, "schema");
    if (graph.schema != "proof-observatory.evidence.v1")
        throw std::runtime_error("Unsupported evidence graph schema in " + file.string());

    std::unordered_set<std::string> ids;
    const auto nodes = root["nodes"];
    if (nodes && !nodes.IsSequence())
        throw std::runtime_error("Evidence graph nodes must be a YAML sequence");
    if (nodes)
    {
        for (const auto& item : nodes)
        {
            EvidenceNode node;
            node.id = scalar(item, "id");
            node.kind = scalar(item, "kind");
            node.title = scalar(item, "title");
            node.description = scalar(item, "description");
            node.uri = scalar(item, "uri");
            node.declaration = scalar(item, "declaration");
            node.status = scalar(item, "status");
            if (node.id.empty() || node.kind.empty())
                throw std::runtime_error("Every evidence graph node needs non-empty id and kind");
            if (!ids.insert(node.id).second)
                throw std::runtime_error("Duplicate evidence graph node id: " + node.id);
            graph.nodes.push_back(std::move(node));
        }
    }

    const auto edges = root["edges"];
    if (edges && !edges.IsSequence())
        throw std::runtime_error("Evidence graph edges must be a YAML sequence");
    if (edges)
    {
        for (const auto& item : edges)
        {
            EvidenceEdge edge{scalar(item, "from"), scalar(item, "relation"), scalar(item, "to")};
            if (edge.from.empty() || edge.to.empty() || edge.relation.empty())
                throw std::runtime_error("Every evidence graph edge needs from, relation, and to");
            if (!ids.contains(edge.from) || !ids.contains(edge.to))
                throw std::runtime_error("Evidence graph edge has an unknown endpoint: " + edge.from + " -> " + edge.to);
            graph.edges.push_back(std::move(edge));
        }
    }
    return graph;
}
