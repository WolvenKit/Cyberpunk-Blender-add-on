from __future__ import annotations

from ..assetio.values import json_array, json_text

EVENT_MARKER_STATE_KEY = "_cp77_event_markers_json"


def _event_marker_state(action):
    result = []
    for item in json_array(action.get(EVENT_MARKER_STATE_KEY)):
        if isinstance(item, list) and len(item) == 2:
            try:
                result.append((str(item[0]), int(item[1])))
            except (TypeError, ValueError):
                pass
    return result


def user_markers(action):
    """The name and frame of each pose marker the event list did not generate"""
    pending = _event_marker_state(action)
    result = []
    for marker in action.pose_markers:
        key = (str(marker.name), int(marker.frame))
        if key in pending:
            pending.remove(key)
        else:
            result.append(key)
    return result


def sync_markers_from_events(action):
    if action is None:
        return
    previous = _event_marker_state(action)
    pending = list(previous)
    for marker in tuple(action.pose_markers):
        key = (str(marker.name), int(marker.frame))
        try:
            index = pending.index(key)
        except ValueError:
            continue
        action.pose_markers.remove(marker)
        pending.pop(index)

    current = []
    for event in getattr(action, "cp77_anim_events", ()):
        marker = action.pose_markers.new(event.event_name or event.event_type)
        marker.frame = event.start_frame
        current.append([str(marker.name), int(marker.frame)])
    action[EVENT_MARKER_STATE_KEY] = json_text(current)
