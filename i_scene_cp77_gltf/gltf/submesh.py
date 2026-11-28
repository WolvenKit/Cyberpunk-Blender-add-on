from __future__ import annotations

import re
from functools import lru_cache

SUBMESH_PATTERN = re.compile(r"submesh_(\d+)", re.IGNORECASE)
LOD_PATTERN = re.compile(r"LOD_(\d+)", re.IGNORECASE)
# WolvenKit names a double-sided submesh with this suffix and rebuilds it from that name.
DOUBLED_SUFFIX = "_doubled"
_DOUBLED_PATTERN = re.compile(r"_doubled(?:\.\d+)?$", re.IGNORECASE)


def submesh_index_from_name(name, fallback=None):
    match = SUBMESH_PATTERN.search(str(name or ""))
    return int(match.group(1)) if match else fallback


def lod_from_name(name, fallback=1):
    match = LOD_PATTERN.search(str(name or ""))
    return int(match.group(1)) if match else fallback


def is_doubled(name) -> bool:
    """Whether a submesh's name marks it double-sided"""
    return bool(_DOUBLED_PATTERN.search(str(name or "")))


def submesh_name(index, lod=1, *, doubled=False, count=0):
    """The name a mesh exports under as submesh index of count, of detail level lod, double-sided ones keeping _doubled"""
    # WolvenKit orders submeshes by name, so every index takes as many digits as the last one (two at least).
    digits = max(2, len(str(max(int(count) - 1, 0))))
    return f"submesh_{int(index):0{digits}d}_LOD_{int(lod)}" + (
        DOUBLED_SUFFIX if doubled else ""
    )


@lru_cache(maxsize=4096)
def _submesh_index_from_names(object_name, material_names):
    index = submesh_index_from_name(object_name, None)
    if index is not None:
        return index
    for material_name in material_names:
        index = submesh_index_from_name(material_name, None)
        if index is not None:
            return index
    return None


def submesh_index_for_object(obj, fallback=None):
    try:
        name = str(getattr(obj, "name", "") or "")
        data = getattr(obj, "data", None)
        materials = getattr(data, "materials", ()) if data is not None else ()
        material_names = tuple(
            str(getattr(material, "name", "") or "")
            for material in materials
            if material is not None
        )
    except (AttributeError, ReferenceError, RuntimeError, TypeError):
        name, material_names = "", ()
    index = _submesh_index_from_names(name, material_names)
    return fallback if index is None else index
