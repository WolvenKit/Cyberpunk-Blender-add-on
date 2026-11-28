from hashlib import blake2b

import numpy as np

from ..bartmoss.tangent_frame import (
    corner_binormals,
    corner_frame_groups,
    repair_normals,
    repair_tangents,
    tangent_signs,
    triangle_binormals,
    welded_frames,
)
from ..core.log import get_logger
from .custom_normals import CUSTOM_NORMAL_PRECISION, corner_normals
from .identity import authored_material_name
from .mesh_appearances import appearance_material_names
from .mesh_validation import loop_vertex_indices
from .morphs import mesh_corner_frame

_LOG = get_logger(__name__)
_UV_EPSILON = 1.0e-12
# Fingerprint of the geometry as imported, which tells an edited mesh from an untouched one.
SOURCE_GEOMETRY_SIGNATURE_KEY = "cp77_source_geometry_signature"
SOURCE_SKIN_EXTRAS_KEY = "cp77_direct_skin_extras"
SOURCE_SKIN_BINDING_KEY = "cp77_direct_mesh_skin_binding"
SOURCE_VERTEX_INDEX_ATTRIBUTE = ".cp77_source_vertex_index"
SOURCE_VERTEX_SIGNATURE_KEY = "cp77_source_vertex_signature"
# The tangent sign the export writes, which the material graphs shade with.
TANGENT_SIGN_ATTRIBUTE = "CP77_TangentSign"
TANGENT_SIGN_VALID_ATTRIBUTE = "CP77_TangentSignValid"
# Set on a Geometry Nodes group that only previews the mesh in Blender; exporters drop modifiers using it.
PREVIEW_ONLY_FLAG = "cp77_preview_only"


def store_source_vertex_indices(mesh, indices):
    """Record aliases introduced to keep repeated source faces editable in Blender"""
    values = np.asarray(indices, dtype=np.int32)
    if values.shape != (len(mesh.vertices),):
        raise ValueError("Source vertex identities must match the mesh vertex count.")
    attribute = mesh.attributes.new(
        name=SOURCE_VERTEX_INDEX_ATTRIBUTE, type="INT", domain="POINT"
    )
    attribute.data.foreach_set("value", values)
    mesh[SOURCE_VERTEX_SIGNATURE_KEY] = geometry_signature(mesh)


def source_vertex_indices(mesh, current_geometry_signature):
    """Reuse source identities only while the imported positions and topology match"""
    if mesh.get(SOURCE_VERTEX_SIGNATURE_KEY, "") != current_geometry_signature:
        return None
    attribute = mesh.attributes.get(SOURCE_VERTEX_INDEX_ATTRIBUTE)
    if (
        attribute is None
        or attribute.data_type != "INT"
        or attribute.domain != "POINT"
        or len(attribute.data) != len(mesh.vertices)
    ):
        return None
    values = np.empty(len(mesh.vertices), dtype=np.int32)
    attribute.data.foreach_get("value", values)
    return values if np.all(values >= 0) else None


def is_mesh(value):
    return value is not None and getattr(value, "type", None) == "MESH"


def is_preview_only_modifier(modifier):
    group = getattr(modifier, "node_group", None)
    return (
        getattr(modifier, "type", "") == "NODES"
        and group is not None
        and bool(group.get(PREVIEW_ONLY_FLAG))
    )


def move_before_armature(obj, modifier):
    """Move a modifier ahead of the object's first Armature modifier, so it works on the rest shape"""
    modifiers = obj.modifiers
    armature = next(
        (index for index, item in enumerate(modifiers) if item.type == "ARMATURE"),
        None,
    )
    current = modifiers.find(modifier.name)
    if armature is not None and current > armature:
        modifiers.move(current, armature)


def _vertex_xy(mesh):
    count = len(mesh.vertices)
    if not count:
        return np.empty((0, 2), dtype=np.float32)
    coordinates = np.empty(count * 3, dtype=np.float32)
    mesh.vertices.foreach_get("co", coordinates)
    return coordinates.reshape(count, 3)[:, :2]


def _bounds_scale_offset(xy):
    if not len(xy):
        return None
    minimum = np.min(xy, axis=0)
    maximum = np.max(xy, axis=0)
    extent = maximum - minimum
    if np.any(np.abs(extent) <= _UV_EPSILON):
        return None
    scale = 1.0 / extent
    offset = -minimum * scale
    return np.asarray((scale[0], scale[1], offset[0], offset[1]), dtype=np.float32)


def _coerce_scale_offset(value):
    if value is None:
        return None
    try:
        result = np.asarray(value, dtype=np.float32).reshape(-1)
    except (TypeError, ValueError):
        return None
    if result.size < 4 or not np.all(np.isfinite(result[:4])):
        return None
    return result[:4]


def _write_uv_layer(mesh, vertex_uv):
    loop_count = len(mesh.loops)
    if not loop_count:
        return False
    loop_vertices = np.empty(loop_count, dtype=np.int32)
    mesh.loops.foreach_get("vertex_index", loop_vertices)
    loop_uv = np.ascontiguousarray(vertex_uv[loop_vertices], dtype=np.float32)
    layer = mesh.uv_layers.new(name="UVMap")
    layer.uv.foreach_set("vector", loop_uv.reshape(-1))
    mesh.update()
    return True


def uv_by_bounds(objects, *, scale_offset=None):
    explicit_scale_offset = _coerce_scale_offset(scale_offset)
    updated = 0
    for obj in objects:
        if not is_mesh(obj):
            continue
        mesh = obj.data
        if mesh.uv_layers:
            continue
        xy = _vertex_xy(mesh)
        if not len(xy):
            continue
        transform = explicit_scale_offset
        if transform is None:
            transform = _bounds_scale_offset(xy)
        if transform is None:
            continue
        vertex_uv = xy * transform[:2] + transform[2:4]
        if _write_uv_layer(mesh, vertex_uv):
            updated += 1
    return updated


def mesh_signature(person, *arrays):
    digest = blake2b(digest_size=16, person=person)
    for values in arrays:
        contiguous = np.ascontiguousarray(values)
        digest.update(np.asarray(contiguous.shape, dtype=np.int64).tobytes())
        digest.update(contiguous.tobytes())
    return digest.hexdigest()


def _geometry_signature_arrays(mesh):
    if not len(mesh.vertices) or not len(mesh.loops) or not len(mesh.polygons):
        return None
    positions = np.empty(len(mesh.vertices) * 3, dtype=np.float32)
    mesh.vertices.foreach_get("co", positions)
    loop_vertices = np.empty(len(mesh.loops), dtype=np.int32)
    mesh.loops.foreach_get("vertex_index", loop_vertices)
    polygon_starts = np.empty(len(mesh.polygons), dtype=np.int32)
    polygon_totals = np.empty(len(mesh.polygons), dtype=np.int32)
    mesh.polygons.foreach_get("loop_start", polygon_starts)
    mesh.polygons.foreach_get("loop_total", polygon_totals)
    return positions, loop_vertices, polygon_starts, polygon_totals


def geometry_signature(mesh):
    arrays = _geometry_signature_arrays(mesh)
    if arrays is None:
        return ""
    return mesh_signature(b"CP77Geometry", *arrays)


def export_material_names(obj) -> list[str]:
    """The material the object shows in each of its mesh appearances, else the one its faces use"""
    mesh = obj.data
    slot_index = mesh.polygons[0].material_index if len(mesh.polygons) else 0
    listed = (
        appearance_material_names(obj, slot_index)
        if len(getattr(mesh, "cp77_appearance_materials", ()))
        else []
    )
    if listed:
        return listed
    if slot_index < len(obj.material_slots):
        materials = [obj.material_slots[slot_index].material]
    else:
        materials = []
    return [
        authored_material_name(material)
        for material in materials
        if material is not None
    ]


def _attribute_arrays(mesh):
    """The per-vertex data an export writes beside the geometry"""
    arrays = []
    for layer in mesh.uv_layers:
        values = np.empty(len(layer.uv) * 2, dtype=np.float32)
        layer.uv.foreach_get("vector", values)
        arrays.extend(
            (np.frombuffer(layer.name.encode("utf-8"), dtype=np.uint8), values)
        )
    for attribute in mesh.color_attributes:
        values = np.empty(len(attribute.data) * 4, dtype=np.float32)
        attribute.data.foreach_get("color", values)
        arrays.extend(
            (np.frombuffer(attribute.name.encode("utf-8"), dtype=np.uint8), values)
        )
    if getattr(mesh, "has_custom_normals", False):
        normals = np.empty(len(mesh.corner_normals) * 3, dtype=np.float32)
        mesh.corner_normals.foreach_get("vector", normals)
        arrays.append(normals)
    if mesh.shape_keys is not None:
        for block in mesh.shape_keys.key_blocks:
            values = np.empty(len(block.data) * 3, dtype=np.float32)
            block.data.foreach_get("co", values)
            arrays.extend(
                (np.frombuffer(block.name.encode("utf-8"), dtype=np.uint8), values)
            )
    return arrays


def deform_weights(mesh, weighted):
    """Every vertex's group assignments in vertex order"""
    counts, groups, weights = [], [], []
    for vertex in mesh.vertices if weighted else ():
        elements = vertex.groups
        counts.append(len(elements))
        for element in elements:
            groups.append(element.group)
            weights.append(element.weight)
    pairs = np.stack(
        (
            np.repeat(np.arange(len(counts), dtype=np.int64), counts),
            np.asarray(groups, dtype=np.int64),
        ),
        axis=1,
    )
    return pairs, np.asarray(weights, dtype=np.float32)


def _export_mesh_arrays(mesh, weighted):
    geometry = np.frombuffer(geometry_signature(mesh).encode("ascii"), dtype=np.uint8)
    return (geometry, *deform_weights(mesh, weighted)), tuple(_attribute_arrays(mesh))


def export_signature(obj, *, mesh_cache=None):
    """A fingerprint of what a mesh export writes"""
    mesh = obj.data
    arrays = mesh_cache.get(mesh.as_pointer()) if mesh_cache is not None else None
    if arrays is None:
        # Objects sharing a mesh share its vertex groups.
        arrays = _export_mesh_arrays(mesh, bool(obj.vertex_groups))
        if mesh_cache is not None:
            mesh_cache[mesh.as_pointer()] = arrays
    (geometry, groups, weights), attributes = arrays
    names = "".join(group.name for group in obj.vertex_groups)
    materials = "".join(export_material_names(obj))
    return mesh_signature(
        b"CP77Export",
        geometry,
        groups,
        weights,
        np.frombuffer(names.encode("utf-8"), dtype=np.uint8),
        np.frombuffer(materials.encode("utf-8"), dtype=np.uint8),
        *attributes,
    )


def engine_corner_frame(mesh, uv_name, *, label=""):
    """Unit corner normals and tangents along the surface, every corner given one, with the tangent sign the engine packs"""
    vertex_count, loop_count = len(mesh.vertices), len(mesh.loops)
    loop_vertices = loop_vertex_indices(mesh)
    normals, tangents, signs = corner_normals(mesh), None, None
    if uv_name and mesh.uv_layers.get(uv_name) is not None:
        try:
            normals, tangents, signs = mesh_corner_frame(mesh, uv_name)
        except (RuntimeError, TypeError) as error:
            _LOG.warning(
                "%r: Blender computed no tangents (%s), so they are built from the normals",
                mesh.name,
                error,
            )
    normals, rebuilt_normals = repair_normals(normals, loop_vertices, vertex_count)
    tangents, rebuilt_tangents = repair_tangents(
        tangents, normals, loop_vertices, vertex_count
    )
    binormals = np.zeros((loop_count, 3), dtype=np.float64)
    if signs is not None:
        mesh.calc_loop_triangles()
        triangles = np.empty(len(mesh.loop_triangles) * 3, dtype=np.int32)
        mesh.loop_triangles.foreach_get("loops", triangles)
        triangles = triangles.reshape(-1, 3)
        positions = np.empty(vertex_count * 3, dtype=np.float32)
        mesh.vertices.foreach_get("co", positions)
        uvs = np.empty(loop_count * 2, dtype=np.float32)
        mesh.uv_layers[uv_name].uv.foreach_get("vector", uvs)
        binormals = corner_binormals(
            triangle_binormals(
                positions.reshape(-1, 3)[loop_vertices[triangles]],
                uvs.reshape(-1, 2)[triangles],
            ),
            triangles,
            loop_count,
        )
    fallback = signs if signs is not None else np.ones(loop_count, dtype=np.float32)
    signs = tangent_signs(
        normals, tangents, binormals, loop_vertices, vertex_count, fallback
    )
    # Blender returns a vertex's one custom normal on its corners only to within its precision, and MikkTSpace gives
    # corners whose normals differ tangents of their own: corners of one vertex that agree share one frame, as the game
    # stores a vertex, and are signed for the frame they share.
    groups = corner_frame_groups(
        loop_vertices, normals, signs, CUSTOM_NORMAL_PRECISION
    )
    normals, tangents = welded_frames(groups, normals, tangents)
    signs = tangent_signs(
        normals, tangents, binormals, loop_vertices, vertex_count, fallback
    )
    if label and (rebuilt_normals or rebuilt_tangents):
        _LOG.warning(
            "%r: %d corners without a normal and %d without a tangent took them from their vertex's other corners "
            "or their normal",
            label,
            rebuilt_normals,
            rebuilt_tangents,
        )
    return normals.astype(np.float32), tangents.astype(np.float32), signs


def refresh_tangent_sign_attributes(
    mesh,
    *,
    uv_name="UVMap",
    sign_name=TANGENT_SIGN_ATTRIBUTE,
    valid_name=TANGENT_SIGN_VALID_ATTRIBUTE,
):
    """Store the tangent sign the export writes on each corner, for the material graphs"""
    attributes = getattr(mesh, "attributes", None)
    uv_layers = getattr(mesh, "uv_layers", None)
    if (
        attributes is None
        or uv_layers is None
        or uv_layers.get(uv_name) is None
        or not len(mesh.loops)
    ):
        return False
    _normals, _tangents, signs = engine_corner_frame(mesh, uv_name)

    for name in (sign_name, valid_name):
        existing = attributes.get(name)
        if existing is not None:
            attributes.remove(existing)

    sign = attributes.new(name=sign_name, type="FLOAT", domain="CORNER")
    sign.data.foreach_set("value", signs)
    valid = attributes.new(name=valid_name, type="FLOAT", domain="CORNER")
    valid.data.foreach_set("value", np.ones(len(mesh.loops), dtype=np.float32))
    return True


def resolve_color_attribute_name(
    names,
    *,
    canonical="Color",
    aliases=("COLOR_0",),
    active_name="",
):
    available = tuple(str(name) for name in names if str(name))
    if canonical in available:
        return canonical
    for alias in aliases:
        if alias in available:
            return alias
    if active_name and active_name in available:
        return active_name
    if len(available) == 1:
        return available[0]
    return ""


def ensure_color_attribute_alias(
    mesh,
    *,
    canonical="Color",
    aliases=("COLOR_0",),
):
    color_attributes = getattr(mesh, "color_attributes", None)
    if color_attributes is None:
        return ""
    names = tuple(getattr(attribute, "name", "") for attribute in color_attributes)
    active = getattr(color_attributes, "active_color", None)
    source_name = resolve_color_attribute_name(
        names,
        canonical=canonical,
        aliases=aliases,
        active_name=getattr(active, "name", ""),
    )
    if not source_name:
        return ""
    if source_name == canonical:
        return source_name

    source = color_attributes.get(source_name)
    if source is None:
        return ""
    existing = color_attributes.get(canonical)
    if existing is not None:
        return canonical
    alias = color_attributes.new(
        name=canonical,
        type=source.data_type,
        domain=source.domain,
    )
    count = len(source.data)
    values = np.empty(count * 4, dtype=np.float32)
    field = "color_srgb" if source.data_type == "BYTE_COLOR" else "color"
    source.data.foreach_get(field, values)
    alias.data.foreach_set(field, values)
    return source_name


def set_constant_float_attribute(mesh, name, value, *, domain="POINT"):
    attributes = getattr(mesh, "attributes", None)
    if attributes is None:
        return False
    attribute = attributes.get(name)
    if attribute is not None and (
        attribute.domain != domain or attribute.data_type != "FLOAT"
    ):
        attributes.remove(attribute)
        attribute = None
    if attribute is None:
        attribute = attributes.new(name=name, type="FLOAT", domain=domain)
    attribute.data.foreach_set(
        "value",
        np.full(len(attribute.data), float(value), dtype=np.float32),
    )
    return True
