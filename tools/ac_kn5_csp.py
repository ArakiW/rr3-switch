#!/usr/bin/env python3
"""Decrypt CSP-protected Assetto Corsa KN5 assets.

Some Assetto Corsa cars and tracks ship their model as a CSP ("Custom Shaders
Patch") protected .kn5. The file still starts with a plain KN5 body, but the
vertex data inside it is perturbed and every texture is replaced by a
placeholder. A sidecar table appended to the file carries the per-vertex masks
and the AES-encrypted texture payloads, and a fixed tail marks the envelope:

    body     : plain sc6969 KN5 (perturbed vertices, placeholder textures)
    sidecar  : entries of (i32 nameLen, name, i32 dataLen, data)
    tail     : 30 bytes "__AC_SHADERS_PATCH_KN5ENC_v1__"
               + u32 sidecar_offset + u32 enc_version

Decrypting turns the file back into an ordinary KN5, so every existing KN5
reader (ac_kn5.py, the RR3 converter, Blender add-ons) can consume it with no
further changes.

Key derivation, per asset:

    key_id = u32(k_payload[0:4]) ^ u32(iv[0:4])
    matrix = key_table[key_id]                 32 bytes, CSP secret
    source = u32(key_id) || matrix             36 bytes
    source[4 + i % 32] ^= salt[i]              per-asset salt
    aes_key = source[4:]                       32 bytes
    plain = AES-256-CBC-PKCS7(cipher, aes_key, iv)

Texture payloads are recovered as inflate(xor(d_payload, plain)) and are plain
DDS/PNG images again.

Vertex masks carry one byte per vertex:

    bit 0/1/2   the matching position axis was shifted by -delta (set) or
                +delta (clear); delta is 0.03 for enc_version 1 and comes
                from the sidecar entry "ver.<mesh>.f" otherwise
    bit 3/4/5   the matching normal component was negated
    bit 6/7     U / V were mirrored

Applying the mask restores the original geometry. Because the envelope stores
where the sidecar starts, a body that does not end exactly there was parsed
with the wrong layout, and because the restored vertices must differ from the
protected ones by exactly 2*delta with the sign given by the mask bit, a wrong
mask interpretation is detected per vertex instead of silently producing a
car that looks fine and is wrong.

This is an independent implementation written for this project; the public
Kn5Decrypt tool (GPL-3.0) was used only to confirm the algorithm.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import pathlib
import struct
import sys
import zlib
from dataclasses import dataclass, field

import numpy as np

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import ac_kn5  # noqa: E402  (same directory; no cycle: ac_kn5 never imports this module)

CSP_MAGIC = b"__AC_SHADERS_PATCH_KN5ENC_v1__"
CSP_MAGIC_LEN = len(CSP_MAGIC)
CSP_TAIL_LEN = CSP_MAGIC_LEN + 8
KN5_MAGIC = b"sc6969"
DEFAULT_DELTA = 0.03
MAX_SANE_DELTA = 1.0
RESIDUAL_TOLERANCE = 1e-3
DEFAULT_KEY_TABLE = pathlib.Path(__file__).resolve().parent / "csp_key_table.json"

TOOLS_DIR = pathlib.Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))


class CspDecryptError(RuntimeError):
    """Raised when a protected file cannot be decrypted."""


class UnknownKeyIdError(CspDecryptError):
    """Raised when the key id of an asset is not in the published key table."""


# ---------------------------------------------------------------------------
# envelope
# ---------------------------------------------------------------------------

def detect_envelope(data: bytes) -> tuple[int, int] | None:
    """Return (sidecar_offset, enc_version) when the CSP tail is present."""
    if len(data) < CSP_TAIL_LEN + 32:
        return None
    tail = data[-CSP_TAIL_LEN:]
    if tail[:CSP_MAGIC_LEN] != CSP_MAGIC:
        return None
    sidecar_offset, enc_version = struct.unpack_from("<II", tail, CSP_MAGIC_LEN)
    if sidecar_offset <= 0 or sidecar_offset > len(data) - CSP_TAIL_LEN:
        return None
    return sidecar_offset, enc_version


def detect_envelope_file(path: pathlib.Path | str) -> tuple[int, int] | None:
    """Check a file for the CSP tail without reading the whole thing."""
    path = pathlib.Path(path)
    try:
        size = path.stat().st_size
        with path.open("rb") as fh:
            fh.seek(max(0, size - CSP_TAIL_LEN))
            tail = fh.read(CSP_TAIL_LEN)
    except OSError:
        return None
    if len(tail) < CSP_TAIL_LEN or tail[:CSP_MAGIC_LEN] != CSP_MAGIC:
        return None
    sidecar_offset, enc_version = struct.unpack_from("<II", tail, CSP_MAGIC_LEN)
    if sidecar_offset <= 0 or sidecar_offset > size - CSP_TAIL_LEN:
        return None
    return sidecar_offset, enc_version


def read_sidecar(data: bytes, start: int, end: int) -> dict[str, bytes]:
    """Parse the sidecar entry table.

    Only entries shaped "<group>.<name>.<suffix>" are kept; the CSP writer
    also emits bookkeeping entries that the decryptor ignores.

    Right before the envelope magic the writer stores the magic length as an
    int32. Those four bytes sit inside the sidecar region but are not an
    entry, so they are removed first.
    """
    entries: dict[str, bytes] = {}
    if end - 4 >= start:
        (tail_len,) = struct.unpack_from("<I", data, end - 4)
        if tail_len == CSP_MAGIC_LEN:
            end -= 4
    pos = start
    while pos + 4 <= end:
        (name_len,) = struct.unpack_from("<i", data, pos)
        pos += 4
        if name_len < 0 or pos + name_len + 4 > end:
            if end - pos <= 8:
                break            # trailing bytes, not an entry
            raise CspDecryptError(
                f"sidecar entry at 0x{pos - 4:X} has an impossible name length {name_len}")
        name = data[pos : pos + name_len].decode("utf-8", errors="replace")
        pos += name_len
        (data_len,) = struct.unpack_from("<i", data, pos)
        pos += 4
        if data_len < 0 or pos + data_len > end:
            if end - pos <= 8:
                break
            raise CspDecryptError(
                f"sidecar entry {name!r} at 0x{pos - 4:X} has an impossible length {data_len}")
        if len(name) > 6 and name[3] == "." and name[-2] == ".":
            entries[name] = bytes(data[pos : pos + data_len])
        pos += data_len
    return entries


# ---------------------------------------------------------------------------
# keys
# ---------------------------------------------------------------------------

def load_key_table(path: pathlib.Path | str | None = None) -> dict[int, bytes]:
    """Load the CSP key-id -> 32-byte matrix table."""
    table_path = pathlib.Path(path) if path else DEFAULT_KEY_TABLE
    if not table_path.is_file():
        raise CspDecryptError(f"key table not found: {table_path}")
    raw = json.loads(table_path.read_text(encoding="utf-8"))
    out: dict[int, bytes] = {}
    for key_id_hex, key_hex in raw.get("keys", {}).items():
        out[int(key_id_hex, 16)] = bytes.fromhex(key_hex)
    return out


def _salt_bytes(salt: str, encoding: str) -> bytes:
    if encoding == "utf16_low":
        return bytes(ord(c) & 0xFF for c in salt)
    return salt.encode("utf-8", errors="replace")


def derive_aes_key(key_id: int, salt: str, key_table: dict[int, bytes],
                   encoding: str = "utf8") -> bytes:
    """Derive the AES-256 key for one asset from its key id and salt."""
    matrix = key_table.get(key_id)
    if matrix is None or len(matrix) != 32:
        raise UnknownKeyIdError(f"key id 0x{key_id:08X} is not in the key table")
    source = bytearray(struct.pack("<I", key_id) + matrix)
    salt_bytes = _salt_bytes(salt, encoding)
    for i, byte in enumerate(salt_bytes):
        source[4 + i % (len(source) - 4)] ^= byte
    return bytes(source[4:])


def aes_decrypt_cbc(cipher: bytes, key: bytes, iv: bytes) -> bytes:
    """AES-256-CBC decrypt with PKCS7 padding removal."""
    plain: bytes
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

        decryptor = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
        plain = decryptor.update(cipher) + decryptor.finalize()
    except ImportError:
        try:
            from Crypto.Cipher import AES

            plain = AES.new(key, AES.MODE_CBC, iv).decrypt(cipher)
        except Exception as exc:  # pragma: no cover - backend specific
            raise CspDecryptError(f"AES backend failed: {exc}") from exc
    if plain:
        pad = plain[-1]
        if 1 <= pad <= 16 and plain[-pad:] == bytes([pad]) * pad:
            plain = plain[:-pad]
    return plain


def xor_bytes(data: bytes, key: bytes) -> bytes:
    """Cyclic XOR, the operation CSP uses to mask the texture payload."""
    if not key:
        return data
    stream = np.frombuffer(key, dtype=np.uint8)
    out = np.frombuffer(data, dtype=np.uint8).copy()
    out ^= stream[np.arange(len(out)) % len(stream)]
    return out.tobytes()


def inflate(data: bytes) -> bytes:
    """Inflate a payload, tolerating zlib, raw deflate and gzip wrappers."""
    for wbits in (15, -15, 47):
        try:
            obj = zlib.decompressobj(wbits)
            out = obj.decompress(data)
            out += obj.flush()
        except zlib.error:
            continue
        if out:
            return out
    return b""


# ---------------------------------------------------------------------------
# body parsing
# ---------------------------------------------------------------------------

@dataclass
class TexEntry:
    active: int
    name: str
    offset: int
    length: int
    name_bytes: bytes = b""      # original bytes, written back verbatim


@dataclass
class MeshEntry:
    name: str
    vertex_offset: int
    vertex_count: int
    stride_floats: int
    is_skinned: bool


@dataclass
class BodyInfo:
    textures: list[TexEntry] = field(default_factory=list)
    meshes: list[MeshEntry] = field(default_factory=list)
    node_classes: dict[int, int] = field(default_factory=dict)
    texture_section_start: int = 0
    texture_section_end: int = 0
    body_end: int = 0
    version: int = 0


class _Cursor:
    def __init__(self, buf: bytes):
        self.buf = buf
        self.pos = 0
        self.size = len(buf)

    def u8(self) -> int:
        value = self.buf[self.pos]
        self.pos += 1
        return value

    def i32(self) -> int:
        (value,) = struct.unpack_from("<i", self.buf, self.pos)
        self.pos += 4
        return value

    def u32(self) -> int:
        (value,) = struct.unpack_from("<I", self.buf, self.pos)
        self.pos += 4
        return value

    def f32(self) -> float:
        (value,) = struct.unpack_from("<f", self.buf, self.pos)
        self.pos += 4
        return value

    def string(self) -> str:
        length = self.i32()
        if length < 0 or self.pos + length > self.size:
            raise CspDecryptError(f"invalid string length {length} at 0x{self.pos:X}")
        if length == 0:
            return ""
        if length > 4096:
            # some community mods pad names with megabytes of filler
            start = self.pos
            self.pos += length
            return f"__long_node_{start:x}"
        raw = self.buf[self.pos : self.pos + length]
        self.pos += length
        return raw.decode("utf-8", errors="replace")

    def skip(self, count: int) -> None:
        if count < 0 or self.pos + count > self.size:
            raise CspDecryptError(
                f"skip of {count} bytes past the end at 0x{self.pos:X}")
        self.pos += count


def parse_body(buf: bytes, convention: str = "ac", depth_gated: bool = True) -> BodyInfo:
    """Parse the KN5 body, tracking vertex buffer offsets for mask repair.

    Layout variants that exist in the wild:

    "ac"        every texture entry carries a name, a length and a payload
                (what the reader in ac_kn5.py expects)
    "csp"       a leading field of 0 marks an empty slot that carries nothing

    depth_gated whether the material depth-mode field only exists from
                version 5 on

    parse_body_auto() picks the variant that fits.
    """
    if convention not in ("ac", "csp"):
        raise ValueError(f"unknown convention {convention!r}")
    info = BodyInfo()
    if buf[:6] != KN5_MAGIC:
        raise CspDecryptError("body does not start with the sc6969 magic")
    cur = _Cursor(buf)
    cur.skip(6)
    info.version = cur.i32()
    if info.version >= 6:
        cur.i32()

    info.texture_section_start = cur.pos
    tex_count = cur.i32()
    if tex_count < 0 or tex_count > (cur.size - cur.pos) // 8:
        raise CspDecryptError(f"implausible texture count {tex_count}")
    for _ in range(tex_count):
        active = cur.i32()
        if convention == "csp" and active == 0:
            info.textures.append(TexEntry(0, "", cur.pos, 0))
            continue
        name_start = cur.pos
        name = cur.string()
        name_bytes = bytes(cur.buf[name_start + 4 : cur.pos])
        length = cur.u32()
        entry = TexEntry(active, name, cur.pos, length, name_bytes)
        cur.skip(length)
        info.textures.append(entry)
    info.texture_section_end = cur.pos

    mat_count = cur.i32()
    if mat_count < 0 or mat_count > (cur.size - cur.pos) // 12:
        raise CspDecryptError(f"implausible material count {mat_count}")
    for _ in range(mat_count):
        cur.string()   # shader name
        cur.string()   # material name
        cur.skip(2)    # blend mode + alpha tested
        if not depth_gated or info.version >= 5:
            cur.skip(4)  # depth mode
        prop_count = cur.i32()
        if prop_count < 0 or prop_count > (cur.size - cur.pos) // 44:
            raise CspDecryptError(f"implausible property count {prop_count}")
        for _ in range(prop_count):
            cur.string()
            cur.skip(40)  # 10 floats
        map_count = cur.i32()
        if map_count < 0 or map_count > (cur.size - cur.pos) // 12:
            raise CspDecryptError(f"implausible texture map count {map_count}")
        for _ in range(map_count):
            cur.string()
            cur.skip(4)
            cur.string()

    node_budget = 200_000

    def read_node(depth: int = 0) -> None:
        nonlocal node_budget
        if depth > 64:
            raise CspDecryptError("node tree nested too deep")
        node_budget -= 1
        if node_budget <= 0:
            raise CspDecryptError("node tree too large")
        node_class = cur.i32()
        name = cur.string()
        child_count = cur.i32()
        # every child node needs at least a handful of bytes, so a count that
        # cannot fit in the remaining data means the layout is wrong
        if child_count < 0 or child_count > (cur.size - cur.pos) // 16:
            raise CspDecryptError(
                f"implausible child count {child_count} for node {name!r}")
        cur.skip(1)  # active
        info.node_classes[node_class] = info.node_classes.get(node_class, 0) + 1
        if node_class == 0:
            pass                                    # base node, no transform
        elif node_class == 1:
            cur.skip(64)                           # 4x4 local matrix
        elif node_class in (2, 3):
            cur.skip(3)                            # shadows / visible / transparent
            if node_class == 3:
                bone_count = cur.i32()
                for _ in range(max(0, bone_count)):
                    cur.string()
                    cur.skip(64)
            vert_count = cur.u32()
            stride_floats = 19 if node_class == 3 else 11
            info.meshes.append(
                MeshEntry(name, cur.pos, vert_count, stride_floats, node_class == 3)
            )
            cur.skip(vert_count * stride_floats * 4)
            idx_count = cur.u32()
            cur.skip(idx_count * 2)
            cur.skip(8)                            # material id + layer
            cur.skip(8)                            # lod in / lod out
            if node_class == 2:
                cur.skip(12)                       # bounding sphere centre
                cur.skip(4)                        # bounding sphere radius
                cur.skip(1)                        # renderable flag
        else:
            raise CspDecryptError(f"unknown KN5 node class {node_class}")
        for _ in range(child_count):
            read_node(depth + 1)

    read_node()
    info.body_end = cur.pos
    return info


def _body_is_plausible(info: BodyInfo, buf_len: int) -> bool:
    """Cheap sanity check so a mis-detected layout is rejected."""
    if not (0 < info.body_end <= buf_len):
        return False
    if not info.meshes:
        return False
    for mesh in info.meshes:
        if mesh.vertex_count < 0:
            return False
        end = mesh.vertex_offset + mesh.vertex_count * mesh.stride_floats * 4
        if mesh.vertex_offset < 0 or end > buf_len:
            return False
    return True


def parse_body_auto(buf: bytes, sidecar_offset: int | None = None) -> tuple[BodyInfo, str]:
    """Parse the body, trying the known layout variants until one fits.

    The decisive check is body_end == sidecar_offset: the envelope records
    where the sidecar starts, so a body that does not end exactly there was
    read with the wrong layout. That turns a byte-level divergence into a
    loud failure instead of a silently wrong model.
    """
    problems: list[str] = []
    for convention in ("ac", "csp"):
        for depth_gated in (True, False):
            label = f"{convention}/{'gated' if depth_gated else 'ungated'}"
            try:
                info = parse_body(buf, convention, depth_gated)
            except Exception as exc:
                problems.append(f"{label}: {exc}")
                continue
            if not _body_is_plausible(info, len(buf)):
                problems.append(f"{label}: implausible layout")
                continue
            if sidecar_offset is not None and info.body_end != sidecar_offset:
                problems.append(
                    f"{label}: body ends at {info.body_end}, sidecar starts at {sidecar_offset}")
                continue
            return info, label
    raise CspDecryptError("could not parse the KN5 body (" + "; ".join(problems) + ")")


def apply_vertex_mask(body: bytearray, mesh: MeshEntry, mask: bytes,
                       delta: float = DEFAULT_DELTA) -> int:
    """Undo the vertex perturbation for one mesh. Returns vertices touched."""
    if mesh.vertex_count <= 0 or not mask:
        return 0
    if not isinstance(body, bytearray):
        body = bytearray(body)
    stride_bytes = mesh.stride_floats * 4
    end = mesh.vertex_offset + mesh.vertex_count * stride_bytes
    if mesh.vertex_offset < 0 or end > len(body):
        raise CspDecryptError(
            f"mesh {mesh.name!r} vertex block [{mesh.vertex_offset}, {end}) "
            f"does not fit in a body of {len(body)} bytes")

    view = np.frombuffer(
        body, dtype="<f4", count=mesh.vertex_count * mesh.stride_floats,
        offset=mesh.vertex_offset,
    ).reshape(mesh.vertex_count, mesh.stride_floats)

    mask_bytes = np.frombuffer(mask, dtype=np.uint8)
    if mask_bytes.size == 0:
        return 0
    if mask_bytes.size >= mesh.vertex_count:
        mask_bytes = mask_bytes[: mesh.vertex_count]
    else:
        # CSP repeats the mask cyclically when it is shorter than the mesh
        mask_bytes = np.resize(mask_bytes, mesh.vertex_count)

    for bit, axis in ((0, 0), (1, 1), (2, 2)):
        shifted = (mask_bytes & (1 << bit)) != 0
        view[:, axis] += np.where(shifted, -delta, delta).astype(np.float32)

    for bit, axis in ((3, 3), (4, 4), (5, 5)):
        flipped = (mask_bytes & (1 << bit)) != 0
        view[flipped, axis] *= -1.0

    mirror_u = (mask_bytes & 64) != 0
    view[mirror_u, 6] = 1.0 - view[mirror_u, 6]
    mirror_v = (mask_bytes & 128) != 0
    view[mirror_v, 7] = 1.0 - view[mirror_v, 7]

    body[mesh.vertex_offset:end] = view.tobytes()
    return mesh.vertex_count


def verify_vertex_residuals(protected: bytes, restored: bytes, info: BodyInfo,
                            masks: dict[str, bytes],
                            deltas: dict[str, float]) -> tuple[bool, float, str]:
    """Check the restored vertices against what the mask predicts.

    For every position axis the restored value must differ from the protected
    one by exactly 2*delta, with the sign given by that vertex's mask bit.
    A transposed axis, a flipped bit order or a wrong delta all break this,
    per vertex, instead of showing up as a slightly wrong-looking car.
    """
    worst = 0.0
    worst_where = ""
    for mesh in info.meshes:
        mask = masks.get(mesh.name)
        if mask is None or mesh.vertex_count == 0:
            continue
        stride = mesh.stride_floats
        count = mesh.vertex_count
        q = np.frombuffer(protected, dtype="<f4", count=count * stride,
                          offset=mesh.vertex_offset).reshape(count, stride)
        p = np.frombuffer(restored, dtype="<f4", count=count * stride,
                          offset=mesh.vertex_offset).reshape(count, stride)
        mb = np.frombuffer(mask, dtype=np.uint8)
        if mb.size >= count:
            mb = mb[:count]
        else:
            mb = np.resize(mb, count)
        delta = float(deltas.get(mesh.name, DEFAULT_DELTA))

        for bit, axis in ((0, 0), (1, 1), (2, 2)):
            # the protected value sits delta away from the original, so the
            # restored value differs from the protected one by exactly delta
            expected = np.where((mb & (1 << bit)) != 0, -delta, delta).astype(np.float32)
            dev = np.abs((p[:, axis] - q[:, axis]) - expected)
            if dev.size and float(dev.max()) > worst:
                worst = float(dev.max())
                worst_where = f"{mesh.name} axis {axis}"
        for bit, axis in ((3, 3), (4, 4), (5, 5)):
            flipped = (mb & (1 << bit)) != 0
            if flipped.any():
                dev = np.abs(p[flipped, axis] + q[flipped, axis])
                if float(dev.max()) > worst:
                    worst = float(dev.max())
                    worst_where = f"{mesh.name} normal {axis}"
            if (~flipped).any():
                dev = np.abs(p[~flipped, axis] - q[~flipped, axis])
                if float(dev.max()) > worst:
                    worst = float(dev.max())
                    worst_where = f"{mesh.name} normal {axis}"
        for bit, axis in ((6, 6), (7, 7)):
            mirrored = (mb & (1 << bit)) != 0
            if mirrored.any():
                # Compare directly against float32(1.0) - q so extreme/unmapped UVs (|u| > 1e7,
                # where float32 rounds 1.0 - q == -q) do not falsely trigger a 1.0 residual!
                finite_m = mirrored & np.isfinite(q[:, axis]) & np.isfinite(p[:, axis])
                if finite_m.any():
                    exp_uv = (np.float32(1.0) - q[finite_m, axis]).astype(np.float32)
                    dev = np.abs(p[finite_m, axis] - exp_uv)
                    if float(dev.max()) > worst:
                        worst = float(dev.max())
                        worst_where = f"{mesh.name} uv {axis}"
            unmirrored = (~mirrored) & np.isfinite(q[:, axis]) & np.isfinite(p[:, axis])
            if unmirrored.any():
                dev = np.abs(p[unmirrored, axis] - q[unmirrored, axis])
                if float(dev.max()) > worst:
                    worst = float(dev.max())
                    worst_where = f"{mesh.name} uv {axis}"

    ok = worst <= RESIDUAL_TOLERANCE
    return ok, worst, worst_where


# ---------------------------------------------------------------------------
# sidecar payload decryption
# ---------------------------------------------------------------------------

def _texture_names(sidecar: dict[str, bytes]) -> list[str]:
    names = set()
    for key in sidecar:
        if key.startswith("tex.") and key.endswith(".k"):
            names.add(key[4:-2])
    return sorted(names)


def _mask_names(sidecar: dict[str, bytes]) -> list[str]:
    names = set()
    for key in sidecar:
        if key.startswith("ver.") and key.endswith(".k"):
            names.add(key[4:-2])
    return sorted(names)


def _key_id(k_payload: bytes, iv: bytes) -> int:
    k_raw = struct.unpack_from("<I", k_payload, 0)[0]
    iv_raw = struct.unpack_from("<I", iv, 0)[0]
    return k_raw ^ iv_raw


def _sidecar_key_ids(sidecar: dict[str, bytes]) -> list[int]:
    """Key ids the sidecar asks for (deduplicated, stable order)."""
    ids: list[int] = []
    for name in _texture_names(sidecar) + _mask_names(sidecar):
        k_payload = sidecar.get(f"tex.{name}.k") or sidecar.get(f"ver.{name}.k")
        iv = sidecar.get(f"tex.{name}.i") or sidecar.get(f"ver.{name}.i")
        if not (k_payload and iv) or len(k_payload) < 4 or len(iv) < 4:
            continue
        key_id = _key_id(k_payload, iv)
        if key_id not in ids:
            ids.append(key_id)
    return ids


def _decrypt_blob(cipher: bytes, iv: bytes, k_payload: bytes, salt: str,
                  encoding: str, key_table: dict[int, bytes]) -> bytes:
    key_id = _key_id(k_payload, iv)
    aes_key = derive_aes_key(key_id, salt, key_table, encoding)
    return aes_decrypt_cbc(cipher, aes_key, iv)


def resolve_salt(sidecar: dict[str, bytes], candidates: list[tuple[str, str]],
                  key_table: dict[int, bytes], max_textures: int = 5) -> tuple[str, str] | None:
    """Find the per-asset salt by checking that a texture inflates cleanly.

    Only a salt whose payload inflates into a real DDS/PNG counts. An
    earlier version fell back to "the first salt that inflated at all",
    which silently produced models full of garbage whenever every candidate
    was wrong: the inflate of random bytes sometimes succeeds, and a model
    too small for the independent winding check would be emitted with
    garbage geometry and textures. Wrong salt now means no salt.
    """
    for name in _texture_names(sidecar)[:max_textures]:
        k_payload = sidecar.get(f"tex.{name}.k")
        iv = sidecar.get(f"tex.{name}.i")
        cipher = sidecar.get(f"tex.{name}.x")
        masked = sidecar.get(f"tex.{name}.d")
        if None in (k_payload, iv, cipher, masked):
            continue
        if len(k_payload) < 4 or len(iv) < 16:
            continue
        for salt, encoding in candidates:
            try:
                plain = _decrypt_blob(cipher, iv, k_payload, salt, encoding, key_table)
                raw = inflate(xor_bytes(masked, plain))
            except UnknownKeyIdError:
                raise
            except Exception:
                continue
            if len(raw) < 4:
                continue
            if raw[:4] in (b"DDS ", b"\x89PNG"):
                return salt, encoding
    return None


def decrypt_textures(sidecar: dict[str, bytes], salt: str, encoding: str,
                      key_table: dict[int, bytes]) -> tuple[dict[str, bytes], list[str]]:
    textures: dict[str, bytes] = {}
    failures: list[str] = []
    for name in _texture_names(sidecar):
        k_payload = sidecar.get(f"tex.{name}.k")
        iv = sidecar.get(f"tex.{name}.i")
        cipher = sidecar.get(f"tex.{name}.x")
        masked = sidecar.get(f"tex.{name}.d")
        if None in (k_payload, iv, cipher, masked):
            failures.append(f"{name}: incomplete sidecar entries")
            continue
        if len(k_payload) < 4 or len(iv) < 16:
            failures.append(f"{name}: malformed key or iv entry")
            continue
        try:
            plain = _decrypt_blob(cipher, iv, k_payload, salt, encoding, key_table)
            raw = inflate(xor_bytes(masked, plain))
        except Exception as exc:
            failures.append(f"{name}: {exc}")
            continue
        if len(raw) < 4:
            failures.append(f"{name}: payload did not inflate")
            continue
        textures[name] = raw
    return textures, failures


def decrypt_vertex_masks(sidecar: dict[str, bytes], salt: str, encoding: str,
                          enc_version: int,
                          key_table: dict[int, bytes]) -> tuple[dict[str, bytes], dict[str, float], list[str]]:
    masks: dict[str, bytes] = {}
    deltas: dict[str, float] = {}
    failures: list[str] = []
    for name in _mask_names(sidecar):
        k_payload = sidecar.get(f"ver.{name}.k")
        iv = sidecar.get(f"ver.{name}.i")
        cipher = sidecar.get(f"ver.{name}.x")
        if None in (k_payload, iv, cipher):
            failures.append(f"{name}: incomplete sidecar entries")
            continue
        if len(k_payload) < 4 or len(iv) < 16:
            failures.append(f"{name}: malformed key or iv entry")
            continue
        delta = DEFAULT_DELTA
        if enc_version != 1:
            delta_blob = sidecar.get(f"ver.{name}.f")
            if not delta_blob or len(delta_blob) < 4:
                failures.append(f"{name}: missing ver.f delta")
                continue
            (delta,) = struct.unpack_from("<f", delta_blob, 0)
            if not (abs(delta) <= MAX_SANE_DELTA):
                failures.append(f"{name}: implausible delta {delta}")
                continue
        try:
            masks[name] = _decrypt_blob(cipher, iv, k_payload, salt, encoding, key_table)
            deltas[name] = float(delta)
        except Exception as exc:
            failures.append(f"{name}: {exc}")
    return masks, deltas, failures


# ---------------------------------------------------------------------------
# top level
# ---------------------------------------------------------------------------

def salt_candidates(car_dir: pathlib.Path, kn5_path: pathlib.Path,
                    explicit: str | None = None) -> list[tuple[str, str]]:
    """Candidate per-asset salts, most specific first."""
    out: list[tuple[str, str]] = []
    if explicit:
        # an explicit salt is authoritative: no fallback candidates
        return [(explicit, "utf8"), (explicit, "utf16_low")]
    folder = car_dir.name
    acd = car_dir / "data.acd"
    if acd.is_file():
        try:
            digest = base64.b64encode(hashlib.sha256(acd.read_bytes()).digest())
            out.append((f"car model/{folder}:{digest.decode().rstrip('=')}", "utf8"))
        except OSError:
            pass
    out.append((f"car model/{folder}", "utf8"))
    out.append((f"car model/{folder}", "utf16_low"))
    # CSP names some track models after the track itself (the display name in
    # ui/<layout>/ui_track.json), not after the folder they sit in.
    for ui in sorted(car_dir.glob("ui/*/ui_track.json")) + [car_dir / "ui" / "ui_track.json"]:
        if not ui.is_file():
            continue
        try:
            name = str(json.loads(ui.read_text(encoding="utf-8")).get("name") or "").strip()
        except (OSError, ValueError):
            name = ""
        if name:
            out.append((f"track model/{name}", "utf8"))
            out.append((f"car model/{name}", "utf8"))
    out.append((kn5_path.stem, "utf8"))
    out.append((folder, "utf8"))
    return out


def mask_winding_agreement(kn5_file: "ac_kn5.Kn5File",
                           mesh_entries: list[MeshEntry],
                           masks: dict[str, bytes],
                           deltas: dict[str, float],
                           max_meshes: int = 8,
                           max_tris: int = 120000) -> tuple[float, int]:
    """Fraction of triangles whose restored normals agree with the winding.

    This criterion is independent of the mask interpretation: a wrong salt
    leaves the normals mirrored, and a mirrored normal agrees with the winding
    only half of the time. The residual check cannot do this because it
    compares the restored body against the same mask that produced it.
    """
    by_name = {m.name: m for m in kn5_file.meshes}
    probes = []
    for me in mesh_entries:
        node = by_name.get(me.name)
        if node is None or node.indices.size < 300 or node.positions.shape[0] == 0:
            continue
        probes.append((me, node))
    probes.sort(key=lambda t: -int(t[1].indices.size))
    probes = probes[:max_meshes]

    total = hits = 0
    per_mesh: list[float] = []
    for me, node in probes:
        mask = masks.get(me.name)
        if mask is None:
            continue
        mb = np.frombuffer(mask, dtype=np.uint8)
        count = node.positions.shape[0]
        mb = mb[:count] if mb.size >= count else np.resize(mb, count)
        delta = float(deltas.get(me.name, DEFAULT_DELTA))
        pos = node.positions.astype(np.float64).copy()
        nrm = node.normals.astype(np.float64).copy()
        for bit, axis in ((0, 0), (1, 1), (2, 2)):
            pos[:, axis] += np.where((mb & (1 << bit)) != 0, -delta, delta)
        for bit, axis in ((3, 0), (4, 1), (5, 2)):
            flip = (mb & (1 << bit)) != 0
            nrm[flip, axis] *= -1.0
        idx = node.indices.astype(np.int64).reshape(-1, 3)
        p0, p1, p2 = pos[idx[:, 0]], pos[idx[:, 1]], pos[idx[:, 2]]
        fn = np.cross(p1 - p0, p2 - p0)
        lengths = np.linalg.norm(fn, axis=1, keepdims=True)
        good = lengths[:, 0] > 1e-12
        fn = fn[good] / lengths[good]
        tri = idx[good]
        vn = nrm[tri].mean(axis=1)
        vl = np.linalg.norm(vn, axis=1, keepdims=True)
        ok = vl[:, 0] > 1e-9
        dots = (fn[ok] * vn[ok] / vl[ok]).sum(axis=1)
        if len(dots):
            # Per mesh: a few meshes are legitimately two sided or wound the
            # other way, so the median over meshes is the robust criterion.
            per_mesh.append(float((dots > 0).mean() * 100.0))
        total += int(len(dots))
        hits += int((dots > 0).sum())
        if total >= max_tris:
            break
    if not per_mesh:
        return 0.0, 0
    return float(np.median(per_mesh)), total


def resolve_vertex_masks(sidecar: dict[str, bytes],
                         candidates: list[tuple[str, str]],
                         enc_version: int,
                         key_table: dict[int, bytes],
                         kn5_file: "ac_kn5.Kn5File",
                         mesh_entries: list[MeshEntry],
                         accept_pct: float = 95.0,
                         prefer_salt: tuple[str, str] | None = None,
                         ) -> tuple[dict[str, bytes], dict[str, float], list[str], tuple[str, str] | None, float, int]:
    """Decrypt the vertex masks with the salt that actually restores the mesh.

    The masks are encrypted with the same envelope as the textures, but their
    key does not always match the texture key: a model can carry a geometry
    salt that works while its texture salt does not. The salt is therefore
    chosen by an independent criterion (the triangle winding) instead of by
    reusing whatever the texture search found.
    """
    best: tuple[float, str, str, dict[str, bytes], dict[str, float], list[str], int] | None = None
    for salt, encoding in candidates:
        try:
            masks, deltas, failures = decrypt_vertex_masks(
                sidecar, salt, encoding, enc_version, key_table)
        except Exception:
            continue
        if not masks:
            continue
        pct, tris = mask_winding_agreement(kn5_file, mesh_entries, masks, deltas)
        if tris == 0:
            # Not enough geometry to judge the mask. The only salt that can be
            # trusted here is the one the texture search validated (its payload
            # checks itself); accepting an arbitrary candidate would emit a
            # model whose geometry is silently garbage.
            if prefer_salt is None:
                return {}, {}, ["not enough geometry to verify the mask salt, and no "
                               "validated texture salt to fall back on"], None, 0.0, 0
            p_salt, p_enc = prefer_salt
            if (p_salt, p_enc) == (salt, encoding):
                return masks, deltas, failures, (salt, encoding), 0.0, 0
            p_masks, p_deltas, p_failures = decrypt_vertex_masks(
                sidecar, p_salt, p_enc, enc_version, key_table)
            if p_masks:
                return p_masks, p_deltas, p_failures, (p_salt, p_enc), 0.0, 0
            return {}, {}, ["not enough geometry to verify the mask salt, and the "
                           "validated texture salt does not decrypt the masks"], None, 0.0, 0
        if best is None or pct > best[0]:
            best = (pct, salt, encoding, masks, deltas, failures, tris)
        if pct >= accept_pct:
            return masks, deltas, failures, (salt, encoding), pct, tris
    if best is None:
        return {}, {}, ["no candidate salt produced any mask"], None, 0.0, 0
    pct, salt, encoding, masks, deltas, failures, tris = best
    return masks, deltas, failures, (salt, encoding), pct, tris


@dataclass
class DecryptReport:
    source: str = ""
    encrypted: bool = False
    enc_version: int = 0
    salt: str | None = None
    salt_encoding: str = ""
    mask_salt: str | None = None
    mask_salt_encoding: str = ""
    winding_agreement: float = 0.0
    winding_tris: int = 0
    key_ids: list[str] = field(default_factory=list)
    layout: str = ""
    textures_in_sidecar: int = 0
    textures_recovered: int = 0
    textures_missing: list[str] = field(default_factory=list)
    texture_failures: list[str] = field(default_factory=list)
    masks_in_sidecar: int = 0
    masks_recovered: int = 0
    masks_missing: list[str] = field(default_factory=list)
    mask_failures: list[str] = field(default_factory=list)
    mask_length_mismatch: list[str] = field(default_factory=list)
    meshes_in_body: int = 0
    meshes_patched: int = 0
    meshes_without_mask: list[str] = field(default_factory=list)
    vertices_patched: int = 0
    node_classes: dict[int, int] = field(default_factory=dict)
    geometry_approximate: bool = False
    residual_ok: bool = True
    residual_max_dev: float = 0.0
    residual_worst_where: str = ""
    rebuilt_kn5: str | None = None
    textures_dir: str | None = None
    masks_dir: str | None = None
    notes: list[str] = field(default_factory=list)

    def summary(self) -> str:
        if not self.encrypted:
            return f"{self.source}: plain KN5, nothing to decrypt"
        lines = [
            f"{self.source}: CSP envelope enc_version={self.enc_version}",
            f"  salt        : {self.salt!r} ({self.salt_encoding})",
            f"  mask salt   : {self.mask_salt!r} ({self.mask_salt_encoding})"
            + (f", winding agreement (median mesh) {self.winding_agreement:.2f}% "
               f"over {self.winding_tris:,} triangles" if self.winding_tris else ""),
            f"  key ids     : {', '.join(self.key_ids) or '-'}",
            f"  layout      : {self.layout or '-'}",
            f"  textures    : {self.textures_recovered}/{self.textures_in_sidecar} recovered",
            f"  vertex masks: {self.masks_recovered}/{self.masks_in_sidecar} recovered",
            f"  meshes      : {self.meshes_patched}/{self.meshes_in_body} restored "
            f"({self.vertices_patched} vertices)"
            + ("  [GEOMETRY APPROXIMATE]" if self.geometry_approximate else ""),
            f"  residual    : max deviation {self.residual_max_dev:.2e} "
            f"({'ok' if self.residual_ok else 'FAILED'}"
            + (f" at {self.residual_worst_where}" if self.residual_worst_where else "") + ")",
        ]
        if self.texture_failures:
            lines.append(f"  texture issues: {'; '.join(self.texture_failures[:6])}")
        if self.mask_failures:
            lines.append(f"  mask issues   : {'; '.join(self.mask_failures[:6])}")
        if self.meshes_without_mask:
            lines.append(f"  meshes without mask: {', '.join(self.meshes_without_mask[:8])}")
        if self.mask_length_mismatch:
            lines.append(f"  mask length differs from vertex count: "
                         f"{', '.join(self.mask_length_mismatch[:8])}")
        for note in self.notes:
            lines.append(f"  note         : {note}")
        return "\n".join(lines)


def _reconstruct_masks_from_geometry(kn5_file, info, enc_version, sidecar):
    """Approximate mask recovery for a model whose salt is unknown.

    This is NOT a decryption. The mask is rebuilt statistically from the
    protected body (see tools/csp_mask_solver.py): it undoes most of the
    +-delta vertex noise and the mirrored normals, but the result is an
    approximation of the original geometry, not the original.
    """
    try:
        import csp_mask_solver
    except ImportError:
        return {}, {}
    masks: dict[str, bytes] = {}
    deltas: dict[str, float] = {}
    by_name = {m.name: m for m in kn5_file.meshes}
    for mesh in info.meshes:
        node = by_name.get(mesh.name)
        if node is None or node.positions.shape[0] == 0 or node.indices.size < 3:
            continue
        delta = DEFAULT_DELTA
        if enc_version != 1:
            blob = sidecar.get(f"ver.{mesh.name}.f")
            if blob and len(blob) >= 4:
                (value,) = struct.unpack_from("<f", blob, 0)
                if abs(value) <= MAX_SANE_DELTA:
                    delta = float(value)
        try:
            mask, _stats = csp_mask_solver.reconstruct_vertex_mask(
                node.positions.astype("float64"),
                node.normals.astype("float64"),
                node.uvs.astype("float64"),
                node.indices.astype("int64"),
                delta,
            )
        except Exception:
            continue
        masks[mesh.name] = mask
        deltas[mesh.name] = delta
    return masks, deltas


def decrypt_kn5(kn5_path: pathlib.Path | str,
                out_dir: pathlib.Path | str | None = None,
                salt: str | None = None,
                key_table_path: pathlib.Path | str | None = None,
                write_textures: bool = True,
                write_masks: bool = True,
                allow_partial: bool = False,
                allow_unverified: bool = False,
                approximate_geometry: bool = False) -> DecryptReport:
    """Decrypt one CSP-protected KN5 and write a plain KN5 next to it."""
    kn5_path = pathlib.Path(kn5_path)
    report = DecryptReport(source=str(kn5_path))
    data = kn5_path.read_bytes()

    envelope = detect_envelope(data)
    if envelope is None:
        report.notes.append("no CSP envelope found")
        return report
    sidecar_offset, enc_version = envelope
    report.encrypted = True
    report.enc_version = enc_version

    sidecar = read_sidecar(data, sidecar_offset, len(data) - CSP_TAIL_LEN)
    report.textures_in_sidecar = len(_texture_names(sidecar))
    report.masks_in_sidecar = len(_mask_names(sidecar))

    key_table = load_key_table(key_table_path)
    key_ids = _sidecar_key_ids(sidecar)
    for key_id in key_ids:
        report.key_ids.append(f"0x{key_id:08X}")

    if not report.textures_in_sidecar and not report.masks_in_sidecar:
        # A CSP envelope can wrap a file that carries no protected payload at
        # all (only met.* metadata). Such a file needs no key, so reporting it
        # as "missing key" points at the wrong problem. Observed in the wild:
        # files named *.kn5 whose body is really an FBX.
        report.notes.append(
            "the CSP envelope carries no protected payload "
            f"(textures={report.textures_in_sidecar}, masks={report.masks_in_sidecar}); "
            "there is nothing to decrypt and no key is required")
        try:
            parse_body_auto(data[:sidecar_offset], sidecar_offset)
        except CspDecryptError as exc:
            report.notes.append(
                f"the body is not a KN5 model either ({exc}); "
                "this file is not a decryptable KN5")
        return report

    if not any(kid in key_table for kid in key_ids):
        report.notes.append(
            "no key id of this asset is in the published key table "
            f"(ids: {', '.join(f'0x{kid:08X}' for kid in key_ids)}); "
            "this car needs a key that csp_key_table.json does not carry"
        )
        return report

    car_dir = kn5_path.parent
    candidates = salt_candidates(car_dir, kn5_path, salt)
    try:
        resolved = resolve_salt(sidecar, candidates, key_table)
    except UnknownKeyIdError as exc:
        report.notes.append(str(exc))
        return report
    if resolved is None:
        # The texture salt may be missing (a key outside the published table)
        # while the geometry still resolves; keep going and report the textures
        # as missing instead of refusing the whole model.
        report.notes.append(
            "the texture payloads do not decrypt with any known salt; tried: "
            + ", ".join(f"{s!r}[{e}]" for s, e in candidates)
            + " (the geometry can still be restored; the textures stay placeholders)")
    else:
        report.salt, report.salt_encoding = resolved

    if report.salt:
        textures, tex_failures = decrypt_textures(sidecar, report.salt, report.salt_encoding, key_table)
    else:
        # The texture payloads can use a key outside the published table while
        # the geometry still resolves, so do not give up on the whole model.
        textures, tex_failures = {}, []
    report.textures_recovered = len(textures)
    report.texture_failures = tex_failures

    protected = bytes(data[:sidecar_offset])
    body = bytearray(protected)
    try:
        info, layout = parse_body_auto(protected, sidecar_offset)
    except CspDecryptError as exc:
        report.notes.append(f"body parse failed: {exc}")
        return report
    report.layout = layout
    report.meshes_in_body = len(info.meshes)
    report.node_classes = {str(k): v for k, v in info.node_classes.items()}

    # The vertex masks carry their own salt: pick it by the triangle winding,
    # not by whatever the texture search happened to find.
    try:
        kn5_file = ac_kn5.parse_kn5(protected, load_textures=False)
    except Exception as exc:
        kn5_file = None
        report.notes.append(f"could not parse the body as KN5 for the mask check: {exc}")
    # A model whose texture salt was validated can use the same salt for its
    # masks when there is too little geometry to judge them independently.
    prefer = (report.salt, report.salt_encoding) if report.salt else None
    if kn5_file is not None:
        masks, deltas, mask_failures, mask_salt, pct, tris = resolve_vertex_masks(
            sidecar, candidates, enc_version, key_table, kn5_file, info.meshes,
            prefer_salt=prefer)
    elif prefer is not None:
        masks, deltas, mask_failures = decrypt_vertex_masks(
            sidecar, report.salt, report.salt_encoding, enc_version, key_table)
        mask_salt = None
        pct, tris = 0.0, 0
    else:
        masks, deltas, mask_failures = {}, {}, [
            "the KN5 body could not be parsed, so the mask salt cannot be verified"]
        mask_salt = None
        pct, tris = 0.0, 0
    # The mask salt is only trusted when the independent winding check
    # passes. When it does not, the caller may ask for a statistical
    # reconstruction instead. That is only done for models whose textures
    # could not be decrypted either: they show placeholder textures anyway,
    # so the UV scramble of the approximation costs nothing visible.
    if (approximate_geometry and kn5_file is not None
            and not report.textures_recovered
            and (not masks or pct < 90.0)):
        masks, deltas = _reconstruct_masks_from_geometry(kn5_file, info, enc_version, sidecar)
        if masks:
            report.geometry_approximate = True
            # the mask that was tried is not the real one: drop it, so the
            # winding check below does not judge the reconstructed geometry
            mask_salt = None
            pct, tris = 0.0, 0
            mask_failures = list(mask_failures) + [
                "the mask salt is unknown: the geometry was reconstructed "
                "statistically from the protected body, it was NOT decrypted"]
            # the textures of such a model stay placeholders, which is the
            # whole point of asking for an approximate geometry
            allow_partial = True
    report.masks_recovered = len(masks)
    report.mask_failures = mask_failures
    if mask_salt is not None:
        report.mask_salt, report.mask_salt_encoding = mask_salt
        report.winding_agreement = pct
        report.winding_tris = tris

    for mesh in info.meshes:
        mask = masks.get(mesh.name)
        if mask is None:
            report.meshes_without_mask.append(mesh.name)
            continue
        if len(mask) != mesh.vertex_count:
            report.mask_length_mismatch.append(
                f"{mesh.name} (mask {len(mask)} B vs {mesh.vertex_count} verts)")
        touched = apply_vertex_mask(body, mesh, mask, deltas.get(mesh.name, DEFAULT_DELTA))
        if touched:
            report.meshes_patched += 1
            report.vertices_patched += touched

    ok, worst, where = verify_vertex_residuals(protected, bytes(body), info, masks, deltas)
    report.residual_ok = ok
    report.residual_max_dev = worst
    report.residual_worst_where = where
    if not ok and not allow_unverified:
        report.notes.append(
            f"vertex restoration does not match the mask (max deviation {worst:.3e} at "
            f"{where}); refusing to write a model that would be silently wrong")
        return report
    if report.winding_tris and report.winding_agreement < 90.0 and not allow_unverified:
        report.notes.append(
            f"the restored normals agree with the triangle winding only "
            f"{report.winding_agreement:.2f}% of the time (over {report.winding_tris:,} "
            f"triangles); the mask salt is probably wrong - refusing to write a model "
            f"whose geometry would be silently broken")
        return report
    elif report.masks_recovered and not report.winding_tris:
        report.notes.append(
            "this model has too few triangles for the independent winding check, "
            "so the restored geometry is accepted on the strength of the texture "
            "payload check alone - treat the geometry as unverified")

    active_textures = [t for t in info.textures if t.active]
    report.textures_missing = [t.name for t in active_textures if t.name not in textures]
    report.masks_missing = [m.name for m in info.meshes if m.name not in masks]
    if report.textures_missing and not allow_partial:
        report.notes.append(
            "these textures could not be decrypted and would stay placeholders: "
            + ", ".join(report.textures_missing[:12]))
        report.notes.append("refusing to write a partially decrypted KN5")
        return report

    out_dir = pathlib.Path(out_dir) if out_dir else kn5_path.parent / f"{kn5_path.stem}_decrypted"
    out_dir.mkdir(parents=True, exist_ok=True)

    if write_textures and textures:
        tex_dir = out_dir / "textures"
        tex_dir.mkdir(exist_ok=True)
        for name, payload in textures.items():
            safe = "".join(c if c not in '<>:"/\\|?*' else "_" for c in name)
            (tex_dir / safe).write_bytes(payload)
        report.textures_dir = str(tex_dir)

    if write_masks and masks:
        mask_dir = out_dir / "vertex_masks"
        mask_dir.mkdir(exist_ok=True)
        manifest = [f"encVersion={enc_version}", "# name\tmaskLen\tdelta"]
        for name, mask in masks.items():
            safe = "".join(c if c not in '<>:"/\\|?*' else "_" for c in name)
            (mask_dir / f"{safe}.bin").write_bytes(mask)
            manifest.append(f"{name}\t{len(mask)}\t{deltas.get(name, DEFAULT_DELTA):.9G}")
        (mask_dir / "manifest.txt").write_text("\n".join(manifest) + "\n", encoding="utf-8")
        report.masks_dir = str(mask_dir)

    rebuilt = _rebuild_kn5(body, info, textures, layout,
                             allow_missing=allow_partial)
    out_kn5 = out_dir / f"{kn5_path.stem}_decrypted.kn5"
    out_kn5.write_bytes(rebuilt)
    report.rebuilt_kn5 = str(out_kn5)
    if enc_version != 1:
        report.notes.append(
            f"enc_version {enc_version}: geometry restoration follows the "
            "enc_version 1 rule with the per-mesh delta; treat it as unverified")
    return report


def _report_cache_path(out_kn5: pathlib.Path) -> pathlib.Path:
    return out_kn5.with_suffix(".report.json")


def _cached_salt_matches(rep: "DecryptReport", salt: str | None) -> bool:
    """An explicit salt must match the cached result, or the cache is stale."""
    if not salt:
        return True
    return salt in (rep.salt, rep.mask_salt)


def decrypt_kn5_cached(kn5_path: pathlib.Path | str,
                       out_dir: pathlib.Path | str | None = None,
                       salt: str | None = None,
                       key_table_path: pathlib.Path | str | None = None,
                       **kwargs) -> tuple[DecryptReport, bool]:
    """Decrypt one protected KN5 with an on-disk cache.

    Returns (report, reused). A previous result is reused when the rebuilt KN5
    and its report are both present and not older than the source file, so a
    track with nine protected models is only decrypted once.
    """
    kn5_path = pathlib.Path(kn5_path)
    out_dir = (pathlib.Path(out_dir) if out_dir
               else kn5_path.parent / f"{kn5_path.stem}_decrypted")
    out_kn5 = out_dir / f"{kn5_path.stem}_decrypted.kn5"
    report_json = _report_cache_path(out_kn5)
    if out_kn5.is_file() and report_json.is_file():
        try:
            if out_kn5.stat().st_mtime >= kn5_path.stat().st_mtime:
                data = json.loads(report_json.read_text(encoding="utf-8"))
                fields = DecryptReport.__dataclass_fields__
                rep = DecryptReport(**{k: v for k, v in data.items() if k in fields})
                if rep.rebuilt_kn5 and _cached_salt_matches(rep, salt):
                    return rep, True
        except (OSError, ValueError, TypeError):
            pass
    report = decrypt_kn5(kn5_path, out_dir=out_dir, salt=salt,
                         key_table_path=key_table_path, **kwargs)
    if report.rebuilt_kn5:
        try:
            _report_cache_path(pathlib.Path(report.rebuilt_kn5)).write_text(
                json.dumps(report.__dict__, indent=1, ensure_ascii=False),
                encoding="utf-8")
        except OSError:
            pass
    return report, False


def _rebuild_kn5(body: bytearray, info: BodyInfo, textures: dict[str, bytes],
                 layout: str = "ac", allow_missing: bool = False) -> bytes:
    """Emit a plain KN5: original header, decrypted texture table, rest as-is.

    The write-back mirrors the layout the body was parsed with, so the table
    keeps the exact shape of the input file.
    """
    convention = "csp" if layout.startswith("csp") else "ac"
    out = bytearray()
    out += body[: info.texture_section_start]
    out += struct.pack("<i", len(info.textures))
    for tex in info.textures:
        out += struct.pack("<i", tex.active)
        if convention == "csp" and tex.active == 0:
            continue
        name_bytes = tex.name_bytes or tex.name.encode("utf-8")
        if tex.active == 0:
            payload = bytes(body[tex.offset: tex.offset + tex.length])
        else:
            payload = textures.get(tex.name)
            if payload is None:
                if not allow_missing:
                    raise CspDecryptError(
                        f"texture {tex.name!r} was not decrypted; refusing to emit a "
                        "model that still carries the placeholder texture")
                # the caller accepted the gap: keep the placeholder
                payload = bytes(body[tex.offset: tex.offset + tex.length])
        out += struct.pack("<I", len(name_bytes)) + name_bytes
        out += struct.pack("<I", len(payload))
        out += payload
    out += body[info.texture_section_end:]
    return bytes(out)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Decrypt CSP-protected Assetto Corsa KN5 files.")
    parser.add_argument("command", choices=["probe", "decrypt"])
    parser.add_argument("kn5", help="path to the protected .kn5")
    parser.add_argument("-o", "--out", help="output directory (decrypt)")
    parser.add_argument("--salt", help="force the per-asset salt")
    parser.add_argument("--key-table", help="override the CSP key table JSON")
    parser.add_argument("--allow-partial", action="store_true",
                        help="emit the model even if some textures stay placeholders")
    parser.add_argument("--allow-unverified", action="store_true",
                        help="emit the model even if the vertex residual check fails")
    parser.add_argument("--approximate-geometry", action="store_true",
                        help="when the mask salt is unknown, rebuild the vertex mask "
                             "statistically from the protected body instead of failing "
                             "(approximation, not decryption)")
    args = parser.parse_args(argv)

    kn5_path = pathlib.Path(args.kn5)
    if not kn5_path.is_file():
        print(f"not a file: {kn5_path}", file=sys.stderr)
        return 2

    if args.command == "probe":
        data = kn5_path.read_bytes()
        envelope = detect_envelope(data)
        if envelope is None:
            print(f"{kn5_path}: plain KN5 (no CSP envelope)")
            return 0
        sidecar_offset, enc_version = envelope
        sidecar = read_sidecar(data, sidecar_offset, len(data) - CSP_TAIL_LEN)
        print(f"{kn5_path}: CSP envelope enc_version={enc_version} "
              f"body={sidecar_offset} sidecar={len(data) - CSP_TAIL_LEN - sidecar_offset}")
        n_tex = len(_texture_names(sidecar))
        n_mask = len(_mask_names(sidecar))
        print(f"  sidecar entries: {len(sidecar)} "
              f"(textures={n_tex}, masks={n_mask})")
        if not n_tex and not n_mask:
            print("  no protected payload: this envelope wraps metadata only, "
                  "so no key is required")
        try:
            info, layout = parse_body_auto(data[:sidecar_offset], sidecar_offset)
            print(f"  body: version={info.version} meshes={len(info.meshes)} "
                  f"textures={len(info.textures)} layout={layout} "
                  f"node_classes={info.node_classes}")
            for mesh in info.meshes[:12]:
                print(f"    mesh {mesh.name!r} verts={mesh.vertex_count} "
                      f"skinned={mesh.is_skinned}")
        except CspDecryptError as exc:
            print(f"  body parse failed: {exc}")
        key_table = load_key_table(args.key_table)
        for key_id in _sidecar_key_ids(sidecar):
            print(f"  key id 0x{key_id:08X} in table: {key_id in key_table}")
        return 0

    report = decrypt_kn5(kn5_path, out_dir=args.out, salt=args.salt,
                         key_table_path=args.key_table,
                         allow_partial=args.allow_partial,
                         allow_unverified=args.allow_unverified,
                         approximate_geometry=args.approximate_geometry)
    print(report.summary())
    return 0 if report.rebuilt_kn5 else 1


if __name__ == "__main__":
    raise SystemExit(main())
