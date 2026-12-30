"""Tests for the CSP-protected KN5 decryptor (tools/ac_kn5_csp.py).

The suite runs under pytest, and also standalone:

    py -3 native-switch/tests/test_ac_kn5_csp.py

Nothing here needs a real encrypted car: a synthetic protected file is built
in-memory, so the whole envelope (AES key derivation, salt resolution, zlib
texture payload, vertex masks, rebuild) is exercised end to end.
"""

from __future__ import annotations

import os
import pathlib
import shutil
import struct
import sys
import tempfile
import zlib

import numpy as np

_TOOLS = pathlib.Path(__file__).resolve().parents[2] / "tools"
if str(_TOOLS) not in sys.path:
    sys.path.insert(0, str(_TOOLS))

import ac_kn5
import ac_kn5_csp as csp


KEY_ID = 0xDB8FBAC7
SALT = "car model/dxx_asurada_d"
# Golden AES key for KEY_ID + SALT, taken from the reference algorithm.
GOLDEN_KEY = "64B0515F94BF739086CDB5CB4B5CA6445613BE09725FC03CD145291775C6D930"


# ---------------------------------------------------------------------------
# helpers: build a synthetic protected file
# ---------------------------------------------------------------------------

def _aes_encrypt(plain: bytes, key: bytes, iv: bytes) -> bytes:
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

    pad = 16 - (len(plain) % 16)
    padded = plain + bytes([pad]) * pad
    encryptor = Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor()
    return encryptor.update(padded) + encryptor.finalize()


def _mask_of(protected: bytes, mesh_name: str) -> bytes:
    """Read the (encrypted) mask entry of one mesh out of a protected file."""
    sidecar_offset, _ = csp.detect_envelope(protected)
    sidecar = csp.read_sidecar(protected, sidecar_offset, len(protected) - csp.CSP_TAIL_LEN)
    key_table = csp.load_key_table()
    iv = sidecar[f"ver.{mesh_name}.i"]
    k_payload = sidecar[f"ver.{mesh_name}.k"]
    plain = csp._decrypt_blob(sidecar[f"ver.{mesh_name}.x"], iv, k_payload, SALT, "utf8", key_table)
    return plain


def _k_raw(key_id: int, iv: bytes) -> int:
    """CSP stores kRaw in the file; the table index is kRaw ^ u32(iv[0:4])."""
    return key_id ^ int.from_bytes(iv[:4], "little")


def _xor(data: bytes, key: bytes) -> bytes:
    stream = np.frombuffer(key, dtype=np.uint8)
    out = np.frombuffer(data, dtype=np.uint8).copy()
    out ^= stream[np.arange(len(out)) % len(stream)]
    return out.tobytes()


def _synthetic_kn5(extra_textures: int = 0) -> tuple[bytes, np.ndarray, np.ndarray, np.ndarray, bytes]:
    """A tiny AC KN5 with one mesh and one texture (plus optional extras)."""
    positions = np.array([
        [0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
    ], dtype=np.float32)
    normals = np.array([
        [0.0, 0.0, 1.0], [0.0, 0.0, 1.0], [0.0, 0.0, 1.0], [0.0, 0.0, 1.0],
    ], dtype=np.float32)
    uvs = np.array([[0.0, 0.0], [1.0, 0.0], [1.0, 1.0], [0.0, 1.0]], dtype=np.float32)
    indices = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint16)
    texture_bytes = b"DDS " + b"\x00" * 60

    textures = [ac_kn5.Kn5Texture(tex_type=1, name="body.dds", data=texture_bytes)]
    for i in range(extra_textures):
        textures.append(ac_kn5.Kn5Texture(tex_type=1, name=f"body{i + 2}.dds",
                                          data=texture_bytes + bytes([i + 1])))

    kn5 = ac_kn5.write_kn5(
        textures=textures,
        materials=[ac_kn5.Kn5Material(
            name="body", shader="ksPerPixel", blend_mode=0, alpha_tested=False,
            depth_mode=0, properties={}, textures={"txDiffuse": "body.dds"},
        )],
        nodes=[{
            "node_class": 2, "name": "BODY", "children": [],
            "positions": positions, "normals": normals, "uvs": uvs, "indices": indices,
        }],
        version=5,
    )
    return kn5, positions, normals, uvs, texture_bytes


def _build_protected(kn5: bytes, salt: str, enc_version: int = 1,
                     key_id: int = KEY_ID) -> bytes:
    """Wrap a plain KN5 into the CSP envelope the way CSP does."""
    key_table = csp.load_key_table()
    aes_key = csp.derive_aes_key(key_id, salt, key_table)

    body = bytearray(kn5)
    info = csp.parse_body(bytes(body))

    # per-vertex mask: random bits, one byte per vertex
    masks: dict[str, bytes] = {}
    for mesh in info.meshes:
        rng = np.random.default_rng(1234 + len(mesh.name))
        masks[mesh.name] = rng.integers(0, 256, size=mesh.vertex_count, dtype=np.uint8).tobytes()
        _encrypt_perturb(body, mesh, masks[mesh.name], csp.DEFAULT_DELTA)

    # texture payloads: plain = random, d = zlib(texture) XOR plain, x = AES(plain)
    entries: list[tuple[str, bytes]] = []
    for tex in info.textures:
        if tex.active == 0:
            continue
        raw = bytes(body[tex.offset:tex.offset + tex.length])
        packed = zlib.compress(raw)
        plain = os.urandom(len(packed))
        iv = os.urandom(16)
        entries.append((f"tex.{tex.name}.k", struct.pack("<I", _k_raw(key_id, iv))))
        entries.append((f"tex.{tex.name}.i", iv))
        entries.append((f"tex.{tex.name}.x", _aes_encrypt(plain, aes_key, iv)))
        entries.append((f"tex.{tex.name}.d", _xor(packed, plain)))

    for name, mask in masks.items():
        iv = os.urandom(16)
        entries.append((f"ver.{name}.k", struct.pack("<I", _k_raw(key_id, iv))))
        entries.append((f"ver.{name}.i", iv))
        entries.append((f"ver.{name}.x", _aes_encrypt(mask, aes_key, iv)))

    sidecar = bytearray()
    for name, payload in entries:
        raw_name = name.encode("utf-8")
        sidecar += struct.pack("<i", len(raw_name)) + raw_name
        sidecar += struct.pack("<i", len(payload)) + payload

    out = bytes(body) + bytes(sidecar)
    out += csp.CSP_MAGIC + struct.pack("<II", len(body), enc_version)
    return out


def _encrypt_perturb(body: bytearray, mesh: csp.MeshEntry, mask: bytes,
                     delta: float) -> None:
    """Inverse of apply_vertex_mask: produce the protected vertex data."""
    stride_bytes = mesh.stride_floats * 4
    end = mesh.vertex_offset + mesh.vertex_count * stride_bytes
    view = np.frombuffer(
        body, dtype="<f4", count=mesh.vertex_count * mesh.stride_floats,
        offset=mesh.vertex_offset,
    ).reshape(mesh.vertex_count, mesh.stride_floats)
    mask_bytes = np.frombuffer(mask, dtype=np.uint8)
    if mask_bytes.size >= mesh.vertex_count:
        mask_bytes = mask_bytes[:mesh.vertex_count]
    else:
        mask_bytes = np.resize(mask_bytes, mesh.vertex_count)

    for bit, axis in ((0, 0), (1, 1), (2, 2)):
        shifted = (mask_bytes & (1 << bit)) != 0
        view[:, axis] += np.where(shifted, delta, -delta).astype(np.float32)
    for bit, axis in ((3, 3), (4, 4), (5, 5)):
        flipped = (mask_bytes & (1 << bit)) != 0
        view[flipped, axis] *= -1.0
    mirror_u = (mask_bytes & 64) != 0
    view[mirror_u, 6] = 1.0 - view[mirror_u, 6]
    mirror_v = (mask_bytes & 128) != 0
    view[mirror_v, 7] = 1.0 - view[mirror_v, 7]
    body[mesh.vertex_offset:end] = view.tobytes()


# ---------------------------------------------------------------------------
# tests
# ---------------------------------------------------------------------------

def test_detect_envelope() -> None:
    kn5, *_ = _synthetic_kn5()
    plain = kn5 + b"\x00" * 64
    assert csp.detect_envelope(plain) is None
    assert csp.detect_envelope_file(_write_tmp(plain, "plain.kn5")) is None

    protected = _build_protected(kn5, SALT)
    found = csp.detect_envelope(protected)
    assert found is not None, "protected file must be detected"
    sidecar_offset, enc_version = found
    assert enc_version == 1
    assert sidecar_offset == len(kn5)
    assert csp.detect_envelope_file(_write_tmp(protected, "prot.kn5")) == found


def test_read_sidecar_filters_entries() -> None:
    sidecar = bytearray()
    for name, payload in (("tex.body.dds.k", b"\x01\x02"),
                          ("meta", b"\x03"),
                          ("ver.BODY.k", b"\x04")):
        raw = name.encode("utf-8")
        sidecar += struct.pack("<i", len(raw)) + raw + struct.pack("<i", len(payload)) + payload
    entries = csp.read_sidecar(bytes(sidecar), 0, len(sidecar))
    assert "tex.body.dds.k" in entries
    assert "ver.BODY.k" in entries
    assert "meta" not in entries, "bookkeeping entries must be skipped"


def test_key_derivation_golden_vector() -> None:
    key_table = csp.load_key_table()
    key = csp.derive_aes_key(KEY_ID, SALT, key_table)
    assert key.hex().upper() == GOLDEN_KEY
    other = csp.derive_aes_key(KEY_ID, SALT + "x", key_table)
    assert other != key, "the salt must change the derived key"
    try:
        csp.derive_aes_key(0xDEADBEEF, SALT, key_table)
    except csp.CspDecryptError:
        pass
    else:
        raise AssertionError("unknown key ids must raise")


def test_mask_restores_the_perturbed_vertices() -> None:
    """The mask undoes exactly what CSP did to the vertex data."""
    mesh = csp.MeshEntry("BODY", 0, 4, 11, False)
    original = np.random.default_rng(7).normal(size=(4, 11)).astype(np.float32)
    mask = bytes([0b11111111, 0b00000000, 0b10101010, 0b01010101])

    protected = bytearray(original.tobytes())
    _encrypt_perturb(protected, mesh, mask, csp.DEFAULT_DELTA)
    assert protected != bytearray(original.tobytes()), "the mask must change the data"

    csp.apply_vertex_mask(protected, mesh, mask, csp.DEFAULT_DELTA)
    back = np.frombuffer(bytes(protected), dtype="<f4").reshape(4, 11)
    assert np.allclose(back, original, atol=1e-5), "the mask must restore the vertices"

    # a mask bit flips the sign of the shift, so the wrong mask must not restore
    wrong = bytearray(original.tobytes())
    _encrypt_perturb(wrong, mesh, mask, csp.DEFAULT_DELTA)
    csp.apply_vertex_mask(wrong, mesh, bytes([0] * 4), csp.DEFAULT_DELTA)
    assert not np.allclose(np.frombuffer(bytes(wrong), dtype="<f4").reshape(4, 11),
                           original, atol=1e-5), "a wrong mask must not restore the data"


def test_salt_resolution_picks_the_right_candidate() -> None:
    kn5, *_ = _synthetic_kn5()
    protected = _build_protected(kn5, SALT)
    sidecar_offset, enc_version = csp.detect_envelope(protected)
    sidecar = csp.read_sidecar(protected, sidecar_offset, len(protected) - csp.CSP_TAIL_LEN)
    key_table = csp.load_key_table()
    resolved = csp.resolve_salt(sidecar, [(SALT, "utf8"), ("car model/wrong", "utf8")], key_table)
    assert resolved == (SALT, "utf8")


def test_decrypt_roundtrip_restores_geometry_and_texture(tmp_path=None) -> None:
    import tempfile

    kn5, positions, normals, uvs, texture_bytes = _synthetic_kn5()
    protected = _build_protected(kn5, SALT)
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5csp_"))
    try:
        car_dir = work / "dxx_asurada_d"
        car_dir.mkdir()
        src = car_dir / "car.kn5"
        src.write_bytes(protected)

        report = csp.decrypt_kn5(src, out_dir=work / "out")
        assert report.encrypted, "the protected file must be reported as encrypted"
        assert report.enc_version == 1
        assert report.salt == SALT
        assert report.textures_recovered == 1, report.texture_failures
        assert report.masks_recovered == 1, report.mask_failures
        assert report.meshes_patched == 1
        assert report.vertices_patched == 4
        assert report.rebuilt_kn5

        rebuilt = ac_kn5.parse_kn5(pathlib.Path(report.rebuilt_kn5).read_bytes(), load_textures=True)
        mesh = rebuilt.meshes[0]
        assert np.allclose(mesh.positions, positions, atol=1e-5), "positions must be restored"
        assert np.allclose(mesh.normals, normals, atol=1e-5), "normals must be restored"
        assert np.allclose(mesh.uvs, uvs, atol=1e-5), "uvs must be restored"
        texture = next(iter(rebuilt.textures.values()))
        assert texture.data == texture_bytes, "the texture payload must be restored"
    finally:
        import shutil
        shutil.rmtree(work, ignore_errors=True)


def test_plain_kn5_is_left_alone() -> None:
    import tempfile

    kn5, *_ = _synthetic_kn5()
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5csp_"))
    try:
        src = work / "plain.kn5"
        src.write_bytes(kn5)
        report = csp.decrypt_kn5(src, out_dir=work / "out")
        assert report.encrypted is False
        assert report.rebuilt_kn5 is None
    finally:
        import shutil
        shutil.rmtree(work, ignore_errors=True)


def test_body_ends_exactly_at_the_sidecar() -> None:
    """The envelope records where the sidecar starts: the body must end there."""
    kn5, *_ = _synthetic_kn5()
    protected = _build_protected(kn5, SALT)
    sidecar_offset, _ = csp.detect_envelope(protected)
    info, layout = csp.parse_body_auto(protected[:sidecar_offset], sidecar_offset)
    assert info.body_end == sidecar_offset, (
        f"body ended at {info.body_end}, sidecar starts at {sidecar_offset}")
    assert layout


def test_wrong_salt_produces_no_output() -> None:
    import shutil
    import tempfile

    kn5, *_ = _synthetic_kn5()
    protected = _build_protected(kn5, SALT)
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5csp_"))
    try:
        car_dir = work / "dxx_asurada_d"
        car_dir.mkdir()
        src = car_dir / "car.kn5"
        src.write_bytes(protected)
        report = csp.decrypt_kn5(src, out_dir=work / "out", salt="car model/wrong")
        assert report.rebuilt_kn5 is None, "a wrong salt must not produce a model"
        assert report.textures_recovered == 0
        assert report.textures_missing, "the unrecoverable textures must be named"
        assert any("salt" in note for note in report.notes), (
            f"the report must say the salt did not work: {report.notes}")
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_residual_check_catches_a_wrong_mask() -> None:
    """The residual check must notice when a mask was applied to wrong data.

    The check compares the protected body with the restored body: for every
    axis the difference has to be exactly the shift the mask predicts. So it
    fails when the mask was applied to the wrong vertices, with the wrong
    delta, or to data that is not the protected body.
    """
    kn5, *_ = _synthetic_kn5()
    protected = _build_protected(kn5, SALT)
    sidecar_offset, _ = csp.detect_envelope(protected)
    body = bytearray(protected[:sidecar_offset])
    info, _ = csp.parse_body_auto(bytes(body), sidecar_offset)
    mesh = info.meshes[0]
    real_mask = _mask_of(protected, mesh.name)

    # the mask applied to the protected body restores it and passes the check
    restored = bytearray(body)
    csp.apply_vertex_mask(restored, mesh, real_mask, csp.DEFAULT_DELTA)
    ok, worst, _where = csp.verify_vertex_residuals(
        bytes(body), bytes(restored), info, {mesh.name: real_mask},
        {mesh.name: csp.DEFAULT_DELTA})
    assert ok, f"the real mask on the real body must pass (worst {worst})"

    # the same mask applied to the unperturbed body does not explain the
    # protected body, and the check has to say so
    wrong_target = bytearray(kn5)
    csp.apply_vertex_mask(wrong_target, mesh, real_mask, csp.DEFAULT_DELTA)
    ok2, worst2, where2 = csp.verify_vertex_residuals(
        bytes(body), bytes(wrong_target), info, {mesh.name: real_mask},
        {mesh.name: csp.DEFAULT_DELTA})
    assert not ok2, "a mask applied to the wrong data must be reported"

    # a mask with flipped bits does not explain the real restoration: the
    # check compares the predicted shift against the observed one, so a wrong
    # mask has to be reported even when the data is correct
    flipped = bytes([b ^ 0b00001111 for b in real_mask])
    ok3, worst3, where3 = csp.verify_vertex_residuals(
        bytes(body), bytes(restored), info, {mesh.name: flipped},
        {mesh.name: csp.DEFAULT_DELTA})
    assert not ok3, "a mask with flipped bits must be reported"

    # one tampered vertex is enough to fail the check
    tampered = bytearray(restored)
    raw = struct.unpack_from("<f", tampered, mesh.vertex_offset)[0]
    struct.pack_into("<f", tampered, mesh.vertex_offset, raw + 0.5)
    ok4, worst4, where4 = csp.verify_vertex_residuals(
        bytes(body), bytes(tampered), info, {mesh.name: real_mask},
        {mesh.name: csp.DEFAULT_DELTA})
    assert not ok4, "a tampered vertex must be reported"


def test_periodic_mask_is_applied_cyclically() -> None:
    """CSP stores a 2048 byte pattern; it repeats over a longer mesh."""
    mesh = csp.MeshEntry("BODY", 0, 3000, 11, False)
    original = np.random.default_rng(3).normal(size=(3000, 11)).astype(np.float32)
    mask = bytes([0b00001111] * 64)

    protected = bytearray(original.tobytes())
    _encrypt_perturb(protected, mesh, mask, csp.DEFAULT_DELTA)
    csp.apply_vertex_mask(protected, mesh, mask, csp.DEFAULT_DELTA)
    back = np.frombuffer(bytes(protected), dtype="<f4").reshape(3000, 11)
    assert np.allclose(back, original, atol=1e-5), "a short mask must repeat"


def test_missing_texture_payload_blocks_the_output() -> None:
    """A model that would keep a placeholder texture must not be written."""
    import shutil
    import tempfile

    kn5, *_ = _synthetic_kn5(extra_textures=1)
    protected = _build_protected(kn5, SALT)
    sidecar_offset, _ = csp.detect_envelope(protected)
    # rebuild the sidecar without the .d payload of the second texture
    entries = []
    pos = sidecar_offset
    end = len(protected) - csp.CSP_TAIL_LEN
    while pos + 4 <= end:
        (name_len,) = struct.unpack_from("<i", protected, pos)
        if name_len < 0 or pos + 4 + name_len + 4 > end:
            break
        name = protected[pos + 4: pos + 4 + name_len].decode("utf-8", "replace")
        (data_len,) = struct.unpack_from("<i", protected, pos + 4 + name_len)
        payload_at = pos + 8 + name_len
        if payload_at + data_len > end:
            break
        if not (name.endswith(".d") and name.startswith("tex.body2.")):
            entries.append((name, protected[payload_at: payload_at + data_len]))
        pos = payload_at + data_len

    new_sidecar = bytearray()
    for name, payload in entries:
        raw_name = name.encode("utf-8")
        new_sidecar += struct.pack("<i", len(raw_name)) + raw_name
        new_sidecar += struct.pack("<i", len(payload)) + payload
    body = protected[:sidecar_offset]
    broken = body + bytes(new_sidecar) + csp.CSP_MAGIC + struct.pack("<II", len(body), 1)

    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5csp_"))
    try:
        car_dir = work / "dxx_asurada_d"
        car_dir.mkdir()
        src = car_dir / "car.kn5"
        src.write_bytes(broken)
        report = csp.decrypt_kn5(src, out_dir=work / "out")
        assert report.rebuilt_kn5 is None, "a half decrypted model must not be written"
        assert report.textures_missing, "the missing texture must be named"
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_decrypted_output_is_not_an_envelope() -> None:
    import shutil
    import tempfile

    kn5, *_ = _synthetic_kn5()
    protected = _build_protected(kn5, SALT)
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5csp_"))
    try:
        car_dir = work / "dxx_asurada_d"
        car_dir.mkdir()
        src = car_dir / "car.kn5"
        src.write_bytes(protected)
        report = csp.decrypt_kn5(src, out_dir=work / "out")
        rebuilt = pathlib.Path(report.rebuilt_kn5).read_bytes()
        assert csp.detect_envelope(rebuilt) is None, "the output must be a plain KN5"
    finally:
        shutil.rmtree(work, ignore_errors=True)


def _write_tmp(data: bytes, name: str) -> pathlib.Path:
    import tempfile

    path = pathlib.Path(tempfile.gettempdir()) / f"kn5csp_probe_{name}"
    path.write_bytes(data)
    return path


def test_approximate_geometry_is_opt_in_and_loud() -> None:
    """Without the flag the model is refused; with it the report says so."""
    import shutil
    import tempfile

    kn5, *_ = _synthetic_kn5()
    protected = _build_protected(kn5, "car model/a_folder_we_cannot_guess")
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5approx_"))
    try:
        src = work / "mystery.kn5"
        src.write_bytes(protected)

        strict = csp.decrypt_kn5(src, out_dir=work / "strict")
        assert not strict.rebuilt_kn5, (
            "without the flag a model with an unknown salt must not be written")
        assert not strict.geometry_approximate

        approx = csp.decrypt_kn5(src, out_dir=work / "approx",
                                  approximate_geometry=True)
        assert approx.rebuilt_kn5, "the approximate mode must still produce a model"
        assert approx.geometry_approximate, "the report must flag the approximation"
        assert any("NOT decrypted" in note for note in approx.mask_failures), (
            f"the report must say the geometry was not decrypted: {approx.mask_failures}")
        assert "[GEOMETRY APPROXIMATE]" in approx.summary()
        assert csp.detect_envelope_file(approx.rebuilt_kn5) is None
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_mask_solver_denoises_a_flat_grid() -> None:
    """The statistical reconstruction must undo the noise on a flat surface.

    A planar patch has a global ambiguity: shifting every vertex of the
    patch by 2*delta keeps it flat, so the mask bits may all be inverted
    while the geometry is right. The geometry is what matters here.
    """
    import csp_mask_solver

    rng = np.random.default_rng(7)
    n = 40
    xs, ys = np.meshgrid(np.linspace(0.0, 10.0, n), np.linspace(0.0, 10.0, n))
    positions = np.stack([xs.ravel(), ys.ravel(), np.zeros(n * n)], axis=1)
    normals = np.tile(np.array([0.0, 0.0, 1.0]), (n * n, 1))
    uvs = np.stack([xs.ravel() / 10.0, ys.ravel() / 10.0], axis=1)
    idx: list[int] = []
    for j in range(n - 1):
        for i in range(n - 1):
            a = j * n + i
            idx += [a, a + 1, a + n + 1, a, a + n + 1, a + n]
    indices = np.array(idx, dtype=np.uint16)
    mask = rng.integers(0, 256, size=n * n, dtype=np.uint8)

    protected = positions.copy()
    for bit, axis in ((0, 0), (1, 1), (2, 2)):
        protected[:, axis] += np.where((mask & (1 << bit)) != 0, -0.03, 0.03)

    got, _stats = csp_mask_solver.reconstruct_vertex_mask(
        protected, normals, uvs, indices, 0.03)
    got_arr = np.frombuffer(got, dtype=np.uint8)
    for axis in range(3):
        same = float((((got_arr >> axis) & 1) == ((mask >> axis) & 1)).mean())
        flipped = float((((got_arr >> axis) & 1) == (1 - ((mask >> axis) & 1))).mean())
        assert max(same, flipped) > 0.9, (
            f"axis {axis}: the mask must match the truth up to the global "
            f"shift ambiguity (same={same:.3f} flipped={flipped:.3f})")

    restored, _n, _uv = csp_mask_solver.apply_mask_arrays(
        got, protected, normals, uvs, 0.03)
    err_protected = float(np.abs(protected - positions).mean())
    err_restored = float(np.abs(restored - positions).mean())
    assert err_restored < 0.25 * err_protected, (
        f"the reconstruction must remove most of the noise "
        f"(protected={err_protected:.4f} restored={err_restored:.4f})")


def test_metadata_only_envelope_needs_no_key() -> None:
    """A CSP envelope can wrap a file that carries no protected payload.

    Seen in the wild: files named *.kn5 whose body is really an FBX and whose
    sidecar only holds met.* metadata. Such a file needs no key, so the
    report must not blame the published key table.
    """
    import shutil
    import tempfile

    kn5, *_ = _synthetic_kn5()
    sidecar = bytearray()
    for name, payload in (("met.user.a", b"author"), ("met.user.m", b"model")):
        raw_name = name.encode("utf-8")
        sidecar += struct.pack("<i", len(raw_name)) + raw_name
        sidecar += struct.pack("<i", len(payload)) + payload

    def wrap(body: bytes) -> bytes:
        return body + bytes(sidecar) + csp.CSP_MAGIC + struct.pack("<II", len(body), 1)

    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5nopay_"))
    try:
        src = work / "plainbody.kn5"
        src.write_bytes(wrap(kn5))
        report = csp.decrypt_kn5(src, out_dir=work / "out1")
        joined = " ".join(report.notes)
        assert report.rebuilt_kn5 is None, "nothing to decrypt means nothing to write"
        assert "no protected payload" in joined, report.notes
        assert "published key table" not in joined, (
            f"a payload-free envelope must not be blamed on a missing key: {report.notes}")

        src2 = work / "fbx.kn5"
        src2.write_bytes(wrap(b"sc6969" + b"\x00" * 6 + b"FBX: daishi_pits.FBX" + b"\x00" * 64))
        report2 = csp.decrypt_kn5(src2, out_dir=work / "out2")
        joined2 = " ".join(report2.notes)
        assert "no protected payload" in joined2, report2.notes
        assert "not a decryptable KN5" in joined2, report2.notes
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    import traceback

    failures = 0
    for name, fn in sorted(globals().items()):
        if not name.startswith("test_") or not callable(fn):
            continue
        try:
            fn()
            print(f"PASS {name}")
        except Exception:
            failures += 1
            print(f"FAIL {name}")
            traceback.print_exc()
    print(f"{'FAILED' if failures else 'OK'}: {failures} failure(s)")
    raise SystemExit(1 if failures else 0)
