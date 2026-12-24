#include "nodes/core/node_tree.hpp"

#include <spdlog/spdlog.h>

#include <atomic>
#include <iostream>
#include <set>
#include <sstream>
#include <stack>
#include <unordered_set>

#include "nodes/core/io/json.hpp"
#include "nodes/core/graph_asset.hpp"
#include "nodes/core/node.hpp"
#include "nodes/core/node_link.hpp"

// Macro for Not implemented with file and line number
#define NOT_IMPLEMENTED()                                               \
    do {                                                                \
        std::cerr << "Not implemented: " << __FILE__ << ":" << __LINE__ \
                  << std::endl;                                         \
        std::abort();                                                   \
    } while (0)

RUZINO_NAMESPACE_OPEN_SCOPE
struct NodeGroupStorage {
    std::shared_ptr<NodeTreeExecutor> executor = nullptr;
    static constexpr bool has_storage = false;
};

NodeTreeDescriptor::NodeTreeDescriptor()
{
    register_node(
        NodeTypeInfo(NODE_GROUP_IDENTIFIER)
            .set_ui_name("Group")
            .set_declare_function([](NodeDeclarationBuilder& b) {
                b.add_input_group(OutsideInputsPH);
                b.add_output_group(OutsideOutputsPH);
            })
            .set_execution_function([](ExeParams params) {
                auto group_storage = params.get_storage<NodeGroupStorage&>();
                if (group_storage.executor == nullptr) {
                    group_storage.executor =
                        params.get_executor()->clone_empty();
                }

                auto subtree = params.get_subtree();

                auto input_group = params.get_input_group(OutsideInputsPH);

                group_storage.executor->prepare_tree(subtree);

                auto [input_node, output_node] = [subtree]() {
                    Node* input_node = nullptr;
                    Node* output_node = nullptr;
                    for (auto& node : subtree->nodes) {
                        {
                            if (node->typeinfo->id_name ==
                                NODE_GROUP_IN_IDENTIFIER) {
                                input_node = node.get();
                            }
                            else if (
                                node->typeinfo->id_name ==
                                NODE_GROUP_OUT_IDENTIFIER) {
                                output_node = node.get();
                            }
                        }
                    }
                    return std::make_pair(input_node, output_node);
                }();
                if (!input_node || !output_node) {
                    params.set_error("Incomplete node group boundary");
                    return false;
                }
                const auto& output_sockets = input_node->get_outputs();
                if (input_group.size() + 1 != output_sockets.size()) {
                    params.set_error("Mismatched node group inputs");
                    return false;
                }

                for (int i = 0; i < input_group.size(); i++) {
                    if (input_group[i]) {
                        group_storage.executor->sync_node_from_external_storage(
                            output_sockets[i], *input_group[i]);
                    }
                }
                group_storage.executor->execute_tree(subtree);

                auto input_sockets = output_node->get_inputs();

                std::vector<entt::meta_any> output_group;

                for (int i = 0; i < input_sockets.size(); i++) {
                    entt::meta_any data;
                    group_storage.executor->sync_node_to_external_storage(
                        input_sockets[i], data);

                    if (data) {
                        output_group.push_back(data);
                    }
                }

                if (output_group.size() == input_sockets.size() - 1) {
                    params.set_output_group(OutsideOutputsPH, output_group);
                    return true;
                }
                else {
                    return false;
                }
            }));

    register_node(
        NodeTypeInfo(NODE_GROUP_IN_IDENTIFIER)
            .set_ui_name("Group In")
            .set_declare_function([](NodeDeclarationBuilder& b) {
                b.add_output_group(InsideOutputsPH);
            })
            .set_execution_function([](ExeParams params) { return true; }));

    register_node(
        NodeTypeInfo(NODE_GROUP_OUT_IDENTIFIER)
            .set_ui_name("Group Out")
            .set_declare_function([](NodeDeclarationBuilder& b) {
                b.add_input_group(InsideInputsPH);
            })
            .set_execution_function([](ExeParams params) { return true; })
            .set_always_required(true));

    add_socket_group_syncronization(
        { { "simulation_in", "Simulation In", PinKind::Input },
          { "simulation_in", "Simulation Out", PinKind::Output },
          { "simulation_out", "Simulation In", PinKind::Input },
          { "simulation_out", "Simulation Out", PinKind::Output } });
}

NodeTreeDescriptor::~NodeTreeDescriptor()
{
}

NodeTreeDescriptor& NodeTreeDescriptor::register_node(
    const NodeTypeInfo& type_info)
{
    node_registry[type_info.id_name] = type_info;
    return *this;
}

NodeTreeDescriptor& NodeTreeDescriptor::register_conversion_name(
    const std::string& conversion_name)
{
    conversion_node_registry.insert(conversion_name);
    return *this;
}

NodeTreeDescriptor& NodeTreeDescriptor::add_socket_group_syncronization(
    const std::vector<GROUP_DESC>& sync)
{
    socket_group_syncronization.push_back(sync);
    return *this;
}

std::vector<std::string> NodeTreeDescriptor::node_types() const
{
    std::vector<std::string> names;
    for (const auto& [name, info] : node_registry) {
        if (!info.INVISIBLE)
            names.push_back(name);
    }
    return names;
}

NodeTypeInfo* NodeTreeDescriptor::get_node_type(const std::string& name)
{
    auto it = node_registry.find(name);
    if (it != node_registry.end()) {
        return &it->second;
    }
    return nullptr;
}

std::string NodeTreeDescriptor::conversion_node_name(
    SocketType from,
    SocketType to)
{
    return std::string("conv_") + get_type_name(from) + "_to_" +
           get_type_name(to);
}

bool NodeTreeDescriptor::can_convert(SocketType from, SocketType to) const
{
    if (!from || !to) {
        return true;
    }
    auto node_name = conversion_node_name(from, to);
    return conversion_node_registry.find(node_name) !=
           conversion_node_registry.end();
}

// using GROUP_DESC = std::tuple<std::string, std::string, PinKind>;
// std::vector<std::vector<GROUP_DESC>> socket_group_syncronization

// TODO: currently we assume for a single node there is only one active group
// seeking synchronization to other groups. Later we could add more complex
// return methods to support multiple groups.
std::vector<NodeTreeDescriptor::GROUP_DESC>
NodeTreeDescriptor::require_syncronization(const std::string& fromnode) const
{
    for (auto& group : socket_group_syncronization) {
        if (std::get<0>(group[0]) == fromnode) {
            return group;
        }
    }
    return {};
}

NodeTree::NodeTree(std::shared_ptr<NodeTreeDescriptor> descriptor)
    : has_available_link_cycle(false),
      descriptor_(descriptor)
{
    links.reserve(32);
    sockets.reserve(32);
    nodes.reserve(32);
    input_sockets.reserve(32);
    output_sockets.reserve(32);
    toposort_right_to_left.reserve(32);
    toposort_left_to_right.reserve(32);
}

NodeTree::NodeTree(const NodeTree& other) : descriptor_(other.descriptor_)
{
    // A deep copy by reconstructing the tree
    deserialize(other.serialize());
}

NodeTree& NodeTree::operator=(const NodeTree& other)
{
    if (this == &other) {
        return *this;
    }
    deserialize(other.serialize());
    return *this;
}

NodeTree::~NodeTree()
{
}
unsigned NodeTree::input_socket_id(NodeSocket* socket)
{
    return std::distance(
        input_sockets.begin(),
        std::find(input_sockets.begin(), input_sockets.end(), socket));
}

unsigned NodeTree::output_socket_id(NodeSocket* socket)
{
    return std::distance(
        output_sockets.begin(),
        std::find(output_sockets.begin(), output_sockets.end(), socket));
}

const std::vector<Node*>& NodeTree::get_toposort_right_to_left() const
{
    return toposort_right_to_left;
}

const std::vector<Node*>& NodeTree::get_toposort_left_to_right() const
{
    return toposort_left_to_right;
}

size_t NodeTree::socket_count() const
{
    return sockets.size();
}

std::shared_ptr<NodeTreeDescriptor> NodeTree::get_descriptor() const
{
    return descriptor_;
}

void NodeTree::set_ui_settings(const std::string& settings)
{
    ui_settings = settings;
}

void NodeTree::SetDirty(bool dirty)
{
    this->dirty_ = dirty;
}

bool NodeTree::GetDirty()
{
    return dirty_;
}

std::string NodeTree::print_tree_structure() const
{
    std::stringstream ss;
    ss << "\n=== Tree Structure ===" << std::endl;
    ss << "Nodes (" << nodes.size() << "):" << std::endl;
    for (const auto& node : nodes) {
        ss << "  - " << node->typeinfo->ui_name
           << " (ID: " << node->ID.AsPointer() << ")" << std::endl;

        // Print inputs
        for (const auto* input : node->get_inputs()) {
            ss << "    Input: " << input->ui_name;
            if (!input->directly_linked_sockets.empty()) {
                ss << " <- connected to "
                   << input->directly_linked_sockets.size() << " socket(s)";
            }
            ss << std::endl;
        }

        // Print outputs
        for (const auto* output : node->get_outputs()) {
            ss << "    Output: " << output->ui_name;
            if (!output->directly_linked_sockets.empty()) {
                ss << " -> connected to "
                   << output->directly_linked_sockets.size() << " socket(s)";
            }
            ss << std::endl;
        }
    }

    ss << "\nLinks (" << links.size() << "):" << std::endl;
    for (const auto& link : links) {
        ss << "  - " << link->from_node->typeinfo->ui_name << "."
           << link->from_sock->ui_name << " -> "
           << link->to_node->typeinfo->ui_name << "." << link->to_sock->ui_name
           << std::endl;
    }
    ss << "===================" << std::endl;

    return ss.str();
}

void NodeTree::clear()
{
    invalidate_topology();
    has_available_link_cycle = false;
    links.clear();
    sockets.clear();
    nodes.clear();
    input_sockets.clear();
    output_sockets.clear();
    toposort_right_to_left.clear();
    toposort_left_to_right.clear();
}

Node* NodeTree::find_node(NodeId id) const
{
    if (!id)
        return nullptr;

    for (auto& node : nodes) {
        if (node->ID == id) {
            return node.get();
        }
    }
    return nullptr;
}

Node* NodeTree::find_node(const char* identifier) const
{
    for (auto& node : nodes) {
        if (node->typeinfo->id_name == identifier) {
            return node.get();
        }
    }
    return nullptr;
}

NodeSocket* NodeTree::find_pin(SocketID id) const
{
    if (!id)
        return nullptr;

    for (auto& socket : sockets) {
        if (socket->ID == id) {
            return socket.get();
        }
    }
    return nullptr;
}

NodeLink* NodeTree::find_link(LinkId id) const
{
    if (!id)
        return nullptr;

    for (auto& link : links) {
        if (link->ID == id) {
            return link.get();
        }
    }

    return nullptr;
}

bool NodeTree::is_pin_linked(SocketID id) const
{
    return !find_pin(id)->directly_linked_links.empty();
}
bool NodeTree::is_pin_linked(NodeSocket* socket) const
{
    return !socket->directly_linked_links.empty();
}

Node* NodeTree::add_node(const char* idname)
{
    auto node = std::make_unique<Node>(this, idname);
    auto bare = node.get();

    // An unregistered id_name leaves typeinfo null (Node::nodeTypeFind has
    // already logged it) and the node invalid. Do NOT install it: everything
    // downstream (refresh_node, serialize, the editor's INVISIBLE check)
    // dereferences typeinfo unconditionally, so pushing it turned a typo in a
    // caller's id_name into a null dereference. Fail loudly-but-safely.
    if (!bare->valid()) {
        spdlog::error(
            "NodeTree::add_node: node type '{}' is not registered - node not "
            "created",
            idname ? idname : "<null>");
        return nullptr;
    }

    nodes.push_back(std::move(node));
    bare->refresh_node();
    return bare;
}

void NodeTree::add_base_id(unsigned max_used_id)
{
    for (auto& node : nodes) {
        node->ID += max_used_id;
    }

    for (auto& socket : sockets) {
        socket->ID += max_used_id;
    }
    for (auto& link : links) {
        link->ID += max_used_id;
        link->StartPinID += max_used_id;
        link->EndPinID += max_used_id;
    }
}

NodeTree& NodeTree::merge(const NodeTree& other)
{
    auto copy_other = other;
    merge(std::move(copy_other));
    return *this;
}

NodeTree& NodeTree::merge(NodeTree&& other)
{
    auto max_used_id = get_max_used_id();

    invalidate_topology();
    other.add_base_id(max_used_id);

    for (auto& node : other.nodes) {
        node->tree_ = this;
        used_ids.insert(node->ID.Get());
    }
    for (auto& link : other.links) {
        used_ids.insert(link->ID.Get());
    }
    for (auto& socket : other.sockets) {
        used_ids.insert(socket->ID.Get());
    }

    nodes.insert(
        nodes.end(),
        std::make_move_iterator(other.nodes.begin()),
        std::make_move_iterator(other.nodes.end()));

    links.insert(
        links.end(),
        std::make_move_iterator(other.links.begin()),
        std::make_move_iterator(other.links.end()));

    sockets.insert(
        sockets.end(),
        std::make_move_iterator(other.sockets.begin()),
        std::make_move_iterator(other.sockets.end()));
    other.clear();  // Invalidate the moved-from tree's cached plan, too.
    ensure_topology_cache();
    return *this;
}

template<
    typename NodePtrContainer,
    typename NodeLinkPtrContainer,
    typename NodeSocketPtrContainer>
std::string tree_serialize(
    const NodePtrContainer& nodes,
    const NodeLinkPtrContainer& links,
    const NodeSocketPtrContainer& sockets,
    const std::string& ui_settings)
{
    nlohmann::json value;

    auto& node_info = value["nodes_info"];
    for (auto&& node : nodes) {
        node->serialize(node_info);
    }

    auto& links_info = value["links_info"];
    for (auto&& link : links) {
        link->Serialize(links_info);
    }

    auto& sockets_info = value["sockets_info"];
    for (auto&& socket : sockets) {
        socket->Serialize(sockets_info);
    }

    if (!ui_settings.empty()) {
        auto layout = nlohmann::json::parse(ui_settings, nullptr, false);
        if (layout.is_discarded()) {
            // Older callers pass the members of the layout object.
            layout = nlohmann::json::parse("{" + ui_settings + "}", nullptr, false);
        }
        if (layout.is_object()) {
            for (auto& [key, entry] : layout.items()) {
                if (!value.contains(key))
                    value[key] = std::move(entry);
            }
        }
    }
    return value.dump();
}

// remembder to adopt the node!
static NodeGroup* create_group_node(NodeTree* tree)
{
    NodeGroup* node = new NodeGroup(tree, NODE_GROUP_IDENTIFIER);
    tree->nodes.push_back(std::unique_ptr<Node>(node));
    return node;
}

static Node* create_group_node_in(NodeTree* tree)
{
    Node* node = new Node(tree, NODE_GROUP_IN_IDENTIFIER);
    tree->nodes.push_back(std::unique_ptr<Node>(node));
    return node;
}

static Node* create_group_node_out(NodeTree* tree)
{
    Node* node = new Node(tree, NODE_GROUP_OUT_IDENTIFIER);
    tree->nodes.push_back(std::unique_ptr<Node>(node));
    return node;
}

NodeGroup* NodeTree::group_up(std::vector<Node*> nodes_to_group)
{
    ensure_topology_cache();
    invalidate_topology();
    auto sockets_to_group = std::set<NodeSocket*>();

    for (auto& node : nodes_to_group) {
        for (auto& socket : node->get_inputs()) {
            sockets_to_group.insert(socket);
        }

        for (auto& socket : node->get_outputs()) {
            sockets_to_group.insert(socket);
        }
    }

    auto links_to_group = std::set<NodeLink*>();

    // find the links between the sockets to group

    for (auto& link : links) {
        if (sockets_to_group.find(link->get_logical_from_socket()) !=
                sockets_to_group.end() &&
            sockets_to_group.find(link->get_logical_to_socket()) !=
                sockets_to_group.end()) {
            links_to_group.insert(link.get());

            if (auto conversion_node = link->get_conversion_node()) {
                nodes_to_group.push_back(conversion_node);
                sockets_to_group.insert(conversion_node->get_inputs()[0]);
                sockets_to_group.insert(conversion_node->get_outputs()[0]);
                links_to_group.insert(link->nextLink);
            }
        }
    }

    // create a new group node
    auto group_node = create_group_node(this);

    // TODO: keep the outside UI subsettings
    auto serialized = tree_serialize(
        nodes_to_group, links_to_group, sockets_to_group, ui_settings);
    group_node->sub_tree->deserialize(serialized);

    group_node->group_in = create_group_node_in(group_node->sub_tree.get());
    group_node->group_out = create_group_node_out(group_node->sub_tree.get());

    group_node->sub_tree->invalidate_topology();
    group_node->sub_tree->ensure_topology_cache();

    // find the group upstream, i.e. any links that is connected to the
    // sockets_to_group, but not in the links_to_group

    auto upstream_links = std::set<NodeLink*>();
    auto downstream_links = std::set<NodeLink*>();

    for (auto& socket : sockets_to_group) {
        for (auto& link : socket->directly_linked_links) {
            if (links_to_group.find(link) == links_to_group.end()) {
                if (socket->in_out == PinKind::Input) {
                    upstream_links.insert(link);
                }
                else {
                    downstream_links.insert(link);
                }
            }
        }
    }

    for (auto& link : upstream_links) {
        auto from_socket = link->get_logical_from_socket();
        auto to_socket = link->get_logical_to_socket();

        std::cout << "from: " << get_type_name(from_socket->type_info)
                  << " to: " << get_type_name(to_socket->type_info)
                  << std::endl;

        auto [added_outside_socket, added_internal_socket] =
            group_node->node_group_add_input_socket(
                get_type_name(to_socket->type_info).c_str(),
                to_socket->identifier,
                to_socket->ui_name);

        add_link(from_socket, added_outside_socket);
        group_node->sub_tree->add_link(
            added_internal_socket,
            group_node->sub_tree->find_pin(link->EndPinID));
    }

    for (auto& link : downstream_links) {
        auto from_socket = link->get_logical_from_socket();
        auto to_socket = link->get_logical_to_socket();

        auto [added_outside_socket, added_internal_socket] =
            group_node->node_group_add_output_socket(
                get_type_name(from_socket->type_info).c_str(),
                from_socket->identifier,
                from_socket->ui_name);

        add_link(added_outside_socket, to_socket, true);
        group_node->sub_tree->add_link(
            group_node->sub_tree->find_pin(link->StartPinID),
            added_internal_socket);
    }

    ensure_topology_cache();

    // remove nodes_to_group
    for (auto& node : nodes_to_group) {
        delete_node(node, true);
    }

    ensure_topology_cache();
    group_node->sub_tree->parent_node = group_node;
    return group_node;
}

NodeGroup* NodeTree::group_up(std::vector<NodeId> nodes_to_group)
{
    std::vector<Node*> nodes;
    for (auto& id : nodes_to_group) {
        nodes.push_back(find_node(id));
    }
    return group_up(nodes);
}

void NodeTree::ungroup(Node* node)
{
    assert(node->typeinfo->id_name == NODE_GROUP_IDENTIFIER);

    NodeGroup* group = static_cast<NodeGroup*>(node);

    spdlog::info(
        "Ungrouping node ID={}, group_in={}, group_out={}",
        node->ID.Get(),
        group->group_in ? group->group_in->ID.Get() : 0,
        group->group_out ? group->group_out->ID.Get() : 0);

    // Copy the mappings before merge to avoid accessing moved data
    auto input_mapping = group->input_mapping_from_interface_to_internal;
    auto output_mapping = group->output_mapping_from_interface_to_internal;

    spdlog::info(
        "Input mapping size: {}, output mapping size: {}",
        input_mapping.size(),
        output_mapping.size());

    // Build reconnection plan before any deletions
    struct ReconnectionPlan {
        NodeSocket* external_from;
        NodeSocket* external_to;
    };
    std::vector<ReconnectionPlan> reconnections;

    // Collect input reconnections (external -> internal)
    for (auto* input_socket : group->get_inputs()) {
        if (!input_socket->directly_linked_links.empty()) {
            auto internal_socket = input_mapping[input_socket];
            auto linked_outside_socket = input_socket->directly_linked_links[0]
                                             ->get_logical_from_socket();

            for (auto& new_tos : internal_socket->directly_linked_sockets) {
                reconnections.push_back({ linked_outside_socket, new_tos });
            }
        }
    }

    // Collect output reconnections (internal -> external)
    for (auto* output_socket : group->get_outputs()) {
        if (!output_socket->directly_linked_links.empty()) {
            auto internal_socket = output_mapping[output_socket];
            auto linked_outside_socket = output_socket->directly_linked_links[0]
                                             ->get_logical_to_socket();

            for (auto& new_froms : internal_socket->directly_linked_sockets) {
                reconnections.push_back({ new_froms, linked_outside_socket });
            }
        }
    }

    spdlog::info("Collected {} reconnections", reconnections.size());

    // Delete all links connected to the group node BEFORE merge
    // This prevents issues with socket group cleanup during merge
    std::vector<NodeSocket*> group_sockets;
    for (auto* sock : group->get_inputs()) {
        group_sockets.push_back(sock);
    }
    for (auto* sock : group->get_outputs()) {
        group_sockets.push_back(sock);
    }

    for (auto* socket : group_sockets) {
        std::vector<LinkId> links_to_delete;
        for (auto* link : socket->directly_linked_links) {
            links_to_delete.push_back(link->ID);
        }
        for (auto link_id : links_to_delete) {
            delete_link(link_id, false, false);
        }
    }

    spdlog::info("Deleted links from {} group sockets", group_sockets.size());

    // Now merge the sub_tree into the main tree
    spdlog::info(
        "Before merge: main tree has {} nodes, sub_tree has {} nodes",
        nodes.size(),
        group->sub_tree->nodes.size());

    merge(std::move(*group->sub_tree.get()));

    spdlog::info("After merge: main tree has {} nodes", nodes.size());

    // Execute the reconnection plan
    for (auto& plan : reconnections) {
        if (plan.external_from && plan.external_to) {
            add_link(plan.external_from, plan.external_to, true, false);
        }
    }

    spdlog::info("Created {} new links", reconnections.size());

    // Find and delete group_in and group_out nodes (they're now in the main
    // tree) Note: We need to find them by identifier, not by the old IDs,
    // because merge() changes their IDs via add_base_id()
    Node* group_in_node = find_node(NODE_GROUP_IN_IDENTIFIER);
    Node* group_out_node = find_node(NODE_GROUP_OUT_IDENTIFIER);

    if (group_in_node) {
        spdlog::info("Deleting group_in node ID={}", group_in_node->ID.Get());
        delete_node(group_in_node, true);
    }
    if (group_out_node) {
        spdlog::info("Deleting group_out node ID={}", group_out_node->ID.Get());
        delete_node(group_out_node, true);
    }

    // Finally delete the group node itself
    spdlog::info("Deleting group node ID={}", node->ID.Get());
    delete_node(group);

    spdlog::info("After ungroup: main tree has {} nodes", nodes.size());

    // Refresh topology once at the end
    ensure_topology_cache();
}

unsigned NodeTree::UniqueID()
{
    while (used_ids.find(current_id) != used_ids.end()) {
        current_id++;
    }

    return current_id++;
}

NodeLink* NodeTree::add_link(
    NodeSocket* fromsock,
    NodeSocket* tosock,
    bool allow_relink_to_output,
    bool refresh_topology)
{
    SetDirty(true);

    if (!fromsock || !tosock || !fromsock->node || !tosock->node ||
        fromsock->node->tree_ != this || tosock->node->tree_ != this ||
        fromsock->in_out == tosock->in_out ||
        (fromsock->is_placeholder() && tosock->is_placeholder())) {
        throw std::invalid_argument("Invalid node link endpoints");
    }
    auto fromnode = fromsock->node;
    auto tonode = tosock->node;

    if (fromsock->is_placeholder()) {
        // Auto-instantiate a real socket from the placeholder, mirroring the
        // explicit group_add_socket workflow. The reuse-vs-materialize choice
        // lives in find_or_materialize_group_socket: synchronized zone groups
        // reuse one slot per ui_name (keeps the 4 boundaries in sync on a
        // single logical slot), collection groups (e.g. merge_geometry.
        // Geometries) materialize a fresh uniquely-identified socket per
        // connect so the placeholder stays at the tail for the next connect.
        fromsock = fromnode->find_or_materialize_group_socket(
            fromsock->socket_group_identifier,
            tosock->type_info,
            tosock->identifier,
            tosock->ui_name,
            fromsock->in_out);
    }

    if (tosock->is_placeholder()) {
        tosock = tonode->find_or_materialize_group_socket(
            tosock->socket_group_identifier,
            fromsock->type_info,
            fromsock->identifier,
            fromsock->ui_name,
            tosock->in_out);
    }

    if (fromsock->in_out == PinKind::Input) {
        std::swap(fromnode, tonode);
        std::swap(fromsock, tosock);
    }

    if (!allow_relink_to_output)
        if (!tosock->directly_linked_sockets.empty()) {
            throw std::runtime_error("Socket already linked.");
        }

    NodeLink* bare_ptr;

    if (fromsock->type_info == tosock->type_info || !fromsock->type_info ||
        !tosock->type_info) {
        auto link =
            std::make_unique<NodeLink>(UniqueID(), fromsock->ID, tosock->ID);

        link->from_node = fromnode;
        link->from_sock = fromsock;
        link->to_node = tonode;
        link->to_sock = tosock;
        bare_ptr = link.get();
        invalidate_topology();
        links.push_back(std::move(link));
        // Deferred batches still need up-to-date occupancy and adjacency
        // (including when a subsequent insert fails).
        fromsock->directly_linked_links.push_back(bare_ptr);
        fromsock->directly_linked_sockets.push_back(tosock);
        tosock->directly_linked_links.push_back(bare_ptr);
        tosock->directly_linked_sockets.push_back(fromsock);
    }
    else if (descriptor_->can_convert(fromsock->type_info, tosock->type_info)) {
        std::string conversion_node_name;

        conversion_node_name = descriptor_->conversion_node_name(
            fromsock->type_info, tosock->type_info);

        auto middle_node = add_node(conversion_node_name.c_str());
        if (!middle_node) {
            // The conversion node type is not registered (add_node logged
            // it) - the link cannot be built; fail without touching the
            // half-made link state.
            return nullptr;
        }
        assert(middle_node->get_inputs().size() == 1);
        assert(middle_node->get_outputs().size() == 1);

        auto middle_tosock = middle_node->get_inputs()[0];
        auto middle_fromsock = middle_node->get_outputs()[0];

        auto firstLink = add_link(
            fromsock, middle_tosock, allow_relink_to_output, refresh_topology);

        auto nextLink = add_link(
            middle_fromsock, tosock, allow_relink_to_output, refresh_topology);
        assert(firstLink);
        assert(nextLink);
        firstLink->nextLink = nextLink;
        nextLink->fromLink = firstLink;
        bare_ptr = firstLink;
    }
    else {
        throw std::runtime_error("Cannot convert between types.");
    }
    if (refresh_topology) {
        ensure_topology_cache();
    }
    return bare_ptr;
}

NodeLink* NodeTree::add_link(
    SocketID startPinId,
    SocketID endPinId,
    bool refresh_topology)
{
    SetDirty(true);
    auto socket1 = find_pin(startPinId);
    auto socket2 = find_pin(endPinId);

    if (socket1 && socket2 && socket1->node && socket2->node)
        return add_link(socket1, socket2, false, refresh_topology);

    return nullptr;
}

void NodeTree::delete_link(
    LinkId linkId,
    bool refresh_topology,
    bool remove_from_group)
{
    SetDirty(true);

    auto link = std::find_if(links.begin(), links.end(), [linkId](auto& link) {
        if (link->fromLink)
            return false;
        if (link->nextLink)
            return link->nextLink->ID == linkId || link->ID == linkId;
        return link->ID == linkId;
    });
    if (link != links.end()) {
        invalidate_topology();
        // Detach both physical edges before deleting group sockets. Deferred
        // edits must never expose a stale link or a freed conversion socket.
        auto from_id = (*link)->get_logical_from_socket()->ID;
        auto to_id = (*link)->get_logical_to_socket()->ID;
        auto detach = [](NodeLink* edge) {
            std::erase(edge->from_sock->directly_linked_links, edge);
            std::erase(edge->to_sock->directly_linked_links, edge);
            std::erase(edge->from_sock->directly_linked_sockets, edge->to_sock);
            std::erase(edge->to_sock->directly_linked_sockets, edge->from_sock);
        };
        detach(link->get());
        if ((*link)->nextLink)
            detach((*link)->nextLink);
        if (remove_from_group) {
            for (auto id : {from_id, to_id}) {
                auto* socket = find_pin(id);
                if (socket && socket->socket_group &&
                    socket->directly_linked_links.empty()) {
                    const auto name = std::string(socket->identifier);
                    socket->node->group_remove_socket(
                        socket->socket_group->identifier, name.c_str(),
                        socket->in_out);
                }
            }
        }

        if ((*link)->nextLink) {
            auto nextLink = (*link)->nextLink;

            auto conversion_node = (*link)->to_node;

            links.erase(link);

            // Find next link iterator
            auto nextLinkIter = std::find_if(
                links.begin(), links.end(), [nextLink](auto& link) {
                    return link.get() == nextLink;
                });

            links.erase(nextLinkIter);

            delete_node(conversion_node, false);
        }
        else {
            links.erase(link);
        }
    }
    if (refresh_topology) {
        ensure_topology_cache();
    }
}

void NodeTree::delete_link(
    NodeLink* link,
    bool refresh_topology,
    bool remove_from_group)
{
    delete_link(link->ID, refresh_topology, remove_from_group);
}

void NodeTree::delete_node(Node* nodeId, bool allow_repeat_delete)
{
    delete_node(nodeId->ID, allow_repeat_delete);
}

void NodeTree::delete_node(NodeId nodeId, bool allow_repeat_delete)
{
    spdlog::info(
        "delete_node called with NodeId={}, allow_repeat={}",
        nodeId.Get(),
        allow_repeat_delete);

    auto id = std::find_if(nodes.begin(), nodes.end(), [nodeId](auto&& node) {
        return node->ID == nodeId;
    });

    if (id != nodes.end()) {
        auto node = id->get();

        spdlog::info(
            "Found node to delete: ID={}, type={}",
            node->ID.Get(),
            node->typeinfo->id_name);

        auto paired = node->paired_node;
        if (paired)
            paired->paired_node = nullptr;

        // Removing a link may refresh a synchronized group and invalidate
        // both the socket vectors and their iterators.
        std::vector<SocketID> ids;
        for (auto* socket : node->get_inputs())
            ids.push_back(socket->ID);
        for (auto* socket : node->get_outputs())
            ids.push_back(socket->ID);
        // Delete edges while all remaining node sockets are still alive.
        for (auto id : ids) {
            auto* socket = find_pin(id);
            if (!socket)
                continue;
            std::vector<LinkId> edges;
            for (auto* edge : socket->directly_linked_links)
                edges.push_back(edge->ID);
            for (auto edge : edges)
                delete_link(edge, false, true);
        }
        std::erase_if(sockets, [node](const auto& socket) {
            return socket->node == node;
        });

        auto new_iter =
            std::find_if(nodes.begin(), nodes.end(), [nodeId](auto&& node) {
                return node->ID == nodeId;
            });

        // Deleting either physical edge also removes its automatic
        // conversion node. It may be the node we were asked to remove.
        if (new_iter == nodes.end())
            return;
        invalidate_topology();
        nodes.erase(new_iter);

        spdlog::info("Node deleted successfully");

        if (paired) {
            delete_node(paired, true);
        }
    }
    else if (!allow_repeat_delete) {
        spdlog::error("Node not found when deleting: NodeId={}", nodeId.Get());
        throw std::runtime_error("Node not found when deleting.");
    }
    else {
        spdlog::warn(
            "Node not found but allow_repeat_delete=true: NodeId={}",
            nodeId.Get());
    }

    ensure_topology_cache();
}

bool NodeTree::can_create_link(NodeSocket* a, NodeSocket* b)
{
    if (!a || !b || a == b || a->in_out == b->in_out || a->node == b->node)
        return false;

    if (a->is_placeholder() && b->is_placeholder()) {
        return false;
    }

    auto in = a->in_out == PinKind::Input ? a : b;
    auto out = a->in_out == PinKind::Output ? a : b;

    if (!in->directly_linked_sockets.empty()) {
        return false;
    }
    if (can_create_direct_link(out, in)) {
        return true;
    }

    if (can_create_convert_link(out, in)) {
        return true;
    }

    return false;
}

bool NodeTree::can_create_direct_link(NodeSocket* socket1, NodeSocket* socket2)
{
    return socket1->type_info == socket2->type_info;
}

bool NodeTree::can_create_convert_link(NodeSocket* out, NodeSocket* in)
{
    return descriptor_->can_convert(out->type_info, in->type_info);
}

void NodeTree::update_directly_linked_links_and_sockets()
{
    for (auto&& node : nodes) {
        for (auto socket : node->get_inputs()) {
            socket->directly_linked_links.clear();
            socket->directly_linked_sockets.clear();
        }
        for (auto socket : node->get_outputs()) {
            socket->directly_linked_links.clear();
            socket->directly_linked_sockets.clear();
        }
        node->has_available_linked_inputs = false;
        node->has_available_linked_outputs = false;
    }
    for (auto&& link : links) {
        link->from_sock->directly_linked_links.push_back(link.get());
        link->from_sock->directly_linked_sockets.push_back(link->to_sock);
        link->to_sock->directly_linked_links.push_back(link.get());
        if (link) {
            link->from_node->has_available_linked_outputs = true;
            link->to_node->has_available_linked_inputs = true;
        }
    }

    for (NodeSocket* socket : input_sockets) {
        if (socket) {
            for (NodeLink* link : socket->directly_linked_links) {
                /* Do this after sorting the input links. */
                socket->directly_linked_sockets.push_back(link->from_sock);
            }
        }
    }
}

unsigned NodeTree::get_max_used_id()
{
    auto max_used_id = std::reduce(
        used_ids.begin(), used_ids.end(), 0u, [](unsigned a, unsigned b) {
            return std::max(a, b);
        });

    return std::max(max_used_id, current_id);
}

void NodeTree::update_socket_vectors_and_owner_node()
{
    input_sockets.clear();
    output_sockets.clear();
    for (auto&& socket : sockets) {
        if (socket->in_out == PinKind::Input) {
            input_sockets.push_back(socket.get());
        }
        else {
            output_sockets.push_back(socket.get());
        }
    }
}

struct ToposortNodeState {
    bool is_done = false;
    bool is_in_stack = false;
};

template<typename T>
using Vector = std::vector<T>;
enum class ToposortDirection {
    LeftToRight,
    RightToLeft,
};
static void toposort_from_start_node(
    const NodeTree& ntree,
    const ToposortDirection direction,
    Node& start_node,
    std::unordered_map<Node*, ToposortNodeState>& node_states,
    Vector<Node*>& r_sorted_nodes,
    bool& r_cycle_detected)
{
    struct Item {
        Node* node;
        int socket_index = 0;
        int link_index = 0;
        int implicit_link_index = 0;
    };

    std::stack<Item> nodes_to_check;
    nodes_to_check.push({ &start_node });
    node_states[&start_node].is_in_stack = true;
    while (!nodes_to_check.empty()) {
        Item& item = nodes_to_check.top();
        Node& node = *item.node;
        bool pushed_node = false;

        auto handle_linked_node = [&](Node& linked_node) {
            ToposortNodeState& linked_node_state = node_states[&linked_node];
            if (linked_node_state.is_done) {
                /* The linked node has already been visited. */
                return true;
            }
            if (linked_node_state.is_in_stack) {
                r_cycle_detected = true;
            }
            else {
                nodes_to_check.push({ &linked_node });
                linked_node_state.is_in_stack = true;
                pushed_node = true;
            }
            return false;
        };

        const auto& sockets = (direction == ToposortDirection::LeftToRight)
                                  ? node.get_inputs()
                                  : node.get_outputs();
        while (true) {
            if (item.socket_index == sockets.size()) {
                /* All sockets have already been visited. */
                break;
            }
            NodeSocket& socket = *sockets[item.socket_index];
            const auto& linked_links = socket.directly_linked_links;
            if (item.link_index == linked_links.size()) {
                /* All links connected to this socket have already been
                 * visited.
                 */
                item.socket_index++;
                item.link_index = 0;
                continue;
            }

            NodeSocket& linked_socket =
                *socket.directly_linked_sockets[item.link_index];
            Node& linked_node = *linked_socket.node;
            if (handle_linked_node(linked_node)) {
                /* The linked node has already been visited. */
                item.link_index++;
                continue;
            }
            break;
        }

        if (!pushed_node) {
            ToposortNodeState& node_state = node_states[&node];
            node_state.is_done = true;
            node_state.is_in_stack = false;
            r_sorted_nodes.push_back(&node);
            nodes_to_check.pop();
        }
    }
}

static void update_toposort_(
    const NodeTree& ntree,
    const ToposortDirection direction,
    Vector<Node*>& r_sorted_nodes,
    bool& r_cycle_detected)
{
    const NodeTree& tree_runtime = ntree;
    r_sorted_nodes.clear();
    r_sorted_nodes.reserve(tree_runtime.nodes.size());
    r_cycle_detected = false;

    std::unordered_map<Node*, ToposortNodeState> node_states(
        tree_runtime.nodes.size());
    for (auto&& node : tree_runtime.nodes) {
        if (!node_states.contains(node.get())) {
            node_states[node.get()] = ToposortNodeState{};
        }
    }
    for (auto&& node : tree_runtime.nodes) {
        if (node_states[node.get()].is_done) {
            /* Ignore nodes that are done already. */
            continue;
        }
        if ((direction == ToposortDirection::LeftToRight)
                ? node->has_available_linked_outputs
                : node->has_available_linked_inputs) {
            /* Ignore non-start nodes. */
            continue;
        }
        toposort_from_start_node(
            ntree,
            direction,
            *node,
            node_states,
            r_sorted_nodes,
            r_cycle_detected);
    }

    if (r_sorted_nodes.size() < tree_runtime.nodes.size()) {
        r_cycle_detected = true;
        for (auto&& node : tree_runtime.nodes) {
            if (node_states[node.get()].is_done) {
                /* Ignore nodes that are done already. */
                continue;
            }
            /* Start toposort at this node which is somewhere in the middle
            of a
             * loop. */
            toposort_from_start_node(
                ntree,
                direction,
                *node,
                node_states,
                r_sorted_nodes,
                r_cycle_detected);
        }
    }

    if (tree_runtime.nodes.size() != r_sorted_nodes.size())
        throw std::runtime_error("Toposort failed");
}

void NodeTree::invalidate_topology()
{
    topology_revision_ = 0;
    if (parent_node && parent_node->tree_ != this)
        parent_node->tree_->invalidate_topology();
}

void NodeTree::ensure_topology_cache()
{
    if (topology_revision_ && toposort_left_to_right.size() == nodes.size() &&
        input_sockets.size() + output_sockets.size() == sockets.size())
        return;
    update_socket_vectors_and_owner_node();
    update_directly_linked_links_and_sockets();
    update_toposort();
    // Unique across graph lifetimes, including allocator address reuse.
    static std::atomic<uint64_t> next{ 1 };
    topology_revision_ = next.fetch_add(1, std::memory_order_relaxed);
}

NodeLink* NodeTree::add_link(
    Node* fromnode,
    Node* tonode,
    const char* from_identifier,
    const char* to_identifier,
    bool refresh_topology)
{
    auto fromsock = fromnode->get_output_socket(from_identifier);
    auto tosock = tonode->get_input_socket(to_identifier);

    if (fromsock && tosock) {
        return add_link(fromsock, tosock, false, refresh_topology);
    }
    return nullptr;
}

void NodeTree::update_toposort()
{
    update_toposort_(
        *this,
        ToposortDirection::LeftToRight,
        toposort_left_to_right,
        has_available_link_cycle);

    // Replace with inverse direction
    // update_toposort_(
    //    *this,
    //    ToposortDirection::RightToLeft,
    //    toposort_right_to_left,
    //    has_available_link_cycle);

    toposort_right_to_left = std::vector(
        toposort_left_to_right.rbegin(), toposort_left_to_right.rend());
}

std::string NodeTree::serialize() const
{
    return tree_serialize(nodes, links, sockets, ui_settings);
}

void NodeTree::deserialize(const std::string& str)
{
    nlohmann::json value;
    std::istringstream in(str);
    in >> value;
    // Group bodies are serialized strings. Resolve the entire hierarchy
    // before clearing the open graph, including unsaved links and defaults.
    auto preflight = [&](auto& self, const nlohmann::json& doc) -> void {
        if (!doc.contains("nodes_info"))
            return;
        const auto& nodes = doc.at("nodes_info");
        for (const auto& entry : nodes) {
            if (!entry.contains("id_name"))
                continue;
            const auto name = entry.at("id_name").get<std::string>();
            if (name.find("::") != std::string::npos &&
                !descriptor_->get_node_type(name)) {
                rda::refresh(descriptor_, true);
                if (!descriptor_->get_node_type(name))
                    throw std::runtime_error("Missing versioned node type: " + name);
            }
            if (entry.contains("subtree")) {
                const auto key = entry.at("subtree").get<std::string>();
                const auto& body = nodes.at("sub_trees").at(key);
                self(self, nlohmann::json::parse(body.get_ref<const std::string&>()));
            }
        }
    };
    preflight(preflight, value);
    clear();

    // To avoid reuse of ID, push up the ID in the beginning

    for (auto&& socket_json : value["sockets_info"]) {
        used_ids.emplace(socket_json["ID"]);
    }

    for (auto&& node_json : value["nodes_info"]) {
        // only add if it has "ID" domain
        if (node_json.contains("ID")) {
            used_ids.emplace(node_json["ID"]);
        }
    }

    for (auto&& link_json : value["links_info"]) {
        used_ids.emplace(link_json["ID"]);
    }

    for (auto&& socket_json : value["sockets_info"]) {
        auto socket = std::make_unique<NodeSocket>();
        socket->DeserializeInfo(socket_json);
        sockets.push_back(std::move(socket));
    }

    for (auto&& node_json : value["nodes_info"]) {
        if (node_json.contains("ID")) {
            auto id = node_json["ID"].get<unsigned>();
            auto id_name = node_json["id_name"].get<std::string>();
            auto storage_info = node_json["storage_info"];

            std::unique_ptr<Node> node;

            if (node_json.contains("subtree")) {
                node = std::make_unique<NodeGroup>(this, id, id_name.c_str());
                NodeGroup* group = static_cast<NodeGroup*>(node.get());

                group->sub_tree->deserialize(
                    value["nodes_info"]["sub_trees"][node_json["subtree"]]);
            }
            else {
                if (descriptor_->get_node_type(id_name.c_str()))
                    node = std::make_unique<Node>(this, id, id_name.c_str());
            }
            if (!node || !node->valid())
                continue;
            if (!storage_info.empty())
                node->storage_info = storage_info;

            node->deserialize(node_json);
            nodes.push_back(std::move(node));
        }
    }

    // Get the saved value in the sockets
    for (auto&& node_socket : sockets) {
        const auto& socket_value =
            value["sockets_info"][std::to_string(node_socket->ID.Get())];
        node_socket->DeserializeValue(socket_value);
    }

    for (auto&& link_json : value["links_info"]) {
        add_link(
            link_json["StartPinID"].get<unsigned>(),
            link_json["EndPinID"].get<unsigned>(), false);
    }

    ensure_topology_cache();
}

RUZINO_NAMESPACE_CLOSE_SCOPE
