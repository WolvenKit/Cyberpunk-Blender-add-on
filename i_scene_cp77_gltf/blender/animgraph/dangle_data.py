from __future__ import annotations

import copy
import json
import re
from typing import Any

import bpy

from ...animation.model.animgraph import dangle
from ...animation.model.animgraph.constants import ANIMGRAPH_TREE_ID
from ...assetio import animgraph_json as json_io
from .dangle_editor import create_dangle_editor_subgraphs
from .property_codec import encode_node_property, property_by_key, set_node_property
from .rig_binding import binding_tree
from .variables import related_trees

# The Dangle editor's chains, kept on the Dangle node; the export never writes node properties like this one.
CHAINS_KEY = "cp77_dangle_chains"
_PRESERVED_KEY = "red_preserved_export_fields_json"


def graph_trees(root) -> list:
    """The graph's own trees, without the Dangle editor subgraphs"""
    return [tree for tree in related_trees(root) if not tree.get("red_editor_subgraph")]


def dangle_graph_nodes(root) -> list:
    """The graph's Dangle and Drag nodes"""
    return [
        node
        for tree in graph_trees(root)
        for node in tree.nodes
        if getattr(node, "red_type", "")
        in (dangle.DANGLE_NODE_TYPE, dangle.DRAG_NODE_TYPE)
    ]


def nodes_by_file_handle(root, handle_map) -> dict[str, Any]:
    """The graph's Dangle and Drag nodes by the HandleId an encoding that filled handle_map gave them"""
    return {
        str(handle_map.get(node.red_handle_id, node.red_handle_id)): node
        for node in dangle_graph_nodes(root)
    }


def _preserved(node) -> dict:
    try:
        fields = json_io.loads(node.get(_PRESERVED_KEY, "") or "{}")
    except (TypeError, ValueError):
        return {}
    return fields if isinstance(fields, dict) else {}


def stored_constraint(node):
    """The Dangle node's dangleConstraint as the graph exports it"""
    return _preserved(node).get("dangleConstraint")


def store_constraint(node, wrapper) -> None:
    fields = _preserved(node)
    fields["dangleConstraint"] = wrapper
    node[_PRESERVED_KEY] = json_io.dumps(fields, indent=None)


def stored_chains(node) -> list:
    try:
        chains = json.loads(node.get(CHAINS_KEY, "") or "[]")
    except (TypeError, ValueError):
        return []
    return chains if isinstance(chains, list) else []


def store_chains(node, chains) -> None:
    node[CHAINS_KEY] = json.dumps(chains, separators=(",", ":"))


def runtime_nodes(nodes_by_handle) -> dict[str, dict]:
    """The Dangle and Drag nodes' game data, by handle, as the Dangle editor patches it"""
    found = {}
    for handle, node in nodes_by_handle.items():
        if node.red_type == dangle.DANGLE_NODE_TYPE:
            found[handle] = {
                "$type": dangle.DANGLE_NODE_TYPE,
                "dangleConstraint": copy.deepcopy(stored_constraint(node)),
            }
            continue
        found[handle] = {"$type": dangle.DRAG_NODE_TYPE}
        for key in dangle.DRAG_FIELDS:
            item = property_by_key(node, key)
            if item is not None:
                found[handle][key] = encode_node_property(item)
    return found


def store_runtime_node(node, data: dict) -> None:
    """Keep a Dangle or Drag node's patched game data on the node"""
    if node.red_type == dangle.DANGLE_NODE_TYPE:
        wrapper = data.get("dangleConstraint")
        if wrapper != stored_constraint(node):
            store_constraint(node, wrapper)
            rebuild_subgraphs(node)
        return
    for key in dangle.DRAG_FIELDS:
        item = property_by_key(node, key)
        if key in data and (item is None or encode_node_property(item) != data[key]):
            set_node_property(node, key, data[key])


def rebuild_subgraphs(node) -> None:
    """Show the Dangle node's current data in its Graph View subgraphs"""
    wrapper = stored_constraint(node)
    if isinstance(wrapper, dict):
        create_dangle_editor_subgraphs(
            binding_tree(node.id_data), node, node.red_handle_id, wrapper
        )


def write_at_path(node, json_path: str, value) -> tuple[bool, bool]:
    """Write value into the Dangle node's simulation data at json_path, saying whether it was written and whether through a shared constraint"""
    wrapper = stored_constraint(node)
    written, shared = dangle.write_at_path(wrapper, json_path, value)
    if written:
        store_constraint(node, wrapper)
    return written, shared


def graph_value_owner(item):
    """The node an edited node property belongs to, or None"""
    match = re.match(r'nodes\["((?:[^"\\]|\\.)*)"\]', item.path_from_id())
    if match is None:
        return None
    return item.id_data.nodes.get(match.group(1).replace('\\"', '"'))


def subgraph_owner(tree):
    """The Dangle node whose editor subgraph tree is, or None"""
    root = binding_tree(tree)
    for node in dangle_graph_nodes(root):
        if tree.name in (
            getattr(node, "red_editor_subgraph_a_name", ""),
            getattr(node, "red_editor_subgraph_b_name", ""),
        ):
            return node
    return None


def rename_bones(node, renames) -> bool:
    """Rename bones in a Dangle or Drag node's data and the chains kept on it"""
    changed = False
    if node.red_type == dangle.DANGLE_NODE_TYPE:
        wrapper = copy.deepcopy(stored_constraint(node))
        if dangle.rename_bones(wrapper, renames):
            store_constraint(node, wrapper)
            changed = True
        chains = stored_chains(node)
        for chain in chains:
            for entry in chain.get("particles", ()):
                if entry.get("bone") in renames:
                    entry["bone"] = renames[entry["bone"]]
                    changed = True
        store_chains(node, chains)
    else:
        for key in dangle.DRAG_BONE_FIELDS:
            item = property_by_key(node, key)
            if item is None:
                continue
            value = encode_node_property(item)
            if dangle.rename_bones(value, renames):
                set_node_property(node, key, value)
                changed = True
    return changed


def remove_graph_node(node) -> None:
    """Remove node from its graph, linking what fed its pose input to what it fed"""
    tree = node.id_data
    upstream = next(
        (link.from_socket for socket in node.inputs for link in socket.links), None
    )
    downstream = [link.to_socket for socket in node.outputs for link in socket.links]
    tree.nodes.remove(node)
    if upstream is not None:
        for socket in downstream:
            tree.links.new(upstream, socket)


def mark_dangle_trees(root, rig_name: str) -> None:
    """Tag the graph's trees, subgraphs included, with the rig whose Dangle editor shows them"""
    for tree in related_trees(root):
        if tree.get("cp77_dangle_rig") != rig_name:
            tree["cp77_dangle_rig"] = rig_name


def rig_tree(rig):
    """The graph tree the rig's Dangle editor shows, or None"""
    tree = bpy.data.node_groups.get(str(rig.dangle_state.animgraph_tree_name or ""))
    return tree if getattr(tree, "bl_idname", "") == ANIMGRAPH_TREE_ID else None
