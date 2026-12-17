"""Exercise concurrent DLL callbacks, storage isolation and plan reuse."""
from ruzino_graph import RuzinoGraph


def test_parallel_geometry_matches_serial():
    def run(limit):
        graph = RuzinoGraph().loadConfiguration("geometry_nodes.json")
        graph.set_parallelism(limit)
        nodes = []
        for i in range(2):
            for kind, args in (
                ("create_grid", {"resolution": i + 4}),
                ("create_wave_mesh", {"resolution": i + 12}),
                ("create_ico_sphere", {"subdivisions": i + 1}),
                ("create_uv_sphere", {"segments": i + 10}),
            ):
                node = graph.createNode(kind, args)
                graph.markOutput(node, "Geometry")
                nodes.append(node)
        graph.execute()
        stats = graph.execution_stats()
        assert stats["executed"] == 8
        assert not stats["reused_plan"]
        if limit == 1 or not stats["parallel_supported"]:
            assert stats["parallel_batches"] == 0
        else:
            assert stats["parallel_batches"] == 1
        graph.execute()
        assert graph.execution_stats()["cached"] == 8
        assert graph.execution_stats()["reused_plan"]
        report = graph.execute_traced()
        assert report["ok"]
        assert all(n["status"] == "cached" for n in report["nodes"])
        import geometry_py as geom
        import numpy as np

        meshes = []
        for node in nodes:
            value = graph.getOutput(node, "Geometry")
            geometry = geom.extract_geometry_from_meta_any(value)
            mesh = geometry.get_mesh_component()
            vertices = np.asarray(mesh.get_vertices())
            assert vertices.size and np.all(np.isfinite(vertices))
            meshes.append((
                vertices.tobytes(),
                tuple(mesh.get_face_vertex_counts()),
                tuple(mesh.get_face_vertex_indices()),
            ))
        graph.prepare_and_execute({(nodes[0], "resolution"): 4})
        assert graph.execution_stats()["cached"] == 8
        graph.prepare_and_execute({(nodes[0], "resolution"): 9})
        assert graph.execution_stats()["executed"] == 1
        return meshes

    assert run(4) == run(1)
