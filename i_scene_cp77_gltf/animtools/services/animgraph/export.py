from ....blender.animgraph.rig_binding import binding_tree
from ....blender.animgraph.source import store_graph_source
from ....collisiontools.blender.dangle_context import rig_for_graph_tree
from ....collisiontools.services.dangles.sync import export_from_specialist_editor
from ....exporters.animgraph.root import write_graph_document
from ....exporters.common.errors import ExportError
from .validation import report_for_tree


def export_graph(path: str, tree, context=None) -> dict:
    """Write the graph tree belongs to at path"""
    root = binding_tree(tree)
    rig = rig_for_graph_tree(root)
    if rig is not None and rig.dangle_state.is_dangle_rig:
        return export_from_specialist_editor(path, rig, context)
    blocking = report_for_tree(root)["blocking"]
    if blocking:
        listed = "; ".join(blocking[:3]) + (
            f" and {len(blocking) - 3} more" if len(blocking) > 3 else ""
        )
        raise ExportError(f"Validate Graph blocks the export: {listed}")
    store_graph_source(root, write_graph_document(path, root), path)
    return {"path": path}
