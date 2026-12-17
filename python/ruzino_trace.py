"""Read-only snapshots for RuzinoGraph. No logging or global profiling needed."""
import math

import nodes_core_py as core


def _json_value(value):
    if isinstance(value, float) and not math.isfinite(value):
        return str(value)
    if isinstance(value, (tuple, list)):
        return [_json_value(v) for v in value]
    if isinstance(value, dict):
        return {k: _json_value(v) for k, v in value.items()}
    return value


def describe_node(node):
    """Describe actual sockets, including plugin-defined defaults and soft bounds."""
    def describe(sock):
        desc = {"name": sock.identifier, "type": sock.declared_type,
                "optional": sock.optional, "placeholder": sock.placeholder}
        if sock.in_out == core.PinKind.Input:
            for key, raw in (("default", sock.get_raw_value()),
                             ("soft_min", sock.soft_min), ("soft_max", sock.soft_max)):
                if raw:
                    desc[key] = _json_value(raw.simple_value())
            if desc.get("soft_min") == desc.get("soft_max"):
                desc.pop("soft_min", None)
                desc.pop("soft_max", None)
        return desc

    return {"type": node.type_id, "inputs": [describe(s) for s in node.inputs],
            "outputs": [describe(s) for s in node.outputs]}


def _snapshot(executor, socket):
    raw = core.meta_any()
    executor.sync_node_to_external_storage(socket, raw)
    if not raw:
        return None
    value = raw.simple_value()
    if value is not None:
        return _json_value(value)
    typename = raw.type_name()
    if "Geometry" in typename:
        try:
            import geometry_py
            # raw owns the borrowed geometry until the summary is complete.
            geom = geometry_py.extract_geometry_from_meta_any(raw)
            return _json_value(geometry_py.geometry_summary(geom))
        except (ImportError, AttributeError, RuntimeError) as exc:
            return {"type": typename, "preview_error": str(exc)}
    return {"type": typename}


def trace_graph(graph, input_values, required_node, on_step):
    """Collect summaries immediately, before downstream nodes can mutate data."""
    marks = {}
    if required_node is None:
        for mark in graph._output_marks:
            name, _, key = mark.rpartition(".")
            node = graph._resolve_node(name)
            node.get_output_socket(key)
            marks[mark] = (node.node_id, key)

    applied = graph._prepare(input_values, required_node, True)
    executor = graph._executor
    steps = []
    visited = set()
    outputs = {}
    edges = [{"from": link.from_node.node_id, "output": link.from_socket.identifier,
              "to": link.to_node.node_id, "input": link.to_socket.identifier}
             for link in graph.links]

    def step(node, success, cached, ms):
        visited.add(node.node_id)
        status = "cached" if cached else "executed"
        if not success:
            status = "missing_input" if node.missing_input else "failed"
        entry = {"id": node.node_id, "name": node.ui_name, "type": node.type_id,
                 "status": status, "cpu_ms": ms, "inputs": {}, "outputs": {}}
        if not success:
            entry["error"] = node.execution_failed
        for sock in node.inputs:
            if sock.placeholder:
                continue
            key = sock.identifier
            data = {"type": sock.declared_type}
            if sock.connected_sockets:
                source = sock.connected_sockets[0]
                data["from"] = [source.node.node_id, source.identifier]
            if not executor.input_available(sock):
                data["source"] = "unset" if sock.optional else "missing"
            elif "from" in data:
                data["source"] = "link"
                # The upstream snapshot is already immutable. Store the input
                # summary without duplicating mesh arrays on every edge.
                value = outputs.get(tuple(data["from"]))
                if isinstance(value, dict):
                    value = {k: v for k, v in value.items()
                             if k not in ("positions", "indices", "counts")}
                data["value"] = value
            else:
                data["source"] = "script" if (node.node_id, key) in applied else "default"
                data["value"] = _snapshot(executor, sock)
            entry["inputs"][key] = data
        for sock in node.outputs:
            if sock.placeholder:
                continue
            data = {"type": sock.declared_type}
            if success:
                value = _snapshot(executor, sock)
                outputs[node.node_id, sock.identifier] = data["value"] = value
            entry["outputs"][sock.identifier] = data
        steps.append(entry)
        if on_step:
            on_step(entry)

    executor.execute_observed(graph._tree, step)
    ok = bool(steps) and all("error" not in s for s in steps)
    for node in graph.nodes:
        if node.node_id not in visited:
            steps.append({"id": node.node_id, "name": node.ui_name, "type": node.type_id,
                          "status": "not_requested", "inputs": {}, "outputs": {}})
    return {"version": 1, "graph": graph.name, "ok": ok, "nodes": steps, "edges": edges,
            "outputs": {mark: outputs.get(key) for mark, key in marks.items()}}
