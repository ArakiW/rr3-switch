#!/usr/bin/env python3
"""Assetto Corsa (AC) binary asset parsers for RR3 Switch Mod Conversion.

Supports:
  - .kn5 v5 & v6 3D scene files (embedded textures, materials, shader props,
    recursive Dummy / Mesh / SkinnedMesh hierarchy, 4x4 row-major transforms,
    vertices, normals, UVs, tangents, uint16 triangle indices)
  - data.acd encrypted physics archive + unpacked data/ folder reader
  - models.ini / models_<layout>.ini / lods.ini / surfaces.ini readers
  - ai/fast_lane.ai binary racing-line / track-boundary parser
  - Synthetic .kn5 writer (for deterministic unit/contract tests)
"""

from __future__ import annotations

import configparser
import io
import json
import os
import pathlib
import struct
from dataclasses import dataclass, field
from typing import Any

import numpy as np


KN5_MAGIC = b"sc6969"


@dataclass
class Kn5Texture:
    tex_type: int
    name: str
    data: bytes


@dataclass
class Kn5TexMapping:
    name: str
    slot: int
    texture: str


@dataclass
class Kn5Material:
    name: str
    shader: str
    blend_mode: int
    alpha_tested: bool
    depth_mode: int
    properties: dict[str, Any] = field(default_factory=dict)
    textures: dict[str, str] = field(default_factory=dict)  # mapping name -> texture name

    @property
    def diffuse_texture(self) -> str:
        for key in ("txDiffuse", "txAlbedo", "txColor", "txMaps"):
            if key in self.textures and self.textures[key]:
                return self.textures[key]
        if self.textures:
            return next(iter(self.textures.values()))
        return ""


@dataclass
class Kn5MeshNode:
    name: str
    parent_path: str
    node_class: int  # 2 = Mesh, 3 = SkinnedMesh
    active: bool
    visible: bool
    transparent: bool
    material_id: int
    layer: int
    lod_in: float
    lod_out: float
    world_matrix: np.ndarray  # (4, 4) float64, AC row-vector convention: p_world = [p, 1] @ M
    positions: np.ndarray     # (N, 3) float32 local
    normals: np.ndarray       # (N, 3) float32 local
    uvs: np.ndarray           # (N, 2) float32
    indices: np.ndarray       # (M,) uint16/uint32 triangle list
    renderable: bool = True   # KN5 isRenderable flag (False = invisible AC physics collider!)

    def world_geometry(self) -> tuple[np.ndarray, np.ndarray]:
        """Return (world_positions[N,3], world_normals[N,3]) in AC space."""
        M = self.world_matrix.astype(np.float64)
        p = self.positions.astype(np.float64)
        pw = p @ M[:3, :3] + M[3, :3]
        # Normal transform = inverse-transpose of upper-left 3x3
        rot = M[:3, :3]
        try:
            inv_t = np.linalg.inv(rot).T
            nw = self.normals.astype(np.float64) @ inv_t
        except np.linalg.LinAlgError:
            nw = self.normals.astype(np.float64) @ rot
        nlen = np.linalg.norm(nw, axis=1, keepdims=True)
        nw = np.where(nlen > 1e-8, nw / np.maximum(nlen, 1e-8), np.array([0.0, 1.0, 0.0]))
        return pw.astype(np.float32), nw.astype(np.float32)

    @property
    def has_negative_det(self) -> bool:
        return float(np.linalg.det(self.world_matrix[:3, :3])) < 0.0


@dataclass
class Kn5DummyNode:
    name: str
    parent_path: str
    active: bool
    world_matrix: np.ndarray  # (4, 4) float64

    @property
    def world_pos(self) -> np.ndarray:
        return self.world_matrix[3, :3].copy()


@dataclass
class Kn5File:
    version: int
    textures: dict[str, Kn5Texture]
    materials: list[Kn5Material]
    meshes: list[Kn5MeshNode]
    dummies: list[Kn5DummyNode]
    source_path: str = ""


class _BinReader:
    __slots__ = ("buf", "pos", "size")

    def __init__(self, data: bytes | memoryview):
        self.buf = memoryview(data)
        self.pos = 0
        self.size = len(self.buf)

    def read(self, n: int) -> bytes:
        end = self.pos + n
        if end > self.size:
            raise ValueError(f"Unexpected EOF at {self.pos} reading {n} bytes (size={self.size})")
        out = self.buf[self.pos : end].tobytes()
        self.pos = end
        return out

    def skip(self, n: int) -> None:
        end = self.pos + n
        if end > self.size:
            raise ValueError(f"Unexpected EOF skipping {n} bytes at {self.pos}")
        self.pos = end

    def u8(self) -> int:
        v = self.buf[self.pos]
        self.pos += 1
        return int(v)

    def i32(self) -> int:
        (v,) = struct.unpack_from("<i", self.buf, self.pos)
        self.pos += 4
        return v

    def u32(self) -> int:
        (v,) = struct.unpack_from("<I", self.buf, self.pos)
        self.pos += 4
        return v

    def f32(self) -> float:
        (v,) = struct.unpack_from("<f", self.buf, self.pos)
        self.pos += 4
        return v

    def str_ascii(self) -> str:
        n = self.i32()
        if n < 0 or self.pos + n > self.size:
            raise ValueError(f"Invalid KN5 string length {n} at 0x{self.pos:x}")
        if n == 0:
            return ""
        # Some AC community mods pad dummy/node names with multi-MB invisible UTF-8 bytes
        # (e.g. 1..30 MB of U+FFEF/U+FEBF) to trip naive 64KB string limits; skip cleanly!
        if n > 4096:
            start = self.pos
            self.skip(n)
            return f"__long_node_{start:x}"
        raw = self.read(n)
        return raw.decode("utf-8", errors="replace")


def parse_kn5(path_or_bytes: str | os.PathLike | bytes, load_textures: bool = True) -> Kn5File:
    """Parse an Assetto Corsa .kn5 (v5 or v6) file into structured scene data."""
    source_path = ""
    if isinstance(path_or_bytes, (str, os.PathLike)):
        source_path = str(path_or_bytes)
        raw = pathlib.Path(path_or_bytes).read_bytes()
    else:
        raw = path_or_bytes

    r = _BinReader(raw)
    magic = r.read(6)
    if magic != KN5_MAGIC:
        raise ValueError(f"Invalid KN5 magic {magic!r} (expected {KN5_MAGIC!r})")
    version = r.i32()
    if version >= 6:
        _unknown = r.i32()

    # 1. Embedded Textures
    tex_count = r.i32()
    textures: dict[str, Kn5Texture] = {}
    for _ in range(tex_count):
        tex_type = r.i32()
        tex_name = r.str_ascii()
        tex_len = r.i32()
        if load_textures:
            tex_data = r.read(tex_len)
        else:
            r.skip(tex_len)
            tex_data = b""
        textures[tex_name] = Kn5Texture(tex_type=tex_type, name=tex_name, data=tex_data)

    # 2. Materials
    mat_count = r.i32()
    materials: list[Kn5Material] = []
    for _ in range(mat_count):
        name = r.str_ascii()
        shader = r.str_ascii()
        blend_mode = r.u8()
        alpha_tested = bool(r.u8())
        depth_mode = r.i32() if version >= 5 else 0
        prop_count = r.i32()
        props: dict[str, Any] = {}
        for _ in range(prop_count):
            pname = r.str_ascii()
            val1 = r.f32()
            val2 = struct.unpack_from("<2f", r.buf, r.pos); r.skip(8)
            val3 = struct.unpack_from("<3f", r.buf, r.pos); r.skip(12)
            val4 = struct.unpack_from("<4f", r.buf, r.pos); r.skip(16)
            props[pname] = (val1, val2, val3, val4)
        tex_map_count = r.i32()
        tmaps: dict[str, str] = {}
        for _ in range(tex_map_count):
            mname = r.str_ascii()
            _slot = r.i32()
            tname = r.str_ascii()
            tmaps[mname] = tname
        materials.append(
            Kn5Material(
                name=name,
                shader=shader,
                blend_mode=blend_mode,
                alpha_tested=alpha_tested,
                depth_mode=depth_mode,
                properties=props,
                textures=tmaps,
            )
        )

    # 3. Node Hierarchy
    meshes: list[Kn5MeshNode] = []
    dummies: list[Kn5DummyNode] = []

    def read_node(parent_mat: np.ndarray, parent_path: str, parent_active: bool) -> None:
        node_class = r.i32()
        name = r.str_ascii()
        children_count = r.i32()
        active = bool(r.u8()) and parent_active
        full_path = f"{parent_path}/{name}" if parent_path else name

        if node_class == 1:
            # Dummy / Transform node: 16 float32 row-major matrix
            m_vals = struct.unpack_from("<16f", r.buf, r.pos)
            r.skip(64)
            local_m = np.array(m_vals, dtype=np.float64).reshape(4, 4)
            # AC row-vector transform accumulation: child_world = child_local @ parent_world
            world_m = local_m @ parent_mat
            dummies.append(
                Kn5DummyNode(
                    name=name,
                    parent_path=parent_path,
                    active=active,
                    world_matrix=world_m,
                )
            )
            for _ in range(children_count):
                read_node(world_m, full_path, active)
        elif node_class in (2, 3):
            # Mesh (2) or SkinnedMesh (3)
            _cast_shadows = bool(r.u8())
            visible = bool(r.u8())
            transparent = bool(r.u8())
            if node_class == 3:
                bone_count = r.i32()
                for _ in range(bone_count):
                    _bname = r.str_ascii()
                    r.skip(64)  # 4x4 bone transform
            vert_count = r.i32()
            if node_class == 2:
                # 44 bytes/vert: pos(3f), norm(3f), uv(2f), tan(3f)
                vbytes = vert_count * 44
                arr = np.frombuffer(r.buf[r.pos : r.pos + vbytes], dtype="<f4").reshape(vert_count, 11)
                r.skip(vbytes)
                positions = arr[:, 0:3].copy()
                normals = arr[:, 3:6].copy()
                uvs = arr[:, 6:8].copy()
            else:
                # SkinnedMesh: 76 bytes/vert: pos(3f), norm(3f), uv(2f), tan(3f), weights(4f), indices(4f)
                vbytes = vert_count * 76
                arr = np.frombuffer(r.buf[r.pos : r.pos + vbytes], dtype="<f4").reshape(vert_count, 19)
                r.skip(vbytes)
                positions = arr[:, 0:3].copy()
                normals = arr[:, 3:6].copy()
                uvs = arr[:, 6:8].copy()

            idx_count = r.i32()
            ibytes = idx_count * 2
            indices = np.frombuffer(r.buf[r.pos : r.pos + ibytes], dtype="<u2").copy()
            r.skip(ibytes)

            mat_id = r.i32()
            layer = r.i32()
            lod_in = r.f32()
            lod_out = r.f32()
            renderable = True
            if node_class == 2:
                r.skip(16)  # bounding sphere (center 3f + radius 1f)
                renderable = bool(r.u8())

            if vert_count >= 3 and idx_count >= 3:
                meshes.append(
                    Kn5MeshNode(
                        name=name,
                        parent_path=parent_path,
                        node_class=node_class,
                        active=active,
                        visible=visible,
                        transparent=transparent,
                        material_id=mat_id,
                        layer=layer,
                        lod_in=lod_in,
                        lod_out=lod_out,
                        world_matrix=parent_mat.copy(),
                        positions=positions,
                        normals=normals,
                        uvs=uvs,
                        indices=indices,
                        renderable=renderable,
                    )
                )
            for _ in range(children_count):
                read_node(parent_mat, full_path, active)
        else:
            raise ValueError(f"Unknown KN5 node class {node_class} for node {name!r} at 0x{r.pos:x}")

    read_node(np.eye(4, dtype=np.float64), "", True)
    return Kn5File(
        version=version,
        textures=textures,
        materials=materials,
        meshes=meshes,
        dummies=dummies,
        source_path=source_path,
    )


def write_kn5(
    textures: list[Kn5Texture],
    materials: list[Kn5Material],
    nodes: list[dict[str, Any]],
    version: int = 5,
) -> bytes:
    """Serialize a clean AC .kn5 v5 file (used for unit tests & synthetic fixtures)."""
    out = bytearray()
    out += KN5_MAGIC
    out += struct.pack("<i", version)
    if version >= 6:
        out += struct.pack("<i", 0)

    def pack_str(s: str) -> bytes:
        b = s.encode("utf-8")
        return struct.pack("<i", len(b)) + b

    # Textures
    out += struct.pack("<i", len(textures))
    for t in textures:
        out += struct.pack("<i", t.tex_type)
        out += pack_str(t.name)
        out += struct.pack("<i", len(t.data))
        out += t.data

    # Materials
    out += struct.pack("<i", len(materials))
    for m in materials:
        out += pack_str(m.name)
        out += pack_str(m.shader)
        out += struct.pack("<BB", m.blend_mode, 1 if m.alpha_tested else 0)
        if version >= 5:
            out += struct.pack("<i", m.depth_mode)
        out += struct.pack("<i", len(m.properties))
        for pname, val in m.properties.items():
            v1, v2, v3, v4 = val
            out += pack_str(pname)
            out += struct.pack("<f2f3f4f", v1, *v2, *v3, *v4)
        out += struct.pack("<i", len(m.textures))
        for slot, (mname, tname) in enumerate(m.textures.items()):
            out += pack_str(mname)
            out += struct.pack("<i", slot)
            out += pack_str(tname)

    def write_node(node: dict[str, Any]) -> None:
        ncls = node.get("node_class", 1)
        children = node.get("children", [])
        out.extend(struct.pack("<i", ncls))
        out.extend(pack_str(node["name"]))
        out.extend(struct.pack("<i", len(children)))
        out.extend(struct.pack("<B", 1 if node.get("active", True) else 0))
        if ncls == 1:
            mat = np.asarray(node.get("matrix", np.eye(4)), dtype="<f4").reshape(16)
            out.extend(mat.tobytes())
            for ch in children:
                write_node(ch)
        elif ncls == 2:
            out.extend(
                struct.pack(
                    "<BBB",
                    1 if node.get("cast_shadows", True) else 0,
                    1 if node.get("visible", True) else 0,
                    1 if node.get("transparent", False) else 0,
                )
            )
            pos = np.asarray(node["positions"], dtype="<f4").reshape(-1, 3)
            nrm = np.asarray(node["normals"], dtype="<f4").reshape(-1, 3)
            uv = np.asarray(node["uvs"], dtype="<f4").reshape(-1, 2)
            tan = np.zeros((len(pos), 3), dtype="<f4")
            verts = np.hstack([pos, nrm, uv, tan]).astype("<f4")
            out.extend(struct.pack("<i", len(pos)))
            out.extend(verts.tobytes())
            idx = np.asarray(node["indices"], dtype="<u2").reshape(-1)
            out.extend(struct.pack("<i", len(idx)))
            out.extend(idx.tobytes())
            out.extend(
                struct.pack(
                    "<iiff",
                    int(node.get("material_id", 0)),
                    int(node.get("layer", 0)),
                    float(node.get("lod_in", 0.0)),
                    float(node.get("lod_out", 0.0)),
                )
            )
            center = pos.mean(axis=0) if len(pos) else np.zeros(3, dtype=np.float32)
            radius = float(np.linalg.norm(pos - center, axis=1).max()) if len(pos) else 1.0
            out.extend(struct.pack("<4fB", float(center[0]), float(center[1]), float(center[2]), radius, 1))
            for ch in children:
                write_node(ch)

    root = {"node_class": 1, "name": "ROOT", "children": nodes}
    write_node(root)
    return bytes(out)


def is_csp_encrypted_kn5(kn5: Kn5File) -> tuple[bool, int, int]:
    """Detect CSP anti-rip encrypted KN5s whose textures are replaced by 70-byte 1x1 blue PNG stubs."""
    total = len(kn5.textures)
    if total == 0:
        return (False, 0, 0)
    stub_cnt = sum(
        1 for tx in kn5.textures.values()
        if len(tx.data) == 70 and tx.data.startswith(b"\x89PNG")
    )
    return (stub_cnt > 0 and stub_cnt * 2 >= total, stub_cnt, total)


def _acd_derive_key(car_folder_name: str) -> bytes:
    """Derive the exact 32-bit C-style 8-part ASCII key string used by Assetto Corsa data.acd archives."""
    name = [b for b in car_folder_name.lower().encode("ascii", errors="ignore")]
    if not name:
        name = [ord("c"), ord("a"), ord("r")]

    def i32(x: int) -> int:
        x &= 0xFFFFFFFF
        return x - 0x100000000 if x >= 0x80000000 else x

    def cdiv(a: int, b: int) -> int:
        if b == 0:
            return 0
        q = abs(a) // abs(b)
        return -q if (a < 0) ^ (b < 0) else q

    def cmod(a: int, b: int) -> int:
        if b == 0:
            return 0
        return a - cdiv(a, b) * b

    k1 = 0
    for b in name:
        k1 = i32(k1 + b)
    k1 &= 0xFF

    k2 = 0
    for i in range(0, len(name) - 1, 2):
        k2 = i32(k2 * name[i] - name[i + 1])
    k2 &= 0xFF

    k3 = 0
    for i in range(1, len(name) - 3, 3):
        k3 = i32(cdiv(i32(k3 * name[i]), name[i + 1] + 27) - 27 - name[i - 1])
    k3 &= 0xFF

    k4 = 5763
    for i in range(1, len(name)):
        k4 = i32(k4 - name[i])
    k4 &= 0xFF

    k5 = 66
    for i in range(1, len(name) - 4, 4):
        k5 = i32(i32(i32(name[i] + 15) * k5) * (name[i - 1] + 15) + 22)
    k5 &= 0xFF

    k6 = 101
    for i in range(0, len(name) - 2, 2):
        k6 = i32(k6 - name[i])
    k6 &= 0xFF

    k7 = 171
    for i in range(0, len(name) - 2, 2):
        k7 = i32(cmod(k7, name[i]))
    k7 &= 0xFF

    k8 = 171
    for i in range(0, len(name) - 1):
        k8 = i32(cdiv(k8, name[i]) + name[i + 1])
    k8 &= 0xFF

    return f"{k1}-{k2}-{k3}-{k4}-{k5}-{k6}-{k7}-{k8}".encode("ascii")


def load_ac_car_data(car_dir: pathlib.Path) -> dict[str, str]:
    """Read car INI files from unpacked data/ directory (or encrypted data.acd)."""
    result: dict[str, str] = {}
    data_dir = car_dir / "data"
    if data_dir.is_dir():
        for fn in data_dir.iterdir():
            if fn.is_file() and fn.suffix.lower() in (".ini", ".lut", ".json"):
                try:
                    result[fn.name.lower()] = fn.read_text(encoding="utf-8", errors="replace")
                except OSError:
                    pass
        if result:
            return result

    acd_path = car_dir / "data.acd"
    if acd_path.is_file():
        try:
            raw = acd_path.read_bytes()
            key = _acd_derive_key(car_dir.name)
            pos = 0
            if len(raw) >= 8:
                first_i = struct.unpack_from("<i", raw, 0)[0]
                if first_i == -1111:
                    pos = 8
            while pos + 8 <= len(raw):
                nlen = struct.unpack_from("<i", raw, pos)[0]
                pos += 4
                if nlen <= 0 or nlen > 256 or pos + nlen + 4 > len(raw):
                    break
                fname = raw[pos : pos + nlen].decode("ascii", errors="replace").lower()
                pos += nlen
                flen = struct.unpack_from("<i", raw, pos)[0]
                pos += 4
                if flen < 0 or pos + flen * 4 > len(raw):
                    break
                # Each byte is stored as a 4-byte little-endian int32 shifted by key[i % len(key)]
                ints = np.frombuffer(raw[pos : pos + flen * 4], dtype="<i4")
                pos += flen * 4
                k_arr = np.frombuffer(key, dtype=np.uint8)
                k_rep = k_arr[np.arange(flen) % len(k_arr)].astype(np.int32)
                dec = ((ints - k_rep) & 0xFF).astype(np.uint8).tobytes()
                result[fname] = dec.decode("utf-8", errors="replace")
        except Exception:
            pass
    return result


def parse_ac_ini(text: str) -> dict[str, dict[str, str]]:
    """Lenient INI parser tolerant of AC duplicate keys, inline comments (;, //), and missing sections."""
    sections: dict[str, dict[str, str]] = {}
    cur = "DEFAULT"
    sections[cur] = {}
    for line in text.splitlines():
        s = line.strip()
        if not s or s.startswith((";", "#", "//")):
            continue
        if s.startswith("[") and "]" in s:
            cur = s[1 : s.index("]")].strip().upper()
            sections.setdefault(cur, {})
            continue
        if "=" in s:
            k, v = s.split("=", 1)
            for cmt in (";", "//"):
                if cmt in v:
                    v = v.split(cmt, 1)[0]
            sections[cur][k.strip().upper()] = v.strip()
    return sections


@dataclass
class AcAiSpline:
    points: np.ndarray       # (N, 3) float32 AC world space (x, y, z)
    lengths: np.ndarray      # (N,) float32 cumulative meters
    left_widths: np.ndarray  # (N,) float32 meters
    right_widths: np.ndarray # (N,) float32 meters


def parse_fast_lane_ai(path: pathlib.Path) -> AcAiSpline | None:
    """Parse Assetto Corsa ai/fast_lane.ai binary racing-line spline."""
    if not path.is_file():
        return None
    raw = path.read_bytes()
    if len(raw) < 16:
        return None
    ver, count, _lap_time, _samples = struct.unpack_from("<4i", raw, 0)
    if count < 4 or count > 200000:
        return None
    p_off = 16
    p_bytes = count * 20  # x(f), y(f), z(f), length(f), id(i)
    if p_off + p_bytes > len(raw):
        return None
    ideal = np.frombuffer(raw[p_off : p_off + p_bytes], dtype="<f4").reshape(count, 5)
    pts = ideal[:, 0:3].copy()
    lengths = ideal[:, 3].copy()

    # Detail section follows: i32 detail_count + detail_count * 72B (18 float32s; [6]=side_left, [7]=side_right)
    left_w = np.full(count, 6.0, dtype=np.float32)
    right_w = np.full(count, 6.0, dtype=np.float32)
    d_off = p_off + p_bytes
    if d_off + 4 <= len(raw):
        d_cnt = struct.unpack_from("<i", raw, d_off)[0]
        d_off += 4
        if d_cnt == count and d_off + d_cnt * 72 <= len(raw):
            det = np.frombuffer(raw[d_off : d_off + d_cnt * 72], dtype="<f4").reshape(d_cnt, 18)
            lw = np.abs(det[:, 5])
            rw = np.abs(det[:, 6])
            if np.all(np.isfinite(lw)) and np.median(lw) > 0.5 and np.median(lw) < 100.0:
                left_w = np.clip(lw, 2.0, 40.0).astype(np.float32)
            if np.all(np.isfinite(rw)) and np.median(rw) > 0.5 and np.median(rw) < 100.0:
                right_w = np.clip(rw, 2.0, 40.0).astype(np.float32)

    return AcAiSpline(points=pts, lengths=lengths, left_widths=left_w, right_widths=right_w)


def read_ui_json(path: pathlib.Path) -> dict[str, Any]:
    """Read AC ui_car.json or ui_track.json tolerating UTF-8 BOM and unescaped newlines."""
    if not path.is_file():
        return {}
    txt = path.read_text(encoding="utf-8-sig", errors="replace")
    try:
        return json.loads(txt)
    except json.JSONDecodeError:
        # AC mod JSONs often have literal tabs/newlines inside description strings
        cleaned = txt.replace("\r\n", " ").replace("\n", " ").replace("\t", " ")
        try:
            return json.loads(cleaned)
        except Exception:
            return {}
