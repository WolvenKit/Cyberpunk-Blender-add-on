from __future__ import annotations

from contextlib import contextmanager

import numpy as np

from ..core.log import FILE_ONLY, get_logger
from .mesh_validation import loop_vertex_indices

_LOG = get_logger(__name__)
CUSTOM_NORMAL_ATTRIBUTE = "custom_normal"
_CARRIED_NORMAL_ATTRIBUTE = "cp77_carried_normal"
_SHARP_EDGE_ATTRIBUTE = "sharp_edge"
_NORMAL_EPSILON = 1.0e-12
# Blender stores a custom normal within 0.81 degrees of its own smooth normal as the smooth normal.
_KEPT_COSINE = float(np.cos(np.radians(1.0)))
# Blender returns one custom normal on a vertex's corners only to within this, so corners this close hold one normal.
CUSTOM_NORMAL_PRECISION = float(np.cos(np.radians(0.81)))


def _normalized_values(normals, expected_count: int, label: str):
    if normals is None or expected_count <= 0:
        return None

    values = np.asarray(normals, dtype=np.float32)
    if values.size != expected_count * 3:
        _LOG.warning(
            "Skipping custom normals for %s: %d values for %d vectors",
            label,
            values.size,
            expected_count,
        )
        return None
    values = values.reshape(expected_count, 3)
    if not np.all(np.isfinite(values)):
        _LOG.warning(
            "Skipping custom normals for %s: non-finite values detected", label
        )
        return None

    lengths_squared = np.einsum("ij,ij->i", values, values, optimize=True)
    if np.any(lengths_squared <= _NORMAL_EPSILON):
        _LOG.warning(
            "Skipping custom normals for %s: zero-length values detected", label
        )
        return None

    if not np.allclose(lengths_squared, 1.0, rtol=1.0e-4, atol=1.0e-6):
        values = values / np.sqrt(lengths_squared)[:, None]
    return np.ascontiguousarray(values, dtype=np.float32)


def _flat_face_corners(mesh):
    """Which corners belong to faces without area"""
    areas = np.empty(len(mesh.polygons), dtype=np.float32)
    mesh.polygons.foreach_get("area", areas)
    totals = np.empty(len(mesh.polygons), dtype=np.int32)
    mesh.polygons.foreach_get("loop_total", totals)
    return np.repeat(areas <= _NORMAL_EPSILON, totals)


def _mark_sharp(mesh, edge_mask) -> None:
    attribute = mesh.attributes.get(_SHARP_EDGE_ATTRIBUTE)
    if attribute is None:
        attribute = mesh.attributes.new(_SHARP_EDGE_ATTRIBUTE, "BOOLEAN", "EDGE")
    flags = np.zeros(len(mesh.edges), dtype=bool)
    attribute.data.foreach_get("value", flags)
    attribute.data.foreach_set("value", flags | edge_mask)


def _store(mesh, values, domain) -> None:
    if domain == "POINT":
        mesh.normals_split_custom_set_from_vertices(values)
    else:
        mesh.normals_split_custom_set(values)


def _lost_corners(mesh, values, domain, loop_vertices):
    """Corners whose stored normal isn't the one asked for"""
    wanted = values[loop_vertices] if domain == "POINT" else values
    return np.einsum("ij,ij->i", corner_normals(mesh), wanted) < _KEPT_COSINE


def _store_where_blender_can(mesh, values, domain, label) -> None:
    """Store custom normals, splitting off with sharp edges the zero-area faces and the fans Blender can't hold them on"""
    flat = _flat_face_corners(mesh)
    loop_edges = np.empty(len(mesh.loops), dtype=np.int32)
    mesh.loops.foreach_get("edge_index", loop_edges)
    if np.any(flat):
        mask = np.zeros(len(mesh.edges), dtype=bool)
        mask[loop_edges[flat]] = True
        _mark_sharp(mesh, mask)
    _store(mesh, values, domain)
    loop_vertices = loop_vertex_indices(mesh)
    lost = _lost_corners(mesh, values, domain, loop_vertices) & ~flat
    if np.any(lost):
        edge_vertices = np.empty(len(mesh.edges) * 2, dtype=np.int32)
        mesh.edges.foreach_get("vertices", edge_vertices)
        vertices = np.unique(loop_vertices[lost])
        _mark_sharp(mesh, np.isin(edge_vertices.reshape(-1, 2), vertices).any(axis=1))
        _store(mesh, values, domain)
        lost = _lost_corners(mesh, values, domain, loop_vertices)
    lost_flat = int(np.count_nonzero(lost & flat))
    lost_shown = int(np.count_nonzero(lost & ~flat))
    if lost_flat or lost_shown:
        _LOG.info(
            "%s: Blender keeps no custom normal on %d corners of faces without area and %d other corners",
            label,
            lost_flat,
            lost_shown,
            extra=FILE_ONLY,
        )


def _set_custom_normals(
    mesh, normals, *, domain: str, expected_count: int, label: str
) -> bool:
    values = _normalized_values(normals, expected_count, label)
    if values is None:
        return False

    # Free normals (a FLOAT_VECTOR custom_normal attribute) keep their world direction
    # when an armature or shape key moves the surface, so posed skin shades as if it
    # were still in the rest pose. Blender's standard custom normals are stored
    # relative to each corner's own frame and rotate with the deformed surface.
    attributes = getattr(mesh, "attributes", None)
    if attributes is not None:
        stale = attributes.get(CUSTOM_NORMAL_ATTRIBUTE)
        if stale is not None:
            attributes.remove(stale)

    try:
        _store_where_blender_can(mesh, values, domain, label)
    except (AttributeError, RuntimeError, TypeError, ValueError) as error:
        _LOG.warning(
            "Unable to set custom normals for %s: %s", label, error, exc_info=True
        )
        return False
    return True


def set_custom_normals_from_vertices(mesh, normals, *, label: str = "mesh") -> bool:
    """Store one custom normal per vertex that follows mesh deformation"""
    return _set_custom_normals(
        mesh,
        normals,
        domain="POINT",
        expected_count=len(mesh.vertices),
        label=label,
    )


def set_custom_normals_from_corners(mesh, normals, *, label: str = "mesh") -> bool:
    """Store one custom normal per face corner"""
    return _set_custom_normals(
        mesh,
        normals,
        domain="CORNER",
        expected_count=len(mesh.loops),
        label=label,
    )


def corner_normals(mesh):
    values = np.empty(len(mesh.loops) * 3, dtype=np.float32)
    mesh.corner_normals.foreach_get("vector", values)
    return values.reshape(-1, 3)


def set_custom_normals_at(mesh, normals, positions, *, label: str = "mesh") -> bool:
    """Set custom normals per face corner"""
    current = np.empty(len(mesh.vertices) * 3, dtype=np.float32)
    mesh.vertices.foreach_get("co", current)
    mesh.vertices.foreach_set(
        "co", np.ascontiguousarray(positions, dtype=np.float32).reshape(-1)
    )
    try:
        return set_custom_normals_from_corners(mesh, normals, label=label)
    finally:
        mesh.vertices.foreach_set("co", current)
        mesh.update()


@contextmanager
def normals_kept(mesh, *, label: str = "mesh"):
    """Keep mesh's custom normals through a change to its faces"""
    if not getattr(mesh, "has_custom_normals", False):
        yield
        return
    carried = mesh.attributes.new(_CARRIED_NORMAL_ATTRIBUTE, "FLOAT_VECTOR", "CORNER")
    carried.data.foreach_set("vector", corner_normals(mesh).reshape(-1))
    try:
        yield
    finally:
        carried = mesh.attributes[_CARRIED_NORMAL_ATTRIBUTE]
        values = np.empty(len(carried.data) * 3, dtype=np.float32)
        carried.data.foreach_get("vector", values)
        mesh.attributes.remove(carried)
        set_custom_normals_from_corners(mesh, values, label=label)
