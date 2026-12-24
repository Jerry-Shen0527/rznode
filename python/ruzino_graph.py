"""
Ruzino Graph API - A clean, Falcor-inspired API for node graph construction and execution.

Example:
    g = RuzinoGraph("MyGraph")
    g.loadConfiguration("path/to/config.json")

    # Create nodes
    add1 = g.createNode("add")
    add2 = g.createNode("add")

    # Connect nodes
    g.addEdge(add1, "value", add2, "value")

    # Set inputs
    g.setInput(add1, "value", 5)
    g.setInput(add1, "value2", 3)
    g.markOutput(add2, "value")

    # Execute
    g.execute()

    # Get outputs
    result = g.getOutput(add2, "value")
    print(f"Result: {result}")
"""

import json
from contextlib import contextmanager
from pathlib import Path
import nodes_core_py as core
import nodes_system_py as system
from typing import Any, Optional, Union, Dict, List, Tuple


class RuzinoGraph:
    """
    High-level interface for node graph construction and execution.
    Provides a clean, Falcor-style API.
    """

    def __init__(self, name: str = "Graph"):
        """
        Create a new render graph.

        Args:
            name: Name of the graph (for debugging/display)
        """
        self.name = name
        self._system: Optional[system.NodeDynamicLoadingSystem] = None
        self._tree: Optional[core.NodeTree] = None
        self._executor: Optional[system.NodeTreeExecutor] = None
        self._initialized = False
        self._node_name_counter = {}  # Track node names for auto-naming
        self._output_marks = []
        # Store IDs instead of borrowed sockets, which can disappear on edits.
        self._pending_inputs = {}

    def _ensure_initialized(self):
        """Ensure the graph system is initialized."""
        if not self._initialized:
            raise RuntimeError(
                "Graph not initialized. Call initialize() or load_configuration() first."
            )

    def initialize(self, config_path: Optional[str] = None) -> "RuzinoGraph":
        """
        Initialize the graph system.

        Args:
            config_path: Optional path to JSON configuration file with node definitions

        Returns:
            self for chaining
        """
        # Only create system if not already initialized
        if self._system is None:
            self._system = system.create_dynamic_loading_system()

        if config_path:
            loaded = self._system.load_configuration(config_path)
            if not loaded:
                raise RuntimeError(f"Failed to load configuration from {config_path}")

        # Only init once
        if not self._initialized:
            self._system.init()
            self._tree = self._system.get_node_tree()
            self._executor = self._system.get_node_tree_executor()
            self._initialized = True

        return self

    def loadConfiguration(self, config_path: str) -> "RuzinoGraph":
        """
        Load node definitions from a configuration file.
        Can be called multiple times to load multiple configuration files.

        Args:
            config_path: Path to the configuration JSON file

        Returns:
            self for method chaining
        """
        # If not initialized yet, do full initialization
        if not self._initialized:
            return self.initialize(config_path)

        # If already initialized, just load the additional configuration
        loaded = self._system.load_configuration(config_path)
        if not loaded:
            raise RuntimeError(f"Failed to load configuration from {config_path}")

        return self

    def assetDocument(self, type_id, *, system, label=None, nodes=None,
                      inputs=None, outputs=None, presets=None, layout=None, panel=None):
        """Capture a selection. A public input can drive a list of (node, socket) pairs."""
        self._ensure_initialized()
        selected = list(self.nodes if nodes is None else nodes)
        if any(node not in self.nodes for node in selected):
            raise ValueError("All selected nodes must belong to this graph")
        def endpoint(pair):
            node, name = pair
            if node not in selected:
                raise ValueError("Endpoint outside selection")
            return [node.node_id, name]
        doc = json.loads(self._tree.capture_asset([n.node_id for n in selected]))
        doc["manifest"].update(id=type_id, label=label or type_id, system=system)
        if inputs is not None:
            doc["interface"]["inputs"] = [
                {"name": name, "targets": [endpoint(p) for p in
                 (targets if isinstance(targets, list) else [targets])]}
                for name, targets in inputs.items()]
        if outputs is not None:
            doc["interface"]["outputs"] = [
                {"name": name, "source": endpoint(p)} for name, p in outputs.items()]
        doc["layout"] = layout if layout is not None else {
            "nodes": {f"node:{n.node_id}": {"location": {
                "x": (i % 4) * 340, "y": (i // 4) * 260}}
                for i, n in enumerate(selected)},
            "labels": {str(n.node_id): n.ui_name for n in selected}}
        doc["presets"] = presets or {}
        controls = {p["name"]: p for p in doc["interface"]["inputs"]}
        for name, fields in (panel or {}).items():
            if name not in controls or {"name", "targets"} & fields.keys():
                raise ValueError(f"Invalid panel binding {name!r}")
            controls[name].update(fields)
        return doc

    def installAsset(self, source, *, replace=False):
        """Install a document, expanded directory or packed RDA into this descriptor."""
        self._ensure_initialized()
        if isinstance(source, dict):
            name = self._tree.install_asset(json.dumps(source, allow_nan=False), replace)
        else:
            name = self._tree.install_asset_file(str(source), replace)
        self._executor.mark_tree_structure_changed()
        return name

    def publishAsset(self, path, type_id, *, packed=False, **kwargs):
        """Publish a new version. Existing files are never silently overwritten."""
        path = Path(path)
        if path.exists():
            raise FileExistsError(path)
        doc = self.assetDocument(type_id, **kwargs)
        self.publishDocument(path, doc, packed=packed)
        return path

    def publishDocument(self, path, document, *, packed=False):
        """Validate, write, register and watch a new type."""
        self._ensure_initialized()
        self._tree.publish_asset(str(path), json.dumps(document, allow_nan=False), packed)

    def validateAsset(self, document, *, replace=False):
        """Run the native compiler without changing the registry or disk."""
        self._ensure_initialized()
        self._tree.validate_asset(json.dumps(document, allow_nan=False), replace)

    def assetStatus(self, *, refresh=False):
        """Return watched sources, content revisions, edit owners and last errors."""
        self._ensure_initialized()
        return json.loads(self._tree.asset_status(refresh))

    @contextmanager
    def editAsset(self, path, *, owner="Python", expected_revision=""):
        """Lock an existing definition. Clean exit commits, exceptions discard."""
        self._ensure_initialized()
        edit = self._tree.edit_asset(str(path), owner, expected_revision)
        try:
            document = json.loads(edit.document())
            yield document
            edit.commit(json.dumps(document, allow_nan=False))
        finally:
            edit.cancel()

    def discoverAssets(self, directory, system=""):
        self._ensure_initialized()
        return self._tree.discover_assets(str(directory), system)

    def expandAsset(self, node):
        """Make the instance local and editable. The original node handle expires."""
        self._ensure_initialized()
        self._reset_execution()
        return self._tree.expand_asset(node)

    def applyPreset(self, node, name):
        self._ensure_initialized()
        node.apply_preset(name)
        self._executor.mark_tree_structure_changed()

    def createNode(
        self,
        node_type: str,
        properties: Optional[dict] = None,
        name: Optional[str] = None,
    ) -> core.Node:
        """
        Create a node in the graph (Falcor-style API).

        Args:
            node_type: Type of node to create (e.g., "add", "multiply")
            properties: Input socket defaults keyed by identifier, serialized with the graph
            name: Optional custom name for the node. If not provided, auto-generates one.

        Returns:
            The created node

        Example:
            add_node = g.createNode("add", {"value": 0}, "MyAdder")
        """
        self._ensure_initialized()

        # Auto-generate name if not provided
        if name is None:
            count = self._node_name_counter.get(node_type, 0)
            name = f"{node_type}_{count}"
            self._node_name_counter[node_type] = count + 1

        node = self._tree.add_node(node_type)
        if node is None:
            raise RuntimeError(f"Failed to create node of type '{node_type}'")

        node.ui_name = name

        try:
            for key, value in (properties or {}).items():
                self.setSocketDefault(node, key, value)
        except Exception:
            self._tree.delete_node(node)
            self._executor.mark_tree_structure_changed()
            raise

        return node

    def addEdge(
        self,
        from_node: Union[core.Node, str],
        from_socket: str,
        to_node: Union[core.Node, str],
        to_socket: str,
    ) -> "RuzinoGraph":
        """
        Connect two nodes (Falcor-style API).

        Args:
            from_node: Source node or node name
            from_socket: Name of output socket on source node
            to_node: Destination node or node name
            to_socket: Name of input socket on destination node

        Returns:
            self for chaining

        Example:
            g.addEdge(node1, "result", node2, "input")
            g.addEdge("node1", "result", "node2", "input")  # By name
        """
        self._ensure_initialized()

        # Resolve node references
        from_n = self._resolve_node(from_node)
        to_n = self._resolve_node(to_node)

        # Get sockets. get_output_socket / get_input_socket return a valid
        # pointer or throw (C++ find_socket raises std::runtime_error, which
        # nanobind surfaces as a Python RuntimeError). Passing a
        # runtime_dynamic socket *group* name (e.g. "Simulation In") resolves
        # to the group's placeholder, and add_link below then auto-instantiates
        # a real socket from it - same workflow as dragging a link in the UI.
        from_sock = from_n.get_output_socket(from_socket)
        to_sock = to_n.get_input_socket(to_socket)

        # Link occupancy is updated immediately. Defer the global sort to
        # has_cycle() or prepare_tree() so building a chain stays linear.
        link = self._tree.add_link(from_sock, to_sock, refresh_topology=False)
        if link is None:
            raise RuntimeError(
                f"Failed to create link from {from_n.ui_name}.{from_socket} "
                f"to {to_n.ui_name}.{to_socket}"
            )

        self._executor.notify_node_dirty(to_n)
        return self

    def addPass(self, node: core.Node, name: str) -> "RuzinoGraph":
        """
        Add a pass to the graph (Falcor compatibility method).
        In Falcor, this names the pass. Here we just rename the node.

        Args:
            node: The node to name
            name: Name for the node

        Returns:
            self for chaining
        """
        node.ui_name = name
        return self

    def createSimulationZone(
        self,
        sim_in_name: Optional[str] = None,
        sim_out_name: Optional[str] = None,
    ) -> Tuple[core.Node, core.Node]:
        """
        Create a simulation_in / simulation_out pair with the framework's
        feedback loop wired up, exactly like the UI does
        (ui_imgui.cpp NodeWidget::add_node).

        This does three things the raw createNode() calls would NOT do, and
        which are mandatory for the zone to actually feed state back frame to
        frame:

        1. Create both ``simulation_in`` and ``simulation_out`` nodes.
        2. Synchronize their four socket groups pairwise so that adding a
           socket to one group adds the matching socket to the others
           (``SocketGroup.add_sync_group``).
        3. Set ``paired_node`` on each to point at the other. This pairing is
           what makes the eager executor move ``simulation_out``'s storage into
           ``simulation_in`` after each cook
           (node_exec_eager.cpp ``simulation_out`` branch), closing the loop.

        Without step 2+3 the zone compiles and runs one frame, but never
        accumulates state across frames. (They are normally set up by the UI
        editor or by JSON deserialization; the Python API needs this helper.)

        Returns:
            (simulation_in_node, simulation_out_node)

        Example::

            sim_in, sim_out = g.createSimulationZone()
            # wire geometry in/out of the zone:
            g.addEdge(grid, "Geometry", sim_in, "Simulation In")  # via group slot
            # ... nodes inside the zone ...
            g.addEdge(inner_out, "Geometry", sim_out, "Simulation In")  # via group slot
        """
        self._ensure_initialized()

        sim_in = self.createNode("simulation_in", name=sim_in_name or "SimulationIn")
        sim_out = self.createNode("simulation_out", name=sim_out_name or "SimulationOut")

        # The four socket groups that must stay synchronized. This mirrors the
        # sync table registered in node_tree.cpp add_socket_group_syncronization
        # and the pairwise loop in ui_imgui.cpp add_node.
        groups = [
            (sim_in, "Simulation In", core.PinKind.Input),
            (sim_in, "Simulation Out", core.PinKind.Output),
            (sim_out, "Simulation In", core.PinKind.Input),
            (sim_out, "Simulation Out", core.PinKind.Output),
        ]
        resolved = [(node.find_socket_group(name, kind), name, kind)
                    for (node, name, kind) in groups]
        for i in range(len(resolved)):
            for j in range(i + 1, len(resolved)):
                gi, _, _ = resolved[i]
                gj, _, _ = resolved[j]
                if gi is None or gj is None:
                    raise RuntimeError(
                        "Could not find socket group to synchronize "
                        f"({resolved[i][1]}/{resolved[i][2]})")
                gi.add_sync_group(gj)

        # Pair the two nodes. paired_node is bidirectional (the setter
        # back-links the other side).
        sim_in.paired_node = sim_out

        return sim_in, sim_out

    def markOutput(
        self, node_or_spec: Union[core.Node, str], socket_name: Optional[str] = None
    ) -> "RuzinoGraph":
        """
        Mark an output for tracking (Falcor-style API).

        Args:
            node_or_spec: Either a Node object/name with socket_name parameter,
                         or a string in format "node_name.socket_name"
            socket_name: Socket name (optional if node_or_spec contains it)

        Returns:
            self for chaining

        Example:
            g.markOutput("AccumulatePass.output")
            g.markOutput(my_node, "output")
            g.markOutput("node_name", "socket_name")
        """
        if socket_name is None:
            # Falcor format: "node_name.socket_name"
            self._output_marks.append(node_or_spec)
        else:
            # Two-argument format
            if isinstance(node_or_spec, core.Node):
                output_spec = f"{node_or_spec.ui_name}.{socket_name}"
            else:
                output_spec = f"{node_or_spec}.{socket_name}"
            self._output_marks.append(output_spec)
        return self

    def setInput(
        self, node: Union[core.Node, str], socket_name: str, value: Any
    ) -> "RuzinoGraph":
        """
        Queue an input for the next execution that schedules this node.

        Args:
            node: Target node or node name
            socket_name: Name of input socket
            value: Value to set

        Returns:
            self for chaining

        Example:
            g.setInput(add_node, "a", 5)
            g.setInput("add_0", "b", 3)
        """
        self._ensure_initialized()

        n = self._resolve_node(node)
        socket = n.get_input_socket(socket_name)

        if socket is None:
            raise ValueError(f"Socket '{socket_name}' not found on node '{n.ui_name}'")

        self._pending_inputs[n.node_id, socket.identifier] = socket.convert_value(value)
        return self

    def setInputs(
        self, input_values: Dict[Tuple[Union[core.Node, str], str], Any]
    ) -> "RuzinoGraph":
        """
        Set multiple input values at once (batch operation).

        Args:
            input_values: Dictionary mapping (node, socket_name) tuples to values.
                         Example: {(add1, "a"): 5, (add1, "b"): 3, (add2, "a"): 10}

        Returns:
            self for chaining

        Example:
            g.setInputs({
                (ray_gen, "Aperture"): 0.0,
                (ray_gen, "Focus Distance"): 2.0,
                (accumulate, "Max Samples"): 16,
            })
        """
        self._ensure_initialized()

        for (node, socket_name), value in input_values.items():
            self.setInput(node, socket_name, value)
        return self

    def setSocketDefault(
        self, node: Union[core.Node, str], socket_name: str, value: Any
    ) -> "RuzinoGraph":
        """
        Set the default value of an input socket.

        Set the serialized default immediately. setInput() only reaches the
        executor when the node is scheduled and may then update its default.

        Args:
            node: Target node or node name
            socket_name: Name of input socket
            value: Default value to set

        Returns:
            self for chaining

        Example:
            g.setSocketDefault(tree_node, "Growth Years", 5)
            g.setSocketDefault("tree_0", "Branch Angle", 45.0)
        """
        self._ensure_initialized()

        n = self._resolve_node(node)
        socket = n.get_input_socket(socket_name)

        if socket is None:
            raise ValueError(f"Socket '{socket_name}' not found on node '{n.ui_name}'")

        # Set the default value directly on the socket
        # This will be serialized with the node graph
        socket.set_default_value(value)
        self._executor.notify_socket_dirty(socket)
        return self

    def setSocketDefaults(
        self, default_values: Dict[Tuple[Union[core.Node, str], str], Any]
    ) -> "RuzinoGraph":
        """
        Set default values for multiple input sockets at once.

        Args:
            default_values: Dictionary mapping (node, socket_name) tuples to values.
                          Example: {(tree, "Growth Years"): 5, (tree, "Branch Angle"): 45.0}

        Returns:
            self for chaining

        Example:
            g.setSocketDefaults({
                (tree, "Growth Years"): 5,
                (tree, "Branch Angle"): 45.0,
                (output, "Sub Path"): "geometry",
            })
        """
        self._ensure_initialized()

        for (node, socket_name), value in default_values.items():
            self.setSocketDefault(node, socket_name, value)

        return self

    def execute(
        self, required_node: Optional[Union[core.Node, str]] = None
    ) -> "RuzinoGraph":
        """
        Execute the graph.

        Runs the marked branches together, or the executor's always-required
        nodes when no outputs are marked. An explicit target takes precedence.
        """
        return self.prepare_and_execute(required_node=required_node)

    def _prepare(self, input_values, required_node, auto_require_outputs):
        self._ensure_initialized()
        if self.has_cycle():
            self._executor.mark_tree_structure_changed()
            raise ValueError("Graph contains a cycle")
        if required_node is not None:
            targets = [self._resolve_node(required_node)]
        elif auto_require_outputs:
            targets = []
            for mark in self._output_marks:
                name, sep, socket = mark.rpartition(".")
                if not sep or not socket:
                    raise ValueError(f"Expected node.socket, got {mark!r}")
                targets.append(self._resolve_node(name))
        else:
            targets = []

        if len(targets) > 1:
            self._executor.prepare_targets(self._tree, targets)
        else:
            self._executor.prepare_tree(self._tree, targets[0] if targets else None)

        # Explicit values override queued ones for this execution. Keep queued
        # values on branches that were not scheduled for a later run.
        values = self._pending_inputs.copy()
        for (ref, key), value in (input_values or {}).items():
            node = self._resolve_node(ref)
            socket = node.get_input_socket(key)
            values[node.node_id, socket.identifier] = socket.convert_value(value)

        applied = set()
        if values:
            active = {n.node_id: n for n in self.nodes if n.required}
            for (node_id, name), value in values.items():
                if node_id in active:
                    socket = active[node_id].get_input_socket(name)
                    self._executor.sync_node_from_external_storage(socket, value)
                    applied.add((node_id, name))
                    self._pending_inputs.pop((node_id, name), None)
        return applied

    def prepare_and_execute(
        self,
        input_values: Optional[Dict] = None,
        required_node: Optional[Union[core.Node, str]] = None,
        auto_require_outputs: bool = True,
    ) -> "RuzinoGraph":
        """
        Prepare the tree, set inputs, and execute - all in the correct order.

        This is the recommended way to execute the graph with inputs, as it ensures
        inputs are set AFTER prepare_tree() initializes the executor.

        Args:
            input_values: Dictionary mapping (node, socket_name) tuples to values.
                         Example: {(add1, "value"): 5, (add1, "value2"): 3}
            required_node: Optional node to execute up to. If None and auto_require_outputs
                          is True, will execute all nodes that have marked outputs.
            auto_require_outputs: If True and required_node is None, automatically
                                 execute nodes with marked outputs.

        Returns:
            self for chaining

        Example:
            g.prepare_and_execute({
                (add1, "value"): 5,
                (add1, "value2"): 3,
                (add2, "value2"): 10
            })
        """
        self._prepare(input_values, required_node, auto_require_outputs)
        self._executor.execute_tree(self._tree)
        return self

    def node_types(self):
        """Return visible type IDs registered by the loaded plugins."""
        self._ensure_initialized()
        return self._tree.node_types()

    def has_cycle(self):
        """Check topology without executing nodes."""
        self._ensure_initialized()
        return self._tree.has_cycle()

    def set_parallelism(self, limit: int) -> "RuzinoGraph":
        """Set CPU worker limit. 0 uses the runtime default, 1 forces serial."""
        self._ensure_initialized()
        self._executor.set_parallelism(limit)
        return self

    def execution_stats(self):
        """Last pass timings (ms), node counts and execution plan reuse."""
        self._ensure_initialized()
        return self._executor.execution_stats()

    def execute_traced(self, input_values=None, required_node=None, *, on_step=None):
        """Run once and return a JSON-compatible report. on_step must be read-only."""
        from ruzino_trace import trace_graph
        return trace_graph(self, input_values, required_node, on_step)

    def getOutput(self, node: Union[core.Node, str], socket_name: str) -> Any:
        """
        Get an output value from a node.

        Args:
            node: Source node or node name
            socket_name: Name of output socket

        Returns:
            A Python scalar, or an owning meta_any for complex types.

        Example:
            result = g.getOutput(add_node, "result")
            result = g.getOutput("add_0", "result")
        """
        self._ensure_initialized()

        n = self._resolve_node(node)
        socket = n.get_output_socket(socket_name)

        if socket is None:
            raise ValueError(f"Socket '{socket_name}' not found on node '{n.ui_name}'")

        # Get value from executor
        result = core.meta_any()
        self._executor.sync_node_to_external_storage(socket, result)

        # An exact type check avoids treating containers of strings as strings.
        value = result.simple_value()
        if isinstance(value, (int, float, bool, str)):
            return value
        return result

    def getNode(self, name: str) -> Optional[core.Node]:
        """
        Get a node by its name.

        Args:
            name: Node name (ui_name)

        Returns:
            The node, or None if not found
        """
        self._ensure_initialized()

        for node in self._tree.nodes:
            if node.ui_name == name:
                return node
        return None

    def _resolve_node(self, node_ref: Union[core.Node, str]) -> core.Node:
        """
        Resolve a node reference (node object or name string).

        Args:
            node_ref: Node object or node name

        Returns:
            The resolved node

        Raises:
            ValueError: If node cannot be resolved
        """
        if isinstance(node_ref, str):
            node = self.getNode(node_ref)
            if node is None:
                raise ValueError(f"Node '{node_ref}' not found in graph")
            return node
        return node_ref

    def serialize(self) -> str:
        """
        Serialize the graph to JSON.

        Returns:
            JSON string representation of the graph
        """
        self._ensure_initialized()
        return self._tree.serialize()

    def deserialize(self, json_str: str) -> "RuzinoGraph":
        """
        Deserialize a graph from JSON.

        Args:
            json_str: JSON string representation

        Returns:
            self for chaining
        """
        self._ensure_initialized()
        self._reset_execution()
        self._tree.deserialize(json_str)
        return self

    def clear(self) -> "RuzinoGraph":
        """
        Clear all nodes and links from the graph.

        Returns:
            self for chaining
        """
        self._ensure_initialized()
        self._reset_execution()
        self._tree.clear()
        return self

    def _reset_execution(self):
        self._executor.mark_tree_structure_changed()
        self._pending_inputs.clear()
        self._node_name_counter.clear()
        self._output_marks.clear()

    def setGlobalParams(self, params: Any) -> "RuzinoGraph":
        """
        Set global parameters for node execution.
        Used for passing context like USD stages, time codes, etc.

        Args:
            params: Global parameters object (e.g., GeomPayload for geometry nodes)

        Returns:
            self for chaining

        Example:
            # For USD export - automatic conversion
            from stage_py import GeomPayload, create_payload_from_stage
            stage = stage_py.Stage(output_file)
            geom_payload = create_payload_from_stage(stage, "/geom")
            g.setGlobalParams(geom_payload)  # Automatically converts to meta_any
        """
        self._ensure_initialized()

        # Auto-convert GeomPayload to meta_any if needed
        # This allows seamless usage without explicit conversion
        try:
            # Check if it's a GeomPayload (from stage_py module)
            import stage_py

            if isinstance(params, stage_py.GeomPayload):
                params = stage_py.create_meta_any_from_payload(params)
        except (ImportError, AttributeError):
            # If stage_py not available or not a GeomPayload, pass as-is
            pass
        self._system.set_global_params(params)
        return self

    def apply_to_stage(
        self,
        stage: Any,
        prim_path: str,
        inputs: Optional[Dict[Tuple[Any, str], Any]] = None,
    ) -> "RuzinoGraph":
        """
        Apply this node graph to a USD stage prim.

        This is a convenience method that:
        1. Sets input values on nodes (if provided)
        2. Serializes the node graph to JSON (including input values)
        3. Saves it to the prim's 'node_json' attribute
        4. Creates a GeomPayload for the prim
        5. Sets the payload as global parameters

        After calling this, you can execute the graph with prepare_and_execute().

        Args:
            stage: stage_py.Stage object
            prim_path: USD prim path (e.g., "/tree", "/geometry")
            inputs: Optional dictionary of input values to set and save.
                   Format: {(node, "socket_name"): value, ...}
                   These values will be saved in the node graph and restored in UI.

        Returns:
            self for chaining

        Example:
            from stage_py import Stage
            from ruzino_graph import RuzinoGraph

            # Create and setup your node graph
            g = RuzinoGraph("MyGraph")
            tree = g.createNode("tree_generate", name="tree")
            output = g.createNode("write_usd", name="output")
            g.addEdge(tree, "Output", output, "Geometry")

            # Define input values
            inputs = {
                (tree, "Growth Years"): 5,
                (tree, "Branch Angle"): 45.0,
                (output, "Sub Path"): "geometry",
            }

            # Create stage and prim
            stage = Stage("output.usdc")
            from pxr import UsdGeom
            UsdGeom.Mesh.Define(stage.get_pxr_stage(), "/tree")

            # Apply graph with inputs - saves everything!
            g.apply_to_stage(stage, "/tree", inputs=inputs)

            # Execute (inputs already set)
            g.prepare_and_execute(inputs, required_node=output)
            stage.save()
        """
        self._ensure_initialized()

        try:
            import stage_py
            from pxr import Sdf
        except ImportError:
            raise RuntimeError(
                "apply_to_stage requires stage_py and pxr modules. "
                "Make sure you're running in the Ruzino environment."
            )

        # 1. Set socket default values if provided (BEFORE serialization!)
        # This ensures the values are saved in the node graph JSON
        if inputs:
            self.setSocketDefaults(inputs)

        # 2. Serialize node graph to JSON (now includes input values)
        node_graph_json = self.serialize()

        # 3. Get pxr stage and prim
        pxr_stage = stage.get_pxr_stage()
        sdf_path = Sdf.Path(prim_path)
        prim = pxr_stage.GetPrimAtPath(sdf_path)

        if not prim:
            raise ValueError(
                f"Prim not found at path: {prim_path}. "
                "Please create the prim before applying the node graph."
            )

        # 4. Save node graph to prim's attribute
        attr = prim.CreateAttribute("node_json", Sdf.ValueTypeNames.String)
        attr.Set(node_graph_json)

        # 5. Create GeomPayload and set as global params
        geom_payload = stage_py.create_payload_from_stage(stage, prim_path)
        self.setGlobalParams(geom_payload)

        return self


    @property
    def nodes(self):
        """Get list of all nodes in the graph."""
        self._ensure_initialized()
        return self._tree.nodes

    @property
    def links(self):
        """Get list of all links in the graph."""
        self._ensure_initialized()
        return self._tree.links

    def to_python_code(
        self,
        required_node: Optional[Union[core.Node, str]] = None,
        include_imports: bool = True,
        include_comments: bool = True,
        use_graph_api: bool = True,
    ) -> str:
        """
        Generate executable Python code that recreates this graph.

        This method generates a Python script that:
        - Imports necessary modules
        - Creates all nodes with their configuration
        - Sets up connections between nodes
        - Provides placeholders for input values
        - Marks outputs
        - Executes the graph
        - Retrieves and prints results

        Args:
            required_node: Optional node to generate code for (and its dependencies).
                          If None, generates code for the entire graph.
            include_imports: Include import statements at the top
            include_comments: Add explanatory comments
            use_graph_api: Use RuzinoGraph API (recommended). If False, uses raw node operations.

        Returns:
            Complete Python script as a string

        Example:
            # Create and build a graph
            g = RuzinoGraph("MyGraph")
            g.loadConfiguration("config.json")
            add1 = g.createNode("add", name="first_add")
            add2 = g.createNode("add", name="second_add")
            g.addEdge(add1, "value", add2, "value")
            g.markOutput(add2, "value")

            # Generate Python code
            code = g.to_python_code()
            print(code)

            # Save to file
            with open("generated_graph.py", "w") as f:
                f.write(code)
        """
        self._ensure_initialized()

        req_node = None
        if required_node is not None:
            req_node = self._resolve_node(required_node)

        # Call C++ to_python_code_with_options through the tree binding
        code = self._tree.to_python_code_with_options(
            include_imports, include_comments, use_graph_api, req_node
        )

        # Post-process the generated code to replace hardcoded config with actual loaded configs
        if self._system is not None:
            loaded_configs = self._system.get_loaded_configs()
            if loaded_configs:
                # Replace the hardcoded config line with actual loaded configs
                import re

                # Find and replace the config loading section
                config_pattern = r'config_path = os\.path\.join\(binary_dir, "test_nodes\.json"\)\ng\.loadConfiguration\(config_path\)'

                # Generate proper config loading code
                config_lines = []
                for config_file in loaded_configs:
                    config_lines.append(
                        f'config_path = os.path.join(binary_dir, "{config_file}")'
                    )
                    config_lines.append("g.loadConfiguration(config_path)")

                replacement = "\n".join(config_lines)
                code = re.sub(config_pattern, replacement, code)

        return code

    def save_python_code(
        self,
        filepath: str,
        required_node: Optional[Union[core.Node, str]] = None,
        include_imports: bool = True,
        include_comments: bool = True,
    ) -> "RuzinoGraph":
        """
        Generate Python code and save it to a file.

        Args:
            filepath: Path to save the generated Python code
            required_node: Optional node to generate code for (and its dependencies)
            include_imports: Include import statements
            include_comments: Add explanatory comments

        Returns:
            self for chaining

        Example:
            g.save_python_code("my_generated_graph.py")
        """
        code = self.to_python_code(required_node, include_imports, include_comments)
        with open(filepath, "w") as f:
            f.write(code)
        return self

    def __repr__(self):
        if not self._initialized:
            return f"RuzinoGraph('{self.name}', uninitialized)"
        return f"RuzinoGraph('{self.name}', nodes={len(self.nodes)}, links={len(self.links)})"
