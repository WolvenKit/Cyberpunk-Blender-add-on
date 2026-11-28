from __future__ import annotations

import os
from dataclasses import dataclass

from ...blender.entity.records import entity_collections, entity_record
from ...entity.domain.light_zones import ZONES, zone_strength_property
from ...entity.model.component_types import LIGHT_COMPONENT_TYPES


@dataclass(frozen=True, slots=True)
class EntityRef:
    """One import of an entity"""

    import_id: str
    label: str
    ent_path: str
    collection: object


class EntityIndex:
    """The file's imported entities in picker order"""

    def __init__(self, entities: tuple[EntityRef, ...]):
        self.entities = entities
        self._by_id = {ref.import_id: ref for ref in entities}
        # Each entity and appearance collection's entity collection, by pointer, made on first use.
        self._owners = None

    def entity(self, import_id: str):
        """The entity collection of one import, or None"""
        ref = self._by_id.get(import_id)
        return ref.collection if ref is not None else None

    def collections(self, import_id: str) -> tuple:
        """The appearance collections of one import, in the order they were imported or made"""
        record = entity_record(self.entity(import_id))
        if record is None:
            return ()
        return tuple(
            member.collection
            for member in record.members
            if member.collection is not None
        )

    def entity_of(self, collection):
        """The entity collection that is collection or lists it among its appearances, or None"""
        if collection is None:
            return None
        if self._owners is None:
            self._owners = {
                owner.as_pointer(): ref.collection
                for ref in self.entities
                for owner in self.owners(ref.import_id)
            }
        entity = self._owners.get(collection.as_pointer())
        # A pointer can be reused by a collection made after the index was.
        if entity is None or collection not in self.owners(entity_record(entity).import_id):
            return None
        return entity

    def owners(self, import_id: str) -> tuple:
        """The entity collection of one import, then its appearance collections"""
        entity = self.entity(import_id)
        return (entity, *self.collections(import_id)) if entity is not None else ()


def _entity_name(ent_path: str) -> str:
    name = os.path.basename(ent_path)
    for suffix in (".json", ".ent"):
        if name.casefold().endswith(suffix):
            name = name[: -len(suffix)]
    return name


def build_entity_index() -> EntityIndex:
    """The entities the file's entity collections hold, in picker order"""
    found = sorted(
        (
            (entity_record(collection), collection)
            for collection in entity_collections()
        ),
        key=lambda pair: (_entity_name(pair[0].ent_path).casefold(), pair[1].name),
    )
    refs = []
    seen_labels: dict[str, int] = {}
    for record, collection in found:
        name = _entity_name(record.ent_path)
        seen_labels[name] = seen_labels.get(name, 0) + 1
        label = name if seen_labels[name] == 1 else f"{name} ({seen_labels[name]})"
        refs.append(EntityRef(record.import_id, label, record.ent_path, collection))
    return EntityIndex(tuple(refs))


def holds_imported_lights(collections) -> bool:
    """Whether an entity's collections hold lights or light zones from its import"""
    strengths = tuple(zone_strength_property(zone) for zone in range(len(ZONES)))
    return any(
        (obj.type == "LIGHT" and obj.get("cp77_type") in LIGHT_COMPONENT_TYPES)
        or any(name in obj for name in strengths)
        for collection in collections
        for obj in collection.all_objects
    )
