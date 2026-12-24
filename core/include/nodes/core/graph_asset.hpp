#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nodes/core/api.h"
#include "nodes/core/io/json_fwd.hpp"

RUZINO_NAMESPACE_OPEN_SCOPE
class NodeTree;
class NodeTreeDescriptor;
struct Node;
struct NodeTypeInfo;

namespace rda {
// A versioned type belongs to a descriptor, just like a native plugin.
// Definitions contain no runtime pointers and may be packed independently.
using Registry = std::shared_ptr<NodeTreeDescriptor>;
// Source-backed definitions are immutable during a cook. Refresh only at
// registry-owner boundaries (editor frame, stage tick, top-level execution).
NODES_CORE_API std::string revision(const nlohmann::json& document);
NODES_CORE_API std::string
install_file(const Registry&, const std::string& path, bool replace = false);
NODES_CORE_API uint64_t refresh(const Registry&, bool force = false);
NODES_CORE_API uint64_t generation(NodeTree&);
NODES_CORE_API nlohmann::json status(const Registry&);
NODES_CORE_API void
validate(const Registry&, const nlohmann::json&, bool replace = false);
NODES_CORE_API void publish(
    const Registry&,
    const std::string& path,
    const nlohmann::json&,
    bool packed = false);
NODES_CORE_API std::string editable_graph(
    const Registry&,
    const nlohmann::json&);
NODES_CORE_API void
set_parameter(Node&, const std::string&, const nlohmann::json&);

// One scoped author per file. Readers keep the last compiled definition.
class NODES_CORE_API Edit {
   public:
    Edit(
        const Registry&,
        const std::string& path,
        const std::string& owner,
        const std::string& expected = {});
    ~Edit();
    Edit(const Edit&) = delete;
    Edit& operator=(const Edit&) = delete;
    nlohmann::json document() const;
    void commit(const nlohmann::json&);
    void cancel();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
NODES_CORE_API nlohmann::json read(const std::string& path);
NODES_CORE_API void
write(const std::string& path, const nlohmann::json& document, bool packed);
NODES_CORE_API std::string install(
    const Registry& registry,
    const nlohmann::json& document,
    bool replace = false);
NODES_CORE_API std::vector<std::string> discover(
    const Registry& registry,
    const std::string& directory,
    const std::string& system);
NODES_CORE_API bool is_asset(const NodeTypeInfo& type);
NODES_CORE_API nlohmann::json definition(const Node& node);
NODES_CORE_API void preset(Node& node, const std::string& name);
NODES_CORE_API nlohmann::json capture(
    NodeTree& tree,
    const std::vector<unsigned>& selection);
NODES_CORE_API std::vector<Node*> expand(NodeTree& tree, Node& instance);
}  // namespace rda
RUZINO_NAMESPACE_CLOSE_SCOPE
