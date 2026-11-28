from __future__ import annotations

from collections.abc import Mapping, Sequence
from dataclasses import replace

import bpy

from ..animation.domain.animgraph.shared_meta_pose import (
    resolve_owner_index,
    resource_stem,
)
from ..animation.domain.rig.assembly import (
    METARIG_PART_LEDGER_KEY,
    METARIG_PART_OVERRIDES_KEY,
    METARIG_REMOVED_PARTS_KEY,
    METARIG_REMOVED_SLOTS_KEY,
    METARIG_USER_ADDITIONS_KEY,
    MetaRigUserEdits,
    apply_metarig_user_edit,
    decode_metarig_part_ledger,
    normalized_part_path,
    part_path_key,
    resolve_metarig_part_ledger,
)
from ..animation.domain.rig.masks import (
    RIG_PART_MASKS_KEY,
    RIG_PART_ROTATION_MS_KEY,
    decode_rig_part_masks,
    decode_rig_part_rotation_ms,
    encode_rig_part_masks,
    encode_rig_part_rotation_ms,
)
from ..animation.domain.rig.metadata import (
    RIG_PART_DOCUMENTS_KEY,
    decode_rig_part_bindings,
    decode_rig_part_documents,
    encode_json_document,
    source_rig_paths_from,
)
from ..assetio.cache import store_bounded
from ..assetio.paths import local_path_key
from ..assetio.values import json_array
from ..entity.model.records import RigPart
from .armature_bones import resolve_data_bone
from .entity.records import (
    appearance_record,
    entity_for_rig,
    entity_record,
    quiet_records,
    rig_parts,
    write_rig_parts,
)
from .identity import rna_identity
from .transactions import track_mutation

_STORED_DOCUMENT_LIMIT = 8
_STORED_DOCUMENTS = {}


def store_rig_part_rotation_ms(
    armature, rotation_ms: Mapping[str, Sequence[str]]
) -> None:
    armature[RIG_PART_ROTATION_MS_KEY] = encode_rig_part_rotation_ms(rotation_ms)


def _stored_part_rotation_ms(armature) -> dict[str, list[str]]:
    return decode_rig_part_rotation_ms(
        armature.get(RIG_PART_ROTATION_MS_KEY) if armature is not None else None
    )


def store_rig_part_masks(armature, masks: Mapping[str, Mapping[str, float]]) -> None:
    armature[RIG_PART_MASKS_KEY] = encode_rig_part_masks(masks)


def _stored_part_masks(armature) -> dict[str, dict[str, float]]:
    return decode_rig_part_masks(
        armature.get(RIG_PART_MASKS_KEY) if armature is not None else None
    )


def _imported_weights(armature, stored: Mapping[str, float]) -> dict[str, float]:
    weights = {}
    for name, weight in stored.items():
        bone = resolve_data_bone(armature, name)
        if bone is not None:
            weights.setdefault(str(bone.name), weight)
    return weights


def rig_part_masks(armature) -> dict[str, dict[str, float]]:
    """Each part's bone weights by bone name, the bones of its bone collection"""
    collections = armature.data.collections_all
    result = {}
    for part, stored in _stored_part_masks(armature).items():
        weights = _imported_weights(armature, stored)
        collection = collections.get(part)
        # The imported weights stand while the collection holds the bones they move; once it holds others, each keeps
        # its imported weight and a bone new to the part gets 1.0. A part without a collection keeps its import.
        if collection is not None:
            held = {str(bone.name) for bone in collection.bones}
            if held != {name for name, weight in weights.items() if weight > 0}:
                weights = {
                    bone.name: weights.get(bone.name, 0.0) or 1.0
                    for bone in armature.data.bones
                    if bone.name in held
                }
        result[part] = weights
    return result


def rig_part_rotation_ms(armature) -> dict[str, list[str]]:
    """Each part's model-space rotation bones by bone name, from the bones' maskRotMS flags"""
    # One flag per bone can't say which parts list it: a part keeps its imported bones whose flag is still on, and a
    # bone flagged since import joins every part that moves it. The game needs each listed bone inside the part.
    masks = rig_part_masks(armature)
    imported = {
        part: set(_imported_weights(armature, dict.fromkeys(names, 1.0)))
        for part, names in _stored_part_rotation_ms(armature).items()
    }
    flagged = {str(bone.name) for bone in armature.pose.bones if bone.get("maskRotMS")}
    added = flagged.difference(*imported.values())
    result = {}
    for part, weights in masks.items():
        moved = {name for name, weight in weights.items() if weight > 0}
        listed = (imported.get(part, set()) & flagged | added & moved) & set(weights)
        result[part] = [
            bone.name for bone in armature.data.bones if bone.name in listed
        ]
    return result


def rig_part_mask_names(armature) -> tuple[str, ...]:
    return tuple(_stored_part_masks(armature))


def source_rig_paths(armature) -> tuple[str, ...]:
    """Collect active source parts, including legacy single-rig import metadata"""
    data = getattr(armature, "data", {})
    return source_rig_paths_from(
        armature.get(METARIG_PART_LEDGER_KEY, "[]"),
        armature.get("cp77_rig_merge_order") or (),
        (
            str(owner.get(key, "") or "")
            for owner in (armature, data)
            for key in ("rig", "cp77_source_rig_file")
        ),
    )


def store_rig_part_documents(armature, documents: Mapping[str, dict]) -> None:
    """Keep the rig documents of armature's parts on it, by part path, for the tools that read a part's rig"""
    armature.data[RIG_PART_DOCUMENTS_KEY] = encode_json_document(dict(documents))


def _stored_documents(payload: str) -> dict:
    documents = _STORED_DOCUMENTS.get(payload)
    if documents is None:
        documents = {
            local_path_key(path): document
            for path, document in decode_rig_part_documents(payload).items()
        }
        store_bounded(
            _STORED_DOCUMENTS, payload, documents, limit=_STORED_DOCUMENT_LIMIT
        )
    return documents


def stored_rig_part_document(path):
    """The rig document a MetaRig in the file carries for the part path path, or None"""
    key = local_path_key(path)
    for armature in bpy.data.armatures:
        payload = armature.get(RIG_PART_DOCUMENTS_KEY)
        if payload:
            document = _stored_documents(str(payload)).get(key)
            if document is not None:
                return document
    return None


def source_rig_part_bindings(armature) -> tuple[dict[str, str], ...]:
    return decode_rig_part_bindings(armature.get("cp77_metarig_part_bindings", "[]"))


def imported_bone_names(armature):
    """Legacy imports already stamp each source bone, so ownership is never inferred by exclusion"""
    source_names = tuple(str(name) for name in armature.data.get("boneNames", ()))
    result = set()
    for bone in armature.data.bones:
        source = str(bone.get("cp77_rig_source_name", "") or "")
        index = bone.get("cp77_rig_index")
        if source == bone.name or (
            not source
            and isinstance(index, int)
            and 0 <= index < len(source_names)
            and source_names[index] == bone.name
        ):
            result.add(bone.name)
    return frozenset(result)


def stored_json_array(owner, key: str) -> list:
    return json_array(owner.get(key, "[]"))


def metarig_user_edits(owner) -> MetaRigUserEdits:
    return MetaRigUserEdits.decode(
        owner.get(METARIG_PART_OVERRIDES_KEY, "{}"),
        owner.get(METARIG_USER_ADDITIONS_KEY, "[]"),
        owner.get(METARIG_REMOVED_PARTS_KEY, "[]"),
        owner.get(METARIG_REMOVED_SLOTS_KEY, "[]"),
    )


def effective_metarig_part_ledger(existing_rig, source_paths):
    return resolve_metarig_part_ledger(source_paths, metarig_user_edits(existing_rig))


def metarig_part_ledger(armature) -> tuple[dict, ...]:
    """The armature's active MetaRig parts, falling back to its legacy source-rig metadata"""
    if armature is None or getattr(armature, "type", None) != "ARMATURE":
        return ()
    entries = decode_metarig_part_ledger(armature.get(METARIG_PART_LEDGER_KEY, "[]"))
    if entries:
        return entries
    return tuple(
        {
            "source_path": normalized_part_path(value),
            "path": normalized_part_path(value),
            "user_addition": False,
        }
        for value in source_rig_paths(armature)
        if value
    )


def _record_entity_part_edit(entity, operation, *, old_path, new_path) -> None:
    """File an entity armature's part edit: an addition with the shown appearance, the rest with the part's owner"""
    record = entity_record(entity)
    appearance = appearance_record(record.shown)
    owners = tuple(owner for owner in (record, appearance) if owner is not None)

    def snapshot():
        return [(owner, rig_parts(owner)) for owner in owners]

    previous = snapshot()

    def restore():
        with quiet_records():
            for owner, parts in previous:
                write_rig_parts(owner, parts)

    track_mutation(
        ("entity-rig-parts", rna_identity(entity)), restore, label="MetaRig part edit"
    )
    with quiet_records():
        if operation == "ADD":
            target = appearance or record
            write_rig_parts(
                target,
                (*rig_parts(target), RigPart("", "", new_path, "", added=True)),
            )
            return
        key = part_path_key(old_path)
        for owner in owners:
            parts = list(rig_parts(owner))
            index = next(
                (
                    index
                    for index, part in enumerate(parts)
                    if not part.removed and part_path_key(part.path) == key
                ),
                None,
            )
            if index is None:
                continue
            part = parts[index]
            if operation == "REPLACE":
                parts[index] = replace(part, path=new_path)
            elif part.added:
                del parts[index]
            else:
                parts[index] = replace(part, removed=True)
            write_rig_parts(owner, parts)
            return


def record_metarig_user_edit(
    target,
    operation,
    *,
    source_path="",
    old_path="",
    new_path="",
    user_addition=False,
) -> None:
    """Record a user ADD, REPLACE or REMOVE so the armature's ledger reproduces it: on an entity's records, else on the armature"""
    entity = entity_for_rig(target)
    if entity is not None:
        _record_entity_part_edit(
            entity, operation, old_path=old_path, new_path=new_path
        )
        return
    edits = apply_metarig_user_edit(
        metarig_user_edits(target),
        operation,
        source_path=source_path,
        old_path=old_path,
        new_path=new_path,
        user_addition=user_addition,
    )
    for key, text in edits.encoded().items():
        target[key] = text


def rig_part_items(armature) -> list[tuple[str, str, str]]:
    """The armature's MetaRig parts as enum items"""
    return [
        (path, resource_stem(path, ".rig.json") or path, path)
        for path in source_rig_paths(armature)
    ]


def default_rig_part(armature, filepath: str) -> str:
    """The part the preview binds the graph to without a pick"""
    paths = source_rig_paths(armature)
    try:
        return paths[
            resolve_owner_index(filepath, paths, source_rig_part_bindings(armature))
        ]
    except ValueError:
        return paths[0] if paths else ""
