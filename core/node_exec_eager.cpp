#include "nodes/core/node_exec_eager.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <set>

#include "entt/core/any.hpp"
#include "entt/meta/resolve.hpp"
#include "nodes/core/api.h"
#include "nodes/core/execution_batches.hpp"
#include "nodes/core/graph_asset.hpp"
#include "nodes/core/node_tree.hpp"
#include "spdlog/spdlog.h"

RUZINO_NAMESPACE_OPEN_SCOPE

namespace {

using profiler_clock = std::chrono::steady_clock;

inline double elapsed_ms(
    profiler_clock::time_point start,
    profiler_clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

inline std::string node_display_name(Node* node)
{
    return node->ui_name.empty() ? std::string(node->typeinfo->id_name)
                                 : std::string(node->ui_name);
}

}  // namespace

void EagerNodeTreeExecutor::mark_node_dirty(Node* node)
{
    dirty_nodes.insert(node);
}

void EagerNodeTreeExecutor::mark_socket_dirty(NodeSocket* socket)
{
    mark_node_dirty(socket->node);
}

void EagerNodeTreeExecutor::notify_node_dirty(Node* node)
{
    mark_node_dirty(node);
}

void EagerNodeTreeExecutor::notify_socket_dirty(NodeSocket* socket)
{
    std::vector<Node*> pending{ socket->node };
    std::unordered_set<Node*> visited;
    while (!pending.empty()) {
        auto* node = pending.back();
        pending.pop_back();
        if (!visited.insert(node).second)
            continue;
        mark_node_dirty(node);
        for (auto* output : node->get_outputs())
            for (auto* input : output->directly_linked_sockets)
                pending.push_back(input->node);
    }
}

entt::meta_any* EagerNodeTreeExecutor::get_socket_value(NodeSocket* socket)
{
    return FindPtr(socket);
}

void EagerNodeTreeExecutor::mark_tree_structure_changed()
{
    planned_revision = 0;
    dirty_nodes.clear();
    steps.clear();
    history_inputs.clear();
    nodes_to_execute.clear();
    input_of_nodes_to_execute.clear();
    output_of_nodes_to_execute.clear();
    index_cache.clear();
    input_states.clear();
    output_states.clear();
    all_cached = false;
}

bool EagerNodeTreeExecutor::is_node_dirty(Node* node) const
{
    return dirty_nodes.contains(node);
}

ExeParams EagerNodeTreeExecutor::prepare_params(NodeTree* tree, Node* node)
{
    node->MISSING_INPUT = false;
    ExeParams params{ *node, global_payload };
    params.inputs_.reserve(node->get_inputs().size());
    params.outputs_.reserve(node->get_outputs().size());
    for (auto* input : node->get_inputs()) {
        if (input->is_placeholder())
            continue;
        auto& state = input_states[index_cache.at(input)];
        const bool available = input_available(input);
        if (available) {
            // Pull only on a miss. Keep a private copy for legacy nodes that
            // mutate their input, including concurrent consumers of one output.
            if (state.source != SIZE_MAX)
                state.value = output_states[state.source].value;
            else if (!state.external)
                state.value = input->dataField.value;
        }
        else if (!input->optional) {
            node->MISSING_INPUT = true;
        }
        state.is_forwarded = available;
        params.inputs_.push_back(available ? &state.value : nullptr);
    }
    for (auto* output : node->get_outputs()) {
        auto& value = output_states[index_cache.at(output)].value;
        if (!value && output->type_info)
            value = output->type_info.construct();
        params.outputs_.push_back(&value);
    }
    params.executor = this;
    params.subtree = node->is_node_group()
                         ? static_cast<NodeGroup*>(node)->sub_tree.get()
                         : nullptr;
    return params;
}

bool EagerNodeTreeExecutor::output_requested(NodeSocket* output) const
{
    if (planned_targets.contains(output->node) ||
        output->node->typeinfo->ALWAYS_REQUIRED)
        return true;
    for (auto* input : output->directly_linked_sockets)
        if (index_cache.contains(input))
            return true;
    return false;
}

bool EagerNodeTreeExecutor::input_available(NodeSocket* input) const
{
    const auto it = index_cache.find(input);
    if (input->in_out != PinKind::Input || it == index_cache.end() ||
        it->second >= input_states.size() ||
        input_states[it->second].instance != input->instance)
        return false;
    const auto& state = input_states[it->second];
    if (state.source == SIZE_MAX)
        return state.external || bool(input->dataField.value);
    const auto& source = output_states[state.source];
    return source.valid && source.value &&
           (!input->type_info ||
            source.value.type().info() == input->type_info.info());
}

bool EagerNodeTreeExecutor::execute_node(NodeTree* tree, Node* node)
{
    node->error_message.clear();
    node->MISSING_INPUT = false;
    if (node->typeinfo->id_name == "simulation_out" && !node->paired_node) {
        node->execution_failed =
            "Unpaired simulation_out: create a simulation zone";
        return false;
    }
    if (frame_history && (history_writer(node) || history_reader(node)) &&
        !node->get_inputs().front()->directly_linked_sockets.empty()) {
        node->execution_failed = "Frame history requires a fixed Name";
        return false;
    }
    bool successfully_filled_data;
    if (try_fill_storage_to_node(node, successfully_filled_data)) {
        return successfully_filled_data;
    }

    ExeParams params = prepare_params(tree, node);
    if (node->MISSING_INPUT) {
        // Surface which required inputs are missing -- this is the single most
        // common cause of a node silently not cooking (and, in a simulation
        // zone, of a downstream crash when the feedback storage stays empty).
        std::string missing_names;
        for (auto* input : node->get_inputs()) {
            if (input->is_placeholder())
                continue;
            if (input->optional)
                continue;
            if (!input_available(input)) {
                if (!missing_names.empty())
                    missing_names += ",";
                missing_names += input->identifier;
            }
        }
        node->execution_failed = "Missing required input: " + missing_names;
        spdlog::warn(
            "[exec] node '{}' skipped: missing required input [{}]",
            std::string(node->typeinfo->id_name),
            missing_names);
        return false;
    }
    // Frame history must never enter the basic plugin's process-global map.
    if (frame_history && history_writer(node)) {
        const auto name =
            node->get_inputs().front()->default_value_typed<std::string>();
        auto writer = history_writers.find(name);
        if (writer == history_writers.end() || !writer->second) {
            node->execution_failed =
                "Missing or ambiguous history writer for " + name;
            return false;
        }
        node->execution_failed.clear();
        return true;
    }
    auto typeinfo = node->typeinfo;
    if (!typeinfo->node_execute(std::move(params))) {
        node->execution_failed = node->error_message.empty()
                                     ? "Execution failed"
                                     : node->error_message;
        return false;
    }
    node->execution_failed = {};
    return true;
}

void EagerNodeTreeExecutor::publish_outputs(Node* node, bool success)
{
    for (auto* output : node->get_outputs()) {
        auto& state = output_states[index_cache.at(output)];
        state.valid = success;
        if (!success)
            state.value.reset();
        if (frame_history)
            continue;  // Render passes never use the CPU result cache.
        for (auto* input : output->directly_linked_sockets) {
            const auto it = index_cache.find(input);
            if (it == index_cache.end())
                continue;
            auto& consumer = input_states[it->second];
            if (!success || node->typeinfo->ALWAYS_DIRTY ||
                !consumer.is_forwarded || consumer.value != state.value)
                mark_node_dirty(input->node);
        }
    }
    if (success && node->typeinfo->id_name == "simulation_out")
        node->paired_node->storage = std::move(node->storage);
}

void EagerNodeTreeExecutor::compile(NodeTree* tree, Node* required_node)
{
    prepare_tree(tree, required_node);
}

void EagerNodeTreeExecutor::compile_targets(
    NodeTree* tree,
    const std::set<Node*>& targets)
{
    planned_revision = 0;
    all_cached = false;
    nodes_to_execute.clear();
    input_of_nodes_to_execute.clear();
    output_of_nodes_to_execute.clear();
    const auto& order = tree->get_toposort_left_to_right();
    for (auto* node : order)
        node->REQUIRED = false;
    if (tree->has_available_link_cycle) {
        // This path also runs on interactive editor/render threads. Reject
        // the whole graph without throwing through a frame callback.
        steps.clear();
        planned_targets = targets;
        for (auto* node : order)
            node->execution_failed = "Graph contains a cycle";
        spdlog::error("[exec] Graph contains a cycle");
        return;
    }
    for (auto* node : order)
        if (node->execution_failed == "Graph contains a cycle")
            node->execution_failed.clear();

    // Reverse topology already visits every consumer before its producers.
    // No recursive walk (and no call stack growth on deep graphs).
    for (auto* node : tree->get_toposort_right_to_left()) {
        if ((targets.empty() ? node->typeinfo->ALWAYS_REQUIRED
                             : targets.contains(node)) ||
            (frame_history && history_writer(node)))
            node->REQUIRED = true;
        if (node->REQUIRED)
            for (auto* input : node->get_inputs())
                for (auto* source : input->directly_linked_sockets)
                    source->node->REQUIRED = true;
    }
    for (auto* node : order) {
        if (!node->REQUIRED)
            continue;
        nodes_to_execute.push_back(node);
        const auto& inputs = node->get_inputs();
        const auto& outputs = node->get_outputs();
        input_of_nodes_to_execute.insert(
            input_of_nodes_to_execute.end(), inputs.begin(), inputs.end());
        output_of_nodes_to_execute.insert(
            output_of_nodes_to_execute.end(), outputs.begin(), outputs.end());
    }
    planned_targets = targets;
    build_batches();
}

void EagerNodeTreeExecutor::build_batches()
{
    steps.assign(nodes_to_execute.size(), {});
    rznode::schedule::BatchBuilder<Node*> batch;
    for (size_t i = 0; i < steps.size(); ++i) {
        auto* node = nodes_to_execute[i];
        const auto& type = *node->typeinfo;
        steps[i].cacheable =
            !type.ALWAYS_DIRTY && !node->get_inputs().empty() &&
            !node->get_outputs().empty() && !history_reader(node) &&
            type.id_name != "storage_out";
        const bool safe = type.PARALLEL_SAFE && !type.ALWAYS_DIRTY &&
                          !type.ALWAYS_REQUIRED && !node->is_node_group() &&
                          !node->paired_node && !history_writer(node) &&
                          !history_reader(node);
        bool barrier = false;
        for (auto* input : node->get_inputs())
            for (auto* source : input->directly_linked_sockets)
                barrier |= batch.contains(source->node);
        steps[batch.append(i, node, safe, barrier)].end = i + 1;
    }
}

void EagerNodeTreeExecutor::prepare_memory()
{
    all_cached = false;
    for (auto& step : steps)
        step.cached = false;
    // Preserve script-owned values without ever dereferencing old graph
    // pointers. All derived values are recomputed after structural changes.
    std::unordered_map<uint64_t, entt::meta_any> supplied;
    for (auto& state : input_states)
        if (state.external)
            supplied.emplace(state.instance, std::move(state.value));

    index_cache.clear();
    index_cache.reserve(
        input_of_nodes_to_execute.size() + output_of_nodes_to_execute.size());
    input_states.clear();
    output_states.clear();
    input_states.resize(input_of_nodes_to_execute.size());
    output_states.resize(output_of_nodes_to_execute.size());
    history_inputs.clear();
    for (size_t i = 0; i < output_states.size(); ++i) {
        index_cache.emplace(output_of_nodes_to_execute[i], i);
        output_states[i].instance = output_of_nodes_to_execute[i]->instance;
    }
    for (size_t i = 0; i < input_states.size(); ++i) {
        auto* socket = input_of_nodes_to_execute[i];
        index_cache.emplace(socket, i);
        auto& state = input_states[i];
        state.instance = socket->instance;
        if (!socket->directly_linked_sockets.empty()) {
            state.source =
                index_cache.at(socket->directly_linked_sockets.front());
            if (history_writer(socket->node) &&
                socket != socket->node->get_inputs().front())
                history_inputs.push_back(socket);
        }
        else if (
            auto it = supplied.find(state.instance); it != supplied.end()) {
            state.external = true;
            state.value = std::move(it->second);
        }
    }
    dirty_nodes.clear();
    plan_built();
}

void EagerNodeTreeExecutor::remove_storage(const std::string& key)
{
    storage.erase(key);
}

bool EagerNodeTreeExecutor::history_writer(const Node* node) const
{
    const auto& id = node->typeinfo->id_name;
    return id == "func_storage_in" || (frame_history && id == "storage_in");
}

bool EagerNodeTreeExecutor::history_reader(const Node* node) const
{
    const auto& id = node->typeinfo->id_name;
    return id == "func_storage_out" || (frame_history && id == "storage_out");
}

void EagerNodeTreeExecutor::refresh_storage()
{
    if (history_inputs.empty() && storage.empty() && history_writers.empty())
        return;
    std::map<std::string, uint64_t> active;
    for (auto* input : history_inputs) {
        const auto name = input->node->get_inputs()
                              .front()
                              ->default_value_typed<std::string>();
        if (frame_history &&
            !input->node->get_inputs().front()->directly_linked_sockets.empty())
            continue;
        if (!active.emplace(name, input->instance).second)
            active[name] = 0;
        // A renderer must not publish a default-constructed null texture.
        if (!frame_history && !storage.contains(name))
            storage[name] =
                input->directly_linked_sockets.front()->type_info.construct();
    }
    for (auto it = storage.begin(); it != storage.end();) {
        auto current = it++;
        const auto next = active.find(current->first);
        if (next == active.end() ||
            (frame_history &&
             (!next->second ||
              history_writers[current->first] != next->second)))
            remove_storage(current->first);
    }
    history_writers.swap(active);
}

void EagerNodeTreeExecutor::try_storage()
{
    // Commit only after all readers have consumed the previous frame.
    for (auto* input : history_inputs) {
        if (!input->node->execution_failed.empty())
            continue;
        if (auto* value = FindPtr(input)) {
            auto* key = input->node->get_inputs().front();
            storage[key->default_value_typed<std::string>()] = *value;
        }
    }
}

bool EagerNodeTreeExecutor::try_fill_storage_to_node(Node* node, bool& success)
{
    if (!history_reader(node))
        return false;
    success = false;
    const auto name =
        node->get_inputs().front()->default_value_typed<std::string>();
    auto it = storage.find(name);
    if (it == storage.end() || !it->second) {
        node->execution_failed = "No history yet for " + name;
        return true;
    }
    auto* output = node->get_outputs().front();
    for (auto* input : output->directly_linked_sockets) {
        if (index_cache.contains(input) && input->type_info &&
            it->second.type().info() != input->type_info.info()) {
            node->execution_failed = "History type mismatch for " + name;
            return true;
        }
    }
    output_states[index_cache.at(output)].value = it->second;
    node->execution_failed.clear();
    success = true;
    return true;
}

EagerNodeTreeExecutor::~EagerNodeTreeExecutor()
{
    storage.clear();
}

void EagerNodeTreeExecutor::prepare_tree(NodeTree* tree, Node* required_node)
{
    prepare_targets(
        tree,
        required_node ? std::set<Node*>{ required_node } : std::set<Node*>{});
}

void EagerNodeTreeExecutor::prepare_targets(
    NodeTree* tree,
    const std::set<Node*>& targets)
{
    const auto start = profiler_clock::now();
    tree->ensure_topology_cache();
    stats = {};
    stats.cycle = tree->has_available_link_cycle;
    stats.reused_plan = planned_revision == tree->topology_revision() &&
                        planned_targets == targets;
    if (!stats.reused_plan) {
        compile_targets(tree, targets);
        prepare_memory();
        planned_revision = tree->topology_revision();
    }
    else {
        // REQUIRED is public UI state and another executor may have used the
        // graph.
        for (auto* node : tree->get_toposort_left_to_right())
            node->REQUIRED = false;
        for (auto* node : nodes_to_execute)
            node->REQUIRED = true;
    }
    if (!frame_history)
        refresh_storage();
    stats.prepare_ms = elapsed_ms(start, profiler_clock::now());
}

void EagerNodeTreeExecutor::check_prepared(const NodeTree* tree) const
{
    if (!planned_revision || planned_revision != tree->topology_revision())
        throw std::logic_error(
            "Graph changed since preparation. Prepare again.");
}

void EagerNodeTreeExecutor::set_parallelism(unsigned limit)
{
    if (limit > static_cast<unsigned>(INT_MAX))
        throw std::invalid_argument("Invalid worker count");
    parallelism = limit;
}

bool EagerNodeTreeExecutor::supports_parallelism()
{
#ifdef RZNODE_USE_TBB
    return true;
#else
    return false;
#endif
}

void EagerNodeTreeExecutor::execute_tree(NodeTree* tree)
{
    rda::refresh(tree->get_descriptor());
    execute_observed(tree, {});
}

void EagerNodeTreeExecutor::execute_child(
    EagerNodeTreeExecutor& child, NodeTree* tree)
{
    child.global_payload = global_payload.as_ref();
    try {
        // A render pass can overwrite the same GPU handle every frame.
        // Reuse the plan, never the previous frame's values. Propagate this
        // rule into nested children without sharing frame-history storage.
        if (frame_history) {
            child.frame_history = true;
            for (auto* node : child.nodes_to_execute)
                child.mark_node_dirty(node);
            for (auto& output : child.output_states) {
                output.value.reset();
                output.valid = false;
            }
        }
        // A child must see the same library snapshot as its parent.
        child.execute_observed(tree, {});
    }
    catch (...) {
        child.global_payload.reset();
        throw;
    }
    child.global_payload.reset();
}

void EagerNodeTreeExecutor::execute_observed(
    NodeTree* tree,
    const StepObserver& observer)
{
    check_prepared(tree);
    if (frame_history)
        refresh_storage();
    const auto start = profiler_clock::now();
    stats.executed = stats.cached = stats.parallel_batches = 0;
    if (all_cached && dirty_nodes.empty() && !observer &&
        !node_profiler.enabled) {
        stats.cached = steps.size();
    }
    else {
        node_profiler.begin_frame();
        run_steps(tree, observer);
        const auto storage_start = profiler_clock::now();
        try_storage();
        if (node_profiler.enabled) {
            node_profiler.record(
                "__post_storage__",
                elapsed_ms(storage_start, profiler_clock::now()),
                false);
            node_profiler.end_frame();
        }
    }
    stats.execute_ms = elapsed_ms(start, profiler_clock::now());
}

void EagerNodeTreeExecutor::run_steps(
    NodeTree* tree,
    const StepObserver& observer)
{
    struct Result {
        bool cached = false;
        bool success = true;
        double ms = 0;
    };
    const bool timed = node_profiler.enabled || observer;
    all_cached = false;
    bool reusable = true;
    auto run = [&](size_t i, Result& result) {
        Node* node = nodes_to_execute[i];
        if (steps[i].cached && !is_node_dirty(node)) {
            result.cached = true;
            return;
        }
        const auto start =
            timed ? profiler_clock::now() : profiler_clock::time_point{};
        try {
            result.success = execute_node(tree, node);
        }
        catch (const std::exception& e) {
            node->execution_failed = e.what();
            result.success = false;
        }
        if (timed)
            result.ms = elapsed_ms(start, profiler_clock::now());
    };
    auto commit = [&](size_t i, const Result& result) {
        Node* node = nodes_to_execute[i];
        if (result.cached) {
            ++stats.cached;
        }
        else {
            ++stats.executed;
            dirty_nodes.erase(node);
            publish_outputs(node, result.success);
            steps[i].cached = steps[i].cacheable && result.success;
        }
        reusable &= steps[i].cached;
        if (node_profiler.enabled)
            node_profiler.record(
                node_display_name(node), result.ms, result.cached);
        if (observer)
            observer(node, result.success, result.cached, result.ms);
    };
    stats.parallel_batches = rznode::schedule::execute<Result>(
        steps.size(),
        observer || frame_history ? 1 : parallelism,
        [&](size_t i) { return steps[i].end; },
        [&](size_t i) {
            return !steps[i].cached || is_node_dirty(nodes_to_execute[i]);
        },
        run,
        commit);
    all_cached = reusable;
}

entt::meta_any* EagerNodeTreeExecutor::FindPtr(NodeSocket* socket)
{
    auto it = index_cache.find(socket);
    if (it == index_cache.end())
        return nullptr;
    if (socket->in_out == PinKind::Input) {
        if (it->second >= input_states.size())
            return nullptr;
        auto& state = input_states[it->second];
        return state.instance == socket->instance && input_available(socket)
                   ? &state.value
                   : nullptr;
    }
    if (it->second >= output_states.size())
        return nullptr;
    auto& state = output_states[it->second];
    return state.instance == socket->instance && state.valid ? &state.value
                                                             : nullptr;
}

void EagerNodeTreeExecutor::sync_node_from_external_storage(
    NodeSocket* socket,
    const entt::meta_any& data)
{
    const auto it = index_cache.find(socket);
    if (it == index_cache.end())
        return;
    // Meta contexts can differ across plugin DLLs for the same C++ type.
    if (!data ||
        (socket->type_info && data.type().info() != socket->type_info.info()))
        throw std::invalid_argument(
            "External value type does not match socket");
    if (socket->in_out == PinKind::Output) {
        // Subgraph boundary (node_group_in) is populated before its callback.
        auto& state = output_states.at(it->second);
        if (state.instance != socket->instance)
            throw std::logic_error("Stale socket. Prepare again.");
        state.value = data;
        state.valid = true;
        mark_node_dirty(socket->node);
        return;
    }
    auto& state = input_states.at(it->second);
    if (state.instance != socket->instance)
        throw std::logic_error("Stale socket. Prepare again.");
    if (state.source != SIZE_MAX)
        return;  // Linked input is supplied by its producer.
    bool cleared_legacy = false;
    if (socket->node && socket->node->typeinfo &&
        socket->node->typeinfo->id_name == "read_usd" &&
        std::strcmp(socket->identifier, "Use Default Time") == 0 &&
        socket->node->storage_info == "legacy_zero_default") {
        socket->node->storage_info.clear();
        cleared_legacy = true;
    }
    const bool changed =
        cleared_legacy || !state.is_forwarded || state.value != data;
    if (socket->dataField.value)
        socket->dataField.value = data;
    state.external = !socket->dataField.value;
    state.value = data;
    state.is_forwarded = true;
    if (changed)
        mark_node_dirty(socket->node);
}

void EagerNodeTreeExecutor::sync_node_to_external_storage(
    NodeSocket* socket,
    entt::meta_any& data)
{
    if (auto* value = FindPtr(socket))
        data = *value;
    else
        data.reset();
}

std::shared_ptr<NodeTreeExecutor> EagerNodeTreeExecutor::clone_empty() const
{
    auto executor = std::make_shared<EagerNodeTreeExecutor>();
    executor->set_parallelism(parallelism);
    return executor;
}

std::set<Node*> EagerNodeTreeExecutor::get_dirty_nodes() const
{
    return dirty_nodes;
}

void EagerNodeTreeExecutor::set_nodes_dirty(const std::set<Node*>& nodes)
{
    dirty_nodes.insert(nodes.begin(), nodes.end());
}

RUZINO_NAMESPACE_CLOSE_SCOPE
