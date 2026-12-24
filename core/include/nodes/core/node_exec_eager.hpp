#pragma once
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

#include "entt/meta/meta.hpp"
#include "nodes/core/node_exec.hpp"
#include "nodes/core/node_profiler.hpp"
#include "nodes/core/node_tree.hpp"

RUZINO_NAMESPACE_OPEN_SCOPE
struct NodeSocket;
struct Node;

struct RuntimeInputState {
    entt::meta_any value;
    uint64_t instance = 0;
    size_t source = SIZE_MAX;
    bool is_forwarded = false;
    bool external = false;
};

struct RuntimeOutputState {
    entt::meta_any value;
    uint64_t instance = 0;
    bool valid = false;
};

struct ExecutionStats {
    double prepare_ms = 0;
    double execute_ms = 0;
    bool cycle = false;
    size_t executed = 0;
    size_t cached = 0;
    size_t parallel_batches = 0;
    bool reused_plan = false;
};

// Graph mutation, scheduling, publishing and observers run on the caller.
// Only explicitly reentrant, independent CPU nodes may run concurrently.
class NODES_CORE_API EagerNodeTreeExecutor : public NodeTreeExecutor {
   public:
    const ExecutionStats& last_stats() const
    {
        return stats;
    }
    void set_parallelism(unsigned limit);
    static bool supports_parallelism();
    void compile(NodeTree* tree, Node* required_node = nullptr);
    void prepare_memory();
    void prepare_tree(NodeTree* tree, Node* required_node = nullptr) override;
    void execute_tree(NodeTree* tree) override;
    void prepare_targets(NodeTree* tree, const std::set<Node*>& targets);
    // Borrow only during synchronous child execution. The parent owns
    // frame-specific resources and may replace its payload between calls.
    void execute_child(EagerNodeTreeExecutor& child, NodeTree* tree);
    // Synchronous, read-only observation after each step, before its consumers.
    using StepObserver = std::function<void(Node*, bool, bool, double)>;
    virtual void execute_observed(NodeTree* tree, const StepObserver& observer);
    bool input_available(NodeSocket* input) const;
    // An explicit node target exposes *all* its sockets to the caller.
    // Otherwise only active consumers can observe an intermediate result.
    bool output_requested(NodeSocket* output) const;

    entt::meta_any* FindPtr(NodeSocket* socket);
    void sync_node_from_external_storage(
        NodeSocket* socket,
        const entt::meta_any& data) override;
    void sync_node_to_external_storage(NodeSocket* socket, entt::meta_any& data)
        override;

    std::shared_ptr<NodeTreeExecutor> clone_empty() const override;

    // Override base class notification methods
    void notify_node_dirty(Node* node) override;
    void notify_socket_dirty(NodeSocket* socket) override;
    entt::meta_any* get_socket_value(NodeSocket* socket) override;

    // Dirty tracking and cache management
    void mark_node_dirty(Node* node);
    void mark_socket_dirty(NodeSocket* socket);
    void mark_tree_structure_changed() override;
    bool is_node_dirty(Node* node) const;  // For debugging/testing

    // Get and set dirty nodes for simulation persistence
    std::set<Node*> get_dirty_nodes() const;
    void set_nodes_dirty(const std::set<Node*>& nodes);

   protected:
    void compile_targets(NodeTree* tree, const std::set<Node*>& targets);
    virtual ExeParams prepare_params(NodeTree* tree, Node* node);
    virtual bool execute_node(NodeTree* tree, Node* node);
    virtual void remove_storage(const std::string& key);
    bool history_writer(const Node* node) const;
    bool history_reader(const Node* node) const;
    // Render graphs use isolated, double-buffered named history. Ordinary
    // CPU storage_in/out plugins retain their existing immediate semantics.
    bool frame_history = false;
    std::vector<NodeSocket*> history_inputs;
    void publish_outputs(Node* node, bool success);
    void check_prepared(const NodeTree* tree) const;
    virtual void plan_built()
    {
    }

    // Sockets own stable slots until the target set or topology changes.
    std::vector<RuntimeInputState> input_states;
    std::vector<RuntimeOutputState> output_states;
    std::unordered_map<NodeSocket*, size_t> index_cache;
    std::vector<Node*> nodes_to_execute;
    std::vector<NodeSocket*> input_of_nodes_to_execute;
    std::vector<NodeSocket*> output_of_nodes_to_execute;
    std::set<Node*> dirty_nodes;
    ExecutionStats stats;

   private:
    struct Step {
        size_t end = 0;
        bool cached = false;
        bool cacheable = false;
    };
    // A key is valid only for the writer socket that produced it. Zero
    // indicates multiple writers, so there is no order-dependent winner.
    std::map<std::string, uint64_t> history_writers;
    std::vector<Step> steps;
    std::set<Node*> planned_targets;
    uint64_t planned_revision = 0;
    unsigned parallelism = 0;
    bool all_cached = false;
    void build_batches();
    void run_steps(NodeTree* tree, const StepObserver& observer);

   protected:
    // Per-node timing (RZ_NODE_PROFILE=1); emits [RZ_GEOM_PROFILE] JSON
    // lines from execute_tree(). Disabled unless the env var is set.
    NodeTimingProfiler node_profiler;

    // Storage related
    virtual void refresh_storage();
    virtual void try_storage();

    // Return value stands for 'this node needs be filled'. If it wants to be
    // filled but connected to wrong storage_in, then successfully_filled_data
    // is set to false.
    virtual bool try_fill_storage_to_node(
        Node* node,
        bool& successfully_filled_data);

   public:
    ~EagerNodeTreeExecutor() override;

   protected:
    std::map<std::string, entt::meta_any> storage;
};

RUZINO_NAMESPACE_CLOSE_SCOPE
