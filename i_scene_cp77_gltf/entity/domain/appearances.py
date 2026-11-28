from __future__ import annotations

import copy
import os

from ...assetio.paths import depot_path_key
from ...assetio.values import (
    cname_entry,
    cname_or_empty,
    cname_text,
    handle_data,
    resource_path_entry,
    resource_path_text,
)
from ..model.edits import EntityEdit
from ..model.records import AppearanceRow, entry_prefix
from .document import AppearanceDocument, EntityDocument


def _entries(app: AppearanceDocument) -> list:
    return app.root.setdefault("appearances", [])


def duplicate_appearance(app: AppearanceDocument, source: str, new_name: str) -> None:
    """Append a copy of source named new_name"""
    entry = next(
        (
            item
            for item in _entries(app)
            if cname_text(handle_data(item).get("name")) == source
        ),
        None,
    )
    if entry is None:
        raise KeyError(f"Appearance '{source}' is not in the .app")
    copied = app.handles.rehandle(entry)
    data = handle_data(copied)
    data["name"] = cname_entry(new_name, data.get("name"))
    _entries(app).append(copied)


def rename_appearance(app: AppearanceDocument, old: str, new: str) -> None:
    definition = app.definition(old)
    if definition is None:
        raise KeyError(f"Appearance '{old}' is not in the .app")
    definition["name"] = cname_entry(new, definition.get("name"))


def remove_appearance(app: AppearanceDocument, name: str) -> None:
    app.root["appearances"] = [
        item
        for item in _entries(app)
        if cname_text(handle_data(item).get("name")) != name
    ]


def keep_appearances(app: AppearanceDocument, names: frozenset[str]) -> None:
    app.root["appearances"] = [
        item
        for item in _entries(app)
        if cname_text(handle_data(item).get("name")) in names
    ]


def refresh_dependencies(
    app: AppearanceDocument, name: str, replaced: dict[str, str]
) -> None:
    """Point the appearance's dependency entries for swapped resources at the new paths"""
    definition = app.definition(name)
    if definition is None or not replaced:
        return
    replacements = {depot_path_key(old): new for old, new in replaced.items()}
    for key in ("resolvedDependencies", "looseDependencies"):
        for entry in definition.get(key) or ():
            new_path = replacements.get(depot_path_key(resource_path_text(entry)))
            if new_path is not None:
                entry.update(
                    resource_path_entry(new_path, entry.get("Flags", "Default"))
                )


def _template_entry(entries, depot: str) -> dict | None:
    """An entry of the same .app to copy for a new one, else any entry"""
    return next(
        (entry for entry in entries if _entry_key(entry)[0] == depot),
        entries[0] if entries else None,
    )


def _new_entry_name(ent: EntityDocument, edit: EntityEdit, app_name: str) -> str:
    stem = os.path.basename(edit.ent_path)
    if stem.casefold().endswith(".ent.json"):
        stem = stem[: -len(".ent.json")]
    rows = tuple(
        AppearanceRow(
            cname_text(entry.get("name")),
            cname_text(entry.get("appearanceName")),
            "",
            resource_path_text(entry.get("appearanceResource")),
        )
        for entry in ent.entries()
    )
    return entry_prefix(rows, stem) + app_name


def _entry_key(entry: dict) -> tuple[str, str]:
    """An entry's .app and appearance: two .app files can hold appearances of the same name"""
    return (
        depot_path_key(resource_path_text(entry.get("appearanceResource"))),
        cname_text(entry.get("appearanceName")),
    )


def sync_entity_entries(
    ent: EntityDocument,
    edit: EntityEdit,
    *,
    app_depots: dict[str, str],
    keep_all: bool,
) -> None:
    """Make the .ent list the edit's appearances, each pointing at its .app's edited copy (app_depots by source)"""
    root = ent.root
    entries = root.setdefault("appearances", [])
    source_entry_names = {cname_text(entry.get("name")) for entry in entries}
    by_key = {_entry_key(entry): entry for entry in entries}
    kept = set()
    for appearance in edit.appearances:
        depot = depot_path_key(appearance.app_depot)
        entry = by_key.get((depot, appearance.name))
        if entry is None:
            source = by_key.get((depot, appearance.source_name)) or _template_entry(
                entries, depot
            )
            if source is None:
                raise KeyError(
                    f"Appearance '{appearance.source_name}' has no entry in the entity"
                )
            entry = copy.deepcopy(source)
            entry["appearanceName"] = cname_entry(
                appearance.name, entry.get("appearanceName")
            )
            if by_key.get((depot, appearance.source_name)) is None:
                # An .app appearance no entry listed is named the way the entity names its entries.
                entry["name"] = cname_entry(
                    appearance.entry_name or _new_entry_name(ent, edit, appearance.name),
                    entry.get("name"),
                )
            entries.append(entry)
            by_key[(depot, appearance.name)] = entry
        if (
            appearance.entry_name
            and cname_text(entry.get("name")) != appearance.entry_name
        ):
            entry["name"] = cname_entry(appearance.entry_name, entry.get("name"))
        kept.add((depot, appearance.name))
    removed = {
        (depot_path_key(depot), name) for depot, name in edit.removed_appearances
    }
    root["appearances"] = [
        entry
        for entry in entries
        if _entry_key(entry) not in removed
        and (keep_all or _entry_key(entry) in kept)
    ]
    written = {depot_path_key(source): depot for source, depot in app_depots.items()}
    for entry in root["appearances"]:
        resource = entry.get("appearanceResource")
        depot = written.get(depot_path_key(resource_path_text(resource)))
        if depot is not None:
            flags = (
                resource.get("Flags", "Default")
                if isinstance(resource, dict)
                else "Default"
            )
            entry["appearanceResource"] = resource_path_entry(depot, flags)
    entry_names = [cname_text(entry.get("name")) for entry in root["appearances"]]
    current = cname_or_empty(root.get("defaultAppearance"))
    if current == "random":
        return
    if edit.default_appearance and edit.default_appearance in entry_names:
        default = edit.default_appearance
    elif current in source_entry_names and current not in entry_names:
        # The default's entry left the entity; the first remaining appearance takes its place. A default naming no
        # entry (Royce's "none") stays as it is.
        default = entry_names[0] if entry_names else ""
    else:
        return
    if default and default != current:
        root["defaultAppearance"] = cname_entry(default, root.get("defaultAppearance"))
