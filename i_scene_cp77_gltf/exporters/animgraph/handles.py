from typing import Any

from ...assetio.handles import document_dicts

NEW_PREFIX = "new:"
_ID_KEYS = ("HandleId", "HandleRefId")


def finalize_new_handles(root_chunk: dict[str, Any]) -> dict[str, str]:
    """Replace new: handle ids in place and return the mapping to numeric ids"""
    maximum = 0
    order: list[str] = []
    seen = set()
    for value in document_dicts(root_chunk):
        for key in _ID_KEYS:
            handle = value.get(key)
            if not isinstance(handle, str):
                continue
            if handle.startswith(NEW_PREFIX):
                if handle not in seen:
                    seen.add(handle)
                    order.append(handle)
            elif key == "HandleId" and handle.isascii() and handle.isdecimal():
                maximum = max(maximum, int(handle))
    mapping = {handle: str(maximum + 1 + index) for index, handle in enumerate(order)}
    if mapping:
        for value in document_dicts(root_chunk):
            for key in _ID_KEYS:
                handle = value.get(key)
                if isinstance(handle, str) and handle in mapping:
                    value[key] = mapping[handle]
    return mapping
