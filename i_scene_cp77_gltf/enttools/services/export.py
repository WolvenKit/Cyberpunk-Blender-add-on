from __future__ import annotations

import os

from ...assetio.atomic import atomic_write_many
from ...assetio.paths import is_plain_file_name
from ...assetio.project_layout import project_layout_for
from ...blender.entity.records import (
    component_mesh_path,
    component_objects,
    is_mesh_item,
)
from ...blender.mesh_source import (
    base_mesh,
    is_edited,
    mesh_source,
    record_import_signature,
)
from ...blender.mesh_validation import MeshValidationError
from ...blender.operator_results import OperationResult
from ...blender.transactions import transactional
from ...core.log import FILE_ONLY, get_logger
from ...entity.model.component_types import SKINNED_TYPES
from ...entity.model.edits import ExportTarget, ValidationIssue
from ...entity.services.export import BaseCopy, MeshWrite, build_export_payloads
from ...exporters.common.errors import ExportError
from ...exporters.mesh.orchestration import build_mesh_glb_payload
from ..blender.placement import PlacementError, attachment_of, component_frame
from ..blender.state import entity_edit, filled_record
from ..model.requests import EntityExportRequest
from ..runtime.scene_cache import entity_index
from ..runtime.updates import suspended

_LOG = get_logger(__name__)


def _stem(path: str, suffix: str) -> str:
    name = os.path.basename(path)
    return (
        name[: -len(suffix)]
        if name.casefold().endswith(suffix)
        else os.path.splitext(name)[0]
    )


def _app_targets(edit, request: EntityExportRequest) -> tuple[tuple[str, str], ...]:
    """Where each source .app's edited copy goes: named after the new .ent, and after its source when there are several"""
    stem = _stem(request.filepath, ".ent.json")
    sources = tuple(dict.fromkeys(appearance.app_path for appearance in edit.appearances))
    return tuple(
        (
            source,
            os.path.join(
                request.appearances_folder or os.path.dirname(source),
                f"{stem}.app.json"
                if len(sources) == 1
                else f"{stem}_{_stem(source, '.app.json')}.app.json",
            ),
        )
        for source in sources
    )


def _mesh_writes(import_id: str, edited_meshes: bool, all_meshes: bool, layout):
    """The meshes to write, the problems that stop the export and the meshes that couldn't be written"""
    writes, copies, written_objects, issues, unwritten = {}, {}, [], [], []
    for collection in entity_index().owners(import_id):
        state = filled_record(collection)
        if getattr(state, "removed", False):
            continue
        for item in state.components:
            if item.removed or not is_mesh_item(item):
                continue
            objects = [obj for obj in component_objects(item) if obj.type == "MESH"]
            if not objects:
                continue
            mesh_path = component_mesh_path(item)
            key = mesh_path.casefold()
            if key in writes or key in copies:
                continue
            source = mesh_source(objects[0])
            base = ""
            new_file = (
                source is None
                or mesh_path != item.mesh
                or source.depot_path.casefold() != key
            )
            if new_file:
                if mesh_path != item.mesh and not is_plain_file_name(
                    item.mesh_collection.name
                ):
                    unwritten.append(
                        f'{item.name}: "{item.mesh_collection.name}" cannot name a mesh file'
                    )
                    continue
                try:
                    glb_path = layout.raw_file(mesh_path, ".glb")
                except ValueError as error:
                    unwritten.append(f"{item.name}: {error}")
                    continue
                base = (
                    item.base_mesh
                    or base_mesh(objects[0])
                    or (item.mesh if mesh_path != item.mesh else "")
                )
            elif all_meshes or (
                edited_meshes and any(is_edited(obj) for obj in objects)
            ):
                glb_path = source.glb_path
            else:
                continue
            skinned = item.type_key in SKINNED_TYPES
            try:
                # A mesh is written in its own frame, as its import read it; its component's placement goes in
                # localTransform. A skinned mesh writes the binds it was skinned with, out of its skin attachment.
                payload, _summary = build_mesh_glb_payload(
                    objects,
                    is_skinned=skinned,
                    origin=component_frame(objects, item.name),
                    bind_space=attachment_of(item) if skinned else None,
                    collection=item.mesh_collection,
                )
            except PlacementError as error:
                issues.append(
                    ValidationIssue(
                        getattr(state, "app_name", ""), item.name, str(error)
                    )
                )
                continue
            except (ExportError, MeshValidationError) as error:
                unwritten.append(f"{item.name}: {error}")
                continue
            writes[key] = MeshWrite(glb_path, payload)
            if base:
                copies[key] = BaseCopy(base, mesh_path)
            written_objects.extend(objects)
    return (
        tuple(writes.values()),
        tuple(copies.values()),
        written_objects,
        issues,
        unwritten,
    )


def _unwritten_warnings(unwritten) -> tuple[str, ...]:
    """The export's warning for meshes that couldn't be written, each one in the log file"""
    for reason in unwritten:
        _LOG.warning("Mesh not written: %s", reason, extra=FILE_ONLY)
    if not unwritten:
        return ()
    if len(unwritten) == 1:
        return (f"A mesh couldn't be written, {unwritten[0]}",)
    return (f"{len(unwritten)} meshes couldn't be written; the log lists them",)


def _store_issues(context, issues) -> None:
    tools = context.scene.cp77_entity_tools
    with suspended():
        tools.issues.clear()
        for issue in issues:
            entry = tools.issues.add()
            entry.appearance, entry.component, entry.message = (
                issue.appearance,
                issue.component,
                issue.message,
            )


@transactional("Entity export")
def export_entity(
    context, import_id: str, request: EntityExportRequest
) -> OperationResult:
    try:
        edit, issues = entity_edit(import_id)
    except (FileNotFoundError, ValueError) as error:
        return OperationResult.cancelled(str(error), error=error)
    layout = project_layout_for(edit.ent_path)
    if layout is None:
        return OperationResult.cancelled(
            f"{edit.ent_path} is not inside a WolvenKit project"
        )
    meshes, copies, written_objects, mesh_issues, unwritten = _mesh_writes(
        import_id, request.edited_meshes, request.all_meshes, layout
    )
    if request.overwrite:
        target = ExportTarget(edit.ent_path, (), True, request.all_appearances)
    else:
        target = ExportTarget(
            request.filepath,
            _app_targets(edit, request),
            False,
            request.all_appearances,
        )
    try:
        payloads = build_export_payloads(
            edit, target, meshes=meshes, base_copies=copies
        )
    except (FileNotFoundError, ValueError, KeyError) as error:
        return OperationResult.cancelled(str(error).strip("'\""), error=error)
    problems = (*issues, *mesh_issues, *payloads.issues)
    if problems:
        _store_issues(context, problems)
        return OperationResult.cancelled(f"Export found {len(problems)} problems")
    atomic_write_many(payloads.files)
    _store_issues(context, ())
    for obj in written_objects:
        record_import_signature(obj)
    return OperationResult.finished(
        f"Exported {os.path.basename(target.ent_path)} and {len(meshes)} meshes.",
        warnings=_unwritten_warnings(unwritten),
    )
