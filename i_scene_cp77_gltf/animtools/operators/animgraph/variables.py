import bpy

from ....blender.animgraph.rig_binding import root_tree_for
from ....blender.animgraph.variables import declare_variable, remove_variable
from .context import animgraph_editor_poll

_TYPE_ITEMS = tuple(
    (name, name, f"A {name} variable")
    for name in ("Bool", "Int", "Float", "Vector", "Quaternion", "Transform")
)


def _root(context):
    tree = context.space_data.node_tree
    return root_tree_for(tree) or tree


class REDENGINE_OT_add_variable(bpy.types.Operator):
    bl_idname = "redengine.add_variable"
    bl_label = "Add Variable"
    bl_description = "Declare a new graph variable of this type"
    bl_options = {"REGISTER", "UNDO"}

    var_type: bpy.props.EnumProperty(name="Type", items=_TYPE_ITEMS)

    @classmethod
    def poll(cls, context):
        return animgraph_editor_poll(context)

    def execute(self, context):
        var = declare_variable(_root(context), self.var_type)
        var.expanded = True
        return {"FINISHED"}


class REDENGINE_OT_remove_variable(bpy.types.Operator):
    bl_idname = "redengine.remove_variable"
    bl_label = "Remove Variable"
    bl_description = "Remove this variable's declaration from the graph"
    bl_options = {"REGISTER", "UNDO"}

    index: bpy.props.IntProperty(name="Index", min=0)

    @classmethod
    def poll(cls, context):
        return animgraph_editor_poll(context)

    def execute(self, context):
        root = _root(context)
        if self.index >= len(root.variables):
            return {"CANCELLED"}
        try:
            remove_variable(root, self.index)
        except ValueError as error:
            self.report({"ERROR"}, str(error))
            return {"CANCELLED"}
        return {"FINISHED"}
