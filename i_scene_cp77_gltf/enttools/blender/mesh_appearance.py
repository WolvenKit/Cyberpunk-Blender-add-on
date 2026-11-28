from __future__ import annotations

from dataclasses import dataclass

import bpy

from ...blender.entity.records import component_objects
from ...blender.mesh_appearances import (
    mesh_appearance_edits,
    mesh_collection,
    record_slot_material,
    show_mesh_appearance,
)
from ...blender.mesh_appearances import (
    mesh_appearance_names as collection_names,
)
from ...blender.mesh_appearances import (
    remove_mesh_appearance as remove_collection_appearance,
)
from ...blender.mesh_source import mesh_source
from .apply import Part, parts


@dataclass(frozen=True, slots=True)
class ComponentView:
    """What the Component and Mesh Appearance sections show of a component"""

    objects: tuple
    modelled: bool
    mesh_appearances: tuple[str, ...]
    parts: tuple[Part, ...]
    # The Mesh panel's change count of the component's mesh collection when the view was made.
    edits: int


def _mesh_objects(objects) -> list:
    return [obj for obj in objects if obj.type == "MESH" and obj.data is not None]


def _collection(objects):
    meshes = _mesh_objects(objects)
    return mesh_collection(meshes[0]) if meshes else None


def mesh_appearance_names(objects) -> tuple[str, ...]:
    """The appearances of the mesh the objects show"""
    return collection_names(_collection(objects))


def scan_component(item) -> ComponentView:
    """The view of one component"""
    objects = component_objects(item)
    meshes = _mesh_objects(objects)
    modelled = bool(meshes) and mesh_source(meshes[0]) is None
    return ComponentView(
        objects,
        modelled,
        mesh_appearance_names(objects),
        parts(objects),
        mesh_appearance_edits(item.mesh_collection),
    )


def set_part_material(part: Part, appearance_index: int, material_name: str) -> None:
    """Make material_name the game material part shows in the mesh's appearance at appearance_index"""
    names = mesh_appearance_names(part.objects)
    if not 0 <= appearance_index < len(names):
        return
    for obj in _mesh_objects(part.objects):
        record_slot_material(
            obj.data,
            0,
            names[appearance_index],
            material_name,
            bpy.data.materials.get(material_name),
        )


def add_mesh_appearance(objects, name: str, copy_from: str) -> None:
    """Add appearance name to the mesh, its materials copied from copy_from"""
    for obj in _mesh_objects(objects):
        for row in list(obj.data.cp77_appearance_materials):
            if row.appearance == copy_from:
                record_slot_material(
                    obj.data, row.slot_index, name, row.material_name, row.material
                )


def remove_mesh_appearance(objects, name: str) -> None:
    collection = _collection(objects)
    if collection is not None:
        remove_collection_appearance(collection, name)


def assign_material(obj, material) -> None:
    """Give the object (not its shared mesh) material in every slot"""
    if not obj.material_slots:
        obj.data.materials.append(None)
    for slot in obj.material_slots:
        slot.link = "OBJECT"
        slot.material = material


def apply_mesh_appearance(objects, appearance: str) -> None:
    """Show the objects' mesh with the materials of appearance"""
    collection = _collection(objects)
    if collection is not None:
        show_mesh_appearance(collection, appearance)
