from bpy.types import Panel

from ...blender.mesh_appearances import (
    materials_built,
    mesh_appearance_names,
    mesh_collection,
    shown_appearance,
)
from ...blender.workspace import is_animation_workspace
from ...core.addon_identity import get_addon_preferences


def _meshtools_shown(context):
    if is_animation_workspace(context):
        return False
    preferences = get_addon_preferences(context)
    return bool(preferences.show_modtools and preferences.show_meshtools)


def _active_collection(context):
    obj = getattr(context, "active_object", None)
    return mesh_collection(obj) if obj is not None and obj.type == "MESH" else None


def draw_appearances_tab(context, layout):
    """The selected mesh's appearances, each with Display, Assign and Remove"""
    collection = _active_collection(context)
    if collection is None:
        layout.label(text="Select a mesh to see its appearances")
        return
    shown = shown_appearance(collection)
    built = materials_built(collection)
    column = layout.column(align=True)
    # Imported without materials: the appearances are listed but stay as they are until their materials are built.
    column.enabled = built
    for name in mesh_appearance_names(collection):
        row = column.row(align=True)
        row.operator(
            "cp77.mesh_appearance_display",
            text=name,
            icon="RADIOBUT_ON" if name == shown else "RADIOBUT_OFF",
            depress=name == shown,
        ).appearance = name
        row.operator("cp77.mesh_appearance_assign", text="", icon="CHECKMARK").appearance = name
        row.operator("cp77.mesh_appearance_remove", text="", icon="X").appearance = name
    row = layout.row(align=True)
    if built:
        row.operator("cp77.mesh_appearance_add", icon="ADD")
    else:
        row.operator("cp77.mesh_build_materials", icon="MATERIAL")
    reset = row.row(align=True)
    reset.enabled = built
    reset.operator("cp77.mesh_appearance_reset", icon="LOOP_BACK")


class CP77_PT_MeshAppearanceMaterials(Panel):
    bl_label = "Mesh Appearances"
    bl_idname = "CP77_PT_MeshAppearanceMaterials"
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "material"
    bl_options = {"DEFAULT_CLOSED"}

    @classmethod
    def poll(cls, context):
        obj = context.object
        return (
            obj is not None
            and obj.type == "MESH"
            and len(obj.material_slots) > 0
            and len(obj.data.cp77_appearance_materials) > 0
            and _meshtools_shown(context)
        )

    def draw(self, context):
        layout = self.layout
        obj = context.object
        slot_index = obj.active_material_index
        for row_index, item in enumerate(obj.data.cp77_appearance_materials):
            if item.slot_index != slot_index:
                continue
            row = layout.row(align=True)
            row.label(text=item.appearance)
            row.prop(item, "material", text="")
            row.operator(
                "cp77.mesh_appearance_material_remove", text="", icon="X"
            ).row = row_index
