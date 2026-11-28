from __future__ import annotations

import copy
import math

import bpy
import numpy as np

from ..animation.domain.clip.additive import is_additive_animation_type
from ..animation.model.clip.binding import (
    ActionBinding,
    TrackBinding,
    create_track_binding,
)
from ..animation.model.clip.metadata import (
    ACTION_DEFAULTS,
    ANIMATION_SCHEMA,
    IMPORTED_NAME_KEY,
    OPTIMIZATION_HINT_DEFAULTS,
    SKIN_EXTRAS_SNAPSHOT_KEY,
    SOURCE_NAME_KEY,
    SOURCE_REST_SNAPSHOT_KEY,
    decode_json_snapshot,
    indexed_strings,
    normalize_animation_extras,
)
from ..assetio.values import json_text, plain_value
from ..core.log import get_logger, log_once
from .event_storage import load_events_to_collection
from .transactions import track_created_datablock

_LOG = get_logger(__name__)


def action_playback_frame_domain(action) -> tuple[float, float]:
    """The action's frame range, its Manual Frame Range when set, otherwise the span of its keys"""
    try:
        start, end = (float(value) for value in action.frame_range)
    except (AttributeError, TypeError, ValueError) as error:
        log_once(
            _LOG,
            "DEBUG",
            ("action_playback_frame_domain", type(error).__name__),
            "action playback frame domain: fell back after %s",
            error,
            exc_info=True,
        )
        start = end = 0.0
    if end <= start:
        end = start + 1.0
    return start, end


def action_playback_frame_bounds(action) -> tuple[int, int]:
    start, end = action_playback_frame_domain(action)
    return math.floor(start), math.ceil(end)


def action_is_additive(action) -> bool:
    """Whether the action's animationType is one of the additive types"""
    return is_additive_animation_type(action.get("animationType", "Normal"))


def store_json_snapshot(owner, key: str, value) -> None:
    owner[key] = json_text(value)


def load_json_snapshot(owner, key: str) -> dict:
    return decode_json_snapshot(owner.get(key) if owner is not None else None)


def ensure_action_defaults(action) -> None:
    for key, default in ACTION_DEFAULTS.items():
        if key not in action:
            action[key] = copy.deepcopy(default)

    action["schema"] = copy.deepcopy(ANIMATION_SCHEMA)

    hints = plain_value(action.get("optimizationHints"))
    if not isinstance(hints, dict):
        action["optimizationHints"] = copy.deepcopy(OPTIMIZATION_HINT_DEFAULTS)
    else:
        for key, default in OPTIMIZATION_HINT_DEFAULTS.items():
            if key not in hints:
                hints[key] = copy.deepcopy(default)
        action["optimizationHints"] = hints


def apply_action_extras(action, extras, *, load_events=True) -> bool:
    """Store a clip's extras fields on its action and its events in the action's event list"""
    normalized = normalize_animation_extras(
        extras,
        label=f"Animation {getattr(action, 'name', '<unnamed>')!r} extras",
    )
    # An ID property assignment copies the value into Blender, so the defaults stay untouched without a deep copy.
    for key, default in ACTION_DEFAULTS.items():
        action[key] = normalized.get(key, default)

    if not load_events:
        return False
    try:
        return load_events_to_collection(action, normalized["animEvents"] or [])
    except (AttributeError, RuntimeError, TypeError, ValueError) as error:
        _LOG.warning(
            "Could not load animation events for %r: %s",
            action.name,
            error,
            exc_info=True,
        )
        return False


def apply_skin_extras(armature, extras) -> None:
    if armature is None or getattr(armature, "type", None) != "ARMATURE":
        return
    if not isinstance(extras, dict):
        return
    store_json_snapshot(armature, SKIN_EXTRAS_SNAPSHOT_KEY, extras)
    rig_path = extras.get("rigPath")
    if rig_path is not None:
        armature["rigPath"] = plain_value(rig_path)
    bone_names = extras.get("boneNames")
    if bone_names:
        armature["boneNames"] = [str(value) for value in bone_names]
    parent_indices = extras.get("boneParentIndexes")
    if parent_indices:
        armature["boneParentIndexes"] = [int(value) for value in parent_indices]
    track_names = extras.get("trackNames")
    if track_names is not None:
        armature["trackNames"] = {
            str(index): str(name) for index, name in enumerate(track_names)
        }


def clip_action_name(clip_name: str, armature) -> str:
    """The clip's own name, or the name qualified by the armature when another Action already has it"""
    if bpy.data.actions.get(clip_name) is None:
        return clip_name
    return f"{clip_name} [{armature.name}]"


def new_clip_action(clip_name: str, armature):
    """A new Action for the clip on armature, tracked by the running import and kept by a fake user"""
    action = track_created_datablock(
        "actions", bpy.data.actions.new(clip_action_name(clip_name, armature))
    )
    action.use_fake_user = True
    return action


def store_action_source(
    action, *, source_name: str, skin=None, source_rest=None
) -> None:
    """Record source identity separately from Blender's unique datablock names"""
    action[SOURCE_NAME_KEY] = str(source_name)
    action[IMPORTED_NAME_KEY] = str(action.name)
    if isinstance(skin, dict):
        store_json_snapshot(action, SKIN_EXTRAS_SNAPSHOT_KEY, skin)
    if isinstance(source_rest, dict):
        store_json_snapshot(action, SOURCE_REST_SNAPSHOT_KEY, source_rest)


def action_export_name(action) -> str:
    """Preserve imported clip identity until the user explicitly renames its Action"""
    current_name = str(action.name)
    source_name = action.get(SOURCE_NAME_KEY)
    imported_name = action.get(IMPORTED_NAME_KEY)
    if isinstance(source_name, str) and source_name and current_name == imported_name:
        return source_name
    return current_name


def armature_track_names(armature) -> list[str]:
    if armature is None or getattr(armature, "type", None) != "ARMATURE":
        return []
    for owner in (armature, getattr(armature, "data", None)):
        if owner is None:
            continue
        names = indexed_strings(owner.get("trackNames"))
        if names:
            return names
    return []


def armature_skin_extras(armature) -> dict:
    if armature is None or getattr(armature, "type", None) != "ARMATURE":
        return {}
    skin = load_json_snapshot(armature, SKIN_EXTRAS_SNAPSHOT_KEY)
    skin.setdefault("rigPath", str(armature.get("rigPath", "")))
    bone_names = indexed_strings(armature.get("boneNames"))
    if bone_names:
        skin.setdefault("boneNames", bone_names)
    parents = armature.get("boneParentIndexes")
    if parents is not None:
        skin.setdefault("boneParentIndexes", [int(value) for value in parents])
    track_names = armature_track_names(armature)
    if track_names:
        skin.setdefault("trackNames", track_names)
    return skin


def action_skin_extras(action, armature=None) -> dict:
    snapshot = load_json_snapshot(action, SKIN_EXTRAS_SNAPSHOT_KEY)
    return snapshot if snapshot else armature_skin_extras(armature)


def action_source_rest(action, armature=None) -> dict:
    snapshot = load_json_snapshot(action, SOURCE_REST_SNAPSHOT_KEY)
    return (
        snapshot if snapshot else load_json_snapshot(armature, SOURCE_REST_SNAPSHOT_KEY)
    )


def action_track_names(action, armature=None, skin=None) -> list[str]:
    source = skin if isinstance(skin, dict) else action_skin_extras(action, armature)
    if isinstance(source, dict) and "trackNames" in source:
        return indexed_strings(source.get("trackNames"))
    return armature_track_names(armature)


def resolve_track_binding(action=None, armature=None, skin=None) -> TrackBinding:
    return create_track_binding(action_track_names(action, armature, skin))


def resolve_action_binding(action, armature=None) -> ActionBinding:
    skin = action_skin_extras(action, armature)
    return ActionBinding(
        skin=skin,
        source_rest=action_source_rest(action, armature),
        tracks=resolve_track_binding(action, armature, skin),
    )


def action_frame_range(action) -> tuple[float, float]:
    """The frames a clip exports, its Manual Frame Range when set, otherwise the span of its keys"""
    start, end = (float(value) for value in action.frame_range)
    if not np.isfinite(start) or not np.isfinite(end) or end < start:
        raise ValueError("The action has an invalid frame range.")
    return start, end
