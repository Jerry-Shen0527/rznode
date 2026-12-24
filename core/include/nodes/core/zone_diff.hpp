#pragma once

#include <nodes/core/io/json.hpp>
#include <nodes/core/node.hpp>

RUZINO_NAMESPACE_OPEN_SCOPE

// simulation_out has transient feedback in Node::storage. Its authored
// settings use the separate serialized channel and never move with feedback.
struct ZoneDiffSettings {
    std::string strategy = "checkpoint";
    int steps = 64;
    int stride = 0;  // automatic
    double tolerance = 1.e-9;
    double adjoint_tolerance = 1.e-10;
    int gmres_limit = 300;
    std::string rule;

    static const Node& output(const Node& node)
    {
        if (node.typeinfo->id_name == "simulation_out")
            return node;
        if (node.typeinfo->id_name == "simulation_in" && node.paired_node &&
            node.paired_node->typeinfo->id_name == "simulation_out")
            return *node.paired_node;
        throw std::invalid_argument("Expected a simulation zone");
    }

    static ZoneDiffSettings read(const Node& node)
    {
        const auto& data = output(node).storage_info;
        ZoneDiffSettings cfg;
        if (data.empty())
            return cfg;
        const auto j = nlohmann::json::parse(data);
        cfg.strategy = j.value("strategy", cfg.strategy);
        cfg.steps = j.value("steps", cfg.steps);
        cfg.stride = j.value("stride", cfg.stride);
        cfg.tolerance = j.value("tolerance", cfg.tolerance);
        cfg.adjoint_tolerance = j.value("adjoint_tolerance", cfg.adjoint_tolerance);
        cfg.gmres_limit = j.value("gmres_limit", cfg.gmres_limit);
        cfg.rule = j.value("rule", cfg.rule);
        return cfg;
    }

    void write(const Node& node) const
    {
        output(node).storage_info = nlohmann::json{
            { "strategy", strategy }, { "steps", steps }, { "stride", stride },
            { "tolerance", tolerance }, { "adjoint_tolerance", adjoint_tolerance },
            { "gmres_limit", gmres_limit }, { "rule", rule }
        }.dump();
    }
};
RUZINO_NAMESPACE_CLOSE_SCOPE
