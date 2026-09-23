#pragma once

#include <spdlog/spdlog.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "nodes/core/api.h"

RUZINO_NAMESPACE_OPEN_SCOPE

// Per-node CPU timing for the geometry-graph executor
// (EagerNodeTreeExecutor::execute_tree), enabled with the RZ_NODE_PROFILE=1
// environment variable. Each execute_tree pass emits one single-line JSON
// record on stdout:
//
//   [RZ_GEOM_PROFILE] {"frame":3,"nodes":[{"node":"Grid","cpu_ms":1.2,
//                                   "cached":false},...]}
//
// cpu_ms is the wall time of the node's execute(); nodes skipped because all
// their sockets were cache-valid are recorded with "cached":true and zero
// cpu_ms, so a fast graph also shows *why* it was fast. Geometry nodes mostly
// run on the CPU; GPU/CUDA-submitting nodes report only their submit-side
// cost here (unlike the render-graph NodeProfiler, which additionally
// attributes GPU drain via EventQuery — see hd_RUZINO/node_profiler.hpp).
struct NodeTimingSample {
    std::string node;
    double cpu_ms = 0.0;
    bool cached = false;
};

class NodeTimingProfiler {
   public:
    NodeTimingProfiler()
    {
        const char* env = std::getenv("RZ_NODE_PROFILE");
        enabled = (env != nullptr && std::string(env) == "1");
    }

    bool enabled = false;

    void begin_frame()
    {
        current.clear();
    }

    void record(std::string node, double cpu_ms, bool cached = false)
    {
        current.push_back(NodeTimingSample{ std::move(node), cpu_ms, cached });
    }

    void end_frame()
    {
        if (!enabled) {
            return;
        }
        std::string json =
            "{\"frame\":" + std::to_string(frame) + ",\"nodes\":[";
        for (size_t i = 0; i < current.size(); ++i) {
            if (i != 0) {
                json += ",";
            }
            json += "{\"node\":\"" + current[i].node +
                    "\",\"cpu_ms\":" + std::to_string(current[i].cpu_ms) +
                    ",\"cached\":" + (current[i].cached ? "true" : "false") +
                    "}";
        }
        json += "]}";
        spdlog::info("[RZ_GEOM_PROFILE] {}", json);
        ++frame;
    }

   private:
    std::vector<NodeTimingSample> current;
    uint64_t frame = 0;
};

RUZINO_NAMESPACE_CLOSE_SCOPE
