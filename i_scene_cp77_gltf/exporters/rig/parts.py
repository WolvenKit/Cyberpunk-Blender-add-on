from __future__ import annotations

from ...animation.domain.rig.masks import engine_part_mask
from ...assetio.values import cname_entry, cname_text, cname_texts
from ...blender.rig_metadata import rig_part_masks, rig_part_rotation_ms


def _single_bone(name: str, weight: float) -> dict:
    return {"$type": "animRigPartBone", "bone": cname_entry(name), "weight": weight}


def write_parts(root: dict, armature, bones, export_names) -> None:
    """Each rig part's bones and model-space rotation bones as the armature holds them"""
    parts = root.get("parts")
    if not isinstance(parts, list):
        return
    export_name = {str(bone.name): name for bone, name in zip(bones, export_names)}
    order = {name: index for index, name in enumerate(export_names)}
    masks = rig_part_masks(armature)
    rotation = rig_part_rotation_ms(armature)
    parents = root.get("boneParentIndexes") or ()
    for part in parts:
        if not isinstance(part, dict):
            continue
        # The game rebuilds both at load.
        part["mask"] = []
        part["maskRotMS"] = []
        name = cname_text(part.get("name"))
        if name not in masks:
            continue
        weights = {
            export_name[bone]: weight
            for bone, weight in masks[name].items()
            if bone in export_name
        }
        moved = sorted(
            (bone for bone, weight in weights.items() if weight > 0),
            key=order.__getitem__,
        )
        defined = engine_part_mask(part, export_names, parents)
        # The game's definition, trees and inherited weights, stays while it moves the same bones.
        if set(moved) != {
            export_names[i] for i, weight in defined.items() if weight > 0
        }:
            part["singleBones"] = [_single_bone(bone, weights[bone]) for bone in moved]
            part["treeBones"] = []
        listed = [
            export_name[bone] for bone in rotation.get(name, ()) if bone in export_name
        ]
        if set(listed) != set(cname_texts(part.get("bonesWithRotationInModelSpace"))):
            part["bonesWithRotationInModelSpace"] = [
                cname_entry(bone) for bone in sorted(listed, key=order.__getitem__)
            ]
