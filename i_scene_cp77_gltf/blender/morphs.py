from __future__ import annotations

import bpy
import numpy as np

from .custom_normals import set_custom_normals_from_corners


def mesh_corner_frame(mesh, uv_name):
    """Read the actual split normal and tangent frame used by Blender for a mesh"""
    if not uv_name or mesh.uv_layers.get(uv_name) is None:
        raise ValueError(
            "Morph shading export requires a UV0 layer for tangent calculation."
        )
    mesh.free_tangents()
    mesh.calc_tangents(uvmap=uv_name)
    count = len(mesh.loops)
    normals = np.empty(count * 3, dtype=np.float32)
    tangents = np.empty_like(normals)
    signs = np.empty(count, dtype=np.float32)
    mesh.corner_normals.foreach_get("vector", normals)
    mesh.loops.foreach_get("tangent", tangents)
    mesh.loops.foreach_get("bitangent_sign", signs)
    return normals.reshape(-1, 3), tangents.reshape(-1, 3), signs


def morph_shading_from_mesh(mesh, morph_targets, uv_name):
    """Each shape's normal and tangent deltas, evaluated on an isolated copy of the mesh"""
    normal_deltas, tangent_deltas = [], []
    sample = None
    base_positions = base_normals = base_tangents = base_signs = basis_key_normals = (
        None
    )
    try:
        for name, position_delta in morph_targets:
            if not np.any(position_delta):
                normal = tangent = np.zeros((len(mesh.loops), 3), dtype=np.float32)
            else:
                if sample is None:
                    sample = mesh.copy()
                    base_positions = np.empty(len(mesh.vertices) * 3, dtype=np.float32)
                    mesh.vertices.foreach_get("co", base_positions)
                    base_positions = base_positions.reshape(-1, 3)
                    base_normals, base_tangents, base_signs = mesh_corner_frame(
                        sample, uv_name
                    )
                    if mesh.shape_keys is not None:
                        basis_key_normals = np.asarray(
                            mesh.shape_keys.key_blocks[0].normals_split_get(),
                            dtype=np.float32,
                        ).reshape(-1, 3)
                sample.vertices.foreach_set(
                    "co", (base_positions + position_delta).reshape(-1)
                )
                sample.update()
                key = (
                    mesh.shape_keys.key_blocks.get(name)
                    if mesh.shape_keys is not None
                    else None
                )
                if key is not None and basis_key_normals is not None:
                    key_normals = np.asarray(
                        key.normals_split_get(), dtype=np.float32
                    ).reshape(-1, 3)
                    desired_normals = base_normals + key_normals - basis_key_normals
                    desired_normals /= np.maximum(
                        np.linalg.norm(desired_normals, axis=1, keepdims=True),
                        1e-12,
                    )
                    set_custom_normals_from_corners(
                        sample, desired_normals, label=f"Morph {name}"
                    )
                    sample.update()
                target_normals, target_tangents, target_signs = mesh_corner_frame(
                    sample, uv_name
                )
                if not np.array_equal(base_signs, target_signs):
                    raise ValueError(
                        f"Morph {name!r} changes tangent handedness, which glTF morph targets cannot encode."
                    )
                normal = target_normals - base_normals
                tangent = target_tangents - base_tangents
            normal_deltas.append((name, np.ascontiguousarray(normal)))
            tangent_deltas.append((name, np.ascontiguousarray(tangent)))
    finally:
        if sample is not None:
            bpy.data.meshes.remove(sample)
    return normal_deltas, tangent_deltas


def evaluated_morph_frame(obj, depsgraph, uv_name):
    """Read one shape through its modifier stack without retaining evaluated datablocks"""
    evaluated = obj.evaluated_get(depsgraph)
    mesh = evaluated.to_mesh(preserve_all_data_layers=True, depsgraph=depsgraph)
    try:
        positions = np.empty(len(mesh.vertices) * 3, dtype=np.float32)
        loops = np.empty(len(mesh.loops), dtype=np.int32)
        totals = np.empty(len(mesh.polygons), dtype=np.int32)
        mesh.vertices.foreach_get("co", positions)
        mesh.loops.foreach_get("vertex_index", loops)
        mesh.polygons.foreach_get("loop_total", totals)
        normals, tangents, signs = mesh_corner_frame(mesh, uv_name)
        return positions.reshape(-1, 3), loops, totals, normals, tangents, signs
    finally:
        evaluated.to_mesh_clear()
