from __future__ import annotations

import json
from collections.abc import Iterable
from contextlib import contextmanager
from typing import Any

import bpy

from ....animation.domain.animgraph.policy import attach_runtime_context
from ....animation.model.animgraph.constants import ANIMGRAPH_TREE_ID
from ....animation.model.animgraph.dangle import DANGLE_NODE_TYPE
from ....animation.model.animgraph.handles import normalized_source_handle
from ....animation.services.animgraph.repository import AnimGraphRepository
from ....blender.animgraph import dangle_data
from ....blender.animgraph.owned_handles import owned_handle_allocator
from ....blender.animgraph.preview_settings import copy_graph_settings
from ....blender.animgraph.property_codec import encode_node_property
from ....blender.animgraph.rig_binding import binding_tree
from ....blender.animgraph.source import store_graph_source
from ....blender.animgraph.validation import roundtrip as roundtrip_audit
from ....blender.animgraph.variables import related_trees
from ....blender.transactions import track_created_datablock
from ....core.log import debug_exception, get_logger
from ....exporters.animgraph.dangle_patch import (
    AnimGraphPatchError,
    dumps_pretty,
    patch_editor_nodes,
    validate_payload,
)
from ....exporters.animgraph.root import encode_wolvenkit_json, write_graph_document
from ....importers.animgraph.graph_import import build_graph_tree
from ...blender.dangle_source import load_source_payload, source_text
from ...runtime.dangle.editor_state import (
    chain_arrangement,
    import_chains_data,
    regroup_chains,
)
from ...runtime.dangle.rigs import dangle_rigs

_LOG = get_logger(__name__)

# The graph tree is the one copy of a dangle graph. The Dangle editor and the rig's source text are views of it: an
# editor edit is written into the tree's Dangle and Drag nodes, a tree change is read back into the editor, and the
# source text is brought up to date when something reads it or the file is saved.

_SOURCE_TEXT_PREFIX = ".CP77_AnimGraph_Source_"
_TOPOLOGY_SIGNATURE_KEY = "cp77_dangle_topology_signature"
_BONES_KEY = "cp77_dangle_bones"
_REST_TOLERANCE = 1.0e-5
_FLUSH_DELAY = 0.15
_SUSPENDED = 0
_PENDING_WRITES: set[str] = set()
_PENDING_REFRESHES: set[str] = set()
_PENDING_REBUILDS: set[tuple[str, str]] = set()
# Each graph's file handles for the nodes it numbers on export, as the editor last read it.
_FILE_HANDLES: dict[str, dict[str, str]] = {}
_STALE_TEXTS: set[str] = set()


@contextmanager
def _suspended():
    """Ignore the edits this module makes itself"""
    global _SUSPENDED
    _SUSPENDED += 1
    try:
        yield
    finally:
        _SUSPENDED = max(0, _SUSPENDED - 1)


def _node_identity(node):
    return (
        str(getattr(node, "red_handle_id", "") or node.name),
        str(getattr(node, "red_type", "") or getattr(node, "bl_idname", "")),
    )


def _socket_identity(socket):
    return str(getattr(socket, "identifier", "") or getattr(socket, "name", ""))


def graph_topology_signature(tree) -> str:
    nodes = sorted(_node_identity(node) for node in tree.nodes)
    links = sorted(
        (
            *_node_identity(link.from_node),
            _socket_identity(link.from_socket),
            *_node_identity(link.to_node),
            _socket_identity(link.to_socket),
        )
        for link in tree.links
    )
    return repr((tuple(nodes), tuple(links)))


def _record_topology_snapshot(root_tree) -> None:
    for tree in dangle_data.graph_trees(root_tree):
        try:
            tree[_TOPOLOGY_SIGNATURE_KEY] = graph_topology_signature(tree)
        except (ReferenceError, RuntimeError, TypeError, ValueError):
            continue


def _flush_timer():
    playing = any(
        getattr(rig.dangle_state, "is_playing", False)
        for name in _PENDING_WRITES | _PENDING_REFRESHES
        if (rig := bpy.data.objects.get(name)) is not None
    )
    if playing:
        return 0.1
    try:
        flush_dangle_edits()
    except Exception as exc:
        _LOG.warning("Dangle editor and Graph View sync failed: %s", exc, exc_info=True)
    return None


def _flush_later() -> None:
    if not bpy.app.timers.is_registered(_flush_timer):
        bpy.app.timers.register(_flush_timer, first_interval=_FLUSH_DELAY)


def schedule_flush() -> None:
    """Check the dangle rigs for renamed bones soon, with any edits waiting"""
    _flush_later()


def cancel_pending_graph_syncs() -> None:
    if bpy.app.timers.is_registered(_flush_timer):
        bpy.app.timers.unregister(_flush_timer)
    _PENDING_WRITES.clear()
    _PENDING_REFRESHES.clear()
    _PENDING_REBUILDS.clear()


def forget_file_handles() -> None:
    _FILE_HANDLES.clear()


def _file_handles(tree) -> dict[str, str]:
    handles = _FILE_HANDLES.get(tree.name)
    if handles is None:
        handles = {}
        encode_wolvenkit_json(tree, handle_map=handles)
        _FILE_HANDLES[tree.name] = handles
    return handles


def flush_dangle_edits() -> None:
    """Carry waiting Dangle editor edits into their graphs, graph changes into their editors, and bone renames into both"""
    for rig in dangle_rigs():
        if dangle_data.rig_tree(rig) is None:
            continue
        renames = _bone_renames(rig)
        if renames:
            rename_dangle_bones(rig, renames)
    writes, refreshes, rebuilds = (
        set(_PENDING_WRITES),
        set(_PENDING_REFRESHES),
        set(_PENDING_REBUILDS),
    )
    cancel_pending_graph_syncs()
    for tree_name, node_name in rebuilds:
        tree = bpy.data.node_groups.get(tree_name)
        node = tree.nodes.get(node_name) if tree is not None else None
        if node is not None:
            with _suspended():
                dangle_data.rebuild_subgraphs(node)
    refreshed = set()
    for name in writes:
        rig = bpy.data.objects.get(name)
        if rig is not None and write_editor(rig):
            refreshed.add(name)
    for name in refreshes - refreshed:
        rig = bpy.data.objects.get(name)
        if rig is not None and dangle_data.rig_tree(rig) is not None:
            refresh_editor(rig)


def _share_constraint_edit(state, item, shared: str) -> None:
    """Give every editor copy of a shared constraint the edited copy's values"""
    keys = [
        key
        for key in type(item).__annotations__
        if key not in ("source_path", "shared_handle")
    ]
    for node in state.dangle_nodes:
        for chain in node.chains:
            for particle in chain.particles:
                for name in (
                    "link_constraints",
                    "ellipsoid_constraints",
                    "pendulum_constraints",
                ):
                    for other in getattr(particle, name):
                        if (
                            type(other) is type(item)
                            and other.shared_handle == shared
                            and other.as_pointer() != item.as_pointer()
                        ):
                            for key in keys:
                                setattr(other, key, getattr(item, key))


def editor_value_edited(item) -> None:
    """A Dangle editor field changed: give it to the places sharing its constraint, then write it into the graph"""
    if _SUSPENDED:
        return
    rig = item.id_data
    if not isinstance(rig, bpy.types.Object) or dangle_data.rig_tree(rig) is None:
        return
    shared = str(getattr(item, "shared_handle", "") or "")
    if shared:
        with _suspended():
            _share_constraint_edit(rig.dangle_state, item, shared)
    _PENDING_WRITES.add(rig.name)
    _flush_later()


def graph_value_edited(item) -> None:
    """A Graph View field of a dangle graph changed: write a subgraph field into its Dangle node, then refresh"""
    if _SUSPENDED or not getattr(item, "editable", False):
        return
    tree = item.id_data
    rig_name = str(tree.get("cp77_dangle_rig", "") or "") if tree is not None else ""
    if not rig_name:
        return
    if tree.get("red_editor_subgraph"):
        owner = dangle_data.subgraph_owner(tree)
        if owner is None:
            return
        written, shared = dangle_data.write_at_path(
            owner, item.json_path, encode_node_property(item)
        )
        if not written:
            return
        if shared:
            _PENDING_REBUILDS.add((owner.id_data.name, owner.name))
    _PENDING_REFRESHES.add(rig_name)
    _flush_later()


def notify_graph_tree_changed(tree) -> None:
    if _SUSPENDED or tree is None:
        return
    root = binding_tree(tree)
    rig_name = str(root.get("cp77_dangle_rig", "") or "") if root is not None else ""
    if not rig_name:
        return
    try:
        signature = graph_topology_signature(tree)
    except (ReferenceError, RuntimeError, TypeError, ValueError):
        return
    if str(tree.get(_TOPOLOGY_SIGNATURE_KEY, "")) == signature:
        return
    tree[_TOPOLOGY_SIGNATURE_KEY] = signature
    _PENDING_REFRESHES.add(rig_name)
    _flush_later()


def _bone_records(rig) -> list:
    """Each bone's name, its parent's name and its rest matrix"""
    return [
        [
            bone.name,
            bone.parent.name if bone.parent is not None else "",
            *(round(value, 6) for row in bone.matrix_local for value in row),
        ]
        for bone in rig.data.bones
    ]


def _remember_bones(rig) -> None:
    rig[_BONES_KEY] = json.dumps(_bone_records(rig), separators=(",", ":"))


def _bone_renames(rig) -> dict[str, str]:
    """Bones renamed since the editor last read the graph: a name gone and a new one with the same parent and rest"""
    try:
        before = json.loads(str(rig.get(_BONES_KEY, "") or "[]"))
    except ValueError:
        before = []
    after = _bone_records(rig)
    current = {record[0] for record in after}
    previous = {record[0] for record in before}
    gone = [record for record in before if record[0] not in current]
    added = [record for record in after if record[0] not in previous]
    renames: dict[str, str] = {}
    # A renamed bone's parent may be renamed too, so passes repeat until no more match.
    matched = True
    while matched and gone and added:
        matched = False
        for old in list(gone):
            parent = renames.get(old[1], old[1])
            new = next(
                (
                    record
                    for record in added
                    if record[1] == parent
                    and all(
                        abs(left - right) <= _REST_TOLERANCE
                        for left, right in zip(record[2:], old[2:])
                    )
                ),
                None,
            )
            if new is not None:
                renames[old[0]] = new[0]
                gone.remove(old)
                added.remove(new)
                matched = True
    if not renames and before != after:
        _remember_bones(rig)
    return renames


def rename_dangle_bones(rig, renames: dict[str, str]) -> None:
    """Rename bones in the rig's graph to match the rig, the names its rig export writes"""
    tree = dangle_data.rig_tree(rig)
    with _suspended():
        for node in dangle_data.dangle_graph_nodes(tree):
            if dangle_data.rename_bones(node, renames) and (
                node.red_type == DANGLE_NODE_TYPE
            ):
                dangle_data.rebuild_subgraphs(node)
    refresh_editor(rig)


def _selection(state) -> tuple:
    return (
        state.active_dangle_node,
        [
            (
                node.active_chain,
                node.active_shape_index,
                [chain.active_particle_index for chain in node.chains],
            )
            for node in state.dangle_nodes
        ],
    )


def _restore_selection(state, selection) -> None:
    active, nodes = selection
    count = len(state.dangle_nodes)
    if count:
        state.active_dangle_node = min(active, count - 1)
    for node, (chain, shape, particles) in zip(state.dangle_nodes, nodes):
        if node.chains:
            node.active_chain = min(chain, len(node.chains) - 1)
        if node.collision_shapes:
            node.active_shape_index = min(shape, len(node.collision_shapes) - 1)
        for current, index in zip(node.chains, particles):
            if current.particles:
                current.active_particle_index = min(index, len(current.particles) - 1)


def refresh_editor(rig) -> int:
    """Show the rig's graph in its Dangle editor, keeping the editor's chains and selection"""
    tree = dangle_data.rig_tree(rig)
    if tree is None:
        raise AnimGraphPatchError("No AnimGraph tree exists for this rig")
    handle_map: dict[str, str] = {}
    payload = encode_wolvenkit_json(tree, handle_map=handle_map)
    _FILE_HANDLES[tree.name] = handle_map
    nodes = dangle_data.nodes_by_file_handle(tree, handle_map)
    state = rig.dangle_state
    selection = _selection(state)
    with _suspended():
        count = import_chains_data(payload, state)
        regroup_chains(
            state,
            {
                f"handle:{handle}": dangle_data.stored_chains(node)
                for handle, node in nodes.items()
                if node.red_type == DANGLE_NODE_TYPE
            },
        )
        _restore_selection(state, selection)
        store_source_text(rig, dumps_pretty(payload), state.animgraph_source_path)
        dangle_data.mark_dangle_trees(tree, rig.name)
        _record_topology_snapshot(tree)
        _remember_bones(rig)
    _STALE_TEXTS.discard(rig.name)
    return count


def refresh_source_text(rig) -> None:
    """Bring the rig's source text up to date with its graph when editor edits changed the graph since"""
    tree = dangle_data.rig_tree(rig)
    if rig.name not in _STALE_TEXTS or tree is None:
        return
    payload = encode_wolvenkit_json(tree)
    store_source_text(
        rig, dumps_pretty(payload), rig.dangle_state.animgraph_source_path
    )
    _STALE_TEXTS.discard(rig.name)


@bpy.app.handlers.persistent
def refresh_source_texts(*_args) -> None:
    for name in tuple(_STALE_TEXTS):
        rig = bpy.data.objects.get(name)
        if rig is None:
            _STALE_TEXTS.discard(name)
            continue
        try:
            refresh_source_text(rig)
        except Exception:
            _LOG.warning(
                "Could not bring %s's graph source text up to date",
                name,
                exc_info=True,
            )


def _handle_number(source_handle) -> str:
    return normalized_source_handle(str(source_handle or ""))


def write_editor(
    rig,
    context: bpy.types.Context | None = None,
    *,
    removed_handles: Iterable[str] = (),
) -> bool:
    """Write the rig's Dangle editor into its graph's Dangle and Drag nodes, and say whether the editor was read back"""
    tree = dangle_data.rig_tree(rig)
    if tree is None:
        raise AnimGraphPatchError("No AnimGraph tree exists for this rig")
    nodes = dangle_data.nodes_by_file_handle(tree, _file_handles(tree))
    state = rig.dangle_state
    with _suspended():
        for handle in removed_handles:
            node = nodes.pop(_handle_number(handle), None)
            if node is not None:
                dangle_data.remove_graph_node(node)
        if removed_handles:
            _record_topology_snapshot(tree)
        runtime = dangle_data.runtime_nodes(nodes)
        reshaped = patch_editor_nodes(state, runtime, owned_handle_allocator(tree))
        for handle, data in runtime.items():
            dangle_data.store_runtime_node(nodes[handle], data)
        for index, dnode in enumerate(state.dangle_nodes):
            node = nodes.get(_handle_number(dnode.source_handle))
            if node is not None:
                dangle_data.store_chains(node, chain_arrangement(state, index))
    _STALE_TEXTS.add(rig.name)
    # New or removed particles, constraints and shapes take their identities from the graph.
    read_back = bool(reshaped or removed_handles)
    if read_back:
        refresh_editor(rig)
    _show_tree(context, tree)
    return read_back


def _show_tree(context, tree) -> None:
    area = getattr(context, "area", None) if context is not None else None
    space = getattr(area, "spaces", None) if area is not None else None
    active_space = getattr(space, "active", None) if space is not None else None
    if area is not None and area.type == "NODE_EDITOR" and active_space is not None:
        try:
            active_space.tree_type = ANIMGRAPH_TREE_ID
            active_space.pin = True
            active_space.node_tree = tree
        except Exception:
            debug_exception(_LOG, "Could not show the AnimGraph in the node editor")


def _safe_name(value: str) -> str:
    return "".join(ch if ch.isalnum() or ch in "_-" else "_" for ch in str(value or ""))


def _source_text_name(rig: bpy.types.Object) -> str:
    return f"{_SOURCE_TEXT_PREFIX}{_safe_name(rig.name)}"


def _remove_animgraph_tree(root_name: str) -> None:
    root = bpy.data.node_groups.get(root_name) if root_name else None
    if root is None:
        return
    related = related_trees(root)
    # Remove child graphs before the root.
    related.sort(key=lambda tree: tree.name == root_name)
    for tree in related:
        try:
            bpy.data.node_groups.remove(tree, do_unlink=True)
        except Exception:
            debug_exception(_LOG, "Could not remove the AnimGraph tree")


def store_source_text(
    rig: bpy.types.Object, raw_text: str, filepath: str
) -> bpy.types.Text:
    name = str(getattr(rig.dangle_state, "animgraph_source_text", "") or "")
    text = bpy.data.texts.get(name) if name else None
    if text is None:
        base = _source_text_name(rig)
        text = bpy.data.texts.get(base) or track_created_datablock(
            "texts", bpy.data.texts.new(base)
        )
    text.clear()
    text.write(str(raw_text or ""))
    rig.dangle_state.animgraph_source_text = text.name
    rig.dangle_state.animgraph_source_path = str(filepath or "")
    return text


def _exception_summary(exc: BaseException) -> str:
    message = str(exc).strip()
    if not message or message == "None":
        message = repr(exc)
    return f"{type(exc).__name__}: {message}"


def create_graph_tree(
    payload: dict,
    filepath: str,
    rig: bpy.types.Object,
    context: bpy.types.Context | None = None,
) -> bpy.types.NodeTree:
    old_name = str(getattr(rig.dangle_state, "animgraph_tree_name", "") or "")
    with _suspended():
        tree = build_graph_tree(payload, filepath, rig, context)
        tree["cp77_dangle_rig"] = rig.name
    # The graph names the rig's source text too, so the graph tools read the same document the dangle editor shows.
    text = source_text(rig)
    if text is not None:
        tree.red_source_text = text.name
        tree.red_source_path = str(rig.dangle_state.animgraph_source_path or "")

    if old_name and old_name != tree.name:
        old = bpy.data.node_groups.get(old_name)
        if getattr(old, "bl_idname", "") == ANIMGRAPH_TREE_ID:
            # The new tree is the same graph: its preview settings and rig part carry over.
            copy_graph_settings(old, tree)
            tree.red_rig_part = old.red_rig_part
        _remove_animgraph_tree(old_name)
    rig.dangle_state.animgraph_tree_name = tree.name
    dangle_data.mark_dangle_trees(tree, rig.name)
    _record_topology_snapshot(tree)
    return tree


def import_into_both_editors(
    filepath: str,
    rig: bpy.types.Object,
    context: bpy.types.Context | None = None,
) -> tuple[int, bpy.types.NodeTree | None, str]:
    document = AnimGraphRepository().load(filepath)
    payload, raw_text = document.payload, document.source_text
    store_source_text(rig, raw_text, filepath)
    try:
        tree = create_graph_tree(payload, filepath, rig, context)
    except Exception as exc:
        rig.dangle_state.animgraph_tree_name = ""
        _LOG.warning(
            "AnimGraph view construction failed; dangle chains were imported without Graph View",
            exc_info=True,
        )
        with _suspended():
            count = import_chains_data(payload, rig.dangle_state)
        return count, None, _exception_summary(exc)
    return refresh_editor(rig), tree, ""


def _state_bone_names(state: Any) -> Iterable[str]:
    for dnode in getattr(state, "dangle_nodes", ()):
        for shape in getattr(dnode, "collision_shapes", ()):
            if shape.bone_name:
                yield shape.bone_name
        for chain in getattr(dnode, "chains", ()):
            for particle in getattr(chain, "particles", ()):
                if particle.bone_name:
                    yield particle.bone_name
                if particle.direction_reference_bone:
                    yield particle.direction_reference_bone
                for link in particle.link_constraints:
                    if link.target_bone:
                        yield link.target_bone
                for ellipsoid in particle.ellipsoid_constraints:
                    if ellipsoid.target_bone:
                        yield ellipsoid.target_bone
                for cone in particle.pendulum_constraints:
                    if cone.target_bone:
                        yield cone.target_bone
    for drag in getattr(state, "drag_nodes", ()):
        if drag.source_bone_name:
            yield drag.source_bone_name
        if drag.bone_name:
            yield drag.bone_name


def validate_state_against_rig(rig: bpy.types.Object) -> list[str]:
    bones = getattr(getattr(rig, "data", None), "bones", None)
    if bones is None:
        return ["Active Dangle target is not an armature"]
    missing = []
    seen = set()
    for name in _state_bone_names(rig.dangle_state):
        if name in seen:
            continue
        seen.add(name)
        if bones.get(name) is None:
            missing.append(name)
    return missing


def validate_imported_document(rig: bpy.types.Object) -> dict:
    flush_dangle_edits()
    refresh_source_text(rig)
    payload = load_source_payload(rig)
    report = validate_payload(payload)
    missing = validate_state_against_rig(rig)
    editor_audit = None
    editor_audit_error = ""
    tree = dangle_data.rig_tree(rig)
    if tree is not None:
        try:
            editor_audit = roundtrip_audit.report_for_tree(tree)
        except Exception as exc:
            debug_exception(
                _LOG, "The editor round-trip audit of the imported AnimGraph failed"
            )
            editor_audit_error = str(exc)
    return attach_runtime_context(
        report,
        missing_bones=missing,
        editor_audit=editor_audit,
        editor_audit_error=editor_audit_error,
    )


def export_from_specialist_editor(
    filepath: str,
    rig: bpy.types.Object,
    context: bpy.types.Context | None = None,
) -> dict:
    """Write the rig's graph to filepath, with every Dangle editor edit in it"""
    flush_dangle_edits()
    tree = dangle_data.rig_tree(rig)
    if tree is None:
        raise AnimGraphPatchError("No AnimGraph tree exists for this rig")
    missing = validate_state_against_rig(rig)
    report = validate_payload(encode_wolvenkit_json(tree))
    if not report.get("ready"):
        raise AnimGraphPatchError("; ".join(report.get("errors", ())))
    attach_runtime_context(report, missing_bones=missing)
    store_graph_source(tree, write_graph_document(filepath, tree), filepath)
    _STALE_TEXTS.discard(rig.name)
    rig.dangle_state.animgraph_last_export_path = filepath
    return report
