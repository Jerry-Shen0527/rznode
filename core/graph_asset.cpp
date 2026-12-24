#include "nodes/core/graph_asset.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

#include "nodes/core/io/json.hpp"
#include "nodes/core/node_exec_eager.hpp"
#include "nodes/core/node_link.hpp"
#include "nodes/core/node_tree.hpp"
#include "spdlog/spdlog.h"

RUZINO_NAMESPACE_OPEN_SCOPE
namespace rda {
using Json = nlohmann::json;
namespace fs = std::filesystem;
namespace {
    constexpr const char* sections[] = { "manifest",
                                         "interface",
                                         "graph",
                                         "layout",
                                         "presets" };

    void check(bool condition, const std::string& message)
    {
        if (!condition)
            throw std::invalid_argument("RDA: " + message);
    }

    std::string checked_name(const Json& value)
    {
        auto name = value.get<std::string>();
        check(
            !name.empty() && name.size() < 64 &&
                name.find('\0') == std::string::npos,
            "invalid socket name: " + name);
        return name;
    }

    NodeSocket* pin(NodeTree& tree, const Json& address, PinKind kind)
    {
        check(
            address.is_array() && address.size() == 2,
            "expected [node ID, socket name]");
        auto* n = tree.find_node(NodeId(address.at(0).get<unsigned>()));
        auto name = checked_name(address.at(1));
        NodeSocket* p = nullptr;
        if (n) {
            for (auto* candidate :
                 kind == PinKind::Input ? n->get_inputs() : n->get_outputs())
                if (candidate->identifier == name)
                    p = candidate;
        }
        check(p && !p->is_placeholder(), "unknown endpoint " + address.dump());
        return p;
    }

    // Materialize ordinary static sockets. Keep the plugin's exact C++ type,
    // optionality, numeric bounds and default, including non-scalar defaults.
    struct Port final : SocketDeclaration {
        NodeSocket::bNodeSocketValue defaults;
        bool optional;
        Port(const NodeSocket& src, const std::string& id)
            : defaults(src.dataField),
              optional(src.optional)
        {
            identifier = name = id;
            type = src.type_info;
            in_out = src.in_out;
        }
        NodeSocket* build(NodeTree*, Node* node) const override
        {
            auto* p = node->add_socket(
                get_type_name(type).c_str(),
                identifier.c_str(),
                name.c_str(),
                in_out);
            update_default_value(p);
            return p;
        }
        void update_default_value(NodeSocket* socket) const override
        {
            socket->optional = optional;
            socket->dataField = defaults;
        }
    };

    struct Definition {
        std::weak_ptr<NodeTreeDescriptor> registry;
        uint64_t generation = 0;
        Json document;
        std::string graph;
        std::set<std::string> dependencies;
    };

    struct State {
        static constexpr bool has_storage = false;
        std::shared_ptr<const Definition> definition;
        std::shared_ptr<NodeTree> tree;
        std::shared_ptr<EagerNodeTreeExecutor> executor;
        std::vector<std::vector<NodeSocket*>> inputs;
        std::vector<NodeSocket*> outputs;
        std::vector<bool> connected;

        void init(const std::shared_ptr<const Definition>& def)
        {
            auto reg = def->registry.lock();
            check(bool(reg), "expired node registry");
            tree = std::make_shared<NodeTree>(reg);
            tree->deserialize(def->graph);
            executor = std::make_shared<EagerNodeTreeExecutor>();
            const auto& ports = def->document.at("interface");
            for (const auto& item : ports.at("inputs")) {
                auto& list = inputs.emplace_back();
                connected.push_back(false);
                for (const auto& address : item.at("targets"))
                    list.push_back(pin(*tree, address, PinKind::Input));
            }
            for (const auto& item : ports.at("outputs")) {
                auto* p = pin(*tree, item.at("source"), PinKind::Output);
                outputs.push_back(p);
            }
            definition = def;
        }
    };

    // A registered graph is a normal NodeTypeInfo. The callable owns the
    // immutable definition. Each instance alone owns its compiled plan, node
    // storage and values.
    struct Kernel {
        std::shared_ptr<const Definition> def;
        bool operator()(ExeParams params) const
        {
            auto* parent =
                dynamic_cast<EagerNodeTreeExecutor*>(params.get_executor());
            if (!parent) {
                params.set_error("RDA requires a target-aware executor");
                return false;
            }
            auto& state = params.get_storage<State&>();
            if (state.definition != def) {
                State fresh;
                fresh.init(def);
                state = std::move(fresh);
            }
            auto& child = *state.executor;
            const auto& ports = def->document.at("interface");
            // An optional input that was disconnected must not retain the
            // previous frame's external value in a reused execution plan.
            size_t slot = 0;
            for (const auto& item : ports.at("inputs")) {
                bool present = params.has_input(
                    item.at("name").get_ref<const std::string&>().c_str());
                if (!present && state.connected[slot])
                    child.mark_tree_structure_changed();
                state.connected[slot++] = present;
            }
            // Plan only the branches observed by this execution. A caller
            // targeting the instance itself can still read every public pin.
            std::set<Node*> targets;
            for (size_t i = 0; i < state.outputs.size(); ++i) {
                auto* output = params.node_.get_outputs().at(i);
                if (parent->output_requested(output))
                    targets.insert(state.outputs[i]->node);
            }
            if (targets.empty())
                return true;
            child.prepare_targets(state.tree.get(), targets);
            size_t index = 0;
            for (const auto& item : ports.at("inputs")) {
                const auto& name =
                    item.at("name").get_ref<const std::string&>();
                auto& list = state.inputs[index++];
                if (!params.has_input(name.c_str()))
                    continue;
                auto input = params.get_input<entt::meta_any>(name.c_str());
                for (auto* p : list)
                    child.sync_node_from_external_storage(p, input);
            }
            parent->execute_child(child, state.tree.get());
            for (const auto& n : state.tree->nodes) {
                if (n->REQUIRED && !n->execution_failed.empty()) {
                    params.set_error(
                        (n->ui_name + ": " + n->execution_failed).c_str());
                    return false;
                }
            }
            index = 0;
            for (const auto& item : ports.at("outputs")) {
                const auto& name =
                    item.at("name").get_ref<const std::string&>();
                auto& dest = force_get_output_to_execute<entt::meta_any>(
                    params, name.c_str());
                // Also retain public aliases of already evaluated sources.
                auto* source = state.outputs[index++];
                if (!source->node->REQUIRED) {
                    dest.reset();
                    continue;
                }
                child.sync_node_to_external_storage(source, dest);
                if (!dest) {
                    params.set_error(("Missing graph result: " + name).c_str());
                    return false;
                }
            }
            return true;
        }
    };

    const Kernel* kernel(const NodeTypeInfo* info)
    {
        return info ? info->node_execute.target<Kernel>() : nullptr;
    }

    // Validate before invoking the legacy native deserializer, which expects
    // all owners and pin IDs to exist and uses fixed-size socket names.
    std::set<std::string> dependencies(const Json& graph)
    {
        std::set<std::string> types;
        std::map<unsigned, PinKind> owners;
        const auto& pins = graph.at("sockets_info");
        for (const auto& [id, n] : graph.at("nodes_info").items()) {
            check(
                id == std::to_string(n.at("ID").get<unsigned>()),
                "invalid node ID");
            const auto type = n.at("id_name").get<std::string>();
            check(
                !n.contains("subtree") && type != NODE_GROUP_IN_IDENTIFIER &&
                    type != NODE_GROUP_OUT_IDENTIFIER,
                "publish inner groups as RDA types first");
            types.insert(type);
            for (auto kind : { PinKind::Input, PinKind::Output }) {
                for (const auto& key :
                     n.at(kind == PinKind::Input ? "inputs" : "outputs")) {
                    unsigned k = key.get<unsigned>();
                    const auto& s = pins.at(std::to_string(k));
                    check(
                        s.at("ID") == k &&
                            s.at("in_out").get<PinKind>() == kind &&
                            owners.emplace(k, kind).second,
                        "invalid socket owner");
                    for (auto name : { "identifier", "ui_name" }) {
                        const auto& text =
                            s.at(name).get_ref<const std::string&>();
                        check(
                            text.size() < 64 &&
                                text.find('\0') == std::string::npos,
                            "invalid socket string");
                    }
                }
            }
        }
        std::set<unsigned> linked;
        for (const auto& link : graph.at("links_info")) {
            const unsigned end = link.at("EndPinID").get<unsigned>();
            check(
                owners.at(link.at("StartPinID").get<unsigned>()) ==
                        PinKind::Output &&
                    owners.at(end) == PinKind::Input &&
                    linked.insert(end).second,
                "invalid graph connection");
        }
        check(owners.size() == pins.size(), "orphan socket in graph");
        return types;
    }

    void verify_dependencies(
        const Registry& registry,
        const std::string& id,
        const std::set<std::string>& types,
        std::set<std::string>& seen)
    {
        for (const auto& type : types) {
            check(type != id, "recursive definition " + id);
            if (!seen.insert(type).second)
                continue;
            const auto* info = registry->get_node_type(type);
            check(info, "missing dependency " + type + " in " + id);
            if (auto* nested = kernel(info))
                verify_dependencies(
                    registry, id, nested->def->dependencies, seen);
        }
    }

    struct Watch {
        std::string path, error, stamp;
    };
    struct SearchRoot {
        std::set<std::string> systems;
        std::map<fs::path, fs::file_time_type> directories;
        std::map<fs::path, std::string> failed;
        std::string error;
    };
    struct Library {
        std::map<std::string, Watch> files;
        std::map<std::string, SearchRoot> roots;
        std::chrono::steady_clock::time_point next{};
        uint64_t generation = 0;
    };

    // Registry lifetimes are independent (multiple stages and Python hosts).
    // Only the descriptor's owner updates its entries, like register_node().
    std::shared_ptr<Library> library(const Registry& reg, bool create = false)
    {
        using Key = std::weak_ptr<NodeTreeDescriptor>;
        static std::map<Key, std::shared_ptr<Library>, std::owner_less<Key>>
            libraries;
        static std::mutex mutex;
        std::lock_guard guard(mutex);
        if (auto it = libraries.find(reg); it != libraries.end())
            return it->second;
        if (!create)
            return {};
        std::erase_if(
            libraries, [](const auto& it) { return it.first.expired(); });
        return libraries[reg] = std::make_shared<Library>();
    }

    std::string stamp(const fs::path& path)
    {
        std::string result;
        auto add = [&](const fs::path& file) {
            std::error_code ec;
            auto time = fs::last_write_time(file, ec);
            result += ec ? "-"
                         : std::to_string(time.time_since_epoch().count()) +
                               "/" + std::to_string(fs::file_size(file, ec));
            result += ",";
        };
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            for (auto section : sections)
                add(path / (std::string(section) + ".json"));
        }
        else
            add(path);
        return result;
    }

    std::string canonical_path(const std::string& file)
    {
        return fs::weakly_canonical(fs::absolute(file)).string();
    }

    void watch(
        const Registry& reg,
        const std::string& id,
        const std::string& path,
        bool replace)
    {
        auto lib = library(reg, true);
        auto& item = lib->files[id];
        if (!item.path.empty() && !replace)
            return;
        item = { canonical_path(path), {}, stamp(path) };
    }

    Json socket_value(NodeSocket& socket)
    {
        Json saved;
        socket.Serialize(saved);
        return saved.begin().value().value("value", Json());
    }

    void check_value(const Json& model, const Json& value)
    {
        if (model.is_array()) {
            check(
                value.is_array() && model.size() == value.size(),
                "wrong vector length");
            for (size_t i = 0; i < model.size(); ++i)
                check_value(model[i], value[i]);
        }
        else if (model.is_number_integer())
            check(
                value.is_number_integer() && value.get<double>() >= INT_MIN &&
                    value.get<double>() <= INT_MAX,
                "expected int");
        else if (model.is_number_float())
            check(
                value.is_number() && std::isfinite(value.get<float>()),
                "expected finite number");
        else
            check(
                !model.is_null() && model.type() == value.type(),
                "wrong parameter type");
    }

    void validate_control(const Json& item, NodeSocket& socket)
    {
        for (auto key : { "label", "group", "help" })
            if (item.contains(key))
                check(item.at(key).is_string(), "expected panel text");
        if (item.contains("order"))
            check(
                item.at("order").is_number_integer(), "expected integer order");
        auto widget = item.value("widget", "auto");
        const auto model = socket_value(socket);
        const bool range = item.contains("min") || item.contains("max");
        check(
            widget == "auto" || (widget == "slider" && range) ||
                (widget == "drag" && model.is_number()) ||
                (widget == "color" && model.is_array() &&
                 (model.size() == 3 || model.size() == 4)) ||
                (widget == "checkbox" && model.is_boolean()) ||
                (widget == "text" && model.is_string()),
            "invalid widget or missing range for " +
                item.at("name").get<std::string>());
        if (!range)
            return;
        check(
            model.is_number() && item.contains("min") && item.contains("max"),
            "both min and max are required for numeric controls");
        const auto& lo = item.at("min");
        const auto& hi = item.at("max");
        check_value(model, lo);
        check_value(model, hi);
        check(
            lo < hi && lo <= model && model <= hi,
            "invalid range or default outside range");
        if (model.is_number_integer()) {
            socket.dataField.min = lo.get<int>();
            socket.dataField.max = hi.get<int>();
        }
        else if (socket.type_info.alias() == entt::type_hash<float>()) {
            socket.dataField.min = lo.get<float>();
            socket.dataField.max = hi.get<float>();
        }
    }

    void apply_value(NodeSocket& socket, const Json& value)
    {
        check(bool(socket.dataField.value), "input has no editable default");
        check_value(socket_value(socket), value);
        if (socket.type_info.alias() == entt::type_hash<double>()) {
            socket.default_value_typed<double&>() = value.get<double>();
            return;
        }
        Json data = { { "value", value } };
        socket.DeserializeValue(data);
        Json saved;
        socket.Serialize(saved);
        check(
            saved.begin().value().contains("value"),
            "unsupported preset socket");
    }
}  // namespace

Json read(const std::string& path)
{
    Json doc;
    if (fs::is_directory(path)) {
        for (auto key : sections) {
            const auto file = fs::path(path) / (std::string(key) + ".json");
            if (!fs::exists(file) && (std::string_view(key) == "layout" ||
                                      std::string_view(key) == "presets")) {
                doc[key] = Json::object();
                continue;
            }
            std::ifstream in(file);
            check(bool(in), "cannot read " + file.string());
            in >> doc[key];
        }
    }
    else {
        std::ifstream in(path, std::ios::binary);
        check(bool(in), "cannot read " + path);
        doc = Json::from_cbor(in);
    }
    return doc;
}

void write(const std::string& path, const Json& doc, bool packed)
{
    const fs::path root(path);
    check(!fs::exists(root), "destination exists: " + path);
    if (!root.parent_path().empty())
        fs::create_directories(root.parent_path());
    if (packed) {
        auto bytes = Json::to_cbor(doc);
        std::ofstream out(root, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        out.close();
        check(bool(out), "cannot write " + path);
        return;
    }
    fs::create_directories(root);
    for (auto key : sections) {
        std::ofstream out(root / (std::string(key) + ".json"));
        out << doc.at(key).dump(2) << '\n';
        out.close();
        check(bool(out), "cannot write " + path);
    }
}

bool is_asset(const NodeTypeInfo& type)
{
    return kernel(&type) != nullptr;
}

Json definition(const Node& node)
{
    auto* k = kernel(node.typeinfo);
    return k ? k->def->document : Json();
}

void preset(Node& node, const std::string& name)
{
    auto* k = kernel(node.typeinfo);
    check(k, "expected a graph node");
    const auto& settings = k->def->document.at("presets").at(name);
    for (const auto& [id, value] : settings.items())
        apply_value(*node.get_input_socket(id.c_str()), value);
}

std::string editable_graph(const Registry& registry, const Json& doc)
{
    const auto& graph = doc.at("graph");
    for (const auto& type : dependencies(graph))
        check(registry->get_node_type(type), "missing dependency " + type);
    // Resolve static pin types from this host. Compiler and USD version
    // namespaces are implementation details, not portable socket IDs.
    auto native = graph;
    for (const auto& n : graph.at("nodes_info")) {
        const auto& decl =
            registry->get_node_type(n.at("id_name").get<std::string>())
                ->static_declaration;
        for (auto key : { "inputs", "outputs" }) {
            const auto& ports =
                std::string_view(key) == "inputs" ? decl.inputs : decl.outputs;
            for (const auto& index : n.at(key)) {
                auto& socket = native["sockets_info"].at(
                    std::to_string(index.get<unsigned>()));
                const auto name = socket.at("identifier").get<std::string>();
                const auto found =
                    std::find_if(ports.begin(), ports.end(), [&](auto p) {
                        return p->identifier == name;
                    });
                if (found != ports.end()) {
                    socket["id_name"] = get_type_name((*found)->type);
                    // Validate shapes before the native vector deserializer
                    // indexes the serialized array.
                    if (socket.contains("value")) {
                        NodeSocket model;
                        model.type_info = (*found)->type;
                        (*found)->update_default_value(&model);
                        if (model.dataField.value)
                            check_value(
                                socket_value(model), socket.at("value"));
                    }
                }
                else
                    check(
                        socket.contains("id_name") &&
                            !decl.socket_group_decls.empty(),
                        "unresolved pin " + name);
            }
        }
    }
    return native.dump();
}

static std::string compile_asset(
    const Registry& registry,
    const Json& doc,
    bool replace,
    bool dry_run,
    const std::function<void()>& save = {})
{
    auto def = std::make_shared<Definition>();
    def->registry = registry;
    def->document = doc;
    const auto& manifest = doc.at("manifest");
    check(manifest.at("format") == 1, "unsupported format version");
    auto id = manifest.at("id").get<std::string>();
    static const std::regex qualified(
        "[A-Za-z_][A-Za-z0-9_]*::[A-Za-z_][A-Za-z0-9_]*::[0-9]+(\\.[0-9]+)*");
    check(std::regex_match(id, qualified), "expected namespace::name::version");
    check(
        !manifest.at("system").get<std::string>().empty(), "expected a system");
    check(
        doc.at("presets").is_object() && doc.at("layout").is_object(),
        "expected layout and presets objects");
    const auto* old = registry->get_node_type(id);
    if (old) {
        const auto* impl = kernel(old);
        check(impl, "cannot replace a native node: " + id);
        check(
            impl->def->document.at("manifest").at("system") ==
                manifest.at("system"),
            "cannot change system");
        if (impl->def->document == doc) {
            if (save)
                save();
            return id;
        }
        check(replace, "conflicting definition " + id);
    }
    const auto& graph = doc.at("graph");
    def->dependencies = dependencies(graph);
    std::set<std::string> seen;
    verify_dependencies(registry, id, def->dependencies, seen);
    def->graph = editable_graph(registry, doc);

    NodeTree prototype(registry);
    prototype.deserialize(def->graph);
    check(!prototype.has_available_link_cycle, "cycle in " + id);
    for (const auto& link : prototype.links) {
        auto* from = link->get_logical_from_socket();
        auto* to = link->get_logical_to_socket();
        check(
            from && to &&
                (from->type_info == to->type_info ||
                 registry->can_convert(from->type_info, to->type_info)),
            "incompatible internal link in " + id);
    }
    NodeTypeInfo type(id.c_str());
    type.set_ui_name(manifest.value("label", id));
    type.set_execution_function(Kernel{ def });
    // The child plan caches pure operations. The wrapper must see external
    // changes, e.g. a newly installed compatible nested definition.
    type.set_always_dirty(true);
    auto& decl = type.static_declaration;
    std::set<NodeSocket*> promoted;
    const auto& interface = doc.at("interface");
    for (auto kind : { PinKind::Input, PinKind::Output }) {
        bool input = kind == PinKind::Input;
        const auto& ports = interface.at(input ? "inputs" : "outputs");
        check(
            ports.is_array() && (input || !ports.empty()),
            "expected an interface with outputs");
        std::set<std::string> names;
        auto& sockets = input ? decl.inputs : decl.outputs;
        for (const auto& item : ports) {
            auto name = checked_name(item.at("name"));
            check(names.insert(name).second, "duplicate port " + name);
            NodeSocket* source = nullptr;
            if (input) {
                const auto& targets = item.at("targets");
                check(
                    targets.is_array() && !targets.empty(),
                    "empty promotion " + name);
                for (const auto& address : targets) {
                    auto* p = pin(prototype, address, kind);
                    check(
                        p->directly_linked_links.empty() &&
                            promoted.insert(p).second,
                        "linked or already exposed input " + address.dump());
                    check(
                        !source || (p->type_info == source->type_info &&
                                    p->optional == source->optional),
                        "incompatible inputs for " + name);
                    if (!source)
                        source = p;
                }
            }
            else {
                source = pin(prototype, item.at("source"), kind);
            }
            if (input) {
                if (item.contains("default"))
                    apply_value(*source, item.at("default"));
                validate_control(item, *source);
            }
            auto port = std::make_shared<Port>(*source, name);
            sockets.push_back(port.get());
            decl.items.push_back(port);
        }
        if (old) {
            const auto& previous = input ? old->static_declaration.inputs
                                         : old->static_declaration.outputs;
            check(
                previous.size() == sockets.size(),
                "change version for a different interface");
            for (size_t i = 0; i < sockets.size(); ++i)
                check(
                    previous[i]->identifier == sockets[i]->identifier &&
                        previous[i]->type == sockets[i]->type &&
                        static_cast<Port*>(previous[i])->optional ==
                            static_cast<Port*>(sockets[i])->optional,
                    "change version for a different interface");
        }
    }
    for (const auto& values : doc.at("presets")) {
        check(values.is_object(), "expected a preset object");
        for (auto& [name, v] : values.items()) {
            auto it = std::find_if(
                decl.inputs.begin(), decl.inputs.end(), [&](auto p) {
                    return p->identifier == name;
                });
            check(it != decl.inputs.end(), "unknown preset parameter " + name);
            NodeSocket tmp;
            tmp.type_info = (*it)->type;
            (*it)->update_default_value(&tmp);
            apply_value(tmp, v);
            validate_control(
                interface.at("inputs").at(it - decl.inputs.begin()), tmp);
        }
    }
    if (dry_run)
        return id;
    auto lib = library(registry, true);
    if (save)
        save();
    def->generation = ++lib->generation;
    registry->register_node(type);
    return id;
}

static std::vector<std::string> scan(
    const Registry& reg,
    const std::string& dir,
    const std::set<std::string>& systems,
    bool additions_only)
{
    std::vector<std::string> installed;
    auto lib = library(reg, true);
    auto& root = lib->roots[dir];
    std::error_code ec;
    root.directories.clear();
    root.failed.clear();
    root.directories[dir] = fs::last_write_time(dir, ec);
    if (!fs::is_directory(dir))
        return installed;
    std::map<std::string, Json> pending;
    std::map<std::string, std::string> paths;
    // Keep explicit discovery strict, but report errors only after installing
    // independent packages. A broken file can be repaired in place without
    // changing its parent directory's timestamp.
    std::ostringstream errors;
    auto failed = [&](const fs::path& path, const std::string& message) {
        root.failed[path] = stamp(path);
        errors << path.string() << ": " << message << '\n';
    };
    for (auto it = fs::recursive_directory_iterator(dir);
         it != fs::recursive_directory_iterator();
         ++it) {
        if (it->is_symlink() || it->path().extension() == ".editing") {
            it.disable_recursion_pending();
            continue;
        }
        if (it->path().extension() != ".rda") {
            if (it->is_directory())
                root.directories[it->path()] = it->last_write_time();
            continue;
        }
        it.disable_recursion_pending();
        if (additions_only &&
            std::any_of(
                lib->files.begin(), lib->files.end(), [&](const auto& pair) {
                    return pair.second.path == it->path().string();
                }))
            continue;
        try {
            auto doc = read(it->path().string());
            const auto& m = doc.at("manifest");
            if (!systems.count("") &&
                !systems.count(m.at("system").get<std::string>()))
                continue;
            auto id = m.at("id").get<std::string>();
            if (!paths.emplace(id, it->path().string()).second) {
                pending.erase(id);
                failed(paths.at(id), "duplicate type " + id);
                failed(it->path(), "duplicate type " + id);
                continue;
            }
            pending.emplace(id, std::move(doc));
        }
        catch (const std::exception& e) {
            failed(it->path(), e.what());
        }
    }
    while (!pending.empty()) {
        bool progress = false;
        for (auto it = pending.begin(); it != pending.end();) {
            const auto& path = paths.at(it->first);
            try {
                auto deps = dependencies(it->second.at("graph"));
                if (std::any_of(deps.begin(), deps.end(), [&](auto& d) {
                        return pending.count(d);
                    })) {
                    ++it;
                    continue;
                }
                installed.push_back(install(reg, it->second));
                watch(reg, it->first, path, false);
            }
            catch (const std::exception& e) {
                failed(path, e.what());
            }
            it = pending.erase(it);
            progress = true;
        }
        if (!progress) {
            for (const auto& [id, doc] : pending)
                failed(paths.at(id), "cycle in asset library " + dir);
            break;
        }
    }
    check(root.failed.empty(), errors.str());
    return installed;
}

std::vector<std::string>
discover(const Registry& reg, const std::string& dir, const std::string& system)
{
    auto path = canonical_path(dir);
    library(reg, true)->roots[path].systems.insert(system);
    return scan(reg, path, { system }, false);
}

std::string revision(const Json& doc)
{
    // Stable change token for clients, not an authentication mechanism.
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : doc.dump())
        hash = (hash ^ c) * 1099511628211ULL;
    std::ostringstream out;
    out << std::hex << hash;
    return out.str();
}

std::string install(const Registry& registry, const Json& doc, bool replace)
{
    auto id = compile_asset(registry, doc, replace, false);
    if (replace)
        library(registry, true)->files.erase(id);
    return id;
}

std::string
install_file(const Registry& registry, const std::string& path, bool replace)
{
    auto id = compile_asset(registry, read(path), replace, false);
    watch(registry, id, path, replace);
    return id;
}

void validate(const Registry& registry, const Json& doc, bool replace)
{
    compile_asset(registry, doc, replace, true);
}

void set_parameter(Node& node, const std::string& name, const Json& value)
{
    auto* k = kernel(node.typeinfo);
    check(k, "expected a graph node");
    for (const auto& item : k->def->document.at("interface").at("inputs")) {
        if (item.at("name") != name)
            continue;
        auto& p = *node.get_input_socket(name.c_str());
        if (item.contains("min"))
            check(
                value >= item.at("min") && value <= item.at("max"),
                "outside parameter range");
        apply_value(p, value);
        return;
    }
    check(false, "unknown parameter " + name);
}

uint64_t refresh(const Registry& reg, bool force)
{
    auto lib = library(reg);
    if (!lib)
        return 0;
    auto now = std::chrono::steady_clock::now();
    if (!force && now < lib->next)
        return lib->generation;
    lib->next = now + std::chrono::milliseconds(500);
    // Track directories outside asset packages too. Newly published types
    // become searchable in an already open editor without a full library read.
    for (auto& [path, root] : lib->roots) {
        bool changed = force || std::any_of(
            root.failed.begin(), root.failed.end(),
            [](const auto& file) { return stamp(file.first) != file.second; });
        for (auto& [dir, time] : root.directories) {
            std::error_code ec;
            if (fs::last_write_time(dir, ec) != time) {
                changed = true;
                break;
            }
        }
        if (!changed)
            continue;
        try {
            scan(reg, path, root.systems, true);
            root.error.clear();
        }
        catch (const std::exception& e) {
            if (root.error != e.what())
                spdlog::warn("RDA scan {}: {}", path, e.what());
            root.error = e.what();
        }
    }
    for (auto& [id, item] : lib->files) {
        try {
            auto signature = stamp(item.path);
            if (!force && signature == item.stamp)
                continue;
            auto doc = read(item.path);
            check(
                doc.at("manifest").at("id") == id,
                "type ID changed on disk: " + id);
            check(signature == stamp(item.path), "source changed during read");
            compile_asset(reg, doc, true, false);
            item.stamp = signature;
            item.error.clear();
        }
        catch (const std::exception& e) {
            if (item.error != e.what())
                spdlog::warn(
                    "RDA {} keeping last valid definition: {}", id, e.what());
            item.error = e.what();
            item.stamp.clear();
        }
    }
    return lib->generation;
}

uint64_t generation(NodeTree& tree)
{
    uint64_t result = 0;
    std::set<const Definition*> visited;
    auto visit = [&](auto& self, const NodeTypeInfo* info) -> void {
        auto* k = kernel(info);
        if (!k || !visited.insert(k->def.get()).second)
            return;
        result = std::max(result, k->def->generation);
        for (const auto& dep : k->def->dependencies)
            self(self, tree.get_descriptor()->get_node_type(dep));
    };
    for (auto& node : tree.nodes) {
        visit(visit, node->typeinfo);
        if (auto* g = dynamic_cast<NodeGroup*>(node.get()); g && g->sub_tree)
            result = std::max(result, generation(*g->sub_tree));
    }
    return result;
}

Json status(const Registry& reg)
{
    Json result = Json::object();
    if (auto lib = library(reg)) {
        for (const auto& [id, item] : lib->files) {
            const auto* k = kernel(reg->get_node_type(id));
            if (!k)
                continue;
            std::ifstream owner(fs::path(item.path + ".editing") / "owner");
            std::string name;
            std::getline(owner, name);
            result[id] = { { "path", item.path },
                           { "error", item.error },
                           { "editing", name },
                           { "revision", revision(k->def->document) },
                           { "generation", k->def->generation } };
        }
    }
    return result;
}

namespace {
    // An atomic directory claim works across processes and on shared drives.
    // The directory also holds the staged replacement and rollback copy.
    struct Claim {
        fs::path path, dir;
        explicit Claim(const std::string& file, const std::string& owner)
            : path(canonical_path(file)),
              dir(path.string() + ".editing")
        {
            check(path.extension() == ".rda", "expected a .rda path");
            check(!owner.empty(), "expected an editor name");
            fs::create_directories(path.parent_path());
            if (!fs::create_directory(dir)) {
                std::ifstream in(dir / "owner");
                std::string other;
                std::getline(in, other);
                throw std::runtime_error(
                    "RDA locked by " + other + " at " + dir.string());
            }
            std::ofstream out(dir / "owner");
            out << owner << "\n";
            out.close();
            if (!out) {
                release();
                throw std::runtime_error("Cannot write RDA lock owner");
            }
        }
        Claim(const Claim&) = delete;
        void release() noexcept
        {
            std::error_code ec;
            fs::remove(dir / "owner", ec);
            fs::remove(dir, ec);
        }
        ~Claim()
        {
            release();
        }

        static void cleanup(const fs::path& root) noexcept
        {
            std::error_code ec;
            if (fs::is_directory(root, ec))
                for (auto section : sections)
                    fs::remove(root / (std::string(section) + ".json"), ec);
            fs::remove(root, ec);
        }
        void store(const Json& doc, bool packed, const Json* base)
        {
            auto temp = dir / "candidate";
            auto previous = dir / "previous";
            if (base && fs::is_directory(path)) {
                for (const auto& entry : fs::directory_iterator(path)) {
                    auto name = entry.path().filename();
                    check(
                        !entry.is_symlink() && entry.is_regular_file() &&
                            std::any_of(
                                std::begin(sections),
                                std::end(sections),
                                [&](auto key) {
                                    return name == std::string(key) + ".json";
                                }),
                        "unexpected asset content, use Save As: " +
                            name.string());
                }
            }
            try {
                write(temp.string(), doc, packed);
                check(read(temp.string()) == doc, "round trip mismatch");
                if (base) {
                    check(
                        read(path.string()) == *base,
                        "source changed during edit, reopen the definition");
                    fs::rename(path, previous);
                }
                else
                    check(
                        !fs::exists(path),
                        "destination exists: " + path.string());
                try {
                    fs::rename(temp, path);
                }
                catch (...) {
                    if (base)
                        fs::rename(previous, path);
                    throw;
                }
                if (base)
                    cleanup(previous);
            }
            catch (...) {
                cleanup(temp);
                throw;
            }
        }
    };
}  // namespace

void publish(
    const Registry& registry,
    const std::string& path,
    const Json& doc,
    bool packed)
{
    auto id = doc.at("manifest").at("id").get<std::string>();
    check(
        !registry->get_node_type(id),
        "type already installed, choose a new version");
    compile_asset(registry, doc, false, false, [&] {
        Claim lock(path, "publisher");
        lock.store(doc, packed, nullptr);
    });
    watch(registry, id, path, true);
}

struct Edit::Impl {
    Registry registry;
    Claim lock;
    Json base;
    Impl(
        const Registry& reg,
        const std::string& path,
        const std::string& owner,
        const std::string& expected)
        : registry(reg),
          lock(path, owner),
          base(read(lock.path.string()))
    {
        check(
            expected.empty() || expected == revision(base),
            "revision changed, inspect again");
        auto id = base.at("manifest").at("id").get<std::string>();
        auto lib = library(reg, true);
        if (auto it = lib->files.find(id); it != lib->files.end())
            check(
                fs::equivalent(it->second.path, lock.path),
                "another source owns " + id);
        compile_asset(reg, base, false, false);
        watch(reg, id, lock.path.string(), false);
    }
};

Edit::Edit(
    const Registry& reg,
    const std::string& path,
    const std::string& owner,
    const std::string& expected)
    : impl_(std::make_unique<Impl>(reg, path, owner, expected))
{
}
Edit::~Edit() = default;
Json Edit::document() const
{
    check(bool(impl_), "closed edit");
    return impl_->base;
}
void Edit::cancel()
{
    impl_.reset();
}
void Edit::commit(const Json& doc)
{
    check(bool(impl_), "closed edit");
    auto& edit = *impl_;
    check(
        doc.at("manifest").at("id") == edit.base.at("manifest").at("id"),
        "use Save As to change type");
    auto id = compile_asset(edit.registry, doc, true, false, [&] {
        edit.lock.store(doc, fs::is_regular_file(edit.lock.path), &edit.base);
    });
    watch(edit.registry, id, edit.lock.path.string(), true);
    cancel();
}

Json capture(NodeTree& tree, const std::vector<unsigned>& selection)
{
    tree.ensure_topology_cache();
    if (selection.size() == 1) {
        auto* group =
            dynamic_cast<NodeGroup*>(tree.find_node(NodeId(selection.front())));
        if (group) {
            std::vector<unsigned> inner;
            for (auto& n : group->sub_tree->nodes)
                if (!n->typeinfo->INVISIBLE &&
                    n->typeinfo->id_name != NODE_GROUP_IN_IDENTIFIER &&
                    n->typeinfo->id_name != NODE_GROUP_OUT_IDENTIFIER)
                    inner.push_back(n->ID.Get());
            return capture(*group->sub_tree, inner);
        }
    }
    Json doc = { { "graph",
                   { { "nodes_info", Json::object() },
                     { "sockets_info", Json::object() },
                     { "links_info", Json::object() } } },
                 { "interface",
                   { { "inputs", Json::array() },
                     { "outputs", Json::array() } } },
                 { "layout", Json::object() },
                 { "presets", Json::object() } };
    auto& graph = doc["graph"];
    std::set<unsigned> ids(selection.begin(), selection.end());
    check(!ids.empty(), "select at least one node");
    std::set<std::string> input_names, output_names, types;
    auto unique = [](std::set<std::string>& used, std::string base) {
        std::string result = base;
        for (int i = 2; !used.insert(result).second; ++i)
            result = base + "_" + std::to_string(i);
        return result;
    };
    for (auto id : ids) {
        auto* n = tree.find_node(NodeId(id));
        check(
            n && !n->typeinfo->INVISIBLE && !n->is_node_group(),
            "select ordinary or published nodes");
        n->serialize(graph["nodes_info"]);
        types.insert(n->typeinfo->id_name);
        for (auto* p : n->get_inputs()) {
            p->Serialize(graph["sockets_info"]);
            if (!p->socket_group)
                graph["sockets_info"][std::to_string(p->ID.Get())].erase(
                    "id_name");
            if (p->is_placeholder())
                continue;
            bool internal = false;
            for (auto* l : p->directly_linked_links)
                internal |=
                    ids.count(l->get_logical_from_socket()->node->ID.Get()) !=
                    0;
            if (!internal)
                doc["interface"]["inputs"].push_back(
                    { { "name", unique(input_names, p->identifier) },
                      { "targets",
                        Json::array(
                            { Json::array({ id, p->identifier }) }) } });
        }
        for (auto* p : n->get_outputs()) {
            p->Serialize(graph["sockets_info"]);
            if (!p->socket_group)
                graph["sockets_info"][std::to_string(p->ID.Get())].erase(
                    "id_name");
            if (p->is_placeholder())
                continue;
            bool exposed = p->directly_linked_links.empty();
            for (auto* l : p->directly_linked_links)
                exposed |=
                    !ids.count(l->get_logical_to_socket()->node->ID.Get());
            if (exposed)
                doc["interface"]["outputs"].push_back(
                    { { "name", unique(output_names, p->identifier) },
                      { "source", Json::array({ id, p->identifier }) } });
        }
    }
    for (auto& l : tree.links)
        if (!l->fromLink &&
            ids.count(l->get_logical_from_socket()->node->ID.Get()) &&
            ids.count(l->get_logical_to_socket()->node->ID.Get()))
            l->Serialize(graph["links_info"]);
    doc["manifest"] = { { "format", 1 }, { "dependencies", types } };
    return doc;
}

std::vector<Node*> expand(NodeTree& tree, Node& instance)
{
    const auto* impl = kernel(instance.typeinfo);
    check(
        impl && tree.find_node(instance.ID) == &instance,
        "expected a graph instance in this tree");
    const auto& def = *impl->def;
    tree.ensure_topology_cache();
    NodeTree child(tree.get_descriptor());
    child.deserialize(def.graph);
    std::vector<Node*> result;
    for (auto& n : child.nodes)
        if (!n->typeinfo->INVISIBLE)
            result.push_back(n.get());
    std::vector<std::pair<NodeSocket*, NodeSocket*>> links;
    const auto& ports = def.document.at("interface");
    for (const auto& item : ports.at("inputs")) {
        auto* p = instance.get_input_socket(
            item.at("name").get<std::string>().c_str());
        for (const auto& target : item.at("targets")) {
            auto* inner = pin(child, target, PinKind::Input);
            inner->dataField = p->dataField;
            for (auto* l : p->directly_linked_links)
                links.emplace_back(l->get_logical_from_socket(), inner);
        }
    }
    for (const auto& item : ports.at("outputs")) {
        auto* p = instance.get_output_socket(
            item.at("name").get<std::string>().c_str());
        auto* inner = pin(child, item.at("source"), PinKind::Output);
        for (auto* l : p->directly_linked_links)
            links.emplace_back(inner, l->get_logical_to_socket());
    }
    tree.merge(std::move(child));
    tree.delete_node(&instance);
    for (auto [from, to] : links)
        check(
            tree.add_link(from, to) != nullptr, "cannot restore boundary link");
    tree.ensure_topology_cache();
    return result;
}
}  // namespace rda
RUZINO_NAMESPACE_CLOSE_SCOPE
