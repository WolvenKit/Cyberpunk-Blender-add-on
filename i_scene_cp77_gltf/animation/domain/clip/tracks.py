from collections import defaultdict

import numpy as np

from ....bartmoss.curve import ordered_key_samples
from ....core.log import get_logger, log_once
from ...model.clip.metadata import FPS

_LOG = get_logger(__name__)

TRACK_ACTION_GROUP_NAME = "Track Keys"


def entry_value(d, key, default=None):
    """d[key] for mappings and keyed sequences, falling back to an attribute of that name"""
    try:
        return d.get(key, default)
    except AttributeError as error:
        log_once(
            _LOG,
            "DEBUG",
            ("entry_value", type(error).__name__),
            "entry value: fell back after %s",
            error,
            exc_info=True,
        )
        try:
            return d[key]
        except (IndexError, KeyError, TypeError):
            return getattr(d, key, default)


def track_property_name(index, name_map):
    if name_map and index in name_map:
        return name_map[index]
    return f"T{index:02d}"


def aligned_track_curve(raw_keys):
    count = len(raw_keys)
    frames = np.fromiter(
        (float(entry_value(item, "time", 0.0)) * FPS for item in raw_keys),
        dtype=np.float64,
        count=count,
    )
    values = np.fromiter(
        (float(entry_value(item, "value", 0.0)) for item in raw_keys),
        dtype=np.float64,
        count=count,
    )
    return ordered_key_samples(frames, values, collapse_constant=True)


def _compressed_track_dt(a: float, b: float) -> float:
    return abs(float(b) - float(a)) ** 0.5


def compressed_track_segment_tangents(p0, p1, p2, p3):
    threshold = 1e-4
    dt0 = _compressed_track_dt(p0, p1)
    dt1 = _compressed_track_dt(p1, p2)
    dt2 = _compressed_track_dt(p2, p3)
    if dt1 < threshold:
        dt1 = 1.0
    if dt0 < threshold:
        dt0 = dt1
    if dt2 < threshold:
        dt2 = dt1

    t1 = (p1 - p0) / dt0 - (p2 - p0) / (dt0 + dt1) + (p2 - p1) / dt1
    t2 = (p2 - p1) / dt1 - (p3 - p1) / (dt1 + dt2) + (p3 - p2) / dt2
    return t1 * dt1, t2 * dt1


def prepare_track_curves(
    track_keys,
    const_track_keys,
    *,
    prefer_simd=False,
):
    animated = defaultdict(list)
    constants = defaultdict(list)
    all_indices = set()

    for entry in track_keys:
        index = entry_value(entry, "trackIndex")
        if index is None:
            continue
        index = int(index)
        animated[index].append(entry)
        all_indices.add(index)

    for entry in const_track_keys:
        index = entry_value(entry, "trackIndex")
        if index is None:
            continue
        index = int(index)
        constants[index].append(
            (
                float(entry_value(entry, "time", 0.0)),
                float(entry_value(entry, "value", 0.0)),
            )
        )
        all_indices.add(index)

    curves = {}
    for index in sorted(all_indices):
        raw_keys = animated.get(index)
        if raw_keys:
            frames, values = aligned_track_curve(raw_keys)
            curves[index] = (
                frames,
                values,
                "LINEAR" if prefer_simd else "BEZIER",
            )
            continue

        keys = constants.get(index, ())
        if not keys:
            continue
        # The key sits at the time the game stores for the constant; its value holds for the whole clip.
        time, value = keys[-1]
        curves[index] = (
            np.asarray((time * FPS,), dtype=np.float64),
            np.asarray((value,), dtype=np.float64),
            "CONSTANT",
        )

    return curves, tuple(sorted(all_indices))


FACIAL_RANGE_2 = frozenset({1, 2, 7, 8})
_FACIAL_ENVELOPE_DESCRIPTIONS = {
    0: "Face envelope — master facial weight",
    1: "Upper face envelope (0–2)",
    2: "Lower face envelope (0–2)",
    3: "Anti-stretch envelope",
    4: "Lipsync envelope — master lipsync weight",
    5: "Lipsync left-side envelope",
    6: "Lipsync right-side envelope",
    7: "JALI jaw slider (0–2)",
    8: "JALI lips slider (0–2)",
    9: "Muzzle lips",
    10: "Muzzle eyes",
    11: "Muzzle brows",
    12: "Muzzle eye directions",
}


def facial_track_description(index, name, segments):
    if index in _FACIAL_ENVELOPE_DESCRIPTIONS:
        return _FACIAL_ENVELOPE_DESCRIPTIONS[index]
    if segments is None:
        return f"Facial track {index}: {name}"
    if segments.main_start <= index < segments.main_end:
        return f"Main pose weight — {name}"
    if segments.lipsync_ovr_start <= index < segments.lipsync_ovr_end:
        return f"Lipsync override weight — {name}"
    if segments.lipsync_out_start <= index < segments.lipsync_out_end:
        return f"[OUTPUT] Lipsync pose output — {name}"
    if segments.wrinkle_start <= index < segments.wrinkle_end:
        return f"[OUTPUT] Wrinkle weight — {name}"
    return name


def sparse_track_indices(values, threshold: float = 0.005) -> np.ndarray:
    """Frames to key so LINEAR interpolation stays within 2 * threshold of every value"""
    track_values = np.asarray(values, dtype=np.float64)
    frame_count = len(track_values)
    if frame_count == 0:
        return np.empty(0, dtype=np.intp)
    threshold = float(threshold)
    first = float(track_values[0])
    if not np.any(np.abs(track_values - first) > threshold):
        return np.asarray(
            [0] if frame_count == 1 else [0, frame_count - 1], dtype=np.intp
        )
    selected = [0]
    previous_value = first
    last = frame_count - 1
    for frame_index, current in enumerate(track_values.tolist()[1:], start=1):
        if frame_index == last or abs(current - previous_value) > threshold:
            if frame_index - selected[-1] > 1:
                selected.append(frame_index - 1)
            selected.append(frame_index)
            previous_value = current
    return np.asarray(selected, dtype=np.intp)
