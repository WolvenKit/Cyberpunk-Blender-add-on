from __future__ import annotations

import json

import bpy

from ..assetio.values import json_object
from ..gltf.submesh import submesh_index_for_object
from .identity import authored_material_name

_STASH = "cp77_stashed_appearances"
# The mesh appearance a mesh collection shows, under the game's own field name, and the one it was imported showing.
MESH_APPEARANCE_KEY = "meshAppearance"
_ORIGINAL_MESH_APPEARANCE_KEY = "cp77_original_mesh_appearance"
# On a mesh collection imported without materials: its appearances are listed but none is built until Build Materials.
MATERIALS_NOT_BUILT_KEY = "cp77_materials_not_built"
_STASH_MATERIAL = "cp77_stashed_appearance_material_"
_STASH_ORIGINAL = "cp77_stashed_appearance_original_"
# Builds the material a table row names but doesn't hold yet: (collection, mesh object, row) -> Material or None.
_BUILDERS = []
# How often the Mesh panel changed each mesh collection's appearances this session, by its session id: the Entity
# panel's views compare it with the count they were made at.
_EDITS: dict[int, int] = {}


def set_material_builder(builder) -> None:
    """The importer's builder of an appearance's game material, used the first time an appearance shows"""
    _BUILDERS[:] = [builder] if builder is not None else []


def note_mesh_appearance_edit(collection) -> None:
    """Count a change the Mesh panel made to a mesh collection's appearances"""
    if collection is not None:
        _EDITS[collection.session_uid] = _EDITS.get(collection.session_uid, 0) + 1


def mesh_appearance_edits(collection) -> int:
    """How many changes the Mesh panel made to a mesh collection's appearances this session"""
    return _EDITS.get(collection.session_uid, 0) if collection is not None else 0


def mesh_collection(obj):
    """The collection that is obj's mesh: the one holding it with meshPath or sourcePath, else its own collection"""
    if obj is None:
        return None
    collections = [
        collection
        for collection in obj.users_collection
        if collection.name in bpy.data.collections
    ]
    return next(
        (
            collection
            for collection in collections
            if "meshPath" in collection or "sourcePath" in collection
        ),
        collections[0] if collections else None,
    )


def mesh_objects(collection) -> tuple:
    """The submeshes of a mesh collection"""
    if collection is None:
        return ()
    return tuple(
        obj
        for obj in collection.all_objects
        if obj.type == "MESH" and obj.data is not None
    )


def _row(mesh, slot_index, appearance):
    return next(
        (
            row
            for row in mesh.cp77_appearance_materials
            if row.slot_index == slot_index and row.appearance == appearance
        ),
        None,
    )


def mesh_appearance_names(collection) -> tuple[str, ...]:
    """The appearances of a mesh collection's submesh tables, in the order they were recorded"""
    names = {}
    for obj in mesh_objects(collection):
        for row in obj.data.cp77_appearance_materials:
            names.setdefault(row.appearance)
    return tuple(names)


def shown_appearance(collection) -> str:
    """The appearance a mesh collection shows"""
    return str(collection.get(MESH_APPEARANCE_KEY, "")) if collection is not None else ""


def record_slot_material(mesh, slot_index, appearance, material_name, material=None):
    """Make the material named material_name, built or not, the one mesh's slot shows in appearance"""
    row = _row(mesh, slot_index, appearance)
    if row is None:
        row = mesh.cp77_appearance_materials.add()
        row.slot_index = slot_index
        row.appearance = appearance
    row.material_name = material_name
    row.material = material


def record_glb_material_names(mesh, material_names) -> None:
    """The materials a GLB names for a submesh, one per appearance, before a Material.json names the appearances"""
    rows = mesh.cp77_appearance_materials
    if len(rows):
        for index, name in enumerate(material_names):
            record_slot_material(
                mesh, 0, "default" if index == 0 else f"appearance_{index}", str(name)
            )
        return
    # A new mesh's table is empty, so each row is added without looking for one.
    for index, name in enumerate(material_names):
        row = rows.add()
        row.appearance = "default" if index == 0 else f"appearance_{index}"
        row.material_name = str(name)


def record_json_appearances(objects, json_apps) -> None:
    """Fill each submesh's table from a Material.json's appearances, the materials built when first shown"""
    if not json_apps:
        return
    for obj in objects:
        if obj.type != "MESH" or obj.data is None:
            continue
        index = submesh_index_for_object(obj)
        own = str(obj.get("cp77_material_name", ""))
        rows = obj.data.cp77_appearance_materials
        for position in reversed(range(len(rows))):
            if rows[position].slot_index == 0 and rows[position].material is None:
                rows.remove(position)
        for appearance, materials in json_apps.items():
            if _row(obj.data, 0, appearance) is not None:
                continue
            name = (
                str(materials[index])
                if index is not None and index < len(materials or ())
                else own
            )
            record_slot_material(obj.data, 0, appearance, name)


def json_appearances(collection) -> dict[str, list[str]]:
    """The Material.json appearances a mesh collection's tables hold: each appearance's materials by submesh index"""
    found = {}
    for obj in mesh_objects(collection):
        index = submesh_index_for_object(obj)
        if index is None:
            continue
        for row in obj.data.cp77_appearance_materials:
            if row.slot_index != 0:
                continue
            materials = found.setdefault(row.appearance, [])
            while len(materials) <= index:
                materials.append("")
            materials[index] = row.material_name
    return found


def appearance_material_names(obj, slot_index=0) -> list[str]:
    """The game material slot slot_index of obj shows in each appearance of its mesh, in the table's order"""
    found = {}
    for row in obj.data.cp77_appearance_materials:
        if row.slot_index == slot_index and row.appearance not in found:
            found[row.appearance] = (
                authored_material_name(row.material)
                if row.material is not None
                else row.material_name
            )
    return list(found.values())


def store_original_materials(collection) -> None:
    """Remember the appearance a mesh collection shows and its submeshes' slot materials as originals, once"""
    if (
        MESH_APPEARANCE_KEY in collection
        and _ORIGINAL_MESH_APPEARANCE_KEY not in collection
    ):
        collection[_ORIGINAL_MESH_APPEARANCE_KEY] = collection[MESH_APPEARANCE_KEY]
    for obj in mesh_objects(collection):
        mesh = obj.data
        if len(mesh.cp77_appearance_defaults):
            continue
        for slot_index, slot in enumerate(obj.material_slots):
            default = mesh.cp77_appearance_defaults.add()
            default.slot_index = slot_index
            default.material = slot.material


def _original_material(mesh, slot_index):
    for default in mesh.cp77_appearance_defaults:
        if default.slot_index == slot_index:
            return default.material, True
    return None, False


def _show_material(obj, slot_index, material) -> None:
    """Show material in obj's slot alone: copies sharing obj's mesh data keep theirs"""
    slot = obj.material_slots[slot_index]
    if slot.link != "OBJECT":
        slot.link = "OBJECT"
    if slot.material != material:
        slot.material = material


def materials_built(collection) -> bool:
    """Whether a mesh collection's appearances build their materials when shown: not one imported without them"""
    return collection is not None and not collection.get(MATERIALS_NOT_BUILT_KEY, False)


def show_mesh_appearance(collection, name: str) -> None:
    """Show appearance name on a mesh collection's submeshes, building a material the first time it shows"""
    store_original_materials(collection)
    build = bool(_BUILDERS) and materials_built(collection)
    for obj in mesh_objects(collection):
        mesh = obj.data
        for slot_index in range(len(obj.material_slots)):
            row = _row(mesh, slot_index, name)
            if row is None:
                continue
            if row.material is None and build:
                row.material = _BUILDERS[0](collection, obj, row)
            if row.material is not None:
                _show_material(obj, slot_index, row.material)
    collection[MESH_APPEARANCE_KEY] = name


def build_materials(collection) -> tuple[str, ...]:
    """Build the materials of the appearance an unbuilt mesh collection shows; the submeshes left without one"""
    # From then on its appearances build when shown, as on a mesh imported with materials.
    name = shown_appearance(collection) or next(iter(mesh_appearance_names(collection)), "default")
    if MATERIALS_NOT_BUILT_KEY in collection:
        del collection[MATERIALS_NOT_BUILT_KEY]
    for obj in mesh_objects(collection):
        # An import without materials leaves no slot for the material to show in.
        if not obj.material_slots and _row(obj.data, 0, name) is not None:
            obj.data.materials.append(None)
    show_mesh_appearance(collection, name)
    return tuple(
        obj.name
        for obj in mesh_objects(collection)
        if (row := _row(obj.data, 0, name)) is None or row.material is None
    )


def assign_mesh_appearance(collection, name: str) -> None:
    """Record the submeshes' current slot materials as appearance name, which the collection then shows"""
    store_original_materials(collection)
    for obj in mesh_objects(collection):
        for slot_index, slot in enumerate(obj.material_slots):
            if slot.material is not None:
                record_slot_material(
                    obj.data, slot_index, name, slot.material.name, slot.material
                )
    collection[MESH_APPEARANCE_KEY] = name


def remove_mesh_appearance(collection, name: str) -> None:
    """Remove appearance name from the collection's submesh tables"""
    for obj in mesh_objects(collection):
        rows = obj.data.cp77_appearance_materials
        for position in reversed(range(len(rows))):
            if rows[position].appearance == name:
                rows.remove(position)


def reset_mesh_appearance(collection) -> None:
    """Give a mesh collection back the appearance and materials it was imported with"""
    for obj in mesh_objects(collection):
        for slot_index in range(len(obj.material_slots)):
            material, known = _original_material(obj.data, slot_index)
            if known:
                _show_material(obj, slot_index, material)
    if _ORIGINAL_MESH_APPEARANCE_KEY in collection:
        collection[MESH_APPEARANCE_KEY] = collection[_ORIGINAL_MESH_APPEARANCE_KEY]


def stash_appearance_materials(mesh, holder):
    """Move mesh's appearance table and originals onto the custom properties of the data-block holder"""
    rows = mesh.cp77_appearance_materials
    defaults = mesh.cp77_appearance_defaults
    holder[_STASH] = json.dumps(
        {
            "materials": [
                [row.slot_index, row.appearance, row.material_name] for row in rows
            ],
            "originals": [default.slot_index for default in defaults],
        },
        separators=(",", ":"),
    )
    for position, row in enumerate(rows):
        if row.material is not None:
            holder[f"{_STASH_MATERIAL}{position}"] = row.material
    for position, default in enumerate(defaults):
        if default.material is not None:
            holder[f"{_STASH_ORIGINAL}{position}"] = default.material
    rows.clear()
    defaults.clear()


def restore_appearance_materials(mesh, holder):
    """Give mesh the appearance table and originals stash_appearance_materials put on holder, and no others"""
    rows = mesh.cp77_appearance_materials
    defaults = mesh.cp77_appearance_defaults
    rows.clear()
    defaults.clear()
    stash = json_object(holder.get(_STASH))
    for position, (slot_index, appearance, material_name) in enumerate(
        stash.get("materials", ())
    ):
        record_slot_material(
            mesh,
            slot_index,
            appearance,
            material_name,
            holder.get(f"{_STASH_MATERIAL}{position}"),
        )
    for position, slot_index in enumerate(stash.get("originals", ())):
        default = defaults.add()
        default.slot_index = slot_index
        default.material = holder.get(f"{_STASH_ORIGINAL}{position}")
