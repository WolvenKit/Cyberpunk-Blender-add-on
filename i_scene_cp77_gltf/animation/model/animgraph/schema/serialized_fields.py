from __future__ import annotations

import copy
from collections.abc import Mapping
from typing import Any

# The fields WolvenKit reads and writes for each animgraph class, with the value a fresh instance holds. A class with
# no entry isn't checked.
_CLASSES: dict[str, dict[str, Mapping]] = {}


def install(classes: Mapping[str, Any]) -> None:
    """Replace the field lists with the bundled ones"""
    _CLASSES.clear()
    for name, info in (classes or {}).items():
        fields = info.get("fields") if isinstance(info, Mapping) else None
        if isinstance(fields, Mapping):
            _CLASSES[str(name)] = dict(fields)


def accepts(red_type: str, field: str) -> bool:
    """Whether WolvenKit reads field on red_type, true for a class it has no list for"""
    fields = _CLASSES.get(red_type)
    return fields is None or field in fields


def refuses_null(red_type: str, field: str) -> bool:
    """Whether WolvenKit fails to write red_type with field left null"""
    entry = _CLASSES.get(red_type, {}).get(field)
    return isinstance(entry, Mapping) and entry.get("nullOk") is False


def field_type(red_type: str, field: str) -> str:
    """The RED type of field on red_type, or '' when unknown"""
    entry = _CLASSES.get(red_type, {}).get(field)
    return str(entry.get("type", "") or "") if isinstance(entry, Mapping) else ""


def default(red_type: str, field: str) -> Any:
    """The value field holds on a fresh red_type"""
    return copy.deepcopy(_CLASSES[red_type][field].get("default"))


def problems(document: Any) -> list[str]:
    """What WolvenKit would refuse in document, a field it doesn't read or a null where it needs a value"""
    found = set()

    def walk(value):
        if isinstance(value, Mapping):
            red_type = value.get("$type")
            fields = _CLASSES.get(red_type) if isinstance(red_type, str) else None
            if fields is not None:
                for key, item in value.items():
                    if key == "$type":
                        continue
                    if key not in fields:
                        found.add(f"WolvenKit refuses {red_type}.{key}")
                    elif item is None and refuses_null(red_type, key):
                        found.add(f"WolvenKit can't write {red_type}.{key} as null")
            for item in value.values():
                walk(item)
        elif isinstance(value, list):
            for item in value:
                walk(item)

    walk(document)
    return sorted(found)
