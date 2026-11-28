from __future__ import annotations

import bpy

from ...blender.entity.records import (
    appearance_record,
    appearance_rows,
    component_for_object,
    component_objects,
    entity_of,
    entity_record,
    is_mesh_item,
    owner_records,
)
from ...blender.selection import select_objects
from ...core.log import get_logger
from ...entity.domain.document import attach_targets, rig_targets
from ..blender.state import filled_record, load_documents, source_name
from ..runtime.scene_cache import entity_index
from ..runtime.updates import suspended, syncing

_LOG = get_logger(__name__)
NOT_IMPORTED = "+"
# tools.component_owner when the selected component is one of the entity's own.
ENTITY_OWNER = "ENTITY"


def appearance_choices(import_id: str):
    """(value, label, description) for each appearance: the imported ones, then the rest of the entity's table"""
    index = entity_index()
    record = entity_record(index.entity(import_id))
    if record is None:
        return []
    items = []
    imported = set()
    for collection in index.collections(import_id):
        state = appearance_record(collection)
        if state is None or state.removed:
            continue
        imported.add((state.app_depot.casefold(), state.origin or state.app_name))
        items.append((collection.name, state.app_name, ""))
    for row in appearance_rows(record):
        if (row.app_depot.casefold(), row.app_name) in imported:
            continue
        imported.add((row.app_depot.casefold(), row.app_name))
        items.append(
            (
                NOT_IMPORTED + (row.entry_name or row.app_name),
                row.app_name,
                "Imports this appearance",
            )
        )
    return items


def current_entity(context):
    """The panel's entity collection, or None"""
    return entity_index().entity(context.scene.cp77_entity_tools.entity)


def current_collection(context):
    """The panel's appearance collection, or None"""
    appearance = context.scene.cp77_entity_tools.appearance
    collection = (
        bpy.data.collections.get(appearance)
        if not appearance.startswith(NOT_IMPORTED)
        else None
    )
    return (
        collection
        if collection is not None
        and appearance_record(collection) is not None
        and entity_index().entity_of(collection) == current_entity(context)
        else None
    )


def current_owner(context):
    """The collection whose component the panel has selected: the entity's own list, or the appearance's"""
    tools = context.scene.cp77_entity_tools
    collection = current_collection(context)
    if tools.component_owner == ENTITY_OWNER or collection is None:
        return current_entity(context)
    return collection


def selected_component(collection, index: int):
    """The live mesh component at index of an entity or appearance collection, or None"""
    record = owner_records(collection) if collection is not None else None
    if record is None or not record.fields_filled or not 0 <= index < len(record.components):
        return None
    item = record.components[index]
    return None if item.removed or not is_mesh_item(item) else item


def current_component(context):
    """The selected component's owner collection, component and index"""
    tools = context.scene.cp77_entity_tools
    collection = current_owner(context)
    index = (
        tools.entity_component_index
        if collection is not None and appearance_record(collection) is None
        else tools.component_index
    )
    item = selected_component(collection, index)
    return (collection, item, index) if item is not None else (collection, None, -1)


def _fill(collection_property, names) -> None:
    collection_property.clear()
    for name in names:
        collection_property.add().name = name


def refresh_choices(context) -> None:
    """The Attach To, Slot and Deform With choices for the selected component"""
    tools = context.scene.cp77_entity_tools
    collection, item, _index = current_component(context)
    targets, rigs, slots = (), (), ()
    record = owner_records(collection) if collection is not None else None
    if record is not None:
        app, ent = load_documents(collection)
        found = dict(attach_targets(app, ent, source_name(record)))
        entity = entity_record(entity_of(collection))
        for owner in (record, entity):
            for other in owner.components if owner is not None else ():
                if not other.removed and other.name not in found:
                    found[other.name] = ()
        if item is not None:
            found.pop(item.name, None)
            slots = found.get(item.attach_target, ())
        targets = tuple(found)
        rigs = rig_targets(app, ent, source_name(record))
    with suspended():
        _fill(tools.attach_choices, targets)
        _fill(tools.slot_choices, slots)
        _fill(tools.rig_choices, rigs)


def select_component_objects(context) -> None:
    _collection, item, _index = current_component(context)
    if item is None:
        return
    objects = component_objects(item)
    if objects:
        with syncing():
            select_objects(list(objects), context=context)


def follow_active_object(context) -> bool:
    """Point the panel at the component of the active object"""
    obj = getattr(context.view_layer.objects, "active", None)
    found = component_for_object(obj) if obj is not None else None
    if found is None:
        return False
    collection, item = found
    # A component is a mesh the panel edits once its record is filled, which this click may be the first to need.
    record = filled_record(collection)
    if item.removed or not is_mesh_item(item):
        return False
    index = next(i for i, candidate in enumerate(record.components) if candidate == item)
    import_id = entity_record(entity_of(collection)).import_id
    owned_by_entity = appearance_record(collection) is None
    tools = context.scene.cp77_entity_tools
    if (
        tools.entity == import_id
        and (tools.component_owner == ENTITY_OWNER) == owned_by_entity
        and (owned_by_entity or tools.appearance == collection.name)
        and (tools.entity_component_index if owned_by_entity else tools.component_index)
        == index
    ):
        return False
    with suspended():
        tools.entity = import_id
        tools.component_owner = ENTITY_OWNER if owned_by_entity else ""
        if owned_by_entity:
            tools.entity_component_index = index
        else:
            tools.appearance = collection.name
            tools.component_index = index
    refresh_choices(context)
    return True
