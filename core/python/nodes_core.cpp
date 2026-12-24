#include <nanobind/nanobind.h>
#include <nanobind/stl/shared_ptr.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

#include <entt/meta/meta.hpp>

#include "nodes/core/math/vec.hpp"
#include "nodes/core/graph_asset.hpp"
#include "nodes/core/io/json.hpp"
#include "nodes/core/node_exec_python.hpp"
#include "nodes/core/node_link.hpp"
#include "nodes/core/node_tree.hpp"
#include "nodes/core/zone_diff.hpp"

namespace nb = nanobind;

using namespace Ruzino;

// Same packed plugin vector layouts supported by node_socket.cpp.
static size_t packed_float_count(SocketType type)
{
    if (!type)
        return 0;
    const std::string_view name = type.info().name();
    if (type.size_of() == 2 * sizeof(float) &&
        (name.ends_with("::GfVec2f") || name.ends_with("glm::vec<2,float,0>")))
        return 2;
    if (type.size_of() == 3 * sizeof(float) &&
        (name.ends_with("::GfVec3f") || name.ends_with("glm::vec<3,float,0>")))
        return 3;
    return 0;
}

NB_MODULE(nodes_core_py, m)
{
    // Bind entt::meta_any for Python interoperability
    nb::class_<entt::meta_any>(m, "meta_any")
        .def(
            "simple_value",
            [](const entt::meta_any& value) -> nb::object {
                if (auto p = value.try_cast<bool>())
                    return nb::cast(*p);
                if (auto p = value.try_cast<int>())
                    return nb::cast(*p);
                if (auto p = value.try_cast<float>())
                    return nb::cast(*p);
                if (auto p = value.try_cast<double>())
                    return nb::cast(*p);
                if (auto p = value.try_cast<std::string>())
                    return nb::cast(*p);
                if (auto p = value.try_cast<Vec2f>())
                    return nb::make_tuple((*p)[0], (*p)[1]);
                if (auto p = value.try_cast<Vec3f>())
                    return nb::make_tuple((*p)[0], (*p)[1], (*p)[2]);
                if (auto count = packed_float_count(value.type())) {
                    float data[3]{};
                    std::memcpy(data, value.base().data(), count * sizeof(float));
                    return nb::cast(std::vector<float>(data, data + count));
                }
                return nb::none();
            })
        .def(nb::init<>())
        .def(nb::init<int>())
        .def(nb::init<float>())
        .def(nb::init<double>())
        .def(nb::init<bool>())
        .def(nb::init<std::string>())
        .def("__bool__", [](const entt::meta_any& self) { return bool(self); })
        .def(
            "cast_int",
            [](const entt::meta_any& self) { return self.cast<int>(); })
        .def(
            "cast_float",
            [](const entt::meta_any& self) { return self.cast<float>(); })
        .def(
            "cast_double",
            [](const entt::meta_any& self) { return self.cast<double>(); })
        .def(
            "cast_bool",
            [](const entt::meta_any& self) { return self.cast<bool>(); })
        .def(
            "cast_string",
            [](const entt::meta_any& self) { return self.cast<std::string>(); })
        .def(
            "type_name",
            [](const entt::meta_any& self) {
                if (!self)
                    return std::string("void");
                return std::string(self.type().info().name());
            })
        .def("__repr__", [](const entt::meta_any& self) {
            if (!self)
                return std::string("meta_any(void)");
            std::string result = "meta_any(";
            result += std::string(self.type().info().name());
            result += ")";
            return result;
        });

    // Helper functions to create meta_any from Python values
    auto convert = [](const nb::object& obj) -> entt::meta_any {
        // Try to convert Python object to appropriate type
        // CRITICAL: Check bool BEFORE int, because in Python bool is a subclass
        // of int!
        if (nb::isinstance<nb::bool_>(obj)) {
            return entt::meta_any{ nb::cast<bool>(obj) };
        }
        else if (nb::isinstance<nb::int_>(obj)) {
            return entt::meta_any{ nb::cast<int>(obj) };
        }
        else if (nb::isinstance<nb::float_>(obj)) {
            return entt::meta_any{ nb::cast<float>(
                obj) };  // Changed from double to float
        }
        else if (nb::isinstance<nb::str>(obj)) {
            return entt::meta_any{ nb::cast<std::string>(obj) };
        }
        else if (
            nb::isinstance<nb::list>(obj) || nb::isinstance<nb::tuple>(obj)) {
            auto size = nb::len(obj);
            if (size == 2) {
                return entt::meta_any{ Vec2f(
                    nb::cast<float>(obj[0]), nb::cast<float>(obj[1])) };
            }
            else if (size == 3) {
                return entt::meta_any{ Vec3f(
                    nb::cast<float>(obj[0]),
                    nb::cast<float>(obj[1]),
                    nb::cast<float>(obj[2])) };
            }
            else {
                throw std::runtime_error(
                    "Unsupported sequence size for meta_any (expected 2 or 3)");
            }
        }
        else {
            throw std::runtime_error(
                "Unsupported type for meta_any conversion");
        }
    };
    m.def("to_meta_any", convert);

    auto socket_value = [convert](const NodeSocket& s, const nb::object& obj) {
        auto value = convert(obj);
        auto type = s.type_info;
        if (!type || type.info() == value.type().info())
            return value;
        if (auto p = value.try_cast<int>()) {
            if (type.info() == entt::type_id<float>())
                return entt::meta_any{ static_cast<float>(*p) };
            if (type.info() == entt::type_id<double>())
                return entt::meta_any{ static_cast<double>(*p) };
        }
        if (auto p = value.try_cast<float>()) {
            if (type.info() == entt::type_id<double>())
                return entt::meta_any{ nb::cast<double>(obj) };
        }
        // Mirror node_socket.cpp's packed float vector support, preserving
        // the declared type. Never cast an arbitrary socket to a Vec reference.
        const auto count = packed_float_count(type);
        if ((count == 2 && value.try_cast<Vec2f>()) ||
            (count == 3 && value.try_cast<Vec3f>())) {
            auto packed = type.construct();
            if (packed && type.size_of() == value.type().size_of()) {
                std::memcpy(
                    const_cast<void*>(packed.base().data()),
                    value.base().data(),
                    type.size_of());
                return packed;
            }
        }
        throw std::invalid_argument(
            s.node->ui_name + "." + s.identifier + " expects " +
            get_type_name(type) + ", got " + get_type_name(value.type()));
    };
    // Basic enums
    nb::enum_<PinKind>(m, "PinKind")
        .value("Input", PinKind::Input)
        .value("Output", PinKind::Output);

    // ID types - simplified as opaque types
    nb::class_<NodeId>(m, "NodeId")
        .def("__bool__", [](const NodeId& id) { return bool(id); })
        .def("__eq__", [](const NodeId& a, const NodeId& b) { return a == b; });

    nb::class_<SocketID>(m, "SocketID")
        .def("__bool__", [](const SocketID& id) { return bool(id); })
        .def("__eq__", [](const SocketID& a, const SocketID& b) {
            return a == b;
        });

    nb::class_<LinkId>(m, "LinkId")
        .def("__bool__", [](const LinkId& id) { return bool(id); })
        .def("__eq__", [](const LinkId& a, const LinkId& b) { return a == b; });

    // NodeSocket - core socket functionality
    nb::class_<NodeSocket>(m, "NodeSocket")
        .def_prop_ro(
            "declared_type",
            [](const NodeSocket& s) { return get_type_name(s.type_info); })
        .def_prop_ro("placeholder", &NodeSocket::is_placeholder)
        .def_prop_ro(
            "soft_min", [](const NodeSocket& s) { return s.dataField.min; })
        .def_prop_ro(
            "soft_max", [](const NodeSocket& s) { return s.dataField.max; })
        .def_prop_ro(
            "identifier",
            [](const NodeSocket& s) { return std::string(s.identifier); })
        .def_prop_ro(
            "ui_name",
            [](const NodeSocket& s) { return std::string(s.ui_name); })
        .def_ro("ID", &NodeSocket::ID)
        .def_ro("in_out", &NodeSocket::in_out)
        .def_ro("optional", &NodeSocket::optional)
        .def_prop_ro(
            "node",
            [](const NodeSocket& s) { return s.node; },
            nb::rv_policy::reference)
        .def_prop_ro(
            "connected_sockets",
            [](const NodeSocket& s) { return s.directly_linked_sockets; },
            nb::rv_policy::reference_internal)
        .def_prop_ro(
            "value_type_name",
            [](const NodeSocket& s) -> std::string {
                if (!s.dataField.value)
                    return "void";
                return std::string(s.dataField.value.type().info().name());
            })
        .def(
            "get_raw_value",
            [](const NodeSocket& s) -> entt::meta_any {
                return s.dataField.value;
            },
            nb::rv_policy::copy)
        .def("convert_value", socket_value)
        .def(
            "set_default_value",
            [socket_value](NodeSocket& s, const nb::object& obj) {
                s.dataField.value = socket_value(s, obj);
            },
            nb::arg("value"),
            "Set the default value of this socket");
    // SocketGroup - dynamic socket container (simulation zones, node groups).
    // Exposed so Python can wire up synchronized groups when building a
    // simulation zone via the API (mirrors ui_imgui.cpp add_node).
    nb::class_<SocketGroup>(m, "SocketGroup")
        .def_ro("identifier", &SocketGroup::identifier)
        .def_ro("kind", &SocketGroup::kind)
        .def_ro("node", &SocketGroup::node, nb::rv_policy::reference)
        .def(
            "add_sync_group",
            &SocketGroup::add_sync_group,
            nb::arg("group"),
            "Make this group keep its sockets in sync with another group "
            "(used to link simulation_in <-> simulation_out).");

    nb::class_<ZoneDiffSettings>(m, "ZoneDiffSettings")
        .def(nb::init<>())
        .def_rw("strategy", &ZoneDiffSettings::strategy)
        .def_rw("steps", &ZoneDiffSettings::steps)
        .def_rw("stride", &ZoneDiffSettings::stride)
        .def_rw("tolerance", &ZoneDiffSettings::tolerance)
        .def_rw("adjoint_tolerance", &ZoneDiffSettings::adjoint_tolerance)
        .def_rw("gmres_limit", &ZoneDiffSettings::gmres_limit)
        .def_rw("rule", &ZoneDiffSettings::rule);

    // Node - core node functionality
    nb::class_<Node>(m, "Node")
        .def_prop_rw(
            "differentiation",
            &ZoneDiffSettings::read,
            [](Node& n, const ZoneDiffSettings& cfg) { cfg.write(n); })
        .def("asset_definition", [](const Node& n) {
            return rda::definition(n).dump();
        })
        .def("apply_preset", &rda::preset)
        .def_prop_ro("node_id", [](const Node& n) { return n.ID.Get(); })
        .def_prop_ro(
            "type_id", [](const Node& n) { return n.typeinfo->id_name; })
        .def_ro("execution_failed", &Node::execution_failed)
        .def_ro("missing_input", &Node::MISSING_INPUT)
        .def_ro("required", &Node::REQUIRED)
        .def_prop_ro("name", &Node::getName)
        .def_ro("ID", &Node::ID)
        .def_rw("ui_name", &Node::ui_name)
        .def_prop_ro(
            "inputs",
            [](const Node& n) { return n.get_inputs(); },
            nb::rv_policy::reference_internal)
        .def_prop_ro(
            "outputs",
            [](const Node& n) { return n.get_outputs(); },
            nb::rv_policy::reference_internal)
        .def(
            "get_input_socket",
            &Node::get_input_socket,
            nb::rv_policy::reference)
        .def(
            "get_output_socket",
            &Node::get_output_socket,
            nb::rv_policy::reference)
        .def(
            "get_sockets_batch",
            [](Node& n,
               const std::vector<std::pair<std::string, bool>>& requests) {
                std::vector<NodeSocket*> result;
                result.reserve(requests.size());
                for (const auto& [identifier, is_input] : requests) {
                    result.push_back(
                        is_input ? n.get_input_socket(identifier.c_str())
                                 : n.get_output_socket(identifier.c_str()));
                }
                return result;
            },
            nb::arg("requests"),
            nb::rv_policy::reference,
            "Batch socket lookup: [(identifier, is_input), ...]")
        .def("get_input_connections", &Node::getInputConnections)
        .def("get_output_connections", &Node::getOutputConnections)
        .def("is_valid", &Node::valid)
        .def("is_node_group", &Node::is_node_group)
        .def(
            "group_add_socket",
            &Node::group_add_socket,
            nb::arg("group_identifier"),
            nb::arg("socket_type"),
            nb::arg("identifier"),
            nb::arg("ui_name"),
            nb::arg("in_out"),
            nb::rv_policy::reference)
        .def(
            "group_remove_socket",
            &Node::group_remove_socket,
            nb::arg("group_identifier"),
            nb::arg("identifier"),
            nb::arg("in_out"),
            nb::arg("is_recursive_call") = false)
        .def(
            "find_socket_group",
            &Node::find_socket_group,
            nb::arg("group_identifier"),
            nb::arg("in_out"),
            nb::rv_policy::reference,
            "Find a socket group on this node by (name, PinKind).")
        // paired_node: read/write the simulation-zone pairing. Setting it from
        // Python automatically back-links the other node, mirroring how the UI
        // (ui_imgui.cpp add_node) and deserialize (node.cpp) establish the
        // link.
        .def_prop_rw(
            "paired_node",
            [](const Node& n) -> Node* { return n.paired_node; },
            [](Node& n, Node* other) {
                n.paired_node = other;
                if (other) {
                    other->paired_node = &n;
                }
            },
            nb::arg("value"),
            nb::rv_policy::reference,
            "Paired node for simulation_in/out zones (bidirectional).");

    // NodeLink - connection between sockets
    nb::class_<NodeLink>(m, "NodeLink")
        .def_ro("ID", &NodeLink::ID)
        .def_prop_ro(
            "from_node",
            [](const NodeLink& l) { return l.from_node; },
            nb::rv_policy::reference)
        .def_prop_ro(
            "to_node",
            [](const NodeLink& l) { return l.to_node; },
            nb::rv_policy::reference)
        .def_prop_ro(
            "from_socket",
            [](const NodeLink& l) { return l.from_sock; },
            nb::rv_policy::reference)
        .def_prop_ro(
            "to_socket",
            [](const NodeLink& l) { return l.to_sock; },
            nb::rv_policy::reference);

    // NodeTreeDescriptor - simplified for basic node registration
    nb::class_<NodeTreeDescriptor>(m, "NodeTreeDescriptor")
        .def(nb::init<>())
        .def(
            "get_node_type",
            &NodeTreeDescriptor::get_node_type,
            nb::rv_policy::reference);

    // NodeTree - main tree management
    m.def("read_asset", [](const std::string& path) {
        return rda::read(path).dump();
    });
    m.def(
        "write_asset",
        [](const std::string& path, const std::string& doc, bool packed) {
            rda::write(path, nlohmann::json::parse(doc), packed);
        },
        nb::arg("path"),
        nb::arg("document"),
        nb::arg("packed") = false);
    m.def("asset_revision", [](const std::string& doc) {
        return rda::revision(nlohmann::json::parse(doc));
    });
    nb::class_<rda::Edit>(m, "AssetEdit")
        .def(
            "document",
            [](const rda::Edit& edit) { return edit.document().dump(); })
        .def(
            "commit",
            [](rda::Edit& edit, const std::string& doc) {
                edit.commit(nlohmann::json::parse(doc));
            })
        .def("cancel", &rda::Edit::cancel);
    nb::class_<NodeTree>(m, "NodeTree")
        .def(
            "edit_asset",
            [](NodeTree& t,
               const std::string& path,
               const std::string& owner,
               const std::string& revision) {
                return new rda::Edit(t.get_descriptor(), path, owner, revision);
            },
            nb::rv_policy::take_ownership)
        .def(
            "install_asset_file",
            [](NodeTree& t, const std::string& path, bool replace) {
                return rda::install_file(t.get_descriptor(), path, replace);
            })
        .def(
            "publish_asset",
            [](NodeTree& t,
               const std::string& path,
               const std::string& doc,
               bool packed) {
                rda::publish(
                    t.get_descriptor(),
                    path,
                    nlohmann::json::parse(doc),
                    packed);
            })
        .def(
            "validate_asset",
            [](NodeTree& t, const std::string& doc, bool replace) {
                rda::validate(
                    t.get_descriptor(), nlohmann::json::parse(doc), replace);
            })
        .def(
            "asset_status",
            [](NodeTree& t, bool refresh) {
                if (refresh)
                    rda::refresh(t.get_descriptor(), true);
                return rda::status(t.get_descriptor()).dump();
            })
        .def("asset_generation", &rda::generation)
        .def(
            "install_asset",
            [](NodeTree& t, const std::string& doc, bool replace) {
                return rda::install(
                    t.get_descriptor(), nlohmann::json::parse(doc), replace);
            },
            nb::arg("document"),
            nb::arg("replace") = false)
        .def(
            "discover_assets",
            [](NodeTree& t, const std::string& dir, const std::string& system) {
                return rda::discover(t.get_descriptor(), dir, system);
            },
            nb::arg("directory"),
            nb::arg("system") = "")
        .def(
            "capture_asset",
            [](NodeTree& t, const std::vector<unsigned>& ids) {
                return rda::capture(t, ids).dump();
            })
        .def("expand_asset", &rda::expand, nb::rv_policy::reference_internal)
        .def(
            "node_types",
            [](const NodeTree& tree) {
                return tree.get_descriptor()->node_types();
            })
        .def(
            "has_cycle",
            [](NodeTree& tree) {
                tree.ensure_topology_cache();
                return tree.has_available_link_cycle;
            })
        .def(nb::init<std::shared_ptr<NodeTreeDescriptor>>())
        .def_prop_ro(
            "nodes",
            [](const NodeTree& tree) {
                std::vector<Node*> result;
                result.reserve(tree.nodes.size());
                for (const auto& node : tree.nodes) {
                    result.push_back(node.get());
                }
                return result;
            },
            nb::rv_policy::reference_internal)
        .def_prop_ro(
            "links",
            [](const NodeTree& tree) {
                std::vector<NodeLink*> result;
                result.reserve(tree.links.size());
                for (const auto& link : tree.links) {
                    result.push_back(link.get());
                }
                return result;
            },
            nb::rv_policy::reference_internal)
        .def_prop_ro(
            "node_count",
            [](const NodeTree& tree) { return tree.nodes.size(); })
        .def_prop_ro(
            "link_count",
            [](const NodeTree& tree) { return tree.links.size(); })
        // Core operations
        .def("add_node", &NodeTree::add_node, nb::rv_policy::reference)
        .def(
            "add_nodes_batch",
            [](NodeTree& tree, const std::vector<std::string>& node_types) {
                std::vector<Node*> result;
                result.reserve(node_types.size());
                for (const auto& type : node_types) {
                    result.push_back(tree.add_node(type.c_str()));
                }
                return result;
            },
            nb::rv_policy::reference)
        .def(
            "find_node",
            static_cast<Node* (NodeTree::*)(NodeId) const>(
                &NodeTree::find_node),
            nb::rv_policy::reference)
        .def(
            "delete_node",
            static_cast<void (NodeTree::*)(Node*, bool)>(
                &NodeTree::delete_node),
            nb::arg("node"),
            nb::arg("allow_repeat_delete") = false)
        .def(
            "delete_node_by_id",
            static_cast<void (NodeTree::*)(NodeId, bool)>(
                &NodeTree::delete_node),
            nb::arg("node_id"),
            nb::arg("allow_repeat_delete") = false)
        // Link operations
        .def(
            "add_link",
            static_cast<NodeLink* (
                NodeTree::*)(NodeSocket*, NodeSocket*, bool, bool)>(
                &NodeTree::add_link),
            nb::arg("from_socket"),
            nb::arg("to_socket"),
            nb::arg("allow_relink_to_output") = false,
            nb::arg("refresh_topology") = true,
            nb::rv_policy::reference)
        .def(
            "add_links_batch",
            [](NodeTree& tree,
               const std::vector<std::pair<NodeSocket*, NodeSocket*>>& links,
               bool refresh_topology) {
                std::vector<NodeLink*> result;
                result.reserve(links.size());
                for (size_t i = 0; i < links.size(); ++i) {
                    bool should_refresh =
                        (i == links.size() - 1) && refresh_topology;
                    auto link = tree.add_link(
                        links[i].first, links[i].second, false, should_refresh);
                    result.push_back(link);
                }
                return result;
            },
            nb::arg("links"),
            nb::arg("refresh_topology") = true,
            nb::rv_policy::reference)
        .def(
            "add_link_by_name",
            static_cast<NodeLink* (
                NodeTree::*)(Node*, Node*, const char*, const char*, bool)>(
                &NodeTree::add_link),
            nb::arg("from_node"),
            nb::arg("to_node"),
            nb::arg("from_identifier"),
            nb::arg("to_identifier"),
            nb::arg("refresh_topology") = true,
            nb::rv_policy::reference)
        .def(
            "delete_link",
            static_cast<void (NodeTree::*)(NodeLink*, bool, bool)>(
                &NodeTree::delete_link),
            nb::arg("link"),
            nb::arg("refresh_topology") = true,
            nb::arg("remove_from_group") = true)
        .def("can_create_link", &NodeTree::can_create_link)
        .def("clear", &NodeTree::clear)
        // Serialization
        .def("serialize", &NodeTree::serialize)
        .def("deserialize", &NodeTree::deserialize)
        // Dirty state
        .def(
            "SetDirty",
            &NodeTree::SetDirty,
            nb::arg("dirty") = true,
            "Mark the tree as dirty")
        .def("GetDirty", &NodeTree::GetDirty, "Check if tree is dirty")
        // Python code generation
        .def(
            "to_python_code",
            [](const NodeTree& tree, Node* required_node) {
                return to_python_code(&tree, required_node);
            },
            nb::arg("required_node") = nullptr,
            "Generate Python code from this node tree")
        .def(
            "to_python_code_with_options",
            [](const NodeTree& tree,
               bool include_imports,
               bool include_comments,
               bool use_graph_api,
               Node* required_node) {
                PythonCodeGenerator::Options opts;
                opts.include_imports = include_imports;
                opts.include_comments = include_comments;
                opts.use_graph_api = use_graph_api;
                return to_python_code(&tree, opts, required_node);
            },
            nb::arg("include_imports") = true,
            nb::arg("include_comments") = true,
            nb::arg("use_graph_api") = true,
            nb::arg("required_node") = nullptr,
            "Generate Python code with custom options");

    // Standalone Python code generation functions
    m.def(
        "to_python_code",
        [](const NodeTree& tree, Node* required_node) {
            return to_python_code(&tree, required_node);
        },
        nb::arg("tree"),
        nb::arg("required_node") = nullptr,
        "Generate Python code from a node tree");

    m.def(
        "to_python_code_with_options",
        [](const NodeTree& tree,
           bool include_imports,
           bool include_comments,
           bool use_graph_api,
           Node* required_node) {
            PythonCodeGenerator::Options opts;
            opts.include_imports = include_imports;
            opts.include_comments = include_comments;
            opts.use_graph_api = use_graph_api;
            return to_python_code(&tree, opts, required_node);
        },
        nb::arg("tree"),
        nb::arg("include_imports") = true,
        nb::arg("include_comments") = true,
        nb::arg("use_graph_api") = true,
        nb::arg("required_node") = nullptr,
        "Generate Python code with custom options");

    // Helper functions
    m.def("create_descriptor", []() {
        return std::make_shared<NodeTreeDescriptor>();
    });
    m.def("create_tree", [](std::shared_ptr<NodeTreeDescriptor> desc) {
        return std::make_shared<NodeTree>(desc);
    });
}
