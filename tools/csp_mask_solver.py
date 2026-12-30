
"""Recover a CSP vertex mask from protected geometry alone (approximate).

CSP protects a KN5 by perturbing every vertex by +-delta on each axis,
mirroring the normal components and mirroring U/V, and by replacing the
textures with placeholders. The real values live in the encrypted sidecar,
so without the salt the mask is unknown.

The *body* is still a plain KN5, so the perturbation can be estimated
statistically: the unperturbed surface is smooth, the perturbation is
i.i.d. +-delta noise. This module rebuilds a mask that undoes most of
that noise.

What this is and is not
------------------------
It is NOT decryption. The reconstruction is a denoiser with a measurable
error, measured against the real masks of the models whose salt is known:

    position bits   ~69% correct (random = 50%)
    normal bits     ~80% correct
    UV mirror bits  no usable signal

so the caller must treat the result as "an approximation of the original
geometry", never as the original. The engine used here (first-order edge
energy) also prefers a slightly flatter surface than the true one
(E(solved) < E(truth)), i.e. it smooths a little too much.
"""

from __future__ import annotations

import numpy as np

# (mask bit, array axis) pairs, matching CSP's ApplyMaskV1
POSITION_BITS = ((0, 0), (1, 1), (2, 2))
NORMAL_BITS = ((3, 0), (4, 1), (5, 2))
UV_BITS = ((6, 0), (7, 1))


def _edge_list(indices: np.ndarray) -> np.ndarray:
    """Directed edge list (both directions) of a triangle list."""
    idx = np.asarray(indices, dtype=np.int64).reshape(-1, 3)
    return np.vstack([idx[:, [0, 1]], idx[:, [1, 2]], idx[:, [2, 0]]])


def _edge_energy(values: np.ndarray, edges: np.ndarray) -> float:
    d = values[edges[:, 1]] - values[edges[:, 0]]
    return float(np.dot(d, d))


def _icm_binary(current: np.ndarray, alternative: np.ndarray, edges: np.ndarray,
                 count: int, iterations: int = 250) -> np.ndarray:
    """Pick per vertex between two candidates so the surface gets smoothest.

    Jacobi iterated conditional modes: a vertex is flipped when doing so
    lowers the total edge energy. The best state seen is kept, because a
    Jacobi sweep can oscillate between two states.
    """
    x = current.copy()
    best = x.copy()
    best_energy = _edge_energy(x, edges)
    for _ in range(iterations):
        neighbour_sum = np.bincount(edges[:, 0], weights=x[edges[:, 1]], minlength=count)
        degree = np.bincount(edges[:, 0], minlength=count).astype(np.float64)
        delta_energy = (2.0 * (x - alternative) * neighbour_sum
                        + degree * (alternative * alternative - x * x))
        flip = delta_energy < -1e-15
        if not flip.any():
            break
        nxt = x.copy()
        nxt[flip] = alternative[flip]
        energy = _edge_energy(nxt, edges)
        if energy < best_energy - 1e-18:
            best_energy = energy
            best = nxt.copy()
        x = nxt
    return best


def _geometric_normals(positions: np.ndarray, indices: np.ndarray) -> np.ndarray:
    idx = np.asarray(indices, dtype=np.int64).reshape(-1, 3)
    face = np.cross(positions[idx[:, 1]] - positions[idx[:, 0]],
                    positions[idx[:, 2]] - positions[idx[:, 0]])
    acc = np.zeros_like(positions)
    for k in range(3):
        np.add.at(acc, idx[:, k], face)
    length = np.linalg.norm(acc, axis=1, keepdims=True)
    return acc / np.maximum(length, 1e-12)


def _uv_mirror_bits(uvs: np.ndarray, indices: np.ndarray) -> np.ndarray:
    """Recover the U/V mirror bits from the orientation of the UV triangles.

    A mirrored U or V flips the signed area of every triangle that touches
    the vertex. The mesh's dominant orientation gives the reference, and a
    vertex is mirrored when flipping one of its coordinates brings its
    triangles back into line with that reference.
    """
    idx = np.asarray(indices, dtype=np.int64).reshape(-1, 3)
    uv = np.asarray(uvs, dtype=np.float64)
    u = uv[:, 0]
    v = uv[:, 1]
    u0, u1, u2 = u[idx[:, 0]], u[idx[:, 1]], u[idx[:, 2]]
    v0, v1, v2 = v[idx[:, 0]], v[idx[:, 1]], v[idx[:, 2]]
    area = (u1 - u0) * (v2 - v0) - (u2 - u0) * (v1 - v0)

    sign = np.sign(area)
    counts = np.bincount((sign + 1).astype(np.int64), minlength=3)
    reference = 1 if counts[2] >= counts[0] else -1

    bits = np.zeros((uv.shape[0], 2), dtype=bool)
    # area of the triangle when u or v of one of its vertices is mirrored
    u_flip = np.empty((idx.shape[0], 3), dtype=np.float64)
    u_flip[:, 0] = area + (2.0 * u0 - 1.0) * (v2 - v1)
    u_flip[:, 1] = area + (2.0 * u1 - 1.0) * (v0 - v2)
    u_flip[:, 2] = area + (2.0 * u2 - 1.0) * (v1 - v0)
    v_flip = np.empty((idx.shape[0], 3), dtype=np.float64)
    v_flip[:, 0] = area + (u2 - u1)
    v_flip[:, 1] = area + (u0 - u2)
    v_flip[:, 2] = area + (u1 - u0)

    cur_ok = (np.sign(area) == reference)
    for hypothesis, table in ((0, u_flip), (1, v_flip)):
        improved = np.zeros(uv.shape[0], dtype=np.int64)
        for k in range(3):
            # for the vertex k of every triangle: does mirroring it help?
            better = (np.sign(table[:, k]) == reference) & ~cur_ok
            np.add.at(improved, idx[:, k], better.astype(np.int64))
        bits[:, hypothesis] = improved > 0
    return bits


def reconstruct_vertex_mask(positions: np.ndarray,
                            normals: np.ndarray,
                            uvs: np.ndarray,
                            indices: np.ndarray,
                            delta: float) -> tuple[bytes, dict]:
    """Rebuild one CSP vertex mask from the protected geometry.

    Returns the mask bytes (one byte per vertex, same layout CSP uses) and
    a small statistics dict. The mask is an approximation: the caller is
    expected to say so.
    """
    positions = np.asarray(positions, dtype=np.float64)
    normals = np.asarray(normals, dtype=np.float64)
    uvs = np.asarray(uvs, dtype=np.float64)
    count = positions.shape[0]
    edges = _edge_list(indices)

    solved = positions.copy()
    for axis in range(3):
        current = positions[:, axis] + delta
        alternative = positions[:, axis] - delta
        solved[:, axis] = _icm_binary(current, alternative, edges, count)

    position_flip = solved < positions           # correction is -delta -> bit set
    geo = _geometric_normals(solved, indices)
    normal_flip = (normals * geo) < 0.0
    uv_flip = _uv_mirror_bits(uvs, indices)

    mask = np.zeros(count, dtype=np.uint8)
    for bit, axis in POSITION_BITS:
        mask |= (position_flip[:, axis].astype(np.uint8) << bit)
    for bit, axis in NORMAL_BITS:
        mask |= (normal_flip[:, axis].astype(np.uint8) << bit)
    for bit, axis in UV_BITS:
        mask |= (uv_flip[:, axis].astype(np.uint8) << bit)

    stats = {
        "vertices": int(count),
        "position_bits_set": float(position_flip.mean()),
        "normal_bits_set": float(normal_flip.mean()),
        "uv_bits_set": float(uv_flip.mean()),
        "edge_energy_protected": _edge_energy(positions[:, 0], edges),
        "edge_energy_solved": _edge_energy(solved[:, 0], edges),
    }
    return bytes(mask.tolist()), stats


def apply_mask_arrays(mask: bytes, positions: np.ndarray, normals: np.ndarray,
                         uvs: np.ndarray, delta: float
                         ) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Undo a CSP mask on plain arrays (same rule as CSP's ApplyMaskV1).

    Returns the restored positions, normals and UVs. The test suite uses
    this to compare a reconstructed mask against the real geometry when the
    salt is known.
    """
    positions = np.asarray(positions, dtype=np.float64).copy()
    normals = np.asarray(normals, dtype=np.float64).copy()
    uvs = np.asarray(uvs, dtype=np.float64).copy()
    count = positions.shape[0]
    arr = np.frombuffer(mask, dtype=np.uint8)
    arr = arr[:count] if arr.size >= count else np.resize(arr, count)
    for bit, axis in POSITION_BITS:
        positions[:, axis] += np.where((arr & (1 << bit)) != 0, -delta, delta)
    for bit, axis in NORMAL_BITS:
        flip = (arr & (1 << bit)) != 0
        normals[flip, axis] = -normals[flip, axis]
    for bit, axis in UV_BITS:
        flip = (arr & (1 << bit)) != 0
        uvs[flip, axis] = 1.0 - uvs[flip, axis]
    return positions, normals, uvs
