from bpy.props import IntProperty, StringProperty
from bpy.types import Operator

from ...blender.mesh_appearances import (
    assign_mesh_appearance,
    build_materials,
    materials_built,
    mesh_appearance_names,
    mesh_collection,
    note_mesh_appearance_edit,
    remove_mesh_appearance,
    reset_mesh_appearance,
    show_mesh_appearance,
)


def _active_collection(context):
    """The mesh collection of the active object"""
    obj = getattr(context, "active_object", None)
    if obj is None or obj.type != "MESH":
        return None
    return mesh_collection(obj)


def _built_collection(context):
    """The active mesh's collection while its appearances can change: not while its materials wait to be built"""
    collection = _active_collection(context)
    return collection if materials_built(collection) else None


class CP77_OT_MeshBuildMaterials(Operator):
    """Build the materials of the appearance the active mesh shows, from its Material.json"""

    bl_idname = "cp77.mesh_build_materials"
    bl_label = "Build Materials"
    bl_options = {"REGISTER", "UNDO"}

    @classmethod
    def poll(cls, context):
        collection = _active_collection(context)
        return collection is not None and not materials_built(collection)

    def execute(self, context):
        collection = _active_collection(context)
        missing = build_materials(collection)
        note_mesh_appearance_edit(collection)
        if missing:
            self.report({"WARNING"}, f"No material was built for {len(missing)} submeshes: {', '.join(missing)}")
        return {"FINISHED"}


class CP77_OT_MeshAppearanceAdd(Operator):
    """Record the active mesh's current materials as a new appearance"""

    bl_idname = "cp77.mesh_appearance_add"
    bl_label = "Add Appearance"
    bl_options = {"REGISTER", "UNDO"}

    name: StringProperty(name="Name", default="appearance")

    @classmethod
    def poll(cls, context):
        return _built_collection(context) is not None

    def execute(self, context):
        collection = _active_collection(context)
        names = set(mesh_appearance_names(collection))
        name, number = self.name.strip() or "appearance", 1
        base = name
        while name in names:
            name = f"{base}_{number}"
            number += 1
        assign_mesh_appearance(collection, name)
        note_mesh_appearance_edit(collection)
        return {"FINISHED"}


class CP77_OT_MeshAppearanceRemove(Operator):
    """Remove an appearance from the active mesh"""

    bl_idname = "cp77.mesh_appearance_remove"
    bl_label = "Remove Appearance"
    bl_options = {"REGISTER", "UNDO"}

    appearance: StringProperty(name="Appearance")

    @classmethod
    def poll(cls, context):
        return _built_collection(context) is not None

    def execute(self, context):
        collection = _active_collection(context)
        remove_mesh_appearance(collection, self.appearance)
        note_mesh_appearance_edit(collection)
        return {"FINISHED"}


class CP77_OT_MeshAppearanceDisplay(Operator):
    """Show an appearance on the active mesh"""

    bl_idname = "cp77.mesh_appearance_display"
    bl_label = "Display Appearance"
    bl_options = {"REGISTER", "UNDO"}

    appearance: StringProperty(name="Appearance")

    @classmethod
    def poll(cls, context):
        return _built_collection(context) is not None

    def execute(self, context):
        collection = _active_collection(context)
        if self.appearance not in mesh_appearance_names(collection):
            self.report({"ERROR"}, f'The mesh has no appearance "{self.appearance}"')
            return {"CANCELLED"}
        show_mesh_appearance(collection, self.appearance)
        note_mesh_appearance_edit(collection)
        return {"FINISHED"}


class CP77_OT_MeshAppearanceAssign(Operator):
    """Record the active mesh's current materials as an appearance"""

    bl_idname = "cp77.mesh_appearance_assign"
    bl_label = "Assign to Appearance"
    bl_options = {"REGISTER", "UNDO"}

    appearance: StringProperty(name="Appearance")

    @classmethod
    def poll(cls, context):
        return _built_collection(context) is not None

    def execute(self, context):
        collection = _active_collection(context)
        assign_mesh_appearance(collection, self.appearance)
        note_mesh_appearance_edit(collection)
        return {"FINISHED"}


class CP77_OT_MeshAppearanceReset(Operator):
    """Give the active mesh back the appearance and materials it was imported with"""

    bl_idname = "cp77.mesh_appearance_reset"
    bl_label = "Reset to Original"
    bl_options = {"REGISTER", "UNDO"}

    @classmethod
    def poll(cls, context):
        return _built_collection(context) is not None

    def execute(self, context):
        collection = _active_collection(context)
        reset_mesh_appearance(collection)
        note_mesh_appearance_edit(collection)
        return {"FINISHED"}


class CP77_OT_MeshAppearanceMaterialRemove(Operator):
    """Remove one slot's material from one appearance of the active mesh"""

    bl_idname = "cp77.mesh_appearance_material_remove"
    bl_label = "Remove Appearance Material"
    bl_options = {"REGISTER", "UNDO"}

    row: IntProperty(min=0)

    @classmethod
    def poll(cls, context):
        obj = getattr(context, "active_object", None)
        return obj is not None and obj.type == "MESH" and obj.data is not None

    def execute(self, context):
        rows = context.active_object.data.cp77_appearance_materials
        if 0 <= self.row < len(rows):
            rows.remove(self.row)
            note_mesh_appearance_edit(mesh_collection(context.active_object))
        return {"FINISHED"}

