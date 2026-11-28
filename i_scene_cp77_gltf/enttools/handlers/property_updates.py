from ...blender.entity.records import (
    appearance_record,
    component_objects,
    owner_records,
)
from ...core.log import get_logger
from ...core.notifications import show_message
from ...importers.entity.rigs import reconcile_entity_rig
from ..blender.state import filled_record
from ..runtime.scene_cache import entity_index
from ..runtime.updates import suspended
from ..services.appearances import switch_appearance
from ..services.components import apply_field
from ..services.selection import (
    ENTITY_OWNER,
    NOT_IMPORTED,
    appearance_choices,
    current_collection,
    refresh_choices,
    select_component_objects,
)

_LOG = get_logger(__name__)


def tools_changed(context, field: str) -> None:
    tools = context.scene.cp77_entity_tools
    if field == "entity":
        choices = appearance_choices(tools.entity)
        with suspended():
            if choices:
                tools.appearance = choices[0][0]
            tools.component_index = 0
        refresh_choices(context)
    elif field == "appearance":
        if tools.appearance.startswith(NOT_IMPORTED):
            result = switch_appearance(
                context, tools.entity, tools.appearance[len(NOT_IMPORTED) :]
            )
        else:
            collection = current_collection(context)

            result = (
                switch_appearance(
                    context, tools.entity, appearance_record(collection).app_name
                )
                if collection
                else None
            )
        if result is not None and not result.ok:
            show_message(result.message, severity="ERROR", logger=_LOG)
        with suspended():
            tools.component_index = 0
        refresh_choices(context)
    elif field in {"component_index", "entity_component_index"}:
        with suspended():
            tools.component_owner = (
                ENTITY_OWNER if field == "entity_component_index" else ""
            )
        refresh_choices(context)
        select_component_objects(context)
    elif field == "issue_index":
        if not 0 <= tools.issue_index < len(tools.issues):
            return
        issue = tools.issues[tools.issue_index]
        for collection in entity_index().owners(tools.entity):
            state = filled_record(collection)
            if getattr(state, "app_name", "") != issue.appearance:
                continue
            index = next(
                (
                    i
                    for i, item in enumerate(state.components)
                    if item.name == issue.component
                ),
                None,
            )
            with suspended():
                owned_by_entity = appearance_record(collection) is None
                tools.component_owner = "ENTITY" if owned_by_entity else ""
                if not owned_by_entity:
                    tools.appearance = collection.name
                if index is not None and owned_by_entity:
                    tools.entity_component_index = index
                elif index is not None:
                    tools.component_index = index
            refresh_choices(context)
            select_component_objects(context)
            return


def field_changed(context, item, field: str) -> None:
    """A component field was edited in the panel"""
    collection = item.id_data
    index = next(
        i
        for i, candidate in enumerate(owner_records(collection).components)
        if candidate == item
    )
    result = apply_field(context, collection, index, field)
    if not result.ok:
        show_message(result.message, severity=result.level, logger=_LOG)
    elif field in {"attach", "name"}:
        refresh_choices(context)


def _follows_rig(constraint) -> bool:
    target = constraint.target
    return (target is None and bool(constraint.subtarget)) or (
        target is not None and target.type == "ARMATURE"
    )


def rig_changed(context, record) -> None:
    """The entity's Rig points at another armature: its components follow it, and it carries the shown appearance's parts"""
    entity = record.id_data
    rig = record.rig
    owners = (entity, *(m.collection for m in record.members if m.collection is not None))
    for owner in owners:
        for item in owner_records(owner).components:
            for obj in component_objects(item):
                for modifier in getattr(obj, "modifiers", ()):
                    if modifier.type == "ARMATURE":
                        modifier.object = rig
                for constraint in getattr(obj, "constraints", ()):
                    if constraint.type == "CHILD_OF" and _follows_rig(constraint):
                        constraint.target = rig
    if rig is None:
        return
    try:
        reconcile_entity_rig(entity, record.shown)
    except (FileNotFoundError, KeyError, RuntimeError, ValueError) as error:
        show_message(f"Rig update failed: {error}", severity="ERROR", logger=_LOG)
