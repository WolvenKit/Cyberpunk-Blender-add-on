from __future__ import annotations

import json

from ...blender.entity.records import (
    appearance_record,
    component_edit,
    component_objects,
    entity_of,
    entity_record,
    is_mesh_item,
    owner_records,
    write_component_fields,
)
from ...entity.domain.components import component_edit_from, component_key
from ...entity.domain.document import (
    AppearanceDocument,
    EntityDocument,
    component_name,
)
from ...entity.domain.lights import static_light_settings
from ...entity.model.component_types import LIGHT_COMPONENT_TYPES
from ...entity.model.edits import (
    AppearanceEdit,
    Binding,
    ComponentKey,
    EntityEdit,
    LightEdit,
    ValidationIssue,
)
from ..runtime.documents import source_documents
from ..runtime.scene_cache import entity_index
from .placement import AppearancePlacements, PlacementError


def applied_values(item) -> dict:
    """The values last shown on the component's objects"""
    return {
        "name": item.name,
        "enabled": item.enabled,
        "type_key": item.type_key,
        "mesh_appearance": item.mesh_appearance,
        "attach_target": item.attach_target,
        "attach_slot": item.attach_slot,
        "skin_target": item.skin_target,
    }


def remember_applied(item) -> None:
    item.applied = json.dumps(applied_values(item))


def source_name(record) -> str:
    """The .app appearance a record's components come from, or '' for the entity's own components"""
    return getattr(record, "source_name", "")


def entity_rig(collection):
    """The armature of an entity collection, or of an appearance collection's entity"""
    record = entity_record(entity_of(collection))
    return record.rig if record is not None else None


def load_documents(collection) -> tuple[AppearanceDocument, EntityDocument]:
    """The source .app and .ent of an entity or appearance collection (read-only)"""
    record = entity_record(entity_of(collection))
    if record is None:
        raise ValueError(
            f"'{collection.name}' was not imported by the entity importer; re-import the entity"
        )
    appearance = appearance_record(collection)
    return source_documents(
        appearance.app_path if appearance is not None else "", record.ent_path
    )


def _owners(collection) -> tuple:
    """The records a component of collection can refer to: its own, then its entity's"""
    own = owner_records(collection)
    entity = entity_record(entity_of(collection))
    records = [own] if own is not None else []
    if entity is not None and entity != own:
        records.append(entity)
    return tuple(records)


def named_item(collection, name: str):
    """The live component named name that collection's components can refer to, or None"""
    for record in _owners(collection):
        found = next(
            (
                item
                for item in record.components
                if item.name == name and not item.removed
            ),
            None,
        )
        if found is not None:
            return found
    return None


def _source_pairs(collection, record):
    app, ent = load_documents(collection)
    if appearance_record(collection) is not None:
        return app.components(record.source_name), app.handles
    return ent.components(), ent.handles


def filled_record(collection):
    """The record of an entity or appearance collection, its components' editable fields read from the source on first use"""
    record = owner_records(collection)
    if record is None:
        raise ValueError(
            f"'{collection.name}' was not imported by the entity importer; re-import the entity"
        )
    if record.fields_filled:
        return record
    pairs, handles = _source_pairs(collection, record)
    edits = {}
    for pair in pairs:
        edit = component_edit_from(pair, handles)
        if edit is not None:
            edits.setdefault((edit.key.name, edit.key.cruid), edit)
            edits.setdefault(edit.key.name, edit)
    for item in record.components:
        edit = edits.get((item.key_name, item.key_cruid)) or edits.get(item.key_name)
        if not item.key_name or edit is None:
            continue
        write_component_fields(item, edit, item.mesh_collection_name)
        remember_applied(item)
    record.fields_filled = True
    return record


def _placement_key(item) -> str:
    """The name placements know a component by: its source name, or its own when added in Blender"""
    return item.key_name or item.name


def appearance_placements(collection, record) -> AppearancePlacements:
    """Where the components of an entity or appearance collection sit now, with the bindings the panel gave them"""
    app, ent = load_documents(collection)
    live = [
        item for item in record.components if not item.removed and is_mesh_item(item)
    ]
    keys = {item.name: _placement_key(item) for item in live}
    bindings = {
        keys[item.name]: Binding(
            keys.get(item.attach_target, item.attach_target), item.attach_slot
        )
        if item.attach_target
        else None
        for item in live
    }

    return AppearancePlacements(
        lambda name: named_item(collection, name),
        app,
        ent,
        source_name(record),
        entity_rig(collection),
        {keys[item.name]: item.name for item in live},
        bindings,
        {keys[item.name] for item in live if item.skin_target},
    )


def _light_settings(obj) -> tuple[tuple[str, object], ...]:
    """The game settings a light object holds"""
    return tuple(
        (key, obj[key].to_list() if hasattr(obj[key], "to_list") else obj[key])
        for key in static_light_settings({})
        if key in obj
    )


def _light_edits(collection, record, placements, issues) -> tuple[LightEdit, ...]:
    pairs, _handles = _source_pairs(collection, record)
    lights = {
        item.key_name: item.obj
        for item in record.components
        if item.obj is not None and item.obj.type == "LIGHT"
    }
    edits = []
    for pair in pairs:
        if pair.listed.get("$type") not in LIGHT_COMPONENT_TYPES:
            continue
        name = component_name(pair.listed)
        light = lights.get(name)
        if light is None:
            continue
        try:
            placement = placements.placement(name)
        except PlacementError as error:
            issues.append(ValidationIssue(_label(collection), name, str(error)))
            continue
        edits.append(
            LightEdit(component_key(pair.listed), _light_settings(light), placement)
        )
    return tuple(edits)


def _label(collection) -> str:
    appearance = appearance_record(collection)
    return appearance.app_name if appearance is not None else ""


def component_edits(collection):
    """(component edits, removed keys, light edits, issues) of an entity or appearance collection"""
    record = filled_record(collection)
    placements = appearance_placements(collection, record)
    edits, removed, issues = [], set(), []
    label = _label(collection)
    for item in record.components:
        if not is_mesh_item(item):
            continue
        if item.removed:
            if item.key_name:
                removed.add(ComponentKey(item.key_name, item.key_cruid))
            continue
        if not component_objects(item):
            issues.append(
                ValidationIssue(label, item.name, f"{item.name} has no objects")
            )
            continue
        try:
            placement = placements.placement(_placement_key(item))
        except PlacementError as error:
            issues.append(ValidationIssue(label, item.name, str(error)))
            continue
        edits.append(component_edit(item, placement))
    lights = _light_edits(collection, record, placements, issues)
    return tuple(edits), frozenset(removed), lights, tuple(issues)


def appearance_edit(collection) -> tuple[AppearanceEdit, tuple[ValidationIssue, ...]]:
    record = filled_record(collection)
    edits, removed, lights, issues = component_edits(collection)
    return (
        AppearanceEdit(
            record.app_name,
            record.source_name,
            record.entry_name,
            edits,
            removed,
            lights,
            app_path=record.app_path,
            app_depot=record.app_depot,
        ),
        issues,
    )


def entity_edit(import_id: str) -> tuple[EntityEdit, tuple[ValidationIssue, ...]]:
    entity = entity_index().entity(import_id)
    if entity is None:
        raise ValueError("The entity is no longer in the scene")
    record = entity_record(entity)
    states = [
        (member.collection, filled_record(member.collection))
        for member in record.members
        if member.collection is not None
    ]
    live = {(state.app_depot, state.app_name) for _collection, state in states if not state.removed}
    # An imported appearance that was removed or renamed leaves the export, unless another appearance of its .app now
    # has its name (it was imported again); duplicates were never in the source and need no removal.
    removed = {
        (state.app_depot, state.origin)
        for _collection, state in states
        if state.origin
        and (state.removed or state.app_name != state.origin)
        and (state.app_depot, state.origin) not in live
    }
    appearances, issues = [], []
    for collection, state in states:
        if state.removed:
            continue
        edit, found = appearance_edit(collection)
        appearances.append(edit)
        issues.extend(found)
    components, removed_components, lights, found = component_edits(entity)
    issues.extend(found)
    return (
        EntityEdit(
            ent_path=record.ent_path,
            appearances=tuple(appearances),
            removed_appearances=frozenset(removed),
            default_appearance=record.default_appearance,
            components=components,
            removed_components=removed_components,
            lights=lights,
        ),
        tuple(issues),
    )
