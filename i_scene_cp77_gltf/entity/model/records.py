from __future__ import annotations

from collections import Counter
from dataclasses import dataclass

from ...animation.domain.rig.assembly import normalized_part_path, part_path_key


@dataclass(frozen=True, slots=True)
class AppearanceRow:
    """One appearance of an entity: an .ent entry, or an .app appearance no entry lists (entry_name empty)"""

    entry_name: str
    app_name: str
    app_path: str
    app_depot: str


@dataclass(frozen=True, slots=True)
class RigPart:
    """A rig merged into the entity's armature: the component it came from, the rig its bones join, and edits to it"""

    component: str
    source_path: str
    path: str
    feeds: str
    added: bool = False
    removed: bool = False


def find_appearance(rows, name: str) -> AppearanceRow | None:
    """The row an appearance name means: an entry name first, then an .app appearance name, ignoring case"""
    key = str(name or "").casefold()
    if not key:
        return None
    return next(
        (row for row in rows if row.entry_name and row.entry_name.casefold() == key),
        None,
    ) or next((row for row in rows if row.app_name.casefold() == key), None)


def entry_prefix(rows, entity_stem: str) -> str:
    """What the entity's entries put before their .app appearance name, the most common one, or the entity's own name"""
    prefixes = Counter(
        row.entry_name[: -len(row.app_name)]
        for row in rows
        if row.entry_name
        and row.app_name
        and len(row.entry_name) > len(row.app_name)
        and row.entry_name.casefold().endswith(row.app_name.casefold())
    )
    if prefixes:
        return prefixes.most_common(1)[0][0]
    return f"{entity_stem}_"


def merged_parts(entity_parts, appearance_parts) -> tuple[RigPart, ...]:
    """The parts an appearance's armature merges: the entity's, then the appearance's, in order, each rig once"""
    merged, seen = [], set()
    for part in (*entity_parts, *appearance_parts):
        key = part_path_key(part.path)
        if part.removed or not key or key in seen:
            continue
        seen.add(key)
        merged.append(part)
    return tuple(merged)


def part_ledger(parts) -> tuple[dict, ...]:
    """The MetaRig part ledger of parts, in merge order"""
    return tuple(
        {
            "source_path": ""
            if part.added
            else normalized_part_path(part.source_path or part.path),
            "path": normalized_part_path(part.path),
            "user_addition": bool(part.added),
        }
        for part in parts
    )
