from __future__ import annotations

from ...bartmoss.matrix import flatten_matrix
from ...blender.entity.records import (
    entity_record,
    owner_records,
    quiet_records,
    write_rig_parts,
)
from ...blender.mesh import export_signature
from ...blender.mesh_source import IMPORT_SIGNATURE_KEY
from ...entity.domain.components import component_key
from .policy import is_component_enabled


def fingerprint_meshes(objects, mesh_cache=None) -> None:
    """Store each mesh object's edit fingerprint as imported"""
    # Objects sharing a mesh (and the same slots) share one fingerprint, computed once.
    mesh_cache = {} if mesh_cache is None else mesh_cache
    signatures = {}
    for obj in objects:
        if obj.type != "MESH":
            continue
        key = (
            obj.data.as_pointer(),
            tuple(
                slot.material.as_pointer() if slot.material else 0
                for slot in obj.material_slots
            ),
        )
        if key not in signatures:
            signatures[key] = export_signature(obj, mesh_cache=mesh_cache)
        obj[IMPORT_SIGNATURE_KEY] = signatures[key]


def record_entity(
    collection, *, ent_path, ent_depot, import_id, default_appearance, rows
) -> None:
    """Make collection the entity: its source, import id, default appearance and appearance table"""
    with quiet_records():
        record = collection.cp77_entity
        record.ent_path = ent_path
        record.ent_depot = ent_depot
        record.import_id = import_id
        record.default_appearance = default_appearance
        for row in rows:
            item = record.appearances.add()
            item.entry_name = row.entry_name
            item.app_name = row.app_name
            item.app_path = row.app_path
            item.app_depot = row.app_depot


def record_appearance(collection, *, entry_name, app_name, app_path, app_depot) -> None:
    """Make collection an appearance: its entry and .app names and its own .app"""
    with quiet_records():
        record = collection.cp77_appearance
        record.entry_name = entry_name
        record.app_name = app_name
        record.app_path = app_path
        record.app_depot = app_depot
        record.source_name = app_name
        record.origin = app_name


def add_member(entity_collection, appearance_collection) -> None:
    with quiet_records():
        entity_record(entity_collection).members.add().collection = appearance_collection


def record_shown(entity_collection, appearance_collection) -> None:
    """The appearance the entity's armature carries the parts of"""
    with quiet_records():
        entity_record(entity_collection).shown = appearance_collection


def record_rig(entity_collection, rig) -> None:
    with quiet_records():
        entity_record(entity_collection).rig = rig


def record_rig_parts(collection, parts) -> None:
    """The rig parts of an entity or appearance, in merge order"""
    with quiet_records():
        write_rig_parts(owner_records(collection), parts)


def record_component(
    owner,
    component,
    *,
    mesh_collection=None,
    obj=None,
    frame=None,
    skin_attachment=None,
    skin_root_bone="",
) -> None:
    """Link an imported component to what shows it, with where the import placed it, on its owner's record"""
    record = owner_records(owner)
    if record is None:
        return
    key = component_key(component)
    with quiet_records():
        item = record.components.add()
        item.key_name = key.name
        item.key_cruid = key.cruid
        item.name = key.name
        item.enabled = is_component_enabled(component)
        item.mesh_collection = mesh_collection
        item.mesh_collection_name = mesh_collection.name if mesh_collection else ""
        item.obj = obj
        if frame is not None:
            item.frame = flatten_matrix(frame).tolist()
            item.placed = True
        if skin_attachment is not None:
            item.skin_attachment = flatten_matrix(skin_attachment).tolist()
            item.has_skin_attachment = True
        item.skin_root_bone = skin_root_bone or ""
