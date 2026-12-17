"""End-to-end checks against real DLLs, without a renderer or a profiling flag."""
import json

import pytest
from ruzino_graph import RuzinoGraph
from ruzino_trace import describe_node


def test_branches_share_one_execution_and_cache():
    graph = RuzinoGraph().loadConfiguration("test_nodes.json")
    assert "add" in graph.node_types()
    root = graph.createNode("add", {"value": 5}, name="root")
    a = graph.createNode("add", {"value2": 10}, name="a")
    b = graph.createNode("add", {"value2": 21}, name="b")
    graph.createNode("add", name="unused")
    graph.addEdge(root, "value", a, "value").addEdge(root, "value", b, "value")
    graph.markOutput(a, "value").markOutput("b.value")
    graph.setInput(root, "value2", 3)
    events = []
    report = graph.execute_traced(on_step=events.append)
    assert report["ok"]
    assert report["outputs"] == {"a.value": 18, "b.value": 29}
    assert len(events) == 3 and events[0]["name"] == "root"
    assert events[0]["inputs"]["value2"]["source"] == "script"
    assert events[1]["inputs"]["value"]["value"] == 8
    assert report["nodes"][-1]["status"] == "not_requested"
    assert len(report["edges"]) == 2
    json.dumps(report, allow_nan=False)
    again = graph.execute_traced()
    assert again["nodes"][0]["status"] == "cached"
    graph.setSocketDefault(root, "value", 6).execute()
    assert (graph.getOutput(a, "value"), graph.getOutput(b, "value")) == (19, 30)


def test_queued_input_and_target_precedence():
    graph = RuzinoGraph().loadConfiguration("test_nodes.json")
    a = graph.createNode("add", name="a")
    b = graph.createNode("add", name="b")
    graph.markOutput(a, "value").markOutput(b, "value")
    graph.setInputs({(a, "value"): 2, (b, "value"): 3}).execute(required_node=a)
    assert graph.getOutput(a, "value") == 3
    graph.setInput(a, "value", 9).prepare_and_execute({("a", "value"): 4})
    assert graph.getOutput(a, "value") == 5
    assert graph.getOutput(b, "value") == 4
    graph.setInput(a, "value", 20).clear()
    fresh = graph.createNode("add")
    graph.execute(fresh)
    assert graph.getOutput(fresh, "value") == 2


def test_schema_and_mesh_preview():
    graph = RuzinoGraph().loadConfiguration("geometry_nodes.json")
    grid = graph.createNode("create_grid", {"resolution": 4}, name="grid")
    schema = describe_node(grid)
    assert schema["inputs"][0]["default"] == 4
    assert schema["inputs"][0]["soft_max"] == 20
    transform = graph.createNode("transform_geom", {"Translate X": 2}, name="shift")
    tri = graph.createNode("triangulate", name="tri")
    graph.addEdge(grid, "Geometry", transform, "Geometry")
    graph.addEdge(transform, "Geometry", tri, "Input")
    graph.markOutput(tri, "Ouput")
    report = graph.execute_traced()
    assert report["ok"]
    before, after, result = [next(iter(n["outputs"].values()))["value"]
                             for n in report["nodes"]]
    assert before["faces"] * 2 == result["faces"]
    assert after["bounds"][0][0] == pytest.approx(before["bounds"][0][0] + 2)
    assert result["bounds"] == after["bounds"]
    assert len(result["positions"]) == result["vertices"]
    assert len(result["indices"]) == sum(result["counts"])
    assert report["outputs"]["tri.Ouput"] == result


def test_failure_names_connected_and_unconnected_missing_inputs():
    graph = RuzinoGraph().loadConfiguration("geometry_nodes.json")
    empty = graph.createNode("transform_geom", name="empty")
    tri = graph.createNode("triangulate", name="tri")
    graph.addEdge(empty, "Geometry", tri, "Input").markOutput("tri.Ouput")
    report = graph.execute_traced()
    assert not report["ok"]
    assert [n["status"] for n in report["nodes"]] == ["missing_input"] * 2
    assert "Geometry" in report["nodes"][0]["error"]
    assert "Input" in report["nodes"][1]["error"]
    assert "value" not in report["nodes"][1]["outputs"]["Ouput"]
    assert report["outputs"]["tri.Ouput"] is None


def test_bad_properties_are_rejected_before_execution():
    graph = RuzinoGraph().loadConfiguration("test_nodes.json")
    with pytest.raises(ValueError, match="expects int"):
        graph.createNode("add", {"value": [1, 2]})
    assert len(graph.nodes) == 0
    a = graph.createNode("add")
    with pytest.raises(ValueError, match="expects int"):
        graph.setInput(a, "value", True)


def test_implicit_numeric_defaults_are_initialized():
    graph = RuzinoGraph().loadConfiguration("basic_nodes.json")
    for _ in range(8):
        add = graph.createNode("value_add")
        for port in describe_node(add)["inputs"]:
            assert port["default"] == 0
            assert "soft_min" not in port and "soft_max" not in port
    graph.markOutput(add, "Result").execute()
    assert graph.getOutput(add, "Result") == 0.0
