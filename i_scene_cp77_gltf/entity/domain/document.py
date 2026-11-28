from __future__ import annotations

from collections.abc import Callable, Mapping
from dataclasses import dataclass

from ...assetio.handles import HandleIndex
from ...assetio.values import cname_or_empty, cname_text, handle_data
from ..model.edits import Binding

RIG_COMPONENT_TYPE = "entAnimatedComponent"
# A binding to one of these names, when no component has it, holds to the entity's vehicle slots.
DEFAULT_SLOT_OWNERS = ("vehicle_slots", "slots")
VEHICLE_SLOT_COMPONENTS = ("vehicle_slots", "slot", "slots")
RIG_BINDING = "deformation_rig"


@dataclass(frozen=True, slots=True)
class ComponentPair:
    """One component's listed and compiled copies"""

    listed: dict
    compiled: dict | None


def component_name(component: dict) -> str:
    return cname_text(component.get("name"))


def _pair_components(
    listed: list[dict], compiled: list[dict]
) -> tuple[ComponentPair, ...]:
    if len(listed) == len(compiled) and all(
        component_name(left) == component_name(right)
        for left, right in zip(listed, compiled)
    ):
        return tuple(
            ComponentPair(left, right) for left, right in zip(listed, compiled)
        )
    by_identity = {}
    for chunk in compiled:
        by_identity.setdefault((str(chunk.get("id", "")), component_name(chunk)), chunk)
    return tuple(
        ComponentPair(
            component,
            by_identity.get((str(component.get("id", "")), component_name(component))),
        )
        for component in listed
    )


class AppearanceDocument:
    def __init__(self, document: dict):
        self.document = document
        self.handles = HandleIndex.build(document)

    @property
    def root(self) -> dict:
        return self.document["Data"]["RootChunk"]

    def definitions(self) -> tuple[dict, ...]:
        return tuple(handle_data(entry) for entry in self.root.get("appearances") or ())

    def appearance_names(self) -> tuple[str, ...]:
        return tuple(
            cname_text(definition.get("name")) for definition in self.definitions()
        )

    def definition(self, name: str) -> dict | None:
        return next(
            (
                item
                for item in self.definitions()
                if cname_text(item.get("name")) == name
            ),
            None,
        )

    def package(self, name: str) -> dict | None:
        definition = self.definition(name)
        compiled = definition.get("compiledData") if definition is not None else None
        data = compiled.get("Data") if isinstance(compiled, dict) else None
        return data if isinstance(data, dict) else None

    def components(self, name: str) -> tuple[ComponentPair, ...]:
        definition = self.definition(name)
        if definition is None:
            return ()
        listed = [
            handle_data(component) for component in definition.get("components") or ()
        ]
        package = self.package(name)
        compiled = [
            chunk
            for chunk in (package or {}).get("Chunks") or ()
            if isinstance(chunk, dict)
        ]
        return _pair_components(listed, compiled)


# The .app of an entity without appearances.
EMPTY_APP = AppearanceDocument({"Data": {"RootChunk": {"appearances": []}}})


class EntityDocument:
    def __init__(self, document: dict):
        self.document = document
        self.handles = HandleIndex.build(document)

    @property
    def root(self) -> dict:
        return self.document["Data"]["RootChunk"]

    def entries(self) -> tuple[dict, ...]:
        return tuple(self.root.get("appearances") or ())

    def entry_for(self, appearance_name: str) -> dict | None:
        return next(
            (
                entry
                for entry in self.entries()
                if cname_text(entry.get("appearanceName")) == appearance_name
            ),
            None,
        )

    def default_appearance(self) -> str:
        return cname_or_empty(self.root.get("defaultAppearance"))

    def root_components(self) -> tuple[dict, ...]:
        return tuple(
            handle_data(component) for component in self.root.get("components") or ()
        )

    def components(self) -> tuple[ComponentPair, ...]:
        """The entity's own components, each with its compiled copy"""
        compiled = (self.root.get("compiledData") or {}).get("Data") or {}
        return _pair_components(
            list(self.root_components()),
            [chunk for chunk in compiled.get("Chunks") or () if isinstance(chunk, dict)],
        )


def binding_disabled(data: dict) -> bool:
    """Whether a binding is switched off, which leaves its component at the entity root"""
    return data.get("enabled", 1) == 0


def binding_of(component: dict, handles: HandleIndex) -> Binding | None:
    """The component's parent binding, or None where it has none or it is disabled"""
    data = handles.resolve(component.get("parentTransform"))
    target = cname_or_empty(data.get("bindName")) if data else ""
    if not target or binding_disabled(data):
        return None
    return Binding(target, cname_or_empty(data.get("slotName")))


def binding_target(
    bind_name: str, components: Mapping[str, dict], is_bone: Callable[[str], bool]
) -> str:
    """What a binding to bind_name holds to: none, component, rig, slots, bone or unresolved"""
    if not bind_name or bind_name == "None":
        return "none"
    if bind_name in components:
        return "component"
    if bind_name == RIG_BINDING:
        return "rig"
    if bind_name in DEFAULT_SLOT_OWNERS:
        return "slots"
    if is_bone(bind_name):
        return "bone"
    return "unresolved"


def skin_of(component: dict, handles: HandleIndex) -> str:
    data = handles.resolve(component.get("skinning"))
    return cname_or_empty(data.get("bindName")) if data else ""


def slot_lookup(slots) -> dict[str, dict]:
    """Each slot entry by its name, the first of a name winning"""
    lookup = {}
    for entry in slots or ():
        name = cname_or_empty(entry.get("slotName")) if isinstance(entry, dict) else ""
        if name:
            lookup.setdefault(name, entry)
    return lookup


def slot_names(component: dict) -> tuple[str, ...]:
    return tuple(slot_lookup(component.get("slots")))


def entry_bone(entry: dict | None, slot: str) -> str:
    """The bone a slot entry sits on, the slot's own name where the entry names none, or '' without an entry"""
    if entry is None:
        return ""
    return cname_or_empty(entry.get("boneName")) or slot


def slot_entry(component: dict, slot: str) -> dict | None:
    return slot_lookup(component.get("slots")).get(slot)


def slot_bone(component: dict, slot: str) -> str:
    """The bone a slot of a slot component sits on, or ''"""
    return entry_bone(slot_entry(component, slot), slot)


def find_component(
    app: AppearanceDocument, ent: EntityDocument, appearance: str, name: str
) -> dict | None:
    """A component of the appearance or of the entity's root components, by name"""
    return next(
        (
            component
            for found, component in _appearance_and_root_components(
                app, ent, appearance
            )
            if found == name
        ),
        None,
    )


def _appearance_and_root_components(
    app: AppearanceDocument, ent: EntityDocument, appearance: str
):
    seen = set()
    for component in (
        *(pair.listed for pair in app.components(appearance)),
        *ent.root_components(),
    ):
        name = component_name(component)
        if name and name not in seen:
            seen.add(name)
            yield name, component


def attach_targets(
    app: AppearanceDocument, ent: EntityDocument, appearance: str
) -> tuple[tuple[str, tuple[str, ...]], ...]:
    """Every component a component of appearance can attach to, with its slot names"""
    return tuple(
        (name, slot_names(component))
        for name, component in _appearance_and_root_components(app, ent, appearance)
    )


def rig_targets(
    app: AppearanceDocument, ent: EntityDocument, appearance: str
) -> tuple[str, ...]:
    """The rigs a skinned component of appearance can deform with"""
    return tuple(
        name
        for name, component in _appearance_and_root_components(app, ent, appearance)
        if component.get("$type") == RIG_COMPONENT_TYPE
    )
