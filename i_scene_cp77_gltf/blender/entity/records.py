from __future__ import annotations

from contextlib import contextmanager

import bpy
from bpy.props import (
    BoolProperty,
    CollectionProperty,
    EnumProperty,
    FloatVectorProperty,
    PointerProperty,
    StringProperty,
)
from bpy.types import PropertyGroup

from ...entity.domain.chunks import FULL_MASK, mask_text, parse_mask
from ...entity.model.component_types import MESH_TYPES, TYPE_LABELS
from ...entity.model.edits import Binding, ComponentEdit, ComponentKey, Placement
from ...entity.model.records import AppearanceRow, RigPart
from ..collections import collection_parent_map
from ..mesh_appearances import MESH_APPEARANCE_KEY, shown_appearance

TYPE_ITEMS = tuple((key, TYPE_LABELS[key], MESH_TYPES[key]) for key in MESH_TYPES)
IDENTITY = tuple(float(row == column) for row in range(4) for column in range(4))
# The entity tools' update callbacks, set while they are registered: (context, component item, field) and
# (context, entity record).
_LISTENERS = {"field": None, "rig": None}
# While above zero, writes to records call no listener: the importer fills records this way.
_QUIET = [0]


def set_record_listeners(*, field_changed=None, rig_changed=None) -> None:
    """Route component field and entity rig updates to the entity tools; None stops routing them"""
    _LISTENERS["field"] = field_changed
    _LISTENERS["rig"] = rig_changed


@contextmanager
def quiet_records():
    """Write records without calling the entity tools' update listeners"""
    _QUIET[0] += 1
    try:
        yield
    finally:
        _QUIET[0] -= 1


def _field_update(field):
    def update(self, context):
        listener = _LISTENERS["field"]
        if listener is not None and not _QUIET[0]:
            listener(context, self, field)

    return update


def _rig_update(self, context):
    listener = _LISTENERS["rig"]
    if listener is not None and not _QUIET[0]:
        listener(context, self)


def _get_mesh_appearance(self) -> str:
    return shown_appearance(self.mesh_collection)


def _set_mesh_appearance(self, value) -> None:
    if self.mesh_collection is not None:
        self.mesh_collection[MESH_APPEARANCE_KEY] = value


def _is_armature(_self, obj) -> bool:
    return obj.type == "ARMATURE"


class CP77EntityComponent(PropertyGroup):
    key_name: StringProperty(options={"HIDDEN"})
    key_cruid: StringProperty(options={"HIDDEN"})
    template_name: StringProperty(options={"HIDDEN"})
    template_cruid: StringProperty(options={"HIDDEN"})
    mesh_collection_name: StringProperty(options={"HIDDEN"})
    applied: StringProperty(options={"HIDDEN"})
    removed: BoolProperty(options={"HIDDEN"})
    name: StringProperty(
        name="Name",
        description="The component's name in the appearance (name)",
        update=_field_update("name"),
    )
    enabled: BoolProperty(
        name="Enabled",
        default=True,
        description="isEnabled",
        update=_field_update("enabled"),
    )
    type_key: EnumProperty(name="Type", items=TYPE_ITEMS, update=_field_update("type_key"))
    mesh: StringProperty(options={"HIDDEN"})
    base_mesh: StringProperty(
        name="Base Mesh",
        description="The game mesh this mesh is exported over (a copy of it is made under the new name)",
    )
    # The component's mesh appearance is its mesh collection's: one value, which the mesh tools show too.
    mesh_appearance: StringProperty(
        name="Mesh Appearance",
        description="meshAppearance",
        get=_get_mesh_appearance,
        set=_set_mesh_appearance,
        update=_field_update("mesh_appearance"),
    )
    chunk_mask: StringProperty(options={"HIDDEN"})
    attach_target: StringProperty(
        name="Attach To",
        description="parentTransform bindName",
        update=_field_update("attach"),
    )
    attach_slot: StringProperty(
        name="Slot",
        description="parentTransform slotName",
        update=_field_update("attach"),
    )
    skin_target: StringProperty(
        name="Deform With",
        description="skinning bindName",
        update=_field_update("skin"),
    )
    mesh_collection: PointerProperty(type=bpy.types.Collection, name="Mesh")
    obj: PointerProperty(type=bpy.types.Object, name="Object")
    frame: FloatVectorProperty(size=16, default=IDENTITY, options={"HIDDEN"})
    placed: BoolProperty(options={"HIDDEN"})
    skin_attachment: FloatVectorProperty(size=16, default=IDENTITY, options={"HIDDEN"})
    has_skin_attachment: BoolProperty(options={"HIDDEN"})
    skin_root_bone: StringProperty(options={"HIDDEN"})


class CP77EntityRigPart(PropertyGroup):
    component: StringProperty()
    source_path: StringProperty()
    path: StringProperty()
    feeds: StringProperty()
    added: BoolProperty()
    removed: BoolProperty()


class CP77EntityAppearanceRow(PropertyGroup):
    entry_name: StringProperty()
    app_name: StringProperty()
    app_path: StringProperty()
    app_depot: StringProperty()


class CP77EntityMember(PropertyGroup):
    collection: PointerProperty(type=bpy.types.Collection)


class CP77EntityRecord(PropertyGroup):
    ent_path: StringProperty(options={"HIDDEN"})
    ent_depot: StringProperty(options={"HIDDEN"})
    import_id: StringProperty(options={"HIDDEN"})
    default_appearance: StringProperty(options={"HIDDEN"})
    rig: PointerProperty(
        type=bpy.types.Object,
        name="Rig",
        description="The armature the entity's components deform with and hang from",
        poll=_is_armature,
        update=_rig_update,
    )
    shown: PointerProperty(type=bpy.types.Collection, options={"HIDDEN"})
    appearances: CollectionProperty(type=CP77EntityAppearanceRow)
    members: CollectionProperty(type=CP77EntityMember)
    rig_parts: CollectionProperty(type=CP77EntityRigPart)
    components: CollectionProperty(type=CP77EntityComponent)
    fields_filled: BoolProperty(options={"HIDDEN"})


class CP77AppearanceRecord(PropertyGroup):
    entry_name: StringProperty(
        name="Entry Name", description="The entity's appearance entry name (name)"
    )
    app_name: StringProperty(name="Appearance")
    app_path: StringProperty(options={"HIDDEN"})
    app_depot: StringProperty(options={"HIDDEN"})
    source_name: StringProperty(options={"HIDDEN"})
    origin: StringProperty(options={"HIDDEN"})
    removed: BoolProperty(options={"HIDDEN"})
    rig_parts: CollectionProperty(type=CP77EntityRigPart)
    components: CollectionProperty(type=CP77EntityComponent)
    fields_filled: BoolProperty(options={"HIDDEN"})


RECORD_CLASSES = (
    CP77EntityComponent,
    CP77EntityRigPart,
    CP77EntityAppearanceRow,
    CP77EntityMember,
    CP77EntityRecord,
    CP77AppearanceRecord,
)


def entity_record(collection) -> CP77EntityRecord | None:
    """The entity record of an entity collection, else None"""
    if collection is None:
        return None
    record = collection.cp77_entity
    return record if record.ent_path else None


def appearance_record(collection) -> CP77AppearanceRecord | None:
    """The appearance record of an appearance collection, else None"""
    if collection is None:
        return None
    record = collection.cp77_appearance
    return record if record.app_name else None


def owner_records(collection) -> CP77EntityRecord | CP77AppearanceRecord | None:
    """The record of an entity or appearance collection, which owns the components in it"""
    return entity_record(collection) or appearance_record(collection)


def entity_collections() -> tuple:
    """Every entity collection, in the file's collection order"""
    return tuple(
        collection for collection in bpy.data.collections if collection.cp77_entity.ent_path
    )


def entity_for_rig(armature):
    """The entity collection whose rig is armature, or None"""
    if armature is None:
        return None
    return next(
        (
            collection
            for collection in entity_collections()
            if collection.cp77_entity.rig == armature
        ),
        None,
    )


def entity_source_path(collection) -> str:
    """The source .ent of an entity collection or of an appearance collection's entity, or ''"""
    record = entity_record(entity_of(collection))
    return record.ent_path if record is not None else ""


def entity_depot_path(collection) -> str:
    """The .ent depot path of an entity collection or of an appearance collection's entity, or ''"""
    record = entity_record(entity_of(collection))
    return record.ent_depot if record is not None else ""


def appearance_name_of(collection) -> str:
    """The .app appearance an appearance collection shows, or ''"""
    record = appearance_record(collection)
    return record.app_name if record is not None else ""


def component_name_of(obj) -> str:
    """The name of the imported component obj shows, or ''"""
    found = component_for_object(obj)
    return found[1].name if found is not None else ""


def component_enabled_of(obj) -> bool:
    """Whether the component obj shows is enabled: a light keeps the state it renders with"""
    if obj.type == "LIGHT":
        return bool(obj.get("cp77_component_enabled", True))
    found = component_for_object(obj)
    return found[1].enabled if found is not None else True


def entity_of(collection):
    """The entity collection itself, or the entity whose appearances include the collection"""
    if collection is None:
        return None
    if entity_record(collection) is not None:
        return collection
    for entity in entity_collections():
        if any(member.collection == collection for member in entity.cp77_entity.members):
            return entity
    return None


def _owners_above(collections):
    """Each entity or appearance collection at or above collections, nearest first, with the path that reached it"""
    parents = collection_parent_map()
    pending = [(collection, (collection,)) for collection in collections]
    seen = set()
    while pending:
        collection, path = pending.pop(0)
        pointer = collection.as_pointer()
        if pointer in seen:
            continue
        seen.add(pointer)
        record = owner_records(collection)
        if record is not None:
            yield collection, record, path
        pending.extend(
            (parent, (*path, parent)) for parent in parents.get(pointer, ())
        )


def component_for_collection(mesh_collection):
    """(owner collection, component record) of the component a mesh collection shows, else None"""
    if mesh_collection is None:
        return None
    for owner, record, _path in _owners_above((mesh_collection,)):
        for item in record.components:
            if item.mesh_collection == mesh_collection:
                return owner, item
    return None


def component_for_object(obj):
    """(owner collection, component record) of the component obj belongs to, else None"""
    if obj is None:
        return None
    lineage = []
    current = obj
    while current is not None:
        lineage.append(current)
        current = current.parent
    for owner, record, path in _owners_above(tuple(obj.users_collection)):
        for item in record.components:
            if item.mesh_collection is not None and item.mesh_collection in path:
                return owner, item
            if item.obj is not None and item.obj in lineage:
                return owner, item
    return None


def component_objects(item) -> tuple:
    """The objects showing a component: its mesh collection's, or its light or widget object with its children"""
    if item.mesh_collection is not None:
        return tuple(item.mesh_collection.all_objects)
    if item.obj is not None:
        return (item.obj, *item.obj.children_recursive)
    return ()


def is_mesh_item(item) -> bool:
    """Whether a component record is a mesh component the panel edits: filled from its source's, or added in Blender"""
    # Occluders, proxies and others the panel doesn't edit keep a link but never a mesh path, and export as imported.
    return bool(item.mesh)


def rig_parts(record) -> tuple[RigPart, ...]:
    return tuple(
        RigPart(
            part.component,
            part.source_path,
            part.path,
            part.feeds,
            part.added,
            part.removed,
        )
        for part in record.rig_parts
    )


def write_rig_parts(record, parts) -> None:
    record.rig_parts.clear()
    for part in parts:
        item = record.rig_parts.add()
        item.component = part.component
        item.source_path = part.source_path
        item.path = part.path
        item.feeds = part.feeds
        item.added = part.added
        item.removed = part.removed


def appearance_rows(record) -> tuple[AppearanceRow, ...]:
    return tuple(
        AppearanceRow(row.entry_name, row.app_name, row.app_path, row.app_depot)
        for row in record.appearances
    )


def component_mesh_path(item) -> str:
    """The mesh path the component exports with: a renamed mesh collection names a new .mesh"""
    collection = item.mesh_collection
    if (
        collection is None
        or not item.mesh_collection_name
        or collection.name == item.mesh_collection_name
    ):
        return item.mesh
    folder = item.mesh.rsplit("\\", 1)[0] if "\\" in item.mesh else ""
    return f"{folder}\\{collection.name}.mesh" if folder else f"{collection.name}.mesh"


def component_edit(item, placement: Placement | None = None) -> ComponentEdit:
    """A component's editable fields as the export writes them"""
    return ComponentEdit(
        key=ComponentKey(item.key_name, item.key_cruid) if item.key_name else None,
        template=ComponentKey(item.template_name, item.template_cruid)
        if item.template_name
        else None,
        name=item.name,
        enabled=item.enabled,
        type_key=item.type_key,
        mesh=component_mesh_path(item),
        mesh_appearance=item.mesh_appearance,
        chunk_mask=parse_mask(item.chunk_mask) if item.chunk_mask else FULL_MASK,
        attach=Binding(item.attach_target, item.attach_slot)
        if item.attach_target
        else None,
        skin=item.skin_target,
        placement=placement,
    )


def write_component_fields(item, edit: ComponentEdit, collection_name: str) -> None:
    """Fill a component's editable fields from its source values"""
    with quiet_records():
        item.key_name = edit.key.name if edit.key else ""
        item.key_cruid = edit.key.cruid if edit.key else ""
        item.name = edit.name
        item.enabled = edit.enabled
        item.type_key = edit.type_key
        item.mesh = edit.mesh
        # A mesh collection showing an appearance keeps it: the Mesh panel may have changed it since the import.
        if (
            item.mesh_collection is not None
            and MESH_APPEARANCE_KEY not in item.mesh_collection
        ):
            item.mesh_appearance = edit.mesh_appearance
        item.chunk_mask = mask_text(edit.chunk_mask)
        item.attach_target = edit.attach.target if edit.attach else ""
        item.attach_slot = edit.attach.slot if edit.attach else ""
        item.skin_target = edit.skin
        item.mesh_collection_name = collection_name
