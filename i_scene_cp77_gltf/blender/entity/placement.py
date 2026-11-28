from __future__ import annotations

from ...bartmoss.matrix import flatten_matrix
from ..matrix import matrix_from_flat

RESOURCE_SPACE_MATRIX_KEY = "cp77_resource_space_matrix"


def store_resource_frame(obj, resource_matrix) -> None:
    """Record obj's frame inside the component its mesh is placed by, as its mesh import placed it"""
    obj[RESOURCE_SPACE_MATRIX_KEY] = flatten_matrix(resource_matrix).tolist()


def resource_frame(obj):
    """obj's frame inside its component, as imported, or None"""
    return matrix_from_flat(obj.get(RESOURCE_SPACE_MATRIX_KEY) or ())
