from __future__ import annotations

import os

import bpy

from ...blender.collections import remap_copied_object_references
from ...blender.entity.records import (
    appearance_record,
    appearance_rows,
    component_mesh_path,
    component_objects,
    entity_of,
    entity_record,
    quiet_records,
    rig_parts,
    write_rig_parts,
)
from ...blender.identity import rna_identity
from ...blender.import_hooks import after_import, before_import
from ...blender.light_channels import relink_entity_lights
from ...blender.operator_results import OperationResult
from ...blender.transactions import (
    track_collection_state,
    track_created_datablock,
    track_mutation,
    transactional,
)
from ...entity.model.records import entry_prefix, find_appearance
from ...importers.entity.execution import import_entity
from ...importers.entity.options import EntityImportRequest
from ...importers.entity.rigs import reconcile_entity_rig
from ..blender import mesh_appearance
from ..blender.scene import holds_imported_lights
from ..blender.state import filled_record, load_documents, remember_applied
from ..runtime.scene_cache import clear_entity_caches, entity_index
from ..runtime.updates import suspended
from .components import shared_mesh_objects, track_item, write_values

_STATE_FIELDS = (
    "key_name",
    "key_cruid",
    "template_name",
    "template_cruid",
    "name",
    "enabled",
    "type_key",
    "mesh",
    "base_mesh",
    "mesh_appearance",
    "chunk_mask",
    "attach_target",
    "attach_slot",
    "skin_target",
    "removed",
    "applied",
    "frame",
    "placed",
    "skin_attachment",
    "has_skin_attachment",
    "skin_root_bone",
)
# The records travel with their collections, never by copying them as custom properties.
_RECORD_KEYS = frozenset({"cp77_entity", "cp77_appearance"})


def _members(collection) -> tuple:
    """The appearance collections of collection's entity"""
    record = entity_record(entity_of(collection))
    if record is None:
        return (collection,)
    return tuple(
        member.collection for member in record.members if member.collection is not None
    )


def _states(collection):
    return [(other, filled_record(other)) for other in _members(collection)]


def _name_taken(collection, name: str) -> bool:
    """Whether another appearance of the entity, in the scene or in its .app, already has name"""
    if any(
        state.app_name == name and not state.removed
        for _other, state in _states(collection)
    ):
        return True
    app, _ent = load_documents(collection)
    origins = {
        state.origin
        for _other, state in _states(collection)
        if state.origin and state.app_name != state.origin
    }
    return name in app.appearance_names() and name not in origins


def _ent_stem(ent_path: str) -> str:
    name = os.path.basename(ent_path)
    return name[: -len(".ent.json")] if name.casefold().endswith(".ent.json") else name


def copied_entry_name(collection, name: str) -> str:
    """The entry name of a new appearance named name: what the entity's entries put before their appearance names"""
    record = entity_record(entity_of(collection))
    return entry_prefix(appearance_rows(record), _ent_stem(record.ent_path)) + name


def is_default(collection) -> bool:
    """Whether collection is the appearance the entity's default names"""
    state = appearance_record(collection)
    entity = entity_record(entity_index().entity_of(collection))
    return (
        state is not None
        and entity is not None
        and bool(state.entry_name)
        and state.entry_name == entity.default_appearance
    )


def _track_record(record_of, label_key, keys) -> None:
    record = record_of()
    previous = {key: getattr(record, key) for key in keys}

    def restore():
        with quiet_records():
            target = record_of()
            for key, value in previous.items():
                setattr(target, key, value)

    track_mutation(
        ("enttools-appearance", label_key, tuple(keys)),
        restore,
        label="Entity appearance",
    )


def _track_state(collection, keys) -> None:
    _track_record(
        lambda: appearance_record(collection), rna_identity(collection), keys
    )


def select_appearance(context, collection) -> None:
    """Point the panel at collection's entity and appearance"""
    tools = context.scene.cp77_entity_tools
    with suspended():
        tools.entity = entity_record(entity_of(collection)).import_id
        tools.appearance = collection.name


def _show_only(target, collections) -> None:
    for collection in collections:
        track_collection_state(collection, label="Entity appearance visibility")
        visible = collection == target
        collection.hide_viewport = not visible
        collection.hide_render = not visible


def _member_named(members, name: str, row):
    """The live appearance collection the name means: by appearance or entry name, else the table row's"""
    key = name.casefold()
    for collection in members:
        state = appearance_record(collection)
        if state is None or state.removed:
            continue
        if state.app_name.casefold() == key or (
            state.entry_name and state.entry_name.casefold() == key
        ):
            return collection
    if row is None:
        return None
    return next(
        (
            collection
            for collection in members
            if (state := appearance_record(collection)) is not None
            and not state.removed
            and state.origin == row.app_name
            and state.app_depot.casefold() == row.app_depot.casefold()
        ),
        None,
    )


@transactional("Switch entity appearance")
def switch_appearance(context, import_id: str, appearance: str) -> OperationResult:
    index = entity_index()
    entity = index.entity(import_id)
    if entity is None:
        return OperationResult.cancelled("The entity is no longer in the scene")
    record = entity_record(entity)
    row = find_appearance(appearance_rows(record), appearance)
    target = _member_named(index.collections(import_id), appearance, row)
    if target is None:
        if row is None:
            return OperationResult.cancelled(
                f'"{appearance}" isn\'t an appearance of this entity'
            )
        imported = []
        before = before_import(context.scene)
        result = import_entity(
            EntityImportRequest(
                with_materials=True,
                filepath=record.ent_path,
                appearances=(row.entry_name or row.app_name,),
                include_animations=False,
                # An entity imported with its lights switches to an appearance with its lights; channels follow them.
                include_lights=holds_imported_lights((entity,)),
                existing_rig=record.rig,
                parent_collection_name=entity.name,
                imported_collections_out=imported,
                import_id=import_id,
                transactional=False,
            )
        )
        if not result.ok or not imported:
            return OperationResult.cancelled(
                "Appearance import failed: "
                + "; ".join(result.failures or result.warnings)
            )
        after_import(context.scene, before)
        target = imported[-1]
        clear_entity_caches()
    else:
        # Its import linked the entity's own lights over another appearance's receivers.
        relink_entity_lights(entity, target)
    try:
        reconcile_entity_rig(entity, target)
    except Exception as error:
        return OperationResult.cancelled(
            f"Appearance rig update failed: {error}", error=error
        )
    with quiet_records():
        record.shown = target
    _show_only(target, entity_index().collections(import_id))
    select_appearance(context, target)
    return OperationResult.finished(f"Showing {appearance_record(target).app_name}.")


def _copy_tree(source, parent, object_map, copied_collections):
    copy = track_created_datablock("collections", bpy.data.collections.new(source.name))
    for key in source.keys():
        if key not in _RECORD_KEYS:
            copy[key] = source[key]
    track_collection_state(parent, label="Entity appearance")
    parent.children.link(copy)
    copied_collections[source.as_pointer()] = copy
    for obj in source.objects:
        duplicate = object_map.get(obj)
        if duplicate is None:
            duplicate = track_created_datablock("objects", obj.copy())
            object_map[obj] = duplicate
        copy.objects.link(duplicate)
    for child in source.children:
        _copy_tree(child, copy, object_map, copied_collections)
    return copy


def _forget_member(entity, copy):
    def forget():
        record = entity_record(entity)
        if record is None:
            return
        with quiet_records():
            for index in range(len(record.members) - 1, -1, -1):
                if record.members[index].collection in (None, copy):
                    record.members.remove(index)

    return forget


@transactional("Duplicate entity appearance")
def duplicate_appearance(
    context, collection, new_name: str, entry_name: str
) -> OperationResult:
    state = filled_record(collection)
    new_name = new_name.strip()
    if not new_name:
        return OperationResult.cancelled("An appearance needs a name")
    if _name_taken(collection, new_name):
        return OperationResult.cancelled(
            f'An appearance named "{new_name}" already exists'
        )
    entity = entity_of(collection)
    object_map = {}
    copied_collections = {}
    copy = _copy_tree(collection, entity, object_map, copied_collections)
    copy.name = (
        f"{collection.name.rsplit(state.app_name, 1)[0]}{new_name}"
        if state.app_name in collection.name
        else new_name
    )
    remap_copied_object_references(list(object_map.values()), object_map)
    with quiet_records():
        target = copy.cp77_appearance
        target.entry_name = entry_name.strip() or copied_entry_name(collection, new_name)
        target.app_name = new_name
        target.app_path = state.app_path
        target.app_depot = state.app_depot
        target.source_name = state.source_name
        target.origin = ""
        target.removed = False
        write_rig_parts(target, rig_parts(state))
        for item in state.components:
            duplicate = target.components.add()
            for field in _STATE_FIELDS:
                setattr(duplicate, field, getattr(item, field))
            holder = (
                copied_collections.get(item.mesh_collection.as_pointer())
                if item.mesh_collection
                else None
            )
            duplicate.mesh_collection = holder
            duplicate.mesh_collection_name = holder.name if holder is not None else ""
            duplicate.obj = object_map.get(item.obj) if item.obj is not None else None
            # A mesh renamed before the copy keeps its new file in the copy, with the original as its base.
            mesh = component_mesh_path(item)
            if mesh != item.mesh:
                duplicate.mesh = mesh
                duplicate.base_mesh = item.base_mesh or item.mesh
        target.fields_filled = True
        entity_record(entity).members.add().collection = copy
    track_mutation(
        ("enttools-member", rna_identity(copy)),
        _forget_member(entity, copy),
        label="Entity appearance",
    )
    clear_entity_caches()
    _show_only(copy, _members(collection))
    # The copy shows, so the rig parts added next are its own.
    with quiet_records():
        entity_record(entity).shown = copy
    select_appearance(context, copy)
    return OperationResult.finished(f"Duplicated {state.app_name} as {new_name}.")


@transactional("Rename entity appearance")
def rename_appearance(
    collection, new_name: str, entry_name: str = ""
) -> OperationResult:
    state = filled_record(collection)
    new_name = new_name.strip()
    if not new_name:
        return OperationResult.cancelled("An appearance needs a name")
    if new_name != state.app_name and _name_taken(collection, new_name):
        return OperationResult.cancelled(
            f'An appearance named "{new_name}" already exists'
        )
    _track_state(collection, ("app_name", "entry_name"))
    with quiet_records():
        state.app_name = new_name
        if entry_name.strip():
            state.entry_name = entry_name.strip()
    return OperationResult.finished(f"Renamed the appearance to {new_name}.")


@transactional("Remove entity appearance")
def remove_appearance(collection) -> OperationResult:
    state = filled_record(collection)
    if is_default(collection):
        return OperationResult.cancelled("Make another appearance the default first")
    _track_state(collection, ("removed",))
    with quiet_records():
        state.removed = True
    track_collection_state(collection, label="Entity appearance visibility")
    collection.hide_viewport = True
    collection.hide_render = True
    return OperationResult.finished(f"Removed the appearance {state.app_name}.")


@transactional("Make entity appearance default")
def make_default(collection) -> OperationResult:
    state = filled_record(collection)
    entity = entity_of(collection)
    if not state.entry_name:
        _track_state(collection, ("entry_name",))
        with quiet_records():
            state.entry_name = copied_entry_name(collection, state.app_name)
    _track_record(
        lambda: entity_record(entity), rna_identity(entity), ("default_appearance",)
    )
    with quiet_records():
        entity_record(entity).default_appearance = state.entry_name
    return OperationResult.finished(f"{state.app_name} is the default appearance.")


@transactional("New mesh appearance")
def new_mesh_appearance(collection, index: int, name: str) -> OperationResult:
    item = filled_record(collection).components[index]
    objects = component_objects(item)
    name = name.strip()
    names = mesh_appearance.mesh_appearance_names(objects)
    if not name:
        return OperationResult.cancelled("A mesh appearance needs a name")
    if name in names:
        return OperationResult.cancelled(
            f'The mesh already has an appearance named "{name}"'
        )
    mesh_appearance.add_mesh_appearance(
        shared_mesh_objects(objects), name, item.mesh_appearance
    )
    track_item(collection, index)
    write_values(item, {"mesh_appearance": name})
    mesh_appearance.apply_mesh_appearance(objects, name)
    remember_applied(item)
    clear_entity_caches()
    return OperationResult.finished(f"Added the mesh appearance {name}.")


@transactional("Remove mesh appearance")
def remove_mesh_appearance(collection, index: int, name: str) -> OperationResult:
    item = filled_record(collection).components[index]
    if name == item.mesh_appearance:
        return OperationResult.cancelled("Choose another mesh appearance first")
    objects = component_objects(item)
    mesh_appearance.remove_mesh_appearance(shared_mesh_objects(objects), name)
    clear_entity_caches()
    return OperationResult.finished(f"Removed the mesh appearance {name}.")
