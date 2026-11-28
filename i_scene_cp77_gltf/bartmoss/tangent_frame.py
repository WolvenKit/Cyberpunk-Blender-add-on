from __future__ import annotations

import numpy as np

from .geometry import orthogonal_vector, unit_vectors

_USABLE_LENGTH = 1.0e-6
_UP = (0.0, 0.0, 1.0)


def _usable(vectors) -> np.ndarray:
    lengths = np.linalg.norm(vectors, axis=1)
    return np.isfinite(lengths) & (lengths > _USABLE_LENGTH)


def _vertex_sums(values, usable, corner_vertices, vertex_count) -> np.ndarray:
    """Each corner's vertex total of the usable values of all its corners"""
    sums = np.zeros((vertex_count, 3), dtype=np.float64)
    np.add.at(sums, corner_vertices[usable], values[usable])
    return sums[corner_vertices]


def _along_surface(values, normals) -> np.ndarray:
    return values - normals * np.einsum("ij,ij->i", values, normals)[:, None]


def triangle_binormals(positions, uvs) -> np.ndarray:
    """Each triangle's dP/dv scaled by its UV area, zero where its UVs have no area or aren't finite"""
    positions = np.asarray(positions, dtype=np.float64)
    uvs = np.asarray(uvs, dtype=np.float64)
    e1, e2 = positions[:, 1] - positions[:, 0], positions[:, 2] - positions[:, 0]
    with np.errstate(invalid="ignore"):
        d1, d2 = uvs[:, 1] - uvs[:, 0], uvs[:, 2] - uvs[:, 0]
        det = d1[:, 0] * d2[:, 1] - d2[:, 0] * d1[:, 1]
        scaled = (e2 * d1[:, 0:1] - e1 * d2[:, 0:1]) * np.sign(det)[:, None]
    scaled[~np.all(np.isfinite(scaled), axis=1)] = 0.0
    return scaled


def corner_binormals(binormals, triangle_corners, corner_count) -> np.ndarray:
    """Each corner's total of the binormals of the triangles it belongs to"""
    result = np.zeros((corner_count, 3), dtype=np.float64)
    np.add.at(
        result,
        np.asarray(triangle_corners).reshape(-1),
        np.repeat(binormals, 3, axis=0),
    )
    return result


def repair_normals(normals, corner_vertices, vertex_count) -> tuple[np.ndarray, int]:
    """Unit corner normals, a corner without one taking its vertex's other corners', else up"""
    normals = np.asarray(normals, dtype=np.float64)
    usable = _usable(normals)
    if np.all(usable):
        return unit_vectors(normals), 0
    result = np.where(usable[:, None], normals, 0.0)
    missing = ~usable
    shared = _vertex_sums(result, usable, corner_vertices, vertex_count)[missing]
    shared[~_usable(shared)] = _UP
    result[missing] = shared
    return unit_vectors(result), int(np.count_nonzero(missing))


def repair_tangents(
    tangents, normals, corner_vertices, vertex_count
) -> tuple[np.ndarray, int]:
    """Unit tangents along the surface, a corner without one taking its vertex's other corners', else its normal's"""
    normals = np.asarray(normals, dtype=np.float64)
    tangents = (
        np.asarray(tangents, dtype=np.float64)
        if tangents is not None
        else np.zeros_like(normals)
    )
    with np.errstate(invalid="ignore"):
        result = _along_surface(tangents, normals)
    usable = _usable(result)
    if np.all(usable):
        return unit_vectors(result), 0
    result[~usable] = 0.0
    missing = ~usable
    shared = _along_surface(
        _vertex_sums(unit_vectors(result), usable, corner_vertices, vertex_count),
        normals,
    )[missing]
    built = ~_usable(shared)
    if np.any(built):
        shared[built] = [
            orthogonal_vector(normal) for normal in normals[missing][built]
        ]
    result[missing] = shared
    return unit_vectors(result), int(np.count_nonzero(missing))


def corner_frame_groups(corner_vertices, normals, signs, cosine) -> np.ndarray:
    """A group number per corner: corners of one vertex with one tangent sign whose normals are within cosine of the group's first"""
    normals = np.asarray(normals, dtype=np.float64)
    owners = np.asarray(corner_vertices, dtype=np.int64) * 2 + (np.asarray(signs) < 0)
    groups = np.empty(owners.shape[0], dtype=np.int64)
    remaining = np.arange(owners.shape[0])
    count = 0
    while remaining.size:
        found, first, local = np.unique(
            owners[remaining], return_index=True, return_inverse=True
        )
        local = local.reshape(-1)
        leaders = remaining[first][local]
        close = np.einsum("ij,ij->i", normals[remaining], normals[leaders]) >= cosine
        groups[remaining[close]] = count + local[close]
        count += found.shape[0]
        remaining = remaining[~close]
    return groups


def group_means(values, groups) -> np.ndarray:
    """Each corner's value replaced by the mean of its group's"""
    values = np.asarray(values, dtype=np.float64)
    counts = np.bincount(groups)
    sums = np.stack(
        [
            np.bincount(groups, weights=values[:, axis], minlength=counts.shape[0])
            for axis in range(values.shape[1])
        ],
        axis=1,
    )
    return (sums / np.maximum(counts, 1)[:, None])[groups]


def welded_frames(groups, normals, tangents) -> tuple[np.ndarray, np.ndarray]:
    """Each group's mean normal and its mean tangent along that normal, on every corner of the group"""
    normals = np.asarray(normals, dtype=np.float64)
    tangents = np.asarray(tangents, dtype=np.float64)
    welded = unit_vectors(group_means(normals, groups))
    along = _along_surface(group_means(tangents, groups), welded)
    # Tangents that cancel out leave each corner its own, laid along the shared normal.
    lost = ~_usable(along)
    along[lost] = _along_surface(tangents[lost], welded[lost])
    built = ~_usable(along)
    if np.any(built):
        along[built] = [orthogonal_vector(normal) for normal in welded[built]]
    return welded, unit_vectors(along)


def tangent_signs(
    normals, tangents, binormals, corner_vertices, vertex_count, fallback
) -> np.ndarray:
    """The sign of dot(cross(N, T), B) per corner, else of its vertex's binormals, else fallback"""
    frames = np.cross(
        np.asarray(normals, dtype=np.float64), np.asarray(tangents, dtype=np.float64)
    )

    def decided(vectors):
        alignment = np.einsum("ij,ij->i", frames, vectors)
        return np.sign(alignment), np.abs(alignment) > 1e-6 * np.linalg.norm(
            vectors, axis=1
        )

    signs, known = decided(binormals)
    if not np.all(known):
        shared, shared_known = decided(
            _vertex_sums(
                binormals,
                np.ones(len(binormals), dtype=bool),
                corner_vertices,
                vertex_count,
            )
        )
        signs = np.where(
            known,
            signs,
            np.where(shared_known, shared, np.asarray(fallback, dtype=np.float64)),
        )
    signs[signs == 0.0] = 1.0
    return signs.astype(np.float32)
