"""Tests for the track side of the CSP decryptor.

    py -3 native-switch/tests/test_ac_track_csp.py

A track is a set of KN5 files, so the track pipeline has to decrypt each one
of them, keep going when one of them cannot be decrypted, and report every
failure at once instead of stopping at the first one.
"""

from __future__ import annotations

import pathlib
import shutil
import sys
import tempfile

import numpy as np

_HERE = pathlib.Path(__file__).resolve().parent
_TOOLS = pathlib.Path(__file__).resolve().parents[2] / "tools"
for _p in (str(_TOOLS), str(_HERE)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ac_kn5
import ac_kn5_csp as csp
import ac_to_rr3_track as track_conv

from test_ac_kn5_csp import _build_protected, _synthetic_kn5


def _track_dir(tmp: pathlib.Path, name: str = "st_test_circuit") -> pathlib.Path:
    d = tmp / name
    d.mkdir(parents=True, exist_ok=True)
    return d


def _write_protected(path: pathlib.Path, salt: str) -> None:
    kn5, *_ = _synthetic_kn5()
    path.write_bytes(_build_protected(kn5, salt))


def test_track_decrypt_reports_every_failure_at_once() -> None:
    """One bad model must not hide the others: all failures are named at the end."""
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5track_"))
    try:
        track_dir = _track_dir(work)
        good = track_dir / "good.kn5"
        bad1 = track_dir / "bad1.kn5"
        bad2 = track_dir / "bad2.kn5"
        _write_protected(good, "car model/" + track_dir.name)
        _write_protected(bad1, "car model/some_other_folder")
        _write_protected(bad2, "car model/another_folder")

        specs = [(p, np.zeros(3)) for p in (good, bad1, bad2)]
        logs: list[str] = []
        try:
            track_conv.decrypt_track_kn5s(track_dir, specs, work / "out", logs.append)
        except RuntimeError as exc:
            message = str(exc)
        else:
            raise AssertionError("undecryptable models must fail the track conversion")

        assert "bad1.kn5" in message and "bad2.kn5" in message, (
            f"every failing model must be named: {message}")
        assert "good.kn5" not in message, (
            f"a model that decrypted must not be listed as a failure: {message}")
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_track_decrypt_can_continue_with_a_partial_track() -> None:
    """With allow_partial the good models survive and the gap is announced."""
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5track_"))
    try:
        track_dir = _track_dir(work)
        good = track_dir / "good.kn5"
        bad = track_dir / "bad.kn5"
        _write_protected(good, "car model/" + track_dir.name)
        _write_protected(bad, "car model/some_other_folder")

        specs = [(p, np.zeros(3)) for p in (good, bad)]
        logs: list[str] = []
        out = track_conv.decrypt_track_kn5s(track_dir, specs, work / "out",
                                             logs.append, allow_partial=True)
        assert len(out) == 1, "only the decrypted model must be kept"
        assert pathlib.Path(out[0][0]).is_file()
        assert pathlib.Path(out[0][0]).suffix == ".kn5"
        joined = "\n".join(logs)
        assert "bad.kn5" in joined, f"the gap must be announced: {joined}"

        # the decrypted model really is a plain KN5 again
        assert csp.detect_envelope_file(out[0][0]) is None
        kf = ac_kn5.parse_kn5(pathlib.Path(out[0][0]).read_bytes(), load_textures=True)
        assert kf.meshes and kf.textures
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_track_decrypt_leaves_plain_models_alone() -> None:
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5track_"))
    try:
        track_dir = _track_dir(work)
        kn5, *_ = _synthetic_kn5()
        plain = track_dir / "plain.kn5"
        plain.write_bytes(kn5)
        out = track_conv.decrypt_track_kn5s(track_dir, [(plain, np.zeros(3))],
                                             work / "out", lambda m: None)
        assert len(out) == 1
        assert pathlib.Path(out[0][0]) == plain, "a plain KN5 must be used as is"
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_texture_override_tsv_is_loaded() -> None:
    """The CSP runtime capture writes "name<TAB>relative path" per line."""
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5track_"))
    try:
        (work / "csp_images").mkdir()
        img = work / "csp_images" / "abc.png"
        img.write_bytes(b"\x89PNG\r\n\x1a\n")
        index = work / "csp_texture_overrides.tsv"
        index.write_text("road_dmGREEN.dds\tcsp_images/abc.png\n", encoding="utf-8")

        overrides = track_conv.load_texture_overrides(index)
        assert "road_dmgreen.dds" in overrides, overrides
        assert overrides["road_dmgreen.dds"] == img

        # a directory of images named after the texture works as well
        by_dir = track_conv.load_texture_overrides(work / "csp_images")
        assert "abc.png" in by_dir, by_dir
    finally:
        shutil.rmtree(work, ignore_errors=True)



def test_track_decrypt_honours_an_explicit_salt() -> None:
    """--salt must actually reach the decryptor, not only be accepted by the CLI."""
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5track_"))
    try:
        track_dir = _track_dir(work)
        kn5 = track_dir / "mystery.kn5"
        _write_protected(kn5, "car model/some_folder_we_cannot_guess")

        # without the salt the folder name is guessed and the model stays locked
        try:
            track_conv.decrypt_track_kn5s(track_dir, [(kn5, np.zeros(3))],
                                          work / "out", lambda m: None,
                                          allow_partial=True)
        except RuntimeError:
            raise AssertionError("a partial track must not raise")
        assert not (work / "out" / ".csp_decrypt").exists() or not list(
            (work / "out" / ".csp_decrypt").rglob("*_decrypted.kn5")), (
            "an unknown salt must not produce a decrypted model")

        # with the salt it decrypts
        out = track_conv.decrypt_track_kn5s(track_dir, [(kn5, np.zeros(3))],
                                             work / "out", lambda m: None,
                                             salt="car model/some_folder_we_cannot_guess")
        assert len(out) == 1
        assert pathlib.Path(out[0][0]).is_file()
        assert csp.detect_envelope_file(out[0][0]) is None
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_cache_is_not_reused_for_a_different_salt() -> None:
    """A cached decrypt made with one salt must not be served for another."""
    work = pathlib.Path(tempfile.mkdtemp(prefix="kn5track_"))
    try:
        track_dir = _track_dir(work)
        kn5 = track_dir / "m.kn5"
        _write_protected(kn5, "car model/right_salt")
        cache = work / "out" / ".csp_decrypt" / track_dir.name

        report, reused = csp.decrypt_kn5_cached(kn5, out_dir=cache,
                                                 salt="car model/right_salt")
        assert report.rebuilt_kn5 and not reused
        report2, reused2 = csp.decrypt_kn5_cached(kn5, out_dir=cache,
                                                   salt="car model/right_salt")
        assert reused2, "the same salt must hit the cache"

        report3, reused3 = csp.decrypt_kn5_cached(kn5, out_dir=cache,
                                                   salt="car model/wrong_salt")
        assert not reused3, "a different salt must not reuse the cached model"
        assert not report3.rebuilt_kn5, (
            "the wrong salt must fail instead of returning the cached model")
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_open_pad_fmc_covers_full_drift_arena_to_berm() -> None:
    """Flat open drift arenas must build a 0-fold, 0-steep full-pad FMC out to the real berm."""
    import fix_ac_tracks_fmc_v0435 as fmc_fix
    import rr3_m3g_io as m3g

    # Build a synthetic flat drift arena at y = -0.55m:
    # - Outer asphalt ring: radius 28..42m (road_hash)
    # - Enclosed concrete pad + outer grass strip: radius 0..54m at y = -0.55m (ground_hash)
    # - Raised earthen perimeter berm: radius 54..66m rising to y = +2.0m (ground_all_hash)
    def _mk_grid_mesh(xmin, xmax, zmin, zmax, step, y_fn, keep_fn):
        xs = np.arange(xmin, xmax + 0.01, step, dtype=np.float64)
        zs = np.arange(zmin, zmax + 0.01, step, dtype=np.float64)
        nx, nz = len(xs), len(zs)
        verts = np.zeros((nx * nz, 3), dtype=np.float32)
        for ix, x in enumerate(xs):
            for iz, z in enumerate(zs):
                verts[ix * nz + iz] = (x, y_fn(x, z), z)
        tris = []
        for ix in range(nx - 1):
            for iz in range(nz - 1):
                cx = 0.5 * (xs[ix] + xs[ix + 1])
                cz = 0.5 * (zs[iz] + zs[iz + 1])
                if not keep_fn(cx, cz):
                    continue
                a = ix * nz + iz
                b = (ix + 1) * nz + iz
                c = ix * nz + (iz + 1)
                d = (ix + 1) * nz + (iz + 1)
                tris.append((a, c, b))
                tris.append((b, c, d))
        return verts, np.array(tris, dtype=np.int32)

    rv, rt = _mk_grid_mesh(
        -48.0, 48.0, -48.0, 48.0, 4.0,
        lambda x, z: -0.55,
        lambda x, z: 26.0 <= float(np.hypot(x, z)) <= 44.0,
    )
    gv, gt = _mk_grid_mesh(
        -56.0, 56.0, -56.0, 56.0, 4.0,
        lambda x, z: -0.55,
        lambda x, z: float(np.hypot(x, z)) <= 54.0,
    )
    bv, bt = _mk_grid_mesh(
        -68.0, 68.0, -68.0, 68.0, 4.0,
        lambda x, z: -0.55 if float(np.hypot(x, z)) <= 54.0 else 2.0,
        lambda x, z: float(np.hypot(x, z)) <= 66.0,
    )

    road_h = fmc_fix._build_tri_hash(rv, rt, cell_sz=10.0)
    gnd_h = fmc_fix._build_tri_hash(gv, gt, cell_sz=10.0)
    gnd_all_h = fmc_fix._build_tri_hash(bv, bt, cell_sz=10.0)

    res = fmc_fix.build_open_pad_fmc((0.0, 0.0), rv, road_h, gnd_h, gnd_all_h, step=3.5)
    assert res is not None, "build_open_pad_fmc must succeed on flat drift arena"
    pv, pt, pf = res
    fmc_v3 = m3g.build_fmc(pv, pt, pf, version=3)
    nt, steep, cliff, folds, min_ny, _ = fmc_fix._audit_built_fmc(fmc_v3)
    assert nt == len(pt) and nt > 200
    assert steep == 0 and cliff == 0 and folds == 0 and min_ny >= 0.999

    fmc_h = fmc_fix._build_tri_hash(pv, pt, pf, cell_sz=10.0)
    # Inner concrete skidpad (r=0m) & outer dark asphalt lane (r=36m) -> FMC_FLAG_ROAD
    _, fl_pad = fmc_fix._query_tri_hash(fmc_h, 0.0, 0.0, -0.55, max_dy=2.0)
    _, fl_asph = fmc_fix._query_tri_hash(fmc_h, 36.0, 0.0, -0.55, max_dy=2.0)
    assert fl_pad == m3g.FMC_FLAG_ROAD, f"inner concrete pad must be ROAD, got {fl_pad}"
    assert fl_asph == m3g.FMC_FLAG_ROAD, f"outer asphalt lane must be ROAD, got {fl_asph}"
    # Outer green grass runoff strip (r=49m) -> FMC_FLAG_GRASS
    _, fl_grass = fmc_fix._query_tri_hash(fmc_h, 49.0, 0.0, -0.55, max_dy=2.0)
    assert fl_grass == m3g.FMC_FLAG_GRASS, f"outer berm grass strip must be GRASS, got {fl_grass}"
    # Raised earthen berm (r=60m) -> outside FMC boundary (solid natural wall!)
    y_berm, _ = fmc_fix._query_tri_hash(fmc_h, 60.0, 0.0, -0.55, max_dy=4.0)
    assert y_berm is None, f"raised earthen berm must be outside FMC, got y={y_berm}"


def test_v088_rally_surface_rules_and_metadata() -> None:
    """v0.88.0: surfaces.ini rally/dirt/gravel/snow keys map to FMC_FLAG_GRAVEL and classify_track_surface_metadata is accurate."""
    import rr3_m3g_io as m3g

    work = pathlib.Path(tempfile.mkdtemp(prefix="rallysurf_"))
    try:
        (work / "data").mkdir()
        (work / "data" / "surfaces.ini").write_text(
            "[SURFACE_0]\nKEY=ROAD\nFRICTION=0.89\nDIRT_ADDITIVE=1\nIS_VALID_TRACK=1\n"
            "[SURFACE_1]\nKEY=GROUND\nFRICTION=0.85\nDIRT_ADDITIVE=1\nWAV=sand.wav\nIS_VALID_TRACK=1\n"
            "[SURFACE_2]\nKEY=TARMAC\nFRICTION=1.0\nDIRT_ADDITIVE=0\nIS_VALID_TRACK=1\n"
            "[SURFACE_3]\nKEY=SNOW\nFRICTION=0.72\nDIRT_ADDITIVE=0.5\nIS_VALID_TRACK=1\n"
            "[SURFACE_4]\nKEY=DIRTY\nFRICTION=0.85\nDIRT_ADDITIVE=1\nIS_VALID_TRACK=1\n"
            "[SURFACE_5]\nKEY=GRASS\nFRICTION=0.65\nDIRT_ADDITIVE=1\nIS_VALID_TRACK=0\n",
            encoding="utf-8",
        )
        rules = track_conv._parse_surface_rules(work, "")
        assert rules["ROAD"] == m3g.FMC_FLAG_GRAVEL, f"rally dirt ROAD should be GRAVEL, got {hex(rules['ROAD'])}"
        assert rules["GROUND"] == m3g.FMC_FLAG_GRAVEL, f"valid sand GROUND should be GRAVEL, got {hex(rules['GROUND'])}"
        assert rules["TARMAC"] == m3g.FMC_FLAG_ROAD
        assert rules["SNOW"] == m3g.FMC_FLAG_GRAVEL
        assert rules["DIRTY"] == m3g.FMC_FLAG_GRAVEL
        assert rules["GRASS"] == m3g.FMC_FLAG_GRASS

        m_dirt = track_conv.classify_track_surface_metadata("chula_vista_corr", "Chula Vista CORR", 100)
        assert m_dirt == {"surface": "dirt", "is_rally": True, "gravel_pct": 100}
        m_mix = track_conv.classify_track_surface_metadata("kouvolarx", "Kouvola RX", 47)
        assert m_mix == {"surface": "mixed", "is_rally": True, "gravel_pct": 47}
        m_conc = track_conv.classify_track_surface_metadata("buyanbulak_concrete", "Buyanbulak Concrete", 0)
        assert m_conc == {"surface": "concrete", "is_rally": True, "gravel_pct": 0}
        m_tarm = track_conv.classify_track_surface_metadata("spa", "Spa-Francorchamps", 0)
        assert m_tarm == {"surface": "tarmac", "is_rally": False, "gravel_pct": 0}
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test_v088_mixed_rally_fmc_preserves_per_segment_gravel() -> None:
    """v0.88.0: build_clean_corridor_fmc must preserve 0x1002 gravel on mixed rally segments even over tarmac underlay."""
    import fix_ac_tracks_fmc_v0435 as fmc_fix
    import rr3_m3g_io as m3g

    # Circular 60m-radius rallycross track: Z >= 0 is gravel/dirt, Z < 0 is tarmac (with tarmac underlay everywhere)
    ang = np.linspace(0.0, 2.0 * np.pi, 48, endpoint=False)
    c_pts = np.stack([60.0 * np.cos(ang), np.zeros_like(ang), 60.0 * np.sin(ang)], axis=1)
    lw = np.full(len(c_pts), 6.0)
    rw = np.full(len(c_pts), 6.0)
    wl = np.full(len(c_pts), 10.0)
    wr = np.full(len(c_pts), 10.0)

    # Full flat ground mesh (tarmac underlay covers entire circle; gravel overlay covers Z >= 0 at same Y=0)
    t_verts = np.array([[-90, 0, -90], [90, 0, -90], [90, 0, 90], [-90, 0, 90]], dtype=np.float32)
    t_tris = np.array([[0, 2, 1], [0, 3, 2]], dtype=np.int32)
    g_verts = np.array([[-90, 0, 0], [90, 0, 0], [90, 0, 90], [-90, 0, 90]], dtype=np.float32)
    g_tris = np.array([[0, 2, 1], [0, 3, 2]], dtype=np.int32)

    tarm_h = fmc_fix._build_tri_hash(t_verts, t_tris, cell_sz=30.0)
    loose_h = fmc_fix._build_tri_hash(g_verts, g_tris, cell_sz=30.0)

    cv, ct, cf = fmc_fix.build_clean_corridor_fmc(
        c_pts, lw, rw, wl, wr,
        road_hash=tarm_h, ground_hash=tarm_h, old_fmc_hash=None,
        closed=True, kn5_loose_hash=loose_h, kn5_tarmac_hash=tarm_h,
    )
    fmc_v3 = m3g.build_fmc(cv, ct, cf, version=3)
    nt, steep, cliff, folds, _, _ = fmc_fix._audit_built_fmc(fmc_v3)
    assert nt > 0 and steep == 0 and cliff == 0 and folds == 0

    fh = fmc_fix._build_tri_hash(cv, ct, cf, cell_sz=15.0)
    _, fl_gravel_side = fmc_fix._query_tri_hash(fh, 0.0, 60.0, 0.0, max_dy=2.0)
    _, fl_tarmac_side = fmc_fix._query_tri_hash(fh, 0.0, -60.0, 0.0, max_dy=2.0)
    assert fl_gravel_side == m3g.FMC_FLAG_GRAVEL, f"Z=+60 gravel segment must stay 0x1002, got {fl_gravel_side}"
    assert fl_tarmac_side == m3g.FMC_FLAG_ROAD, f"Z=-60 tarmac segment must stay 0x4001, got {fl_tarmac_side}"


def test_v088_pvs_optimizer_vista_skyline_contract() -> None:
    """v0.88.0: ac_pvs_optimizer.cpp must parse 3D minY/maxY, clamp sub-terrain reflections, and enforce Vista/Skyline radii."""
    src = (pathlib.Path(__file__).resolve().parents[1] / "source" / "ac_pvs_optimizer.cpp").read_text(encoding="utf-8")
    assert "kMaxEntriesPerCell = 260u" in src
    assert "kMaxPvsBytes = 1800000u" in src
    assert "const float biasY = readF32(vb + vp + 12);" in src
    assert "bool isVista{false};" in src
    assert "const float effY0 = std::max(m.y0, nearestY - 12.0f);" in src
    assert "r.maxR = (effHy >= 45.0f) ? 1650.0f : 1350.0f;" in src
    assert "r.maxR = 2800.0f;" in src


def test_v088_seattle_void_reflection_and_mmd_asphalt_contract() -> None:
    """v0.88.0: Track converter must strip sub-terrain reflection tris, calibrate NMDetail tarmac, and protect road edges in Stage 7."""
    src = (pathlib.Path(__file__).resolve().parents[2] / "tools" / "ac_to_rr3_track.py").read_text(encoding="utf-8")
    assert "is_calibrated_tarmac_mmd = True" in src
    assert "_subterrain_dropped_tris" in src
    assert "is_mega_seam_guard" in src
    assert "if span_m > 240.0 or len(m_s.positions) > 12000:" in src
    assert "m.mat_index == 0 and md[0] != 9 and len(m.positions) > 5000, 0.55" in src


def test_v088_macro_grass_and_bank_1k_detail_contract() -> None:
    """v0.88.0: Spatially-varied satellite grounds (<1200m) and trackside grass banks must upgrade to 1024px + high-pass relief without wiping UVs."""
    src = (pathlib.Path(__file__).resolve().parents[2] / "tools" / "ac_to_rr3_track.py").read_text(encoding="utf-8")
    assert "((mesh_uvm < 0.00083) or (mesh_span > 1200.0))" in src
    assert "is_spatial_macro_uvm = (" in src
    assert "is_hero_bank_uvm = (" in src
    assert "is_natural_terrain_mat = (mat_idx == 1) or (" in src
    assert "det_relief = np.clip(1.0 + (det_l - dl_m) * (0.28 / dl_s), 0.54, 1.48)" in src
    assert "is_hd_terr_mmd = (" in src


def _run() -> int:
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    failed = 0
    for fn in tests:
        try:
            fn()
            print(f"PASS {fn.__name__}")
        except Exception as exc:  # noqa: BLE001
            failed += 1
            print(f"FAIL {fn.__name__}: {exc}")
    print(f"OK: {len(tests) - failed} passed, {failed} failure(s)")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(_run())
