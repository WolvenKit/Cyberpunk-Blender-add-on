from __future__ import annotations

import json
import os
from dataclasses import dataclass, replace

from ...assetio.documents import load_json_payload
from ...assetio.paths import (
    depot_path_key,
    normalize_local_path,
    same_local_path,
    split_source_tree_root,
)
from ...assetio.project_layout import base_mesh_copy_payloads, project_layout_for
from ...assetio.values import resource_path_text
from ..domain.appearances import (
    duplicate_appearance,
    keep_appearances,
    refresh_dependencies,
    remove_appearance,
    sync_entity_entries,
)
from ..domain.components import (
    apply_appearance_edit,
    apply_entity_edit,
    component_key,
    document_cruids,
    entity_cruids,
)
from ..domain.document import EMPTY_APP, AppearanceDocument, EntityDocument
from ..domain.validation import validate
from ..model.edits import EntityEdit, ExportTarget, ValidationIssue

RAW_FOLDER_MESSAGE = "Export into the project's source/raw folder"
OVERWRITE_MESSAGE = "To write over the imported files, turn on Overwrite Imported"


@dataclass(frozen=True, slots=True)
class MeshWrite:
    glb_path: str
    payload: bytes


@dataclass(frozen=True, slots=True)
class BaseCopy:
    base_depot: str
    new_depot: str


@dataclass(frozen=True, slots=True)
class ExportPayloads:
    files: dict[str, bytes]
    issues: tuple[ValidationIssue, ...]


def _load(path: str) -> dict:
    if not os.path.isfile(path):
        raise FileNotFoundError(
            f"{path} is missing; it was moved or deleted after import"
        )
    return load_json_payload(path)


def _require_raw(path: str):
    root, remainder = split_source_tree_root(path, "raw")
    layout = project_layout_for(path)
    if not root or not remainder or layout is None:
        raise ValueError(RAW_FOLDER_MESSAGE)
    return layout


def _replaced_meshes(source: AppearanceDocument, appearance_edit) -> dict[str, str]:
    current = {
        component_key(pair.listed): resource_path_text(pair.listed.get("mesh"))
        for pair in source.components(appearance_edit.source_name)
    }
    return {
        current[component.key]: component.mesh
        for component in appearance_edit.components
        if component.key in current
        and current[component.key]
        and current[component.key] != component.mesh
    }


def _json_bytes(document: dict) -> bytes:
    return json.dumps(document, indent=2, ensure_ascii=False).encode("utf-8")


def _app_depot(app_path: str) -> str:
    layout = project_layout_for(app_path)
    if layout is None:
        raise ValueError(f"{app_path} is not inside a WolvenKit project")
    return layout.depot_path_for(app_path)


def _app_sources(edit: EntityEdit) -> tuple[str, ...]:
    """The source .app of each exported appearance, each once, in the edit's order"""
    return tuple(dict.fromkeys(appearance.app_path for appearance in edit.appearances))


def _edited_app(edit: EntityEdit, source: str, target: ExportTarget, layout, written):
    """The source .app with its appearances' edits, and the depot path of the edited copy"""
    group = tuple(appearance for appearance in edit.appearances if appearance.app_path == source)
    source_depot = group[0].app_depot or _app_depot(source)
    app_source = _load(source)
    source_app = AppearanceDocument(app_source)
    app = AppearanceDocument(json.loads(json.dumps(app_source)))
    for appearance in group:
        if appearance.name not in app.appearance_names():
            duplicate_appearance(app, appearance.source_name, appearance.name)
    source_key = depot_path_key(source_depot)
    for depot, name in edit.removed_appearances:
        if depot_path_key(depot) == source_key:
            remove_appearance(app, name)
    for appearance in group:
        apply_appearance_edit(app, appearance, taken_cruids=document_cruids(app))
        refresh_dependencies(
            app, appearance.name, _replaced_meshes(source_app, appearance)
        )
    if not (target.overwrite or target.all_appearances):
        keep_appearances(app, frozenset(appearance.name for appearance in group))
    depot = source_depot if target.overwrite else layout.depot_path_for(written)
    if not target.overwrite:
        app.document["Header"]["ArchiveFileName"] = layout.archive_file(depot)
    return group, source_depot, app, source_app, depot


def build_export_payloads(
    edit: EntityEdit,
    target: ExportTarget,
    *,
    meshes: tuple[MeshWrite, ...],
    base_copies: tuple[BaseCopy, ...],
) -> ExportPayloads:
    ent_source = _load(edit.ent_path)
    sources = _app_sources(edit)
    targets = dict(target.app_paths)
    if target.overwrite:
        ent_path, ent_layout = edit.ent_path, None
        targets = {source: source for source in sources}
        layouts = dict.fromkeys(sources)
    else:
        ent_layout = _require_raw(target.ent_path)
        layouts = {source: _require_raw(targets[source]) for source in sources}
        # Absolute from here on: a relative spelling of the imported file is still the imported file.
        ent_path = normalize_local_path(target.ent_path)
        targets = {source: normalize_local_path(targets[source]) for source in sources}
        originals = (
            normalize_local_path(edit.ent_path),
            *(normalize_local_path(source) for source in sources),
        )
        if any(
            same_local_path(path, original)
            for path in (ent_path, *targets.values())
            for original in originals
        ):
            raise ValueError(OVERWRITE_MESSAGE)

    ent = EntityDocument(ent_source)
    apply_entity_edit(ent, edit, taken_cruids=entity_cruids(ent))
    edited = [
        _edited_app(edit, source, target, layouts[source], targets[source])
        for source in sources
    ]
    sync_entity_entries(
        ent,
        edit,
        app_depots={source_depot: depot for _group, source_depot, _app, _source, depot in edited},
        keep_all=target.overwrite or target.all_appearances,
    )

    source_ent = EntityDocument(load_json_payload(edit.ent_path))
    issues = {
        issue
        for group, _source_depot, app, source_app, _depot in edited
        for issue in validate(
            app,
            ent,
            replace(edit, appearances=group),
            source_app=source_app,
            source_ent=source_ent,
        )
    }
    if not edited:
        issues.update(
            validate(EMPTY_APP, ent, edit, source_app=EMPTY_APP, source_ent=source_ent)
        )
    if issues:
        return ExportPayloads(
            {},
            tuple(
                sorted(
                    issues,
                    key=lambda issue: (issue.appearance, issue.component, issue.message),
                )
            ),
        )

    if not target.overwrite:
        ent.document["Header"]["ArchiveFileName"] = ent_layout.archive_file(
            ent_layout.depot_path_for(ent_path)
        )
    files = {ent_path: _json_bytes(ent.document)}
    for (source, (_group, _source_depot, app, _source, _depot)) in zip(sources, edited):
        files[targets[source]] = _json_bytes(app.document)
    for mesh in meshes:
        files[mesh.glb_path] = mesh.payload
    if base_copies:
        source_layout = project_layout_for(edit.ent_path)
        if source_layout is None:
            raise ValueError(f"{edit.ent_path} is not inside a WolvenKit project")
        for copy_ in base_copies:
            # A base copy that already exists may already hold the author's WolvenKit import; it is never rewritten.
            files.update(
                (path, payload)
                for path, payload in base_mesh_copy_payloads(
                    source_layout, copy_.base_depot, copy_.new_depot
                ).items()
                if not os.path.exists(path)
            )
    return ExportPayloads(files, ())
