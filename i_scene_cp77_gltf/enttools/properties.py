from __future__ import annotations

import zlib

from bpy.props import (
    CollectionProperty,
    EnumProperty,
    IntProperty,
    StringProperty,
)
from bpy.types import PropertyGroup

from .handlers.property_updates import tools_changed
from .runtime.scene_cache import entity_index
from .runtime.updates import updates_suspended
from .services.selection import appearance_choices


def _tools_changed(field):
    def update(self, context):
        if updates_suspended():
            return
        tools_changed(context, field)

    return update


_ITEM_CACHE: dict[str, tuple] = {}


def _cached_items(owner, key, items):
    """Dynamic enum items, each numbered from its identifier"""
    numbered = tuple(
        (
            identifier,
            label,
            description,
            "NONE",
            zlib.crc32(identifier.encode("utf-8")) & 0x7FFFFFFF,
        )
        for identifier, label, description in items
    )
    stored = owner.get(key, 0)
    if not any(item[4] == stored for item in numbered):
        numbered = (("__NONE__", "None", "", "NONE", stored), *numbered)
    # Blender keeps no reference to dynamic enum strings; holding them here keeps them alive.
    _ITEM_CACHE[key] = numbered
    return numbered


def _entity_items(self, context):
    return _cached_items(
        self,
        "entity",
        ((ref.import_id, ref.label, ref.ent_path) for ref in entity_index().entities),
    )


def _appearance_items(self, context):
    return _cached_items(self, "appearance", appearance_choices(self.entity))


class CP77EntityChoice(PropertyGroup):
    name: StringProperty()


class CP77EntityIssue(PropertyGroup):
    appearance: StringProperty()
    component: StringProperty()
    message: StringProperty()


class CP77EntityToolsState(PropertyGroup):
    entity: EnumProperty(
        name="Entity", items=_entity_items, update=_tools_changed("entity")
    )
    appearance: EnumProperty(
        name="Appearance", items=_appearance_items, update=_tools_changed("appearance")
    )
    component_index: IntProperty(
        name="Component", default=0, min=0, update=_tools_changed("component_index")
    )
    entity_component_index: IntProperty(
        name="Entity Component",
        default=0,
        min=0,
        update=_tools_changed("entity_component_index"),
    )
    # "ENTITY" while the selected component is one of the entity's own.
    component_owner: StringProperty(options={"HIDDEN"})
    issues: CollectionProperty(type=CP77EntityIssue)
    issue_index: IntProperty(default=0, min=0, update=_tools_changed("issue_index"))
    attach_choices: CollectionProperty(type=CP77EntityChoice)
    slot_choices: CollectionProperty(type=CP77EntityChoice)
    rig_choices: CollectionProperty(type=CP77EntityChoice)
    choices_key: StringProperty(options={"HIDDEN"})


ENTITY_PROPERTY_CLASSES = (
    CP77EntityChoice,
    CP77EntityIssue,
    CP77EntityToolsState,
)
