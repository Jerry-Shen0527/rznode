#pragma once

#include <map>
#include <string>

#include "nodes/system/api.h"

RUZINO_NAMESPACE_OPEN_SCOPE
class NodeTreeDescriptor;

// Presentation only. The registry's ui_name is also a scripting API and
// serialized graphs may carry user labels.
struct NodePresentation {
    std::string category, label, summary, detail;
    bool hidden;
    size_t order;
};
using NodePalette = std::map<std::string, NodePresentation>;

NODES_SYSTEM_API const NodePalette& node_palette(const NodeTreeDescriptor& descriptor);
RUZINO_NAMESPACE_CLOSE_SCOPE
