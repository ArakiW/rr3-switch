#!/usr/bin/env python3
"""Assetto Corsa (AC) Track Mod -> Real Racing 3 (Nintendo Switch) Track Mod Converter.

Converts any AC track folder (multi-KN5 + models.ini + surfaces.ini + ai/fast_lane.ai
+ AC_START_*/AC_TIME_* dummies) into a plug-and-play RR3 Switch track mod package:
  <out_dir>/mods/tracks/<mod_id>/
    mod.json
    files/.depot/Tracks/<donor_folder>/...
    files/.depot/gamemodes/<donor_evt>.evt

Supports:
  - Multi-KN5 layout discovery via models.ini / models_<layout>.ini
  - Visual mesh merging & spatial tiling (<= 24,000 verts/chunk) + sun/sky vertex lighting
  - Diffuse & alpha-cutout texture conversion to RR3 .dxt.dds.z with ExternalReferences
  - Collision .fmc v3 & v2 generation from AC physics surfaces + road safety ribbon
  - Track .spline v10 from ai/fast_lane.ai aligned to start/finish line
  - Spatial visibility .pvs v2, minimap M3G ribbon, neutralized donor lightmaps/shadowmaps
  - Exact 22-car grid + intro marker gamemodes/*.evt from AC_START_* dummies
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import math
import pathlib
import re
import shutil
import sys
from dataclasses import dataclass
from typing import Any

import numpy as np
from PIL import Image, ImageDraw, ImageEnhance, ImageFilter, ImageOps
Image.MAX_IMAGE_PIXELS = None

_TOOLS_DIR = pathlib.Path(__file__).resolve().parent
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))

import ac_kn5
import ac_kn5_csp
import ac_to_rr3_car as car_conv
import rr3_m3g_io as m3g


# Donor track presets (default: Brands Hatch Indy Noon, trackId = 22)
DONOR_TRACK_PRESETS: dict[str, dict[str, Any]] = {
    "hatch-indy": {
        "display": "Brands Hatch Indy (Track ID 22) [Recommended]",
        "track_id": 22,
        "folder": "Brands_Hatch",
        "variation": "indy",
        "base": "hatch",
        "evt_name": "hatch-indy",
        "lightmaps_var": 15,      # sprites_0..14
        "lightmaps_proc": 11,     # sprites_1..11 (1-based)
        "shadowmaps": 7,          # shadows_0..6
    },
}

DEFAULT_DONOR_TRACK = "hatch-indy"

# Standard material table verified on live RR3 Switch (Brands_Hatch/processed/high/hatch.m3g):
# "Material #0" renders 100% solid, razor-sharp, full-color diffuse without needing donor
# sprites.android.atlas lightmap lookups or missing Tracks/common/detail/detailmap_road_surface_norm_b.pvr.
# "fencewire-mat_fence_small_wire_01" renders alpha-tested double-sided fences, foliage, trees & decals.
TRACK_MATERIAL_NAMES = [
    "Material #0",                         # 0 = road / asphalt / kerb (opaque diffuse)
    "Material #0",                         # 1 = terrain / grass / sand / outer ground (opaque diffuse)
    "fencewire-mat_fence_small_wire_01",   # 2 = alpha-tested fences / wire / decals
    "Material #0",                         # 3 = solid architecture / walls / barriers / props
    "tree-org_tree_oak_a_type_a",          # 4 = alpha-tested trees & foliage (native RR3 tree_diff shader)
]


def sanitize_mod_id(name: str) -> str:
    s = re.sub(r"[^a-zA-Z0-9_\-]+", "_", name.strip().lower()).strip("_")
    return s[:44] or "ac_track_mod"


# ---------------------------------------------------------------------------
# AC Track Layout & Surface Discovery
# ---------------------------------------------------------------------------

def discover_ac_track_layouts(track_dir: pathlib.Path) -> list[str]:
    """Return available layout names ('' represents default models.ini)."""
    layouts: list[str] = []
    if (track_dir / "models.ini").is_file():
        layouts.append("")
    for p in sorted(track_dir.glob("models_*.ini")):
        lay = p.name[len("models_") : -len(".ini")]
        if lay and lay not in layouts:
            layouts.append(lay)
    return layouts


def _load_layout_kn5_specs(track_dir: pathlib.Path, layout: str) -> list[tuple[pathlib.Path, np.ndarray]]:
    """Return list of (kn5_path, offset_xyz) for the selected layout."""
    ini_path = track_dir / (f"models_{layout}.ini" if layout else "models.ini")
    specs: list[tuple[pathlib.Path, np.ndarray]] = []
    if ini_path.is_file():
        parsed = ac_kn5.parse_ac_ini(ini_path.read_text(encoding="utf-8", errors="replace"))
        for sec, kv in parsed.items():
            if sec.startswith("MODEL") and "FILE" in kv:
                kp = track_dir / kv["FILE"].strip()
                if not kp.is_file():
                    # Case-insensitive fallback
                    for cand in track_dir.glob("*.kn5"):
                        if cand.name.lower() == kv["FILE"].strip().lower():
                            kp = cand
                            break
                if kp.is_file():
                    off = np.zeros(3, dtype=np.float64)
                    if "POSITION" in kv:
                        try:
                            parts = [float(x.strip()) for x in kv["POSITION"].split(",")[:3]]
                            if len(parts) == 3:
                                off = np.array(parts, dtype=np.float64)
                        except ValueError:
                            pass
                    specs.append((kp, off))
    if not specs:
        for kp in sorted(track_dir.glob("*.kn5")):
            specs.append((kp, np.zeros(3, dtype=np.float64)))
    return specs


def _parse_surface_rules(track_dir: pathlib.Path, layout: str) -> dict[str, int]:
    """Build uppercase surface prefix -> RR3 FMC surface flag mapping from surfaces.ini."""
    rules: dict[str, int] = {
        "ROAD": m3g.FMC_FLAG_ROAD,
        "ASPH": m3g.FMC_FLAG_ROAD,
        "TARMAC": m3g.FMC_FLAG_ROAD,
        "TRACK": m3g.FMC_FLAG_ROAD,
        "CONCRETE": m3g.FMC_FLAG_ROAD,
        "PIT": m3g.FMC_FLAG_RUNOFF,
        "RUNOFF": m3g.FMC_FLAG_RUNOFF,
        "KERB": m3g.FMC_FLAG_KERB,
        "CURB": m3g.FMC_FLAG_KERB,
        "RUMBLE": m3g.FMC_FLAG_KERB,
        "ASTROT": m3g.FMC_FLAG_KERB,
        "SAND": m3g.FMC_FLAG_GRAVEL,
        "GRAV": m3g.FMC_FLAG_GRAVEL,
        "GRVL": m3g.FMC_FLAG_GRAVEL,
        "DIRT": m3g.FMC_FLAG_GRAVEL,
        "DIRTY": m3g.FMC_FLAG_GRAVEL,
        "SNOW": m3g.FMC_FLAG_GRAVEL,
        "ICE": m3g.FMC_FLAG_GRAVEL,
        "NEIGE": m3g.FMC_FLAG_GRAVEL,
        "SCHNEE": m3g.FMC_FLAG_GRAVEL,
        "MUD": m3g.FMC_FLAG_GRAVEL,
        "CLAY": m3g.FMC_FLAG_GRAVEL,
        "LOOSE": m3g.FMC_FLAG_GRAVEL,
        "EARTH": m3g.FMC_FLAG_GRAVEL,
        "TERRA": m3g.FMC_FLAG_GRAVEL,
        "SOIL": m3g.FMC_FLAG_GRAVEL,
        "STERRAT": m3g.FMC_FLAG_GRAVEL,
        "SCHOTTER": m3g.FMC_FLAG_GRAVEL,
        "GRASS": m3g.FMC_FLAG_GRASS,
        "GRAS": m3g.FMC_FLAG_GRASS,
        "TERRAIN": m3g.FMC_FLAG_GRASS,
        "GROUND": m3g.FMC_FLAG_GRASS,
    }
    loose_kws = (
        "SAND", "GRAV", "GRVL", "DIRT", "SNOW", "ICE", "NEIGE", "SCHNEE",
        "MUD", "CLAY", "LOOSE", "EARTH", "TERRA", "SOIL", "STERRAT", "SCHOTTER",
    )
    cands = []
    if layout:
        cands.append(track_dir / layout / "data" / "surfaces.ini")
    cands.append(track_dir / "data" / "surfaces.ini")
    for sp in cands:
        if sp.is_file():
            parsed = ac_kn5.parse_ac_ini(sp.read_text(encoding="utf-8", errors="replace"))
            for sec, kv in parsed.items():
                if not sec.startswith("SURFACE"):
                    continue
                key = kv.get("KEY", "").strip().upper()
                if not key:
                    continue
                valid = kv.get("IS_VALID_TRACK", "1").strip()
                grip = 0.96
                try:
                    grip = float(kv.get("FRICTION", "0.96"))
                except ValueError:
                    pass
                dirt_add = 0.0
                try:
                    dirt_add = float(kv.get("DIRT_ADDITIVE", "0"))
                except ValueError:
                    pass
                wav = kv.get("WAV", "").strip().lower()
                is_grass_kw = any(k in key for k in ("GRASS", "GRAS", "OFF"))
                is_pit_kw = any(k in key for k in ("PIT", "RUNOFF"))
                is_loose_wav = any(k in wav for k in ("gravel", "dirt", "sand", "snow", "ice"))
                if any(k in key for k in ("KERB", "CURB", "RUMBLE")):
                    rules[key] = m3g.FMC_FLAG_KERB
                elif any(k in key for k in loose_kws):
                    rules[key] = m3g.FMC_FLAG_GRAVEL
                elif (not is_grass_kw) and (not is_pit_kw) and (valid != "0") and (
                    is_loose_wav or (dirt_add >= 0.50 and grip <= 0.92)
                ):
                    # Authentic AC rally dirt/gravel/sand roads that use generic keys like
                    # KEY=ROAD (pineridgerally: f=0.89, d=1), KEY=GROUND (chula_vista_corr:
                    # f=0.85, d=1, w=sand.wav), or KEY=RUNWAY (croft_sp_rally_x: w=gravel.wav)!
                    rules[key] = m3g.FMC_FLAG_GRAVEL
                elif is_grass_kw:
                    rules[key] = m3g.FMC_FLAG_GRASS
                elif valid == "0" or grip < 0.80:
                    rules[key] = m3g.FMC_FLAG_GRASS
                elif is_pit_kw:
                    rules[key] = m3g.FMC_FLAG_RUNOFF
                else:
                    rules[key] = m3g.FMC_FLAG_ROAD
            break
    return rules


def classify_track_surface_metadata(
    track_id: str,
    display_name: str,
    gravel_pct: int,
    extra_tags: list[str] | None = None,
) -> dict[str, object]:
    """Classify canonical v0.88.0 mod.json track surface metadata for runtime & shader sync."""
    gp = max(0, min(100, int(round(gravel_pct))))
    combo = f"{track_id} {display_name} {' '.join(extra_tags or [])}".lower()
    is_snow = bool(re.search(r"(^|[_\-\s])(snow|ice|winter|frozen|glacier)($|[_\-\s])", combo))
    is_dirt_kw = any(k in combo for k in ("dirt", "corr", "mud", "baja", "offroad", "off-road"))
    is_conc_kw = any(k in combo for k in ("concrete", "buyanbulak"))
    if is_snow:
        surface = "snow"
    elif gp >= 80:
        surface = "dirt" if is_dirt_kw else "gravel"
    elif gp >= 12:
        surface = "mixed"
    elif is_conc_kw:
        surface = "concrete"
    else:
        surface = "tarmac"

    is_rally_kw = (
        any(
            k in combo
            for k in (
                "rally", "rallyx", "rally_x", "rallycross", "dirt", "gravel", "corr",
                "baja", "dakar", "offroad", "off-road", "offtrack", "buyanbulak",
                "targaflorio", "semetin", "buzetski", "muracciole", "verzegnis",
                "glava", "cabanette", "trento-bondone", "transfa", "aspertsham",
                "hillclimb", "pikes", "tianmen", "irohazaka", "gunsai", "touge",
                "superspecial", "pineridge", "kouvola", "holjes",
            )
        )
        or bool(re.search(r"(^|[_\-\s])rx($|[_\-\s])|rx$", track_id.lower()))
    )
    is_rally = bool((surface in ("gravel", "dirt", "snow", "mixed")) or is_rally_kw)
    return {
        "surface": surface,
        "is_rally": is_rally,
        "gravel_pct": gp,
    }


def _match_physics_surface_flag(mesh_name: str, mat_name: str, rules: dict[str, int]) -> int | None:
    """Return RR3 FMC flag if mesh represents a driveable AC physics surface, else None."""
    nu = mesh_name.upper()
    mu = mat_name.upper()
    # Explicit non-driveable AC collision helpers
    if re.match(r"^\d*(WALL|BARRIER|FENCE|GUARD|ARMCO|TIRE|TYRE|COLL|BUMP|SIGN|TREE|BLDG|ROOF)", nu):
        return None
    if any(k in nu for k in ("AC_START", "AC_PIT", "AC_TIME", "AC_HOTLAP", "SKY", "CLOUD", "TREE", "BUSH", "CROWD", "SPECTATOR", "CAR_", "BILLBOARD", "POLE", "LAMP")):
        return None

    # Standard AC physics naming: starts with digit(s) followed by surface KEY
    # (e.g., 1ROAD_01, 01KERB_a, Kunos Nordschleife 1TRM-NRM5675478 / 1CNC-KLN / 13DIMP,
    # Imola 1TARMAC-IMA, Zandvoort KEY=1ROAD_MAIN_1).
    if nu and nu[0].isdigit():
        sorted_rules = sorted(rules.items(), key=lambda kv: len(kv[0]), reverse=True)
        # 1) Direct prefix match when surfaces.ini KEY itself includes leading digits (e.g. Zandvoort 1ROAD_MAIN_1)
        for key, flag in sorted_rules:
            if key[0].isdigit() and nu.startswith(key):
                return flag
        # 2) Exact AC engine rule: one or more leading digits immediately followed by KEY (handles hyphens & digits!)
        for key, flag in sorted_rules:
            if re.match(r"^\d+" + re.escape(key), nu):
                return flag
        # 3) General stem match preserving hyphens/digits (e.g. 01ASPH-NURB_02)
        m = re.match(r"^\d+([A-Z0-9_-]+)", nu)
        if m:
            stem = m.group(1)
            for key, flag in sorted_rules:
                if stem.startswith(key) or key in stem:
                    return flag
        # Do NOT blindly treat arbitrary digit-prefixed meshes (e.g. 0start_point_SUB0 gantry roof) as ROAD!
        # Fall through to explicit keyword matching below.

    # Fallback by mesh/material keywords for non-standard mod tracks
    combo = f"{nu} {mu}"
    if any(k in combo for k in ("KERB", "CURB", "RUMBLE")):
        return m3g.FMC_FLAG_KERB
    if any(k in combo for k in ("ROAD", "ASPHALT", "TARMAC", "PITLANE", "TRACK_SURF", "RACE_SURF", "PAVEMENT", "STREET")):
        return m3g.FMC_FLAG_ROAD
    if any(k in combo for k in ("GRAVEL", "GRVL", "DIRT", "SANDTRAP", "SAND_", "SNOW", "ICE", "MUD", "CLAY", "STERRAT")):
        return m3g.FMC_FLAG_GRAVEL
    if any(k in combo for k in ("GRASS", "TERRAIN", "GROUND", "LANDSCAPE")):
        return m3g.FMC_FLAG_GRASS
    return None


def _classify_visual_track_mesh(node: ac_kn5.Kn5MeshNode, mat: ac_kn5.Kn5Material) -> tuple[int, str, bool, bool]:
    """Return (mat_index, name_prefix, alpha_blend, double_sided) for RR3 track M3G."""
    combo = f"{node.name} {mat.name} {mat.shader}".lower()
    mat_tex_combo = f"{mat.name} {mat.diffuse_texture or ''}".lower()
    combo_tex = f"{combo} {mat.diffuse_texture or ''}".lower()
    sh = mat.shader.lower()
    # CRITICAL: In AC, opaque shaders (ksPerPixel / ksPerPixelNM / ksPerPixelMultiMap with bm=0, at=0)
    # store SPECULAR glossiness in txDiffuse alpha! NEVER force solid opaque guardrail posts, metal
    # fence poles (e.g. Road America METAL2 on FenceWtoppole), concrete wall bases, or tree trunks into
    # alpha-blended DXT5 merely because the node name contains "fence" or "tree"!
    explicit_alpha = bool(
        mat.alpha_tested
        or mat.blend_mode in (1, 2)
        or node.transparent
        or "tree" in sh
        or "grass" in sh
        or "alpha" in sh
        or sh.endswith("at")
        or "_at_" in sh
        or sh.endswith("_at")
    )
    # Fallback keyword alpha ONLY when the material/texture itself (NOT just a parent pole node!) names
    # wire/mesh/leaf/crowd and is NOT clearly solid metal/post/pole/concrete/wood/trunk/tire/armco.
    solid_struct_mat = any(
        k in mat_tex_combo
        for k in (
            "metal", "steel", "pole", "post", "pillar", "column", "conc", "cement", "brick",
            "wood", "trunk", "bark", "armco", "grail", "tire", "tyre", "wall", "barrier",
            "safer", "tecpro", "plastic", "asph", "road", "kerb", "curb", "gravel", "sand",
        )
    )
    kw_alpha = (not solid_struct_mat) and any(
        k in mat_tex_combo for k in ("leaf", "leaves", "foliage", "bush", "wire", "chainlink", "crowd", "netting")
    )
    is_alpha = explicit_alpha or kw_alpha
    # Note: NEVER force opaque ksPerPixel/ksMultilayer meshes named "1GROOVE_*" to alpha/foliage!
    # Chinese ST-* tracks (st_zhejiang, st_cdtf_circuit, st_stctk) prefix opaque mountains/rock cliffs/walls
    # with "1GROOVE_" to disable physics collision — real AC skid/groove decals already set blend_mode/alpha_tested.
    is_double = is_alpha or any(k in combo for k in ("tree", "bush", "fence", "flag", "banner", "wire", "net", "grail", "armco"))

    if is_alpha:
        return (2, "org_ac", True, is_double)
    is_vertical_struct = any(
        k in combo
        for k in (
            "wall", "barrier", "building", "bui_", "roof", "canopy", "stand", "grandstand",
            "bleacher", "tower", "garage", "bridge", "gantry", "sign", "board", "banner", "pillar",
            "column", "post", "pole", "rail", "guardrail", "grail", "hulan", "zalan",
            "fence", "tyre", "tire", "luntai", "armco", "tecpro", "safer", "jersey",
            "sponsor", "tent", "truck", "crane", "lamp", "streetlight", "street_light", "floodlight", "lightpole", "light_pole", "lightpost", "light_post", "box_", "paddock",
            "crew", "props", "prop_", "objects", "object_", "flag", "veh", "marsh",
            "roadam_", "roadamerica_", "roadatlanta_",
            "sobj_", "_sobj", "gr_roada", "grbelen", "metpole", "roadsign", "roadword",
            "road_sign", "road_pole", "road_wall", "road_rail", "road_barrier",
        )
    )
    is_mountain_terrain = any(
        k in combo
        for k in (
            "trrian", "trrain", "grrian", "mou", "mountain", "hill", "cliff", "ridge",
            "mtn", "horinz", "horizon", "terrain", "rock4", "mount_", "yanshi",
        )
    )
    if not is_vertical_struct and not is_mountain_terrain and any(
        k in combo_tex
        for k in (
            "road", "asph", "asfalto", "tarmac", "tarm", "kerb", "curb", "pitlane", "pit_lane", "pit_road",
            "pit_asph", "pit_ground", "pit_surf", "runoff", "offtrack", "tracksurface", "track_sec",
            "street", "pave", "concrete", "apron", "track_surf", "race_surf", "drain",
        )
    ):
        return (0, "arc_ac", False, True)
    if is_mountain_terrain or (
        (not is_vertical_struct)
        and (
            ("multilayer" in sh and "objsp" not in sh)
            or any(
                k in combo_tex
                for k in (
                    "grass", "gras", "terrain", "terreno", "prato", "ground", "sand", "gravel", "grvl",
                    "hill", "dirt", "soil", "mud", "earth", "field", "mountain", "carpet", "astro",
                    "astroturf", "verge", "shoulder", "land", "bank", "embank", "sbanc", "srtm", "topmap",
                )
            )
        )
    ):
        return (1, "arc_ac", False, True)
    return (3, "arc_ac", False, True)


def _classify_scenery_role(
    kn5_name: str,
    node_name: str,
    mat_name: str,
    shader: str,
    tex_name: str,
    mat_idx: int,
) -> tuple[int, bool, bool]:
    """Classify track scenery chunk role for budget & geometry preservation.

    Returns (arch_tier, is_tree, is_grass_billboard):
      - arch_tier: 0 = micro_prop (crowds, pit crew, bollards, cones, distant clutter)
                   1 = normal scenery / props
                   2 = major_arch & TRACKSIDE BARRIERS (guardrails, armco, concrete walls, tire walls,
                       catch fences, grandstands, pit buildings, towers, skybridges, sponsor boards)
      - is_tree: True for ksTree / foliage billboard meshes thinned whole-tree (ZERO vertex welding!)
      - is_grass_billboard: True for ksGrass 3D grass tufts / roadside bushes thinned whole-cluster
                            (ZERO vertex welding into stretched floating shards!)
    """
    combo = f"{kn5_name} {node_name} {mat_name} {shader} {tex_name}".lower()
    sh_l = shader.lower()

    is_fence_or_rail = any(
        k in combo
        for k in (
            "fence", "cfence", "catchfence", "barbfence", "wire", "net", "zalan",
            "hulan", "grail", "guardrail", "guard_", "gr_low", "gr_hi", "armco",
            "barrier", "viswall", "safer", "tecpro", "jersey",
        )
    )

    # 1. 3D Grass blades / tufts / roadside bushes (ksGrass BBgrass3/8, Forest*_KSLAYER5 with ksGrass,
    #    bushes_new, erba, weeds, plants.*) — MUST run BEFORE is_tree so Nordschleife Forest004_KSLAYER5 (ksGrass)
    #    never steals tree budget and strips real roadside trees down to bare trunks!
    #    Allow opaque 3D plants/bushes (mat_idx == 3, e.g. Hong plants.*/hon_bush_*) when NOT terrain/road/buildings.
    is_non_foliage_m3 = mat_idx == 3 and any(
        k in combo
        for k in ("terr", "ground", "hill", "field", "lawn", "road", "asph", "wall", "build", "house", "bridge", "curb", "kerb", "street")
    )
    is_grass_bb = (
        mat_idx in (2, 3)
        and (not is_fence_or_rail)
        and (not is_non_foliage_m3)
        and (
            "grass" in sh_l
            or any(k in combo for k in ("bbgrass", "3dgrass", "grass_blade", "grassfx", "erba", "tuft", "weed", "bush", "shrub", "plants."))
        )
        and not any(k in combo for k in ("crowd", "people", "blend", "brd", "bord", "border", "trans", "decal", "skid"))
    )
    if is_grass_bb:
        return (1, False, True)

    # 1b. Tree / hedge / foliage billboards & dense opaque 3D trees (e.g. Hong trees.*/hon_tree_*)
    is_tree = (
        mat_idx in (2, 3)
        and (not is_fence_or_rail)
        and (not is_non_foliage_m3)
        and (
            "tree" in sh_l
            or any(k in combo for k in ("tree", "foliage", "leaf", "leaves", "treestyle", "treesgrass", "pine", "oak", "hedge", "veget", "forest", "alber", "piant", "siep", "cipress", "arbor"))
        )
        and not any(k in combo for k in ("crowd", "people"))
    )
    if is_tree:
        return (1, True, False)

    # 2. Trackside guardrails, walls, tire walls, catch fences & barriers ALWAYS get arch_tier = 2!
    #    (Previously 55/68 tracks downgraded hulan_tielan/grails/barbfence/tire/luntai to tier=0 micro_prop!)
    #    Keep ultra-high-poly individual 3D tire-cylinder stacks (tiresx5, 480k-920k verts) at tier=0 compact
    #    so concrete VISWALL / Armco guardrails / catch fences & sponsor boards stay 100% razor-sharp!
    if "tiresx" in combo:
        return (0, False, False)
    is_track_barrier = is_fence_or_rail or any(
        k in combo
        for k in (
            "tirewall", "tyrewall", "walltires", "luntai", "3wall", "wall0",
            "wall_", "wallkqq", "walls", "concretewall", "pitwall", "pit_wall",
            "muro", "muretti", "curb", "kerb", "boundary", "signage", "ad_sign", "billboard",
        )
    )
    if is_track_barrier:
        return (2, False, False)

    # 3. Genuine micro-clutter & ultra-dense parked props (pit crew, spectators, loose cones, marshals,
    #    speaker poles, parked vehicles/RVs/campers, distant bleachers)
    is_micro = any(
        k in combo
        for k in (
            "cerw", "ac_crew", "crew", "crowd", "people", "spectator", "marshal", "commissario",
            "bollard", "cone", "light_spot", "light_pole", "speaker_pole", "lightbar", "groove_lights",
            "linght", "rocksub", "elegan", "mxian", "ele_tk", "tv_stuff", "tractor", "driver_suit",
            "driver_face", "jiankong", "lprv", "generator", "vehicles", "camper", "rv_", "trailer",
            "bleacher", "car0", "car 5r",
        )
    )
    if is_micro:
        return (0, False, False)

    # 4. Major trackside architecture (pit buildings, grandstands, canopies, walls, glass facades, gantries)
    is_arch = any(
        k in combo
        for k in (
            "builds", "build", "bui_", "pad0", "pad1", "pad2", "pad3", "pad4", "pad5",
            "pad6", "pad7", "pad8", "pad9", "paddock", "exb", "stand", "grandstand",
            "tribun", "pit", "garage", "tower", "bridge", "roof", "canopy", "cladding",
            "window", "glass", "welcome", "hotel", "house", "box_", "arch", "conc",
            "wall", "cement", "mullion", "aluminium", "padsteel", "tyre", "tire",
            "plaza", "medical", "banner", "sign", "board", "adstand", "gantry", "longm",
            "skybridge", "skyscraper", "loufang", "stadium", "gstands",
        )
    )
    if is_arch:
        return (2, False, False)
    return (1, False, False)


def _tree_3d_connected_components(
    pos: np.ndarray,
    tris: np.ndarray,
    tol: float = 0.08,
) -> np.ndarray:
    """Group triangles into indivisible whole-tree components by 3D vertex proximity.

    AC multi-quad 3D trees (e.g. Imola/Mugello/Road America 24-tri 3-plane 2x2 sub-quad trees)
    split vertex indices along sub-quad seams due to per-plane normals/UVs. Quantizing positions
    to `tol` meters (8cm) fuses all touching sub-quads of a tree into one indivisible component
    while keeping every original vertex, normal, and UV 100% untouched.
    """
    q = np.round(pos / tol).astype(np.int64)
    _, vmap = np.unique(q, axis=0, return_inverse=True)
    n_v = int(vmap.max()) + 1
    parent = np.arange(n_v, dtype=np.int32)
    t0 = vmap[tris[:, 0]].astype(np.int32)
    t1 = vmap[tris[:, 1]].astype(np.int32)
    t2 = vmap[tris[:, 2]].astype(np.int32)
    for _ in range(16):
        r0 = parent[t0]
        r1 = parent[t1]
        r2 = parent[t2]
        rm = np.minimum(np.minimum(r0, r1), r2)
        if np.all(r0 == rm) and np.all(r1 == rm) and np.all(r2 == rm):
            break
        np.minimum.at(parent, r0, rm)
        np.minimum.at(parent, r1, rm)
        np.minimum.at(parent, r2, rm)
        parent = parent[parent]
        parent = parent[parent]
    return parent[t0]


def _thin_whole_billboards(
    pos: np.ndarray,
    nrm: np.ndarray,
    uv: np.ndarray,
    idx: np.ndarray,
    max_verts: int,
    sp_sub_xz: np.ndarray,
    cluster_size_m: float = 3.2,
    band_edges: tuple[float, float, float] = (65.0, 150.0, 300.0),
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Thin ksTree / foliage billboard meshes by dropping WHOLE intact tree clusters (ZERO vertex welding!).

    Groups triangles into ~3.2m XZ tree clusters so every crossed-quad tree stays 100% intact with
    original crisp UVs and vertices (completely eliminating horizontal smeared tree ribbons!).
    Prioritizes roadside trees near the track while thinning distant forests uniformly.
    """
    pos = np.asarray(pos, dtype=np.float32).reshape(-1, 3)
    nrm = np.asarray(nrm, dtype=np.float32).reshape(-1, 3)
    uv = np.asarray(uv, dtype=np.float32).reshape(-1, 2)
    idx = np.asarray(idx, dtype=np.uint32).reshape(-1)
    tri_cnt = len(idx) // 3
    if tri_cnt == 0 or len(pos) < 3:
        return pos[:0], nrm[:0], uv[:0], idx[:0]
    tris = idx[: tri_cnt * 3].reshape(-1, 3)
    used, inv_used = np.unique(tris, return_inverse=True)
    pos = pos[used]
    nrm = nrm[used]
    uv = uv[used]
    tris = inv_used.reshape(-1, 3).astype(np.uint32)
    if len(pos) <= max_verts:
        return pos, nrm, uv, tris.reshape(-1)

    # 1. Group triangles that touch in 3D space (within 8cm) into indivisible whole-tree components FIRST
    #    (guarantees multi-plane 2x2 sub-quad trees like Imola/Road America 24-tri trees are NEVER
    #    sliced into half-trees or floating rectangular sub-quads across a 3.2m grid line!).
    tri_comp = _tree_3d_connected_components(pos, tris, tol=0.08)

    # 2. Compute each connected component's centroid, then group nearby components into ~3.2m XZ tree clusters
    uniq_cc, inv_cc = np.unique(tri_comp, return_inverse=True)
    n_cc = len(uniq_cc)
    tc_x = (pos[tris[:, 0], 0] + pos[tris[:, 1], 0] + pos[tris[:, 2], 0]) * (1.0 / 3.0)
    tc_z = (pos[tris[:, 0], 2] + pos[tris[:, 1], 2] + pos[tris[:, 2], 2]) * (1.0 / 3.0)
    cc_cnt = np.bincount(inv_cc, minlength=n_cc).astype(np.float64)
    cc_x = np.bincount(inv_cc, weights=tc_x, minlength=n_cc) / np.maximum(cc_cnt, 1.0)
    cc_z = np.bincount(inv_cc, weights=tc_z, minlength=n_cc) / np.maximum(cc_cnt, 1.0)
    gx_cc = np.floor(cc_x / max(0.5, float(cluster_size_m))).astype(np.int64)
    gz_cc = np.floor(cc_z / max(0.5, float(cluster_size_m))).astype(np.int64)
    gx = gx_cc[inv_cc]
    gz = gz_cc[inv_cc]
    ckeys = gx * 1000003 + gz
    uniq_c, first_t, inv_c = np.unique(ckeys, return_index=True, return_inverse=True)
    n_c = len(uniq_c)
    if n_c <= 1:
        # Degenerate single cluster: keep prefix of whole quad pairs (2 tris each)
        max_t = max(2, (max_verts // 4) * 2)
        sel_t = tris[: min(len(tris), max_t)]
        u2, inv2 = np.unique(sel_t, return_inverse=True)
        return pos[u2], nrm[u2], uv[u2], inv2.ravel().astype(np.uint32)

    # Cluster center XZ & minimum distance to track centerline
    cx = tc_x[first_t].astype(np.float64)
    cz = tc_z[first_t].astype(np.float64)
    if len(sp_sub_xz) > 0:
        d2_min = np.full(n_c, 1e18, dtype=np.float64)
        sx = sp_sub_xz[:, 0]
        sz = sp_sub_xz[:, 1]
        for b0 in range(0, n_c, 512):
            dx = cx[b0 : b0 + 512, None] - sx[None, :]
            dz = cz[b0 : b0 + 512, None] - sz[None, :]
            d2_min[b0 : b0 + 512] = np.min(dx * dx + dz * dz, axis=1)
        d_c = np.sqrt(d2_min)
    else:
        d_c = np.zeros(n_c, dtype=np.float64)

    # Deterministic spatial hash inside distance bands so thinning stays evenly distributed across hillsides!
    b0_d, b1_d, b2_d = band_edges
    d_band = np.where(d_c <= b0_d, 0, np.where(d_c <= b1_d, 1, np.where(d_c <= b2_d, 2, 3)))
    shash = ((gx[first_t] * 73856093) ^ (gz[first_t] * 19349663)) & 0xFFFF
    order_c = np.lexsort((shash, d_band))

    # Estimate unique verts per cluster (~2.0 * tris_per_cluster for disjoint quads, capped by 3*tris)
    tri_counts = np.bincount(inv_c, minlength=n_c)
    est_verts = np.maximum(4, tri_counts * 2)
    # Binary search how many whole clusters fit cleanly inside max_verts
    cum_est = np.cumsum(est_verts[order_c])
    k_est = int(np.searchsorted(cum_est, int(max_verts * 0.96), side="right"))
    k_est = max(1, min(n_c, k_est))

    keep_c = np.zeros(n_c, dtype=bool)
    keep_c[order_c[:k_est]] = True
    sel_t = tris[keep_c[inv_c]]
    u2, inv2 = np.unique(sel_t, return_inverse=True)
    # Trim a few clusters if actual shared-vert ratio exceeded estimate
    while len(u2) > max_verts and k_est > 1:
        k_est = max(1, int(k_est * (max_verts / float(len(u2))) * 0.95))
        keep_c[:] = False
        keep_c[order_c[:k_est]] = True
        sel_t = tris[keep_c[inv_c]]
        u2, inv2 = np.unique(sel_t, return_inverse=True)
    return pos[u2], nrm[u2], uv[u2], inv2.ravel().astype(np.uint32)


def _compute_daylight_vertex_colors(normals: np.ndarray, is_road: bool = False) -> np.ndarray:
    """Bake crisp directional noon sunlight + sky/ground hemisphere ambient into RGB [0..1]."""
    sun = np.array([0.42, 0.84, 0.34], dtype=np.float32)
    sun /= np.linalg.norm(sun)
    n = np.asarray(normals, dtype=np.float32)
    ndotl = np.clip(n @ sun, 0.0, 1.0)
    hemi = np.clip(0.5 * (n[:, 1] + 1.0), 0.0, 1.0)
    # Bright crisp daylight: road surfaces stay bright (0.86..1.00) for clear asphalt contrast
    if is_road:
        lum = 0.84 + 0.16 * ndotl
        lum = np.clip(lum, 0.58, 1.0)
    else:
        # Cap non-road scenery at 0.91 so pure-white marquees/tents/grandstands (e.g. Montreal, Imola)
        # preserve crisp 3D sun/shadow gradation instead of clipping to flat blown-out white!
        lum = 0.60 + 0.12 * hemi + 0.20 * ndotl
        lum = np.clip(lum, 0.56, 0.91)
    col = np.empty((len(n), 3), dtype=np.float32)
    # Subtle warm sun / cool sky tint
    col[:, 0] = np.clip(lum * (0.98 + 0.04 * ndotl), 0.0, 1.0)
    col[:, 1] = np.clip(lum * 1.00, 0.0, 1.0)
    col[:, 2] = np.clip(lum * (1.02 - 0.04 * ndotl), 0.0, 1.0)
    return col


def _build_road_ribbon_collision(
    center_pts: np.ndarray,
    left_w: np.ndarray,
    right_w: np.ndarray,
    closed: bool = True,
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Synthesize a continuous road+shoulder collision ribbon from the track spline.

    When closed=False (point-to-point touge/rally stages like Buyanbulak or Tianmen Mountain),
    never connects the finish line back across AC_START_0 (which created a multi-km ramp!).
    """
    if closed:
        c_pts, c_lw, c_rw, _ = m3g._resample_closed_loop(center_pts, left_w, right_w, spacing_m=4.0)
    else:
        # Open-stage resampling every ~4m without closing finish -> start
        pts_a = np.asarray(center_pts, dtype=np.float64)
        lw_a = np.asarray(left_w, dtype=np.float64)
        rw_a = np.asarray(right_w, dtype=np.float64)
        segs = np.linalg.norm(np.diff(pts_a, axis=0), axis=1)
        cum = np.concatenate([[0.0], np.cumsum(segs)])
        total_len = float(cum[-1])
        n_steps = max(16, min(4000, int(round(total_len / 4.0))))
        s_grid = np.linspace(0.0, total_len, n_steps)
        c_pts = np.column_stack([np.interp(s_grid, cum, pts_a[:, ax]) for ax in range(3)])
        c_lw = np.interp(s_grid, cum, lw_a)
        c_rw = np.interp(s_grid, cum, rw_a)
        # Extend open-stage collision ribbon 24m behind start and 24m past finish so cars spawning
        # at/near sp_pts[0] (e.g. route_twisk) never hang rear wheels off the start edge!
        if len(c_pts) >= 2:
            d0 = c_pts[1] - c_pts[0]
            u0 = d0 / (float(np.linalg.norm(d0)) or 1.0)
            pre_pts = np.array([c_pts[0] - u0 * (4.0 * k) for k in range(6, 0, -1)], dtype=np.float64)
            d1 = c_pts[-1] - c_pts[-2]
            u1 = d1 / (float(np.linalg.norm(d1)) or 1.0)
            post_pts = np.array([c_pts[-1] + u1 * (4.0 * k) for k in range(1, 7)], dtype=np.float64)
            c_pts = np.vstack([pre_pts, c_pts, post_pts])
            c_lw = np.concatenate([np.full(6, c_lw[0]), c_lw, np.full(6, c_lw[-1])])
            c_rw = np.concatenate([np.full(6, c_rw[0]), c_rw, np.full(6, c_rw[-1])])

    n = len(c_pts)
    # 4 columns across road: outer_left (grass), road_left, road_right, outer_right (grass)
    verts = np.zeros((n * 4, 3), dtype=np.float32)
    for i in range(n):
        p_prev = c_pts[(i - 1) % n] if closed else c_pts[max(0, i - 1)]
        p_next = c_pts[(i + 1) % n] if closed else c_pts[min(n - 1, i + 1)]
        tx = p_next[0] - p_prev[0]
        tz = p_next[2] - p_prev[2]
        tlen = math.hypot(tx, tz) or 1.0
        # Left normal in Y-up RH: cross(up=(0,1,0), fwd=(tx,0,tz)) = (tz, 0, -tx)
        lx, lz = tz / tlen, -tx / tlen
        lw = max(4.5, float(c_lw[i]))
        rw = max(4.5, float(c_rw[i]))
        offsets = [lw + 8.0, lw + 1.0, -(rw + 1.0), -(rw + 8.0)]
        for ci, off in enumerate(offsets):
            verts[i * 4 + ci] = [c_pts[i, 0] + lx * off, c_pts[i, 1] - 0.03, c_pts[i, 2] + lz * off]

    tris = []
    flags = []
    strip_flags = [m3g.FMC_FLAG_GRASS, m3g.FMC_FLAG_ROAD, m3g.FMC_FLAG_GRASS]
    seg_count = n if closed else (n - 1)
    for i in range(seg_count):
        j = (i + 1) % n
        for s in range(3):
            a = i * 4 + s
            b = i * 4 + s + 1
            c = j * 4 + s
            d = j * 4 + s + 1
            tris.append([a, b, c])
            flags.append(strip_flags[s])
            tris.append([b, d, c])
            flags.append(strip_flags[s])
    return verts, np.array(tris, dtype=np.int64), np.array(flags, dtype=np.uint16)


def _measure_track_wall_corridor(
    sp_pts: np.ndarray,
    sp_lw: np.ndarray,
    sp_rw: np.ndarray,
    wall_phys_pts: np.ndarray | None,
    wall_vis_pts: np.ndarray | None,
    closed: bool = True,
) -> tuple[np.ndarray, np.ndarray]:
    """Measure real left & right guardrail/barrier distances along every track spline station.

    Uses Voronoi nearest-station partitioning so walls across hairpins NEVER clip the opposite side,
    and filters strictly to ground-level barriers [spline_y - 0.6m, spline_y + 2.5m] so overhead
    pedestrian bridges, gantries & building roofs are never mistaken for roadside walls.
    """
    n = len(sp_pts)
    lw_base = np.maximum(2.2, np.asarray(sp_lw, dtype=np.float64))
    rw_base = np.maximum(2.2, np.asarray(sp_rw, dtype=np.float64))
    default_l = np.clip(lw_base + 10.0, 12.0, 26.0)
    default_r = np.clip(rw_base + 10.0, 12.0, 26.0)
    if n < 4:
        return default_l, default_r

    # Prefer explicit AC physics walls (1WALL/BARRIER/COLL) + ground-level visual barriers
    pts_parts: list[np.ndarray] = []
    if wall_phys_pts is not None and len(wall_phys_pts) >= 20:
        pts_parts.append(wall_phys_pts)
    if wall_vis_pts is not None and len(wall_vis_pts) >= 20:
        # Include visual barriers too (covers tracks where some tirewalls/armco lack separate 1WALL colliders)
        pts_parts.append(wall_vis_pts)
    if not pts_parts:
        return default_l, default_r
    wpts = np.vstack(pts_parts).astype(np.float64)
    if len(wpts) > 90000:
        wpts = wpts[:: max(1, len(wpts) // 90000)]

    # Compute unit left normals along sp_pts
    sx = sp_pts[:, 0]
    sy = sp_pts[:, 1]
    sz = sp_pts[:, 2]
    if closed:
        p_prev = np.roll(sp_pts, 1, axis=0)
        p_next = np.roll(sp_pts, -1, axis=0)
    else:
        p_prev = np.vstack([sp_pts[0:1], sp_pts[:-1]])
        p_next = np.vstack([sp_pts[1:], sp_pts[-1:]])
    tx = p_next[:, 0] - p_prev[:, 0]
    tz = p_next[:, 2] - p_prev[:, 2]
    tlen = np.maximum(np.hypot(tx, tz), 1e-5)
    lx = tz / tlen
    lz = -tx / tlen

    # Subsample spline stations to <= 900 for O(N) vectorized Voronoi lookup (~0.08s)
    st_step = max(1, n // 900)
    st_idx = np.arange(0, n, st_step, dtype=np.int64)
    m = len(st_idx)
    qx, qy, qz = sx[st_idx], sy[st_idx], sz[st_idx]
    qlx, qlz = lx[st_idx], lz[st_idx]
    qlw, qrw = lw_base[st_idx], rw_base[st_idx]

    left_hits: list[list[float]] = [[] for _ in range(m)]
    right_hits: list[list[float]] = [[] for _ in range(m)]

    # Batch nearest-station Voronoi assignment
    batch = 2048
    max_r2 = 52.0 * 52.0
    for b0 in range(0, len(wpts), batch):
        wb = wpts[b0 : b0 + batch]
        dx = wb[:, 0:1] - qx[None, :]
        dz = wb[:, 2:3] - qz[None, :]
        d2 = dx * dx + dz * dz
        ni = np.argmin(d2, axis=1)
        md2 = d2[np.arange(len(wb)), ni]
        ok = md2 < max_r2
        if not np.any(ok):
            continue
        wb_ok = wb[ok]
        ni_ok = ni[ok]
        # Ground-level barrier height check (ignore overhead bridges/gantries > +2.5m & underground < -0.6m)
        dy = wb_ok[:, 1] - qy[ni_ok]
        ok_y = (dy >= -0.65) & (dy <= 2.55)
        if not np.any(ok_y):
            continue
        wb_ok = wb_ok[ok_y]
        ni_ok = ni_ok[ok_y]
        lat = (wb_ok[:, 0] - qx[ni_ok]) * qlx[ni_ok] + (wb_ok[:, 2] - qz[ni_ok]) * qlz[ni_ok]
        for k in range(len(ni_ok)):
            si = int(ni_ok[k])
            lv = float(lat[k])
            if lv >= max(float(qlw[si]) - 0.35, 2.4):
                left_hits[si].append(lv)
            elif -lv >= max(float(qrw[si]) - 0.35, 2.4):
                right_hits[si].append(-lv)

    raw_l = np.full(m, np.nan, dtype=np.float64)
    raw_r = np.full(m, np.nan, dtype=np.float64)
    for si in range(m):
        # Gather hits from [si-1, si, si+1] so sparse wall vertices don't leave gaps
        lh = list(left_hits[si])
        rh = list(right_hits[si])
        for d_off in (-1, 1):
            sj = (si + d_off) % m if closed else max(0, min(m - 1, si + d_off))
            if sj != si:
                lh.extend(left_hits[sj])
                rh.extend(right_hits[sj])
        if len(lh) >= 2:
            # 15th percentile hugs true inner face of barrier while ignoring single stray poles/cones
            raw_l[si] = max(float(qlw[si]) + 0.45, float(np.percentile(lh, 15)) - 0.35)
        if len(rh) >= 2:
            raw_r[si] = max(float(qrw[si]) + 0.45, float(np.percentile(rh, 15)) - 0.35)

    def _fill_and_smooth(arr: np.ndarray, def_sub: np.ndarray, road_sub: np.ndarray) -> np.ndarray:
        valid = np.isfinite(arr)
        if not np.any(valid):
            return def_sub.copy()
        idx_v = np.nonzero(valid)[0]
        if len(idx_v) < m:
            if closed:
                # Circular linear interpolation across gaps
                ext_x = np.concatenate([idx_v - m, idx_v, idx_v + m])
                ext_y = np.concatenate([arr[idx_v], arr[idx_v], arr[idx_v]])
                filled = np.interp(np.arange(m, dtype=np.float64), ext_x.astype(np.float64), ext_y)
            else:
                filled = np.interp(np.arange(m, dtype=np.float64), idx_v.astype(np.float64), arr[idx_v])
        else:
            filled = arr.copy()
        # 5-point median smoothing preserves crisp street-circuit walls while suppressing single-station noise
        sm = filled.copy()
        for k in range(m):
            win = []
            for d_o in (-2, -1, 0, 1, 2):
                kk = (k + d_o) % m if closed else max(0, min(m - 1, k + d_o))
                win.append(filled[kk])
            sm[k] = float(np.median(win))
        return np.clip(sm, np.maximum(road_sub + 0.45, 3.0), 46.0)

    sub_l = _fill_and_smooth(raw_l, default_l[st_idx], qlw)
    sub_r = _fill_and_smooth(raw_r, default_r[st_idx], qrw)

    # Interpolate back to full sp_pts resolution
    if st_step == 1:
        return sub_l, sub_r
    full_x = np.arange(n, dtype=np.float64)
    if closed:
        ex_x = np.concatenate([st_idx.astype(np.float64) - n, st_idx.astype(np.float64), st_idx.astype(np.float64) + n])
        wl = np.interp(full_x, ex_x, np.concatenate([sub_l, sub_l, sub_l]))
        wr = np.interp(full_x, ex_x, np.concatenate([sub_r, sub_r, sub_r]))
    else:
        wl = np.interp(full_x, st_idx.astype(np.float64), sub_l)
        wr = np.interp(full_x, st_idx.astype(np.float64), sub_r)
    wl = np.clip(wl, np.maximum(lw_base + 0.45, 3.0), 46.0)
    wr = np.clip(wr, np.maximum(rw_base + 0.45, 3.0), 46.0)
    return wl, wr


def _compact_ground_mesh_watertight(
    v: np.ndarray,
    t: np.ndarray,
    f: np.ndarray | None,
    max_tris: int = 55000,
) -> tuple[np.ndarray, np.ndarray, np.ndarray | None]:
    """Spatially grid-weld giant ground meshes WITHOUT randomly dropping grass/gravel triangles."""
    if len(t) <= max_tris:
        return v, t, f
    cell_m = 0.8
    cur_v, cur_t, cur_f = v, t, f
    for _ in range(10):
        if len(cur_t) <= max_tris:
            break
        qx = np.round(cur_v[:, 0] / cell_m).astype(np.int64)
        qy = np.round(cur_v[:, 1] / 0.10).astype(np.int64)
        qz = np.round(cur_v[:, 2] / cell_m).astype(np.int64)
        keys = np.stack([qx, qy, qz], axis=1)
        _, inv = np.unique(keys, axis=0, return_inverse=True)
        n_new = int(inv.max()) + 1
        counts = np.bincount(inv, minlength=n_new).astype(np.float64)
        nv = np.zeros((n_new, 3), dtype=np.float32)
        for ax in range(3):
            nv[:, ax] = (np.bincount(inv, weights=cur_v[:, ax], minlength=n_new) / np.maximum(counts, 1.0)).astype(np.float32)
        nt = inv[cur_t]
        ok = (nt[:, 0] != nt[:, 1]) & (nt[:, 1] != nt[:, 2]) & (nt[:, 0] != nt[:, 2])
        nt = nt[ok]
        nf = cur_f[ok] if cur_f is not None else None
        if len(nt) >= 300:
            cur_v, cur_t, cur_f = nv, nt, nf
        cell_m *= 1.45
    return cur_v, cur_t, cur_f


def _build_unified_corridor_fmc(
    center_pts: np.ndarray,
    left_w: np.ndarray,
    right_w: np.ndarray,
    wall_l: np.ndarray,
    wall_r: np.ndarray,
    phys_v: np.ndarray | None,
    phys_t: np.ndarray | None,
    phys_f: np.ndarray | None,
    vis_g_v: np.ndarray | None,
    vis_g_t: np.ndarray | None,
    closed: bool = True,
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Build ONE single 100%-watertight manifold FMC corridor clipped to real AC guardrails/walls.

    v0.43.5 Zero-Sink / Zero-Cliff / Zero-Fold Corridor Builder:
      1. Dense longitudinal sampling (up to 3,200 stations at ~3.5m spacing).
      2. Quantization-aware 2D convexity anti-fold solver (ZERO 2D-folded hairpin triangles).
      3. Continuous centerline Y elevation tracking + strictly proportional lateral &
         longitudinal slope clamps (ZERO 4m-8m underground/bridge cliff drops!).
      4. Authentic AC surface flags (ROAD / KERB / RUNOFF / GRAVEL / GRASS).
    """
    import fix_ac_tracks_fmc_v0435 as _fmc_clean

    # Filter physics & visual ground triangles strictly to upward-facing surfaces (|ny| >= 0.72)
    def _filter_upward(vv, tt, ff=None):
        if vv is None or tt is None or len(tt) == 0:
            return None, None, None
        p0, p1, p2 = vv[tt[:, 0]], vv[tt[:, 1]], vv[tt[:, 2]]
        fn = np.cross(p1 - p0, p2 - p0)
        fl = np.linalg.norm(fn, axis=1)
        ok = (fl > 1e-4) & ((np.abs(fn[:, 1]) / np.maximum(fl, 1e-9)) >= 0.72)
        if not np.any(ok):
            return None, None, None
        return vv, tt[ok], (ff[ok] if ff is not None else None)

    pv, pt, pf = _filter_upward(phys_v, phys_t, phys_f)
    vv, vt, _ = _filter_upward(vis_g_v, vis_g_t, None)
    # Build separate road-only physics hash (preferring ROAD/KERB) and full ground visual hash
    if pv is not None and pf is not None:
        rm = (pf == m3g.FMC_FLAG_ROAD) | (pf == m3g.FMC_FLAG_KERB) | (pf == m3g.FMC_FLAG_RUNOFF)
        road_h = _fmc_clean._build_tri_hash(pv, pt[rm], None, cell_sz=10.0) if np.any(rm) else _fmc_clean._build_tri_hash(vv, vt, None, cell_sz=10.0)
    else:
        road_h = _fmc_clean._build_tri_hash(vv, vt, None, cell_sz=10.0)
    vis_h = _fmc_clean._build_tri_hash(vv, vt, None, cell_sz=10.0)
    phys_h = _fmc_clean._build_tri_hash(pv, pt, pf, cell_sz=10.0)
    # Prefer visual ground hash if physics road systematically deviates from visual ground (>0.28m)
    if road_h is not None and vis_h is not None and len(center_pts) >= 8:
        _diffs = []
        for _si in np.linspace(0, len(center_pts) - 1, min(24, len(center_pts)), dtype=int):
            _px, _py, _pz = float(center_pts[_si, 0]), float(center_pts[_si, 1]), float(center_pts[_si, 2])
            _yp, _ = _fmc_clean._query_tri_hash(road_h, _px, _pz, _py, max_dy=4.0)
            _yv, _ = _fmc_clean._query_tri_hash(vis_h, _px, _pz, _py, max_dy=4.0)
            if _yp is not None and _yv is not None:
                _diffs.append(_yp - _yv)
        if len(_diffs) >= 6 and abs(float(np.median(_diffs))) > 0.28:
            road_h = vis_h
    ground_h = vis_h if vis_h is not None else phys_h
    return _fmc_clean.build_clean_corridor_fmc(
        center_pts, left_w, right_w, wall_l, wall_r,
        road_hash=(road_h if road_h is not None else ground_h),
        ground_hash=ground_h,
        old_fmc_hash=phys_h,
        anchor_pt=None,
        closed=closed,
    )


def _build_visual_road_ribbon(
    center_pts: np.ndarray,
    left_w: np.ndarray,
    right_w: np.ndarray,
    closed: bool = True,
    max_half_width: float = 0.0,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Build a watertight dark-asphalt visual road underlay ribbon for heavily decimated or partial-decrypt tracks."""
    if closed:
        c_pts, c_lw, c_rw, _ = m3g._resample_closed_loop(center_pts, left_w, right_w, spacing_m=4.0)
    else:
        pts_a = np.asarray(center_pts, dtype=np.float64)
        lw_a = np.asarray(left_w, dtype=np.float64)
        rw_a = np.asarray(right_w, dtype=np.float64)
        segs = np.linalg.norm(np.diff(pts_a, axis=0), axis=1)
        cum = np.concatenate([[0.0], np.cumsum(segs)])
        total_len = float(cum[-1])
        n_steps = max(16, min(3000, int(round(total_len / 4.0))))
        s_grid = np.linspace(0.0, total_len, n_steps)
        c_pts = np.column_stack([np.interp(s_grid, cum, pts_a[:, ax]) for ax in range(3)])
        c_lw = np.interp(s_grid, cum, lw_a)
        c_rw = np.interp(s_grid, cum, rw_a)
        if len(c_pts) >= 2:
            d0 = c_pts[1] - c_pts[0]
            u0 = d0 / (float(np.linalg.norm(d0)) or 1.0)
            pre_pts = np.array([c_pts[0] - u0 * (4.0 * k) for k in range(6, 0, -1)], dtype=np.float64)
            d1 = c_pts[-1] - c_pts[-2]
            u1 = d1 / (float(np.linalg.norm(d1)) or 1.0)
            post_pts = np.array([c_pts[-1] + u1 * (4.0 * k) for k in range(1, 7)], dtype=np.float64)
            c_pts = np.vstack([pre_pts, c_pts, post_pts])
            c_lw = np.concatenate([np.full(6, c_lw[0]), c_lw, np.full(6, c_lw[-1])])
            c_rw = np.concatenate([np.full(6, c_rw[0]), c_rw, np.full(6, c_rw[-1])])

    n = len(c_pts)
    verts = np.zeros((n * 2, 3), dtype=np.float32)
    nrms = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (n * 2, 1))
    uvs = np.zeros((n * 2, 2), dtype=np.float32)
    cum_v = 0.0
    for i in range(n):
        p_prev = c_pts[(i - 1) % n] if closed else c_pts[max(0, i - 1)]
        p_next = c_pts[(i + 1) % n] if closed else c_pts[min(n - 1, i + 1)]
        if i > 0:
            cum_v += float(np.linalg.norm(c_pts[i] - c_pts[i - 1]))
        tx = p_next[0] - p_prev[0]
        tz = p_next[2] - p_prev[2]
        tlen = math.hypot(tx, tz) or 1.0
        lx, lz = tz / tlen, -tx / tlen
        lw = max(4.2, float(c_lw[i]) + 0.6)
        rw = max(4.2, float(c_rw[i]) + 0.6)
        if max_half_width > 0.0:
            lw = min(lw, max_half_width)
            rw = min(rw, max_half_width)
        verts[i * 2 + 0] = [c_pts[i, 0] + lx * lw, c_pts[i, 1] - 0.025, c_pts[i, 2] + lz * lw]
        verts[i * 2 + 1] = [c_pts[i, 0] - lx * rw, c_pts[i, 1] - 0.025, c_pts[i, 2] - lz * rw]
        uvs[i * 2 + 0] = [0.0, cum_v / 14.0]
        uvs[i * 2 + 1] = [1.0, cum_v / 14.0]

    tris = []
    seg_count = n if closed else (n - 1)
    for i in range(seg_count):
        j = (i + 1) % n
        a, b = i * 2, i * 2 + 1
        c, d = j * 2, j * 2 + 1
        tris.append([a, b, c])
        tris.append([b, d, c])
    return verts, nrms, uvs, np.array(tris, dtype=np.uint32).reshape(-1)


def _build_roadside_shoulder_skirt(
    center_pts: np.ndarray,
    left_w: np.ndarray,
    right_w: np.ndarray,
    closed: bool = True,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Build watertight left+right textured roadside shoulder/embankment skirts tucked cleanly beneath
    the road edges (inner -1.6m at y-0.14m -> edge +0.3m at y-0.12m -> shoulder +4.5m at y-0.85m ->
    outer +22m at y-5.2m) so mountain/canyon road edges NEVER expose blue sky voids underneath!"""
    if closed:
        c_pts, c_lw, c_rw, _ = m3g._resample_closed_loop(center_pts, left_w, right_w, spacing_m=6.0)
    else:
        pts_a = np.asarray(center_pts, dtype=np.float64)
        lw_a = np.asarray(left_w, dtype=np.float64)
        rw_a = np.asarray(right_w, dtype=np.float64)
        segs = np.linalg.norm(np.diff(pts_a, axis=0), axis=1)
        cum = np.concatenate([[0.0], np.cumsum(segs)])
        total_len = float(cum[-1])
        n_steps = max(16, min(2200, int(round(total_len / 6.0))))
        s_grid = np.linspace(0.0, total_len, n_steps)
        c_pts = np.column_stack([np.interp(s_grid, cum, pts_a[:, ax]) for ax in range(3)])
        c_lw = np.interp(s_grid, cum, lw_a)
        c_rw = np.interp(s_grid, cum, rw_a)

    n = len(c_pts)
    # 4 cross-section vertices per side (8 per station): inner tuck -> edge lip -> mid berm -> outer slope
    all_v, all_n, all_uv, all_t = [], [], [], []
    # Profile offsets relative to road edge (positive = outward from road centerline):
    prof = [(-1.6, -0.14, 0.0), (0.35, -0.11, 0.14), (4.5, -0.80, 0.45), (22.0, -5.20, 1.55)]
    for side in (1.0, -1.0):  # +1 = left (+lx,+lz), -1 = right (-lx,-lz)
        base_v = len(all_v) * 4 if all_v else 0
        sv = np.zeros((n * 4, 3), dtype=np.float32)
        sn = np.zeros((n * 4, 3), dtype=np.float32)
        suv = np.zeros((n * 4, 2), dtype=np.float32)
        cum_v = 0.0
        for i in range(n):
            p_prev = c_pts[(i - 1) % n] if closed else c_pts[max(0, i - 1)]
            p_next = c_pts[(i + 1) % n] if closed else c_pts[min(n - 1, i + 1)]
            if i > 0:
                cum_v += float(np.linalg.norm(c_pts[i] - c_pts[i - 1]))
            tx = p_next[0] - p_prev[0]
            tz = p_next[2] - p_prev[2]
            tlen = math.hypot(tx, tz) or 1.0
            ox = (tz / tlen) * side
            oz = (-tx / tlen) * side
            hw = max(3.6, float(c_lw[i] if side > 0 else c_rw[i]))
            for k, (d_out, dy, u_c) in enumerate(prof):
                dist = max(0.8, hw + d_out)
                vx = c_pts[i, 0] + ox * dist
                vy = c_pts[i, 1] + dy
                vz = c_pts[i, 2] + oz * dist
                sv[i * 4 + k] = [vx, vy, vz]
                # Slightly outward-tilted upward normal for natural sunlit hillside shading
                nx, ny, nz = (ox * 0.25, 0.968, oz * 0.25) if k >= 2 else (0.0, 1.0, 0.0)
                sn[i * 4 + k] = [nx, ny, nz]
                suv[i * 4 + k] = [vx * 0.055, vz * 0.055]
        tris = []
        seg_count = n if closed else (n - 1)
        v_off = sum(len(x) for x in all_v)
        for i in range(seg_count):
            j = (i + 1) % n
            for k in range(3):
                a = v_off + i * 4 + k
                b = v_off + i * 4 + k + 1
                c = v_off + j * 4 + k
                d = v_off + j * 4 + k + 1
                if side > 0:
                    tris.append([a, c, b])
                    tris.append([b, c, d])
                else:
                    tris.append([a, b, c])
                    tris.append([b, d, c])
        all_v.append(sv)
        all_n.append(sn)
        all_uv.append(suv)
        all_t.append(np.array(tris, dtype=np.uint32).reshape(-1))
    return np.vstack(all_v), np.vstack(all_n), np.vstack(all_uv), np.concatenate(all_t)


def _make_procedural_canyon_earth_tex(size: int = 256) -> Image.Image:
    """Create a natural California canyon sandy-earth / scrub-rock tiling shoulder texture."""
    rng = np.random.default_rng(107)
    base = np.full((size, size, 3), [104.0, 94.0, 79.0], dtype=np.float32)
    fine = rng.normal(0.0, 11.0, size=(size, size, 1)).astype(np.float32)
    coarse_s = rng.normal(0.0, 14.0, size=(size // 8, size // 8, 3)).astype(np.float32)
    coarse_im = Image.fromarray(np.clip(coarse_s + 128.0, 0, 255).astype(np.uint8), mode="RGB").resize(
        (size, size), Image.Resampling.BILINEAR
    )
    coarse = np.asarray(coarse_im, dtype=np.float32) - 128.0
    arr = base + fine + coarse * 0.85
    return Image.fromarray(np.clip(np.rint(arr), 24, 210).astype(np.uint8), mode="RGB")


def _make_procedural_asphalt_tex(size: int = 256) -> Image.Image:
    """Create a realistic dark asphalt tile with subtle grain and crisp white road-edge lines."""
    rng = np.random.default_rng(42)
    base = np.full((size, size, 3), [58.0, 60.0, 63.0], dtype=np.float32)
    noise = rng.normal(0.0, 6.5, size=(size, size, 1)).astype(np.float32)
    # Subtle longitudinal tire-rubber darker lanes around u=0.35 and u=0.65
    xs = np.linspace(0.0, 1.0, size, dtype=np.float32)[None, :, None]
    rubber = -9.0 * (np.exp(-((xs - 0.35) / 0.10) ** 2) + np.exp(-((xs - 0.65) / 0.10) ** 2))
    arr = base + noise + rubber
    # Subtle crisp white edge lines near u=0.05 and u=0.95
    edge_l = int(size * 0.04)
    edge_w = max(2, int(size * 0.018))
    arr[:, edge_l : edge_l + edge_w, :] = [188.0, 188.0, 184.0]
    arr[:, size - edge_l - edge_w : size - edge_l, :] = [188.0, 188.0, 184.0]
    return Image.fromarray(np.clip(np.rint(arr), 0, 255).astype(np.uint8), mode="RGB")


def _align_loop_to_start(
    pts: np.ndarray,
    lw: np.ndarray,
    rw: np.ndarray,
    start_pos: np.ndarray,
    start_fwd: np.ndarray | None,
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Rotate and orient closed loop so index 0 is closest to start_pos and direction matches start_fwd."""
    d2 = (pts[:, 0] - start_pos[0]) ** 2 + (pts[:, 2] - start_pos[2]) ** 2
    idx0 = int(np.argmin(d2))
    pts = np.roll(pts, -idx0, axis=0)
    lw = np.roll(lw, -idx0)
    rw = np.roll(rw, -idx0)

    if start_fwd is not None and len(pts) >= 4:
        tang = pts[min(3, len(pts) - 1)] - pts[0]
        dot = float(tang[0] * start_fwd[0] + tang[2] * start_fwd[2])
        if dot < 0.0:
            pts = np.vstack([pts[0:1], pts[1:][::-1]])
            lw_old, rw_old = lw.copy(), rw.copy()
            lw = np.concatenate([[rw_old[0]], rw_old[1:][::-1]])
            rw = np.concatenate([[lw_old[0]], lw_old[1:][::-1]])
    return pts, lw, rw


def _extract_centerline_from_road_mesh(
    phys_verts_list: list[np.ndarray],
    phys_tris_list: list[np.ndarray],
    phys_flags_list: list[np.ndarray],
    start_pos: np.ndarray | None,
    start_fwd: np.ndarray | None,
) -> tuple[np.ndarray, np.ndarray, np.ndarray] | None:
    """Trace an authentic closed racing centerline loop directly from AC 1ROAD physics meshes.

    Used when an AC circuit lacks ai/fast_lane.ai (e.g. guangzhou_gic 1ROAD99, fugang_sari 1ROAD)
    instead of falling back to a fake 502m synthetic circle.
    """
    if not phys_verts_list:
        return None
    all_v = np.vstack(phys_verts_list)
    all_t = np.vstack(phys_tris_list)
    all_f = np.concatenate(phys_flags_list)
    road_mask = all_f == m3g.FMC_FLAG_ROAD
    if int(road_mask.sum()) < 40:
        road_mask = (all_f == m3g.FMC_FLAG_ROAD) | (all_f == m3g.FMC_FLAG_RUNOFF) | (all_f == m3g.FMC_FLAG_KERB)
    if int(road_mask.sum()) < 40:
        return None
    rt = all_t[road_mask]
    v0, v1, v2 = all_v[rt[:, 0]], all_v[rt[:, 1]], all_v[rt[:, 2]]
    cents = ((v0 + v1 + v2) * (1.0 / 3.0)).astype(np.float64)
    # Remove extreme stray triangles far from main road cluster (>3km from median)
    med = np.median(cents, axis=0)
    keep_c = np.hypot(cents[:, 0] - med[0], cents[:, 2] - med[2]) < 3000.0
    cents = cents[keep_c]
    if len(cents) < 40:
        return None

    # Downsample road centroids onto a 2.5m XZ grid (average Y) for fast, uniform-density road following
    span_xz = max(float(cents[:, 0].max() - cents[:, 0].min()), float(cents[:, 2].max() - cents[:, 2].min()))
    if span_xz < 80.0:
        return None
    grid_step = 2.0 if span_xz < 500.0 else 3.0
    gx = np.rint(cents[:, 0] / grid_step).astype(np.int64)
    gz = np.rint(cents[:, 2] / grid_step).astype(np.int64)
    gkey = gx * 1000003 + gz
    _, inv = np.unique(gkey, return_inverse=True)
    n_u = int(inv.max()) + 1
    cnt = np.bincount(inv, minlength=n_u).astype(np.float64)
    pts = np.zeros((n_u, 3), dtype=np.float64)
    for ax in range(3):
        pts[:, ax] = np.bincount(inv, weights=cents[:, ax], minlength=n_u) / np.maximum(cnt, 1.0)
    if len(pts) < 30:
        return None

    # Pick starting point on tarmac (snap start_pos to nearest road grid cell, or outermost road cell)
    if start_pos is not None:
        d2_0 = (pts[:, 0] - start_pos[0]) ** 2 + (pts[:, 2] - start_pos[2]) ** 2
        idx0 = int(np.argmin(d2_0))
    else:
        # Pick a clean straight point on outer perimeter (farthest from centroid -> guaranteed on circuit edge)
        d2_m = (pts[:, 0] - float(pts[:, 0].mean())) ** 2 + (pts[:, 2] - float(pts[:, 2].mean())) ** 2
        idx0 = int(np.argmax(d2_m))
    p_start = pts[idx0].copy()

    # Initial forward tangent: honor start_fwd if given, else local PCA principal axis of nearby road points
    if start_fwd is not None and math.hypot(float(start_fwd[0]), float(start_fwd[2])) > 0.2:
        flen = math.hypot(float(start_fwd[0]), float(start_fwd[2]))
        d_cur = np.array([float(start_fwd[0]) / flen, 0.0, float(start_fwd[2]) / flen], dtype=np.float64)
    else:
        d2_n = (pts[:, 0] - p_start[0]) ** 2 + (pts[:, 2] - p_start[2]) ** 2
        loc = pts[d2_n < 35.0 ** 2]
        if len(loc) >= 4:
            xz = loc[:, [0, 2]] - loc[:, [0, 2]].mean(axis=0)
            _, _, vt = np.linalg.svd(xz, full_matrices=False)
            d_cur = np.array([float(vt[0, 0]), 0.0, float(vt[0, 1])], dtype=np.float64)
        else:
            d_cur = np.array([1.0, 0.0, 0.0], dtype=np.float64)

    # Guided road-following centerline tracer
    step_m = 7.0 if span_xz < 450.0 else 10.0
    search_r = step_m * 2.2
    half_band = step_m * 1.45
    loop_pts: list[np.ndarray] = [p_start.copy()]
    loop_lw: list[float] = [6.5]
    loop_rw: list[float] = [6.5]
    p_cur = p_start.copy()
    traveled = 0.0
    min_close_dist = max(180.0, span_xz * 0.55)
    closed_ok = False

    for step in range(900):
        # Probe forward along d_cur; try small steering sweep if hitting a tight hairpin
        dx_all = pts[:, 0] - p_cur[0]
        dz_all = pts[:, 2] - p_cur[2]
        dist_all = np.hypot(dx_all, dz_all)
        near_mask = (dist_all >= step_m * 0.45) & (dist_all <= search_r)
        if not np.any(near_mask):
            near_mask = (dist_all >= 2.0) & (dist_all <= search_r * 2.2)
        if not np.any(near_mask):
            break

        cand_idx = np.nonzero(near_mask)[0]
        ux = dx_all[cand_idx] / np.maximum(dist_all[cand_idx], 1e-6)
        uz = dz_all[cand_idx] / np.maximum(dist_all[cand_idx], 1e-6)
        fwd_dot = ux * d_cur[0] + uz * d_cur[2]

        # Avoid revisiting points too close to recent trail (last 4..40 steps)
        recent_start = max(0, len(loop_pts) - 45)
        recent_end = max(0, len(loop_pts) - 3)
        avoid_pts = np.array(loop_pts[recent_start:recent_end], dtype=np.float64) if recent_end > recent_start else None

        # Prefer points in forward cone (dot > 0.35), widening gently for hairpins (dot > -0.15)
        sel = None
        for dot_thr in (0.45, 0.15, -0.15):
            m_cone = fwd_dot >= dot_thr
            if not np.any(m_cone):
                continue
            c_sub = cand_idx[m_cone]
            if avoid_pts is not None and len(avoid_pts) > 0:
                ax_d = pts[c_sub, 0:1] - avoid_pts[None, :, 0]
                az_d = pts[c_sub, 2:3] - avoid_pts[None, :, 2]
                min_av = np.min(ax_d * ax_d + az_d * az_d, axis=1)
                fresh = min_av > (step_m * 1.15) ** 2
                if np.any(fresh):
                    c_sub = c_sub[fresh]
            if len(c_sub) > 0:
                sel = c_sub
                break
        if sel is None or len(sel) == 0:
            break

        # Choose local cross-section center around target step distance
        d_sel = dist_all[sel]
        # Weight points near step_m and aligned with d_cur
        f_sel = (dx_all[sel] * d_cur[0] + dz_all[sel] * d_cur[2]) / np.maximum(d_sel, 1e-6)
        w_sel = np.exp(-((d_sel - step_m) / (step_m * 0.55)) ** 2) * np.clip(f_sel + 0.35, 0.05, 1.5)
        w_sum = float(w_sel.sum())
        if w_sum <= 1e-6:
            break
        p_raw = np.sum(pts[sel] * w_sel[:, None], axis=0) / w_sum
        step_vec = p_raw - p_cur
        step_xz = math.hypot(float(step_vec[0]), float(step_vec[2]))
        if step_xz < 1.5:
            break
        dir_new = np.array([step_vec[0] / step_xz, 0.0, step_vec[2] / step_xz], dtype=np.float64)
        p_next = p_cur + dir_new * min(step_m, max(step_m * 0.65, step_xz))

        # Re-center p_next laterally onto the true asphalt cross-section & measure left/right road widths
        lx_n, lz_n = dir_new[2], -dir_new[0]
        rx_a = pts[:, 0] - p_next[0]
        rz_a = pts[:, 2] - p_next[2]
        long_a = rx_a * dir_new[0] + rz_a * dir_new[2]
        lat_a = rx_a * lx_n + rz_a * lz_n
        band = (np.abs(long_a) < half_band * 0.65) & (np.abs(lat_a) < 18.0)
        if int(band.sum()) >= 3:
            lats = lat_a[band]
            lat_lo = float(np.percentile(lats, 5))
            lat_hi = float(np.percentile(lats, 95))
            lat_mid = 0.5 * (lat_lo + lat_hi)
            # Gently pull toward tarmac midpoint (max 3.5m/step to avoid snapping onto pit lane!)
            pull = max(-3.5, min(3.5, lat_mid))
            p_next[0] += lx_n * pull
            p_next[2] += lz_n * pull
            p_next[1] = float(np.median(pts[band, 1]))
            half_w = max(4.5, min(14.0, 0.5 * (lat_hi - lat_lo) + 1.0))
        else:
            p_next[1] = float(p_raw[1])
            half_w = 6.5

        traveled += float(math.hypot(p_next[0] - p_cur[0], p_next[2] - p_cur[2]))
        d_to_start = float(math.hypot(p_next[0] - p_start[0], p_next[2] - p_start[2]))
        if traveled >= min_close_dist and d_to_start <= step_m * 2.4:
            closed_ok = True
            break

        loop_pts.append(p_next.copy())
        loop_lw.append(half_w)
        loop_rw.append(half_w)
        d_cur = np.array([0.45 * d_cur[0] + 0.55 * dir_new[0], 0.0, 0.45 * d_cur[2] + 0.55 * dir_new[2]], dtype=np.float64)
        dn = math.hypot(float(d_cur[0]), float(d_cur[2])) or 1.0
        d_cur /= dn
        p_cur = p_next

    if len(loop_pts) < 16 or traveled < 180.0:
        return None

    # If the loop got close to start without triggering strict close, check end-to-start gap
    arr_p = np.array(loop_pts, dtype=np.float64)
    arr_lw = np.array(loop_lw, dtype=np.float64)
    arr_rw = np.array(loop_rw, dtype=np.float64)
    end_gap = float(math.hypot(arr_p[-1, 0] - arr_p[0, 0], arr_p[-1, 2] - arr_p[0, 2]))
    if not closed_ok and end_gap > max(85.0, span_xz * 0.28):
        return None

    # Periodic Laplacian smoothing (2 gentle passes preserving index 0 start line)
    n_p = len(arr_p)
    for _ in range(2):
        sm = arr_p.copy()
        for i in range(1, n_p):
            sm[i] = 0.25 * arr_p[(i - 1) % n_p] + 0.50 * arr_p[i] + 0.25 * arr_p[(i + 1) % n_p]
        arr_p = sm
    return arr_p, arr_lw, arr_rw


def _zhang_suen_thin(bin_mask: np.ndarray) -> np.ndarray:
    """Fast vectorized Zhang-Suen morphological thinning (returns 1px skeleton mask)."""
    p = np.pad(bin_mask.astype(np.uint8), 1, mode="constant", constant_values=0)
    for _ in range(40):
        changed = False
        for step in (0, 1):
            p2, p3, p4 = p[:-2, 1:-1], p[:-2, 2:], p[1:-1, 2:]
            p5, p6, p7 = p[2:, 2:], p[2:, 1:-1], p[2:, :-2]
            p8, p9, c = p[1:-1, :-2], p[:-2, :-2], p[1:-1, 1:-1]
            nb = p2 + p3 + p4 + p5 + p6 + p7 + p8 + p9
            tr = (
                ((p2 == 0) & (p3 == 1)).astype(np.uint8)
                + ((p3 == 0) & (p4 == 1)).astype(np.uint8)
                + ((p4 == 0) & (p5 == 1)).astype(np.uint8)
                + ((p5 == 0) & (p6 == 1)).astype(np.uint8)
                + ((p6 == 0) & (p7 == 1)).astype(np.uint8)
                + ((p7 == 0) & (p8 == 1)).astype(np.uint8)
                + ((p8 == 0) & (p9 == 1)).astype(np.uint8)
                + ((p9 == 0) & (p2 == 1)).astype(np.uint8)
            )
            if step == 0:
                cond = (c == 1) & (nb >= 2) & (nb <= 6) & (tr == 1) & ((p2 * p4 * p6) == 0) & ((p4 * p6 * p8) == 0)
            else:
                cond = (c == 1) & (nb >= 2) & (nb <= 6) & (tr == 1) & ((p2 * p4 * p8) == 0) & ((p2 * p6 * p8) == 0)
            if np.any(cond):
                p[1:-1, 1:-1][cond] = 0
                changed = True
        if not changed:
            break
    return p[1:-1, 1:-1]


def _extract_skeleton_circuit_loop(
    phys_verts_list: list[np.ndarray],
    phys_tris_list: list[np.ndarray],
    phys_flags_list: list[np.ndarray],
    phys_mesh_names: list[str],
    anchor: np.ndarray | None = None,
) -> tuple[np.ndarray, np.ndarray, np.ndarray] | None:
    """Topology-robust closed-circuit centerline extractor via 2D road-mask skeletonization.

    Handles razor-sharp 180-deg hairpins, pit-lane branches, and dual freeroam+circuit maps
    (e.g. guangzhou_gic) where greedy step-following can stall or wander off-circuit.
    """
    from collections import deque
    from PIL import ImageDraw

    if not phys_verts_list:
        return None

    # Build local (verts, local_tris) pairs for ROAD meshes (preferring racesurface/road99 subset when present)
    race_pairs: list[tuple[np.ndarray, np.ndarray]] = []
    all_pairs: list[tuple[np.ndarray, np.ndarray]] = []
    v_base = 0
    for pv, pt, pf, nm in zip(phys_verts_list, phys_tris_list, phys_flags_list, phys_mesh_names):
        rmask = pf == m3g.FMC_FLAG_ROAD
        if np.any(rmask):
            lt = pt[rmask] - v_base
            all_pairs.append((pv, lt))
            nl = nm.lower()
            if "racesurface" in nl or "road99" in nl:
                race_pairs.append((pv, lt))
        v_base += len(pv)

    anchor_xz = np.array([float(anchor[0]), float(anchor[2])], dtype=np.float64) if anchor is not None else np.zeros(2, dtype=np.float64)

    for cand_pairs in ([race_pairs, all_pairs] if len(race_pairs) >= 4 else [all_pairs]):
        if not cand_pairs:
            continue
        all_v = np.vstack([v for v, _ in cand_pairs])
        if len(all_v) < 30:
            continue
        # Connected 35m spatial component around anchor_xz (isolates main circuit from 6km-distant city!)
        gx = np.floor(all_v[:, 0] / 35.0).astype(np.int64)
        gz = np.floor(all_v[:, 2] / 35.0).astype(np.int64)
        bmap: dict[tuple[int, int], list[int]] = {}
        for i, (bx, bz) in enumerate(zip(gx, gz)):
            bmap.setdefault((int(bx), int(bz)), []).append(i)
        d2_a = (all_v[:, 0] - anchor_xz[0]) ** 2 + (all_v[:, 2] - anchor_xz[1]) ** 2
        i0 = int(np.argmin(d2_a))
        seed = (int(gx[i0]), int(gz[i0]))
        vis = {seed}
        q_bfs = [seed]
        while q_bfs:
            bx, bz = q_bfs.pop()
            for dx in (-1, 0, 1):
                for dz in (-1, 0, 1):
                    nb = (bx + dx, bz + dz)
                    if nb in bmap and nb not in vis:
                        vis.add(nb)
                        q_bfs.append(nb)
        comp_v = all_v[[i for b in vis for i in bmap[b]]]
        if len(comp_v) < 30:
            continue
        xmin, xmax = float(comp_v[:, 0].min()) - 20.0, float(comp_v[:, 0].max()) + 20.0
        zmin, zmax = float(comp_v[:, 2].min()) - 20.0, float(comp_v[:, 2].max()) + 20.0
        span = max(xmax - xmin, zmax - zmin)
        if span < 80.0:
            continue
        px_m = max(1.5, min(3.5, span / 480.0))
        W = int(math.ceil((xmax - xmin) / px_m)) + 4
        H = int(math.ceil((zmax - zmin) / px_m)) + 4
        im = Image.new("L", (W, H), 0)
        dr = ImageDraw.Draw(im)
        for v, tr in cand_pairs:
            if float(v[:, 0].max()) < xmin or float(v[:, 0].min()) > xmax or float(v[:, 2].max()) < zmin or float(v[:, 2].min()) > zmax:
                continue
            px = ((v[:, 0] - xmin) / px_m).astype(np.int32)
            pz = ((v[:, 2] - zmin) / px_m).astype(np.int32)
            for a, b, c in tr:
                dr.polygon([(int(px[a]), int(pz[a])), (int(px[b]), int(pz[b])), (int(px[c]), int(pz[c]))], fill=255)
        mask = (np.asarray(im) > 0).astype(np.uint8)
        pad_m = np.pad(mask, 1)
        dil = np.maximum.reduce([pad_m[dy : dy + H, dx : dx + W] for dy in (0, 1, 2) for dx in (0, 1, 2)])
        skel = _zhang_suen_thin(dil)
        ys, xs = np.nonzero(skel)
        pix_set = set(zip(xs.tolist(), ys.tolist()))
        adj: dict[tuple[int, int], set[tuple[int, int]]] = {n: set() for n in pix_set}
        for x, y in pix_set:
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    if (dx or dy) and (x + dx, y + dy) in pix_set:
                        adj[(x, y)].add((x + dx, y + dy))
        # Remove redundant diagonal edges in 90-deg pixel L-corners
        for x, y in list(adj):
            for nx, ny in list(adj[(x, y)]):
                if nx != x and ny != y and ((nx, y) in adj[(x, y)] or (x, ny) in adj[(x, y)]):
                    adj[(x, y)].discard((nx, ny))
                    adj[(nx, ny)].discard((x, y))
        # Prune degree-1 spurs (pit lanes, side roads, parking accesses)
        while True:
            leaves = [n for n, nbs in adj.items() if len(nbs) <= 1]
            if not leaves:
                break
            for lf in leaves:
                for nb in list(adj[lf]):
                    adj[nb].discard(lf)
                del adj[lf]
        if len(adj) < 20:
            continue

        ax_p = (anchor_xz[0] - xmin) / px_m
        az_p = (anchor_xz[1] - zmin) / px_m
        deg2 = [n for n, v in adj.items() if len(v) == 2]
        pool = deg2 if deg2 else list(adj.keys())
        seeds = [
            min(pool, key=lambda n: (n[0] - ax_p) ** 2 + (n[1] - az_p) ** 2),
            min(pool, key=lambda n: n[0]),
            max(pool, key=lambda n: n[0]),
            min(pool, key=lambda n: n[1]),
            max(pool, key=lambda n: n[1]),
        ]
        best_cycle: list[tuple[int, int]] = []
        for start_n in dict.fromkeys(seeds):
            nbs_s = sorted(adj[start_n])
            if len(nbs_s) < 2:
                continue
            for first_nb in nbs_s:
                path = [start_n, first_nb]
                vis_n = {start_n, first_nb}
                cur = first_nb
                for _ in range(len(adj) + 5):
                    if len(path) >= 24 and start_n in adj[cur]:
                        if len(path) > len(best_cycle):
                            best_cycle = list(path)
                        break
                    cands = [nb for nb in adj[cur] if nb not in vis_n]
                    if not cands:
                        break
                    if len(cands) == 1:
                        nxt = cands[0]
                    else:
                        ref = path[max(0, len(path) - 5)]
                        vx, vy = cur[0] - ref[0], cur[1] - ref[1]
                        vlen = math.hypot(vx, vy) or 1.0
                        nxt = max(
                            cands,
                            key=lambda nb: ((nb[0] - cur[0]) * vx + (nb[1] - cur[1]) * vy)
                            / (vlen * (math.hypot(nb[0] - cur[0], nb[1] - cur[1]) or 1.0)),
                        )
                    path.append(nxt)
                    vis_n.add(nxt)
                    cur = nxt
            src_n, dst_n = nbs_s[0], nbs_s[1]
            parent: dict[tuple[int, int], tuple[int, int]] = {src_n: start_n}
            dq = deque([src_n])
            while dq:
                u = dq.popleft()
                if u == dst_n:
                    break
                for v_nb in adj[u]:
                    if v_nb == start_n or v_nb in parent:
                        continue
                    parent[v_nb] = u
                    dq.append(v_nb)
            if dst_n in parent:
                cyc = [dst_n]
                c_cur = dst_n
                while c_cur != start_n:
                    c_cur = parent[c_cur]
                    cyc.append(c_cur)
                if len(cyc) > len(best_cycle):
                    best_cycle = list(reversed(cyc))
        if len(best_cycle) < 20:
            continue
        wx = np.array([xmin + n[0] * px_m for n in best_cycle], dtype=np.float64)
        wz = np.array([zmin + n[1] * px_m for n in best_cycle], dtype=np.float64)
        step_k = max(1, int(round(7.5 / px_m)))
        wx, wz = wx[::step_k], wz[::step_k]
        if len(wx) < 16:
            continue
        wy = np.zeros_like(wx)
        for i in range(len(wx)):
            d2y = (comp_v[:, 0] - wx[i]) ** 2 + (comp_v[:, 2] - wz[i]) ** 2
            near_y = comp_v[d2y < 14.0 ** 2, 1]
            wy[i] = float(np.median(near_y)) if len(near_y) > 0 else float(comp_v[int(np.argmin(d2y)), 1])
        pts3 = np.stack([wx, wy, wz], axis=1)
        n_p = len(pts3)
        for _ in range(3):
            sm = pts3.copy()
            for i in range(n_p):
                sm[i] = 0.25 * pts3[(i - 1) % n_p] + 0.50 * pts3[i] + 0.25 * pts3[(i + 1) % n_p]
            pts3 = sm
        segs = np.linalg.norm(np.diff(np.vstack([pts3, pts3[:1]]), axis=0), axis=1)
        if float(segs.sum()) >= 350.0:
            return pts3, np.full(len(pts3), 6.5, dtype=np.float64), np.full(len(pts3), 6.5, dtype=np.float64)
    return None


def _extract_start_grid_dummies(
    dummies: list[ac_kn5.Kn5DummyNode],
    center_shift: np.ndarray,
) -> tuple[list[np.ndarray], list[float], np.ndarray | None, np.ndarray | None]:
    """Extract sorted AC_START_0..N positions and yaws, plus AC_TIME_0 midpoint."""
    starts: list[tuple[int, ac_kn5.Kn5DummyNode]] = []
    time0_pts: list[np.ndarray] = []

    for d in dummies:
        nu = d.name.upper()
        m = re.match(r"^AC_START_(\d+)$", nu)
        if m:
            starts.append((int(m.group(1)), d))
        elif nu.startswith("AC_TIME_0"):
            time0_pts.append(d.world_pos - center_shift)

    starts.sort(key=lambda pair: pair[0])
    positions: list[np.ndarray] = []
    yaws: list[float] = []
    first_fwd: np.ndarray | None = None

    for _, d in starts:
        p = d.world_pos - center_shift
        # AC dummy row 2 is forward vector in AC space
        fwd = d.world_matrix[2, :3].astype(np.float64)
        flen = math.hypot(fwd[0], fwd[2])
        if flen < 0.5:
            # Dummy forward is vertical/degenerate (e.g. Tianmen Mountain [0,1,0]): mark NaN so spline tangent overrides it!
            fwd_valid = False
            yaw = float("nan")
        else:
            fwd_valid = True
            fwd = np.array([fwd[0] / flen, 0.0, fwd[2] / flen])
            if first_fwd is None:
                first_fwd = fwd
            # RR3 EVT yaw_deg = degrees(atan2(-fwd_x, -fwd_z_m3g))
            yaw = math.degrees(math.atan2(-fwd[0], -fwd[2]))
        positions.append(p)
        yaws.append(yaw)

    # Reject degenerate all-collapsed AC_START_* dummies (e.g. guangzhou_gic where all 28 sit at [0,0,0]!)
    if len(positions) >= 2:
        p_arr = np.vstack(positions)
        spread = float(np.linalg.norm(p_arr - p_arr[0], axis=1).max())
        if spread < 1.0:
            positions, yaws, first_fwd = [], [], None
    if len(time0_pts) >= 2:
        t_arr = np.vstack(time0_pts)
        if float(np.linalg.norm(t_arr - t_arr[0], axis=1).max()) < 0.5:
            time0_pts = []

    time0_mid = np.mean(time0_pts, axis=0) if time0_pts else (positions[0] if positions else None)
    return positions, yaws, first_fwd, time0_mid


def _snap_height_to_mesh(
    pt: np.ndarray,
    road_verts: np.ndarray,
    road_tris: np.ndarray | None = None,
    road_flags: np.ndarray | None = None,
) -> float:
    """Find exact road surface Y directly underneath (pt.x, pt.z) via vertical triangle hit test.

    Falls back to nearest vertex within 5m horizontally & 3.5m vertically if no triangle covers (x, z).
    """
    if len(road_verts) == 0:
        return float(pt[1])
    px, py, pz = float(pt[0]), float(pt[1]), float(pt[2])

    if road_tris is not None and len(road_tris) > 0:
        # Prefer drivable ROAD/RUNOFF/KERB triangles first
        if road_flags is not None and len(road_flags) == len(road_tris):
            driv = (road_flags == m3g.FMC_FLAG_ROAD) | (road_flags == m3g.FMC_FLAG_RUNOFF) | (road_flags == m3g.FMC_FLAG_KERB)
            tris_cand = road_tris[driv] if int(driv.sum()) > 0 else road_tris
        else:
            tris_cand = road_tris
        v0 = road_verts[tris_cand[:, 0]]
        v1 = road_verts[tris_cand[:, 1]]
        v2 = road_verts[tris_cand[:, 2]]
        # Fast XZ AABB reject
        xmin = np.minimum(np.minimum(v0[:, 0], v1[:, 0]), v2[:, 0])
        xmax = np.maximum(np.maximum(v0[:, 0], v1[:, 0]), v2[:, 0])
        zmin = np.minimum(np.minimum(v0[:, 2], v1[:, 2]), v2[:, 2])
        zmax = np.maximum(np.maximum(v0[:, 2], v1[:, 2]), v2[:, 2])
        cand = np.nonzero((xmin <= px + 0.05) & (xmax >= px - 0.05) & (zmin <= pz + 0.05) & (zmax >= pz - 0.05))[0]
        if len(cand) > 0:
            a = v0[cand]; b = v1[cand]; c = v2[cand]
            # 2D barycentric coordinates in XZ
            abx = b[:, 0] - a[:, 0]; abz = b[:, 2] - a[:, 2]
            acx = c[:, 0] - a[:, 0]; acz = c[:, 2] - a[:, 2]
            apx = px - a[:, 0]; apz = pz - a[:, 2]
            denom = abx * acz - abz * acx
            ok = np.abs(denom) > 1e-6
            if np.any(ok):
                u = (apx[ok] * acz[ok] - apz[ok] * acx[ok]) / denom[ok]
                v = (abx[ok] * apz[ok] - abz[ok] * apx[ok]) / denom[ok]
                inside = (u >= -0.02) & (v >= -0.02) & (u + v <= 1.02)
                if np.any(inside):
                    ai = a[ok][inside]; bi = b[ok][inside]; ci = c[ok][inside]
                    ui = u[inside]; vi = v[inside]
                    ys = ai[:, 1] + ui * (bi[:, 1] - ai[:, 1]) + vi * (ci[:, 1] - ai[:, 1])
                    # Choose road plane closest to dummy Y within ±4m
                    dy = np.abs(ys - py)
                    within = dy < 4.5
                    if np.any(within):
                        return float(ys[within][int(np.argmin(dy[within]))])
                    return float(ys[int(np.argmin(dy))])

    dx = road_verts[:, 0] - px
    dz = road_verts[:, 2] - pz
    d2 = dx * dx + dz * dz
    near = np.nonzero((d2 < 25.0) & (np.abs(road_verts[:, 1] - py) < 4.0))[0]
    if len(near) > 0:
        best = near[int(np.argmin(d2[near]))]
        return float(road_verts[best, 1])
    best = int(np.argmin(d2))
    if d2[best] < 400.0:
        return float(road_verts[best, 1])
    return py


def _enforce_grid_wall_clearance(
    grid_pos: list[np.ndarray],
    grid_yaws: list[float],
    sp_pts: np.ndarray,
    sp_lw: np.ndarray,
    sp_rw: np.ndarray,
    is_open_loop: bool = False,
    min_wall_margin: float = 2.4,
) -> tuple[list[np.ndarray], list[float]]:
    """Keep every grid slot strictly inside the drivable asphalt and aligned with track direction.

    Prevents pit-wall clipping (e.g. Hunan/Zhuzhou where AC_START_0 sits 4.1m off centerline)
    and fixes rotated/vertical AC_START dummies (e.g. Tianmen Mountain pointing 165 deg into rock wall).
    """
    if not grid_pos or len(sp_pts) < 4:
        return grid_pos, grid_yaws
    out_pos: list[np.ndarray] = []
    out_yaws: list[float] = []
    n = len(sp_pts)
    # Precompute spline unit forward tangents so two-way highways / out-and-back touges
    # (e.g. fukuoka_wmmt5, pk_gunsaitouge_enhanced) NEVER snap grid slots onto the oncoming lane 6m away!
    if is_open_loop:
        _p_prev_all = np.vstack([sp_pts[0:1], sp_pts[0:1], sp_pts[:-2]])
        _p_next_all = np.vstack([sp_pts[2:], sp_pts[-1:], sp_pts[-1:]])
    else:
        _p_prev_all = np.roll(sp_pts, 2, axis=0)
        _p_next_all = np.roll(sp_pts, -2, axis=0)
    _tx_all = _p_next_all[:, 0] - _p_prev_all[:, 0]
    _tz_all = _p_next_all[:, 2] - _p_prev_all[:, 2]
    _tl_all = np.maximum(np.hypot(_tx_all, _tz_all), 1e-5)
    _tx_all = _tx_all / _tl_all
    _tz_all = _tz_all / _tl_all

    for gi, gp in enumerate(grid_pos):
        d2 = (sp_pts[:, 0] - gp[0]) ** 2 + (sp_pts[:, 2] - gp[2]) ** 2 + 4.0 * (sp_pts[:, 1] - gp[1]) ** 2
        raw_yaw_pre = grid_yaws[gi] if gi < len(grid_yaws) else float("nan")
        if not math.isnan(raw_yaw_pre):
            _rad = math.radians(raw_yaw_pre)
            _fx, _fz = -math.sin(_rad), -math.cos(_rad)
            _dots = _fx * _tx_all + _fz * _tz_all
            _same_dir = np.nonzero((d2 < 225.0) & (_dots > 0.25))[0]
            idx = int(_same_dir[int(np.argmin(d2[_same_dir]))]) if len(_same_dir) > 0 else int(np.argmin(d2))
        else:
            idx = int(np.argmin(d2))
        p_c = sp_pts[idx]
        if is_open_loop:
            p_prev = sp_pts[max(0, idx - 2)]
            p_next = sp_pts[min(n - 1, idx + 2)]
        else:
            p_prev = sp_pts[(idx - 2) % n]
            p_next = sp_pts[(idx + 2) % n]
        tx = p_next[0] - p_prev[0]
        tz = p_next[2] - p_prev[2]
        tlen = math.hypot(tx, tz) or 1.0
        sp_yaw = math.degrees(math.atan2(-tx, -tz))
        # Left normal in Y-up RH
        lx, lz = tz / tlen, -tx / tlen
        dx = gp[0] - p_c[0]
        dz = gp[2] - p_c[2]
        lat = dx * lx + dz * lz
        idx_w = min(n - 1, idx + 2) if (is_open_loop and idx < 2 and float(sp_lw[idx]) <= 2.1 and float(sp_rw[idx]) <= 2.1) else idx
        lw = float(sp_lw[idx_w])
        rw = float(sp_rw[idx_w])
        if gi == 0:
            # Player P0 slot: stay near the TRUE road centerline so asymmetric narrow touge roads
            # (e.g. st_simingtk_lyz_down lw=6.25, rw=2.65) don't launch on the right cliff edge!
            road_center_lat = 0.5 * (lw - rw) if (abs(lw - rw) > 2.2 and (lw + rw) >= 7.0 and min(lw, rw) < 3.4) else 0.0
            cap = max(0.35, min(1.5, 0.25 * min(lw, rw)))
            max_l = min(road_center_lat + cap, max(0.35, lw - min_wall_margin))
            max_r_neg = max(road_center_lat - cap, -(max(0.35, rw - min_wall_margin)))
            if lat > max_l or lat < max_r_neg:
                clamped_lat = max(max_r_neg, min(max_l, lat))
                delta = clamped_lat - lat
                out_pos.append(np.array([gp[0] + lx * delta, gp[1], gp[2] + lz * delta], dtype=np.float64))
            else:
                out_pos.append(gp.copy())
        else:
            max_l = min(max(0.4, lw - min_wall_margin), max(0.4, 0.55 * lw))
            max_r = min(max(0.4, rw - min_wall_margin), max(0.4, 0.55 * rw))
            if lat > max_l or lat < -max_r:
                clamped_lat = max(-max_r, min(max_l, lat))
                delta = clamped_lat - lat
                out_pos.append(np.array([gp[0] + lx * delta, gp[1], gp[2] + lz * delta], dtype=np.float64))
            else:
                out_pos.append(gp.copy())

        raw_yaw = grid_yaws[gi] if gi < len(grid_yaws) else float("nan")
        if math.isnan(raw_yaw):
            out_yaws.append(sp_yaw)
        else:
            ang_diff = abs(((raw_yaw - sp_yaw + 180.0) % 360.0) - 180.0)
            out_yaws.append(sp_yaw if ang_diff > 12.0 else raw_yaw)
    return out_pos, out_yaws


def decrypt_track_kn5s(
    track_dir: pathlib.Path,
    kn5_specs: list[tuple[pathlib.Path, np.ndarray]],
    output_root: pathlib.Path,
    log=print,
    allow_partial: bool = False,
    salt: str | None = None,
    approximate_geometry: bool = False,
) -> list[tuple[pathlib.Path, np.ndarray]]:
    """Replace CSP-protected KN5s with decrypted plain copies.

    A track is many KN5 files (road, walls, scenery) and each of them can be
    protected: until the sidecar is applied the body carries perturbed
    vertices, mirrored normals and placeholder textures. The decrypted copies
    live in <output_root>/.csp_decrypt/<track>/ so the original folder keeps
    providing models.ini, ai/ and the rest of the track metadata.
    """
    cache = pathlib.Path(output_root) / ".csp_decrypt" / track_dir.name
    if approximate_geometry:
        # the reconstructed model must not be served to a strict run
        cache = cache.with_name(cache.name + "_approx")
    out_specs: list[tuple[pathlib.Path, np.ndarray]] = []
    protected = 0
    failures: list[tuple[str, str]] = []
    for kp, off in kn5_specs:
        if ac_kn5_csp.detect_envelope_file(kp) is None:
            out_specs.append((kp, off))
            continue
        protected += 1
        report, reused = ac_kn5_csp.decrypt_kn5_cached(
            kp, out_dir=cache, salt=salt, approximate_geometry=approximate_geometry)
        if not report.rebuilt_kn5:
            reason = "; ".join(report.notes) or "unknown error"
            failures.append((kp.name, reason))
            log(f"[CSP] {kp.name}: 解密失败 -> {reason}")
            continue
        log(f"[CSP] {kp.name}: enc_version={report.enc_version} | "
            f"贴图 {report.textures_recovered}/{report.textures_in_sidecar} | "
            f"网格 {report.meshes_patched}/{report.meshes_in_body} | "
            f"残差 {report.residual_max_dev:.2e}"
            + (" | 几何为统计重建（非解密）" if report.geometry_approximate else "")
            + ("（复用缓存）" if reused else ""))
        out_specs.append((pathlib.Path(report.rebuilt_kn5), off))
    if protected:
        log(f"[CSP] 赛道模型解密：{protected - len(failures)}/{protected} 个受保护 KN5 "
            f"已还原为普通 KN5 -> {cache}")
    if failures:
        detail = "; ".join(f"{name}: {reason}" for name, reason in failures)
        if not allow_partial:
            raise RuntimeError(
                f"CSP 解密失败（{len(failures)}/{protected} 个受保护 KN5 未能还原）: {detail}"
                "  —— 若接受缺失这些模型，加 --allow-partial-track 产出残缺赛道。")
        log(f"[CSP] 警告：{len(failures)} 个受保护 KN5 未能解密，赛道将缺少这些部分: "
            + ", ".join(name for name, _ in failures))
    return out_specs


def load_texture_overrides(path: pathlib.Path | None) -> dict[str, pathlib.Path]:
    """Map texture names to external image files.

    Accepts a TSV index ("<name>\t<relative path>", the shape CSP's runtime
    capture writes next to a captured track) or a directory whose files are
    named after the texture they replace. Used for models whose protected
    texture payloads cannot be decrypted offline.
    """
    out: dict[str, pathlib.Path] = {}
    if path is None:
        return out
    path = pathlib.Path(path)
    if path.is_file() and path.suffix.lower() in (".tsv", ".txt", ".csv"):
        base = path.parent
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if not line.strip():
                continue
            parts = line.replace(",", "\t").split("\t")
            if len(parts) < 2:
                continue
            name, rel = parts[0].strip(), parts[1].strip()
            if not name or not rel:
                continue
            target = pathlib.Path(rel)
            target = target if target.is_absolute() else (base / target)
            if target.is_file():
                out[name.lower()] = target
        return out
    if path.is_dir():
        for p in sorted(path.rglob("*")):
            if p.is_file() and p.suffix.lower() in (".dds", ".png", ".jpg", ".jpeg", ".tga", ".bmp"):
                out[p.name.lower()] = p
    return out


def convert_ac_track(
    source_path: pathlib.Path,
    output_root: pathlib.Path,
    donor: str = DEFAULT_DONOR_TRACK,
    layout: str | None = None,
    mod_id: str | None = None,
    max_tex_dim: int = 1024,
    max_total_verts: int = 520000,
    tile_size_m: float = 250.0,
    texconv_path: pathlib.Path | None = None,
    texture_overrides: pathlib.Path | None = None,
    allow_missing_textures: bool = False,
    allow_partial_models: bool = False,
    salt: str | None = None,
    approximate_geometry: bool = False,
    progress_cb=None,
) -> dict[str, Any]:
    """Convert an Assetto Corsa track mod into a complete RR3 Switch track mod package."""
    def log(msg: str) -> None:
        if progress_cb:
            progress_cb(msg)
        else:
            print(msg)

    if donor not in DONOR_TRACK_PRESETS:
        raise ValueError(f"Unsupported track donor {donor!r}. Available: {list(DONOR_TRACK_PRESETS.keys())}")
    preset = DONOR_TRACK_PRESETS[donor]
    donor_folder = preset["folder"]
    donor_var = preset["variation"]
    donor_base = preset["base"]
    donor_evt = preset["evt_name"]

    src = pathlib.Path(source_path).resolve()
    if src.is_file() and src.suffix.lower() == ".kn5":
        track_dir = src.parent
        chosen_layout = ""
        kn5_specs = [(src, np.zeros(3, dtype=np.float64))]
    elif src.is_dir():
        track_dir = src
        avail_layouts = discover_ac_track_layouts(track_dir)
        if layout is not None:
            chosen_layout = layout
        elif avail_layouts:
            chosen_layout = avail_layouts[0]
        else:
            chosen_layout = ""
        kn5_specs = _load_layout_kn5_specs(track_dir, chosen_layout)
        if not kn5_specs:
            raise FileNotFoundError(f"No .kn5 files found in AC track folder: {track_dir}")
    else:
        raise FileNotFoundError(f"AC track source not found: {src}")

    # UI metadata
    ui_cands = [
        track_dir / "ui" / chosen_layout / "ui_track.json" if chosen_layout else track_dir / "ui" / "ui_track.json",
        track_dir / "ui" / "ui_track.json",
    ]
    ui_meta: dict[str, Any] = {}
    for uc in ui_cands:
        if uc.is_file():
            ui_meta = ac_kn5.read_ui_json(uc)
            if ui_meta:
                break

    display_name = str(ui_meta.get("name") or (f"{track_dir.name} ({chosen_layout})" if chosen_layout else track_dir.name))
    base_id_name = f"{track_dir.name}_{chosen_layout}" if chosen_layout else track_dir.name
    final_mod_id = sanitize_mod_id(mod_id or base_id_name)

    # Drop giant distant background *_far.kn5 on multi-gigabyte photogrammetry tracks
    # (e.g. GCIC 2.5GB) while ALWAYS retaining *_near.kn5 (terrain, grandstands, walls, trees!).
    if len(kn5_specs) > 1:
        total_kn5_bytes = sum(kp.stat().st_size for kp, _ in kn5_specs if kp.is_file())
        if total_kn5_bytes > 1_000_000_000:
            non_far = [(kp, off) for kp, off in kn5_specs if "_far" not in kp.stem.lower()]
            if non_far:
                log(f"[AC->RR3 Track] Large multi-KN5 track ({total_kn5_bytes / 1e9:.2f} GB): skipping distant *_far.kn5 ({len(kn5_specs) - len(non_far)} file(s)), keeping *_near.kn5 for terrain & grandstands.")
                kn5_specs = non_far

    kn5_specs = decrypt_track_kn5s(track_dir, kn5_specs, output_root, log,
                                   allow_partial=allow_partial_models, salt=salt,
                                   approximate_geometry=approximate_geometry)

    if texture_overrides is None:
        auto_index = track_dir / "csp_texture_overrides.tsv"
        if auto_index.is_file():
            texture_overrides = auto_index
            log(f"[CSP] using the track folder texture override index: {auto_index}")

    log(f"[AC->RR3 Track] Parsing {len(kn5_specs)} KN5 file(s) for {display_name} (layout={chosen_layout or 'default'})...")
    tc = texconv_path or m3g.find_texconv()

    kn5_files: list[tuple[ac_kn5.Kn5File, np.ndarray]] = []
    all_textures: dict[str, bytes] = {}
    all_dummies: list[ac_kn5.Kn5DummyNode] = []
    multi_kn5 = len(kn5_specs) > 1
    for kf_idx, (kp, off) in enumerate(kn5_specs):
        kf = ac_kn5.parse_kn5(kp, load_textures=True)
        kn5_files.append((kf, off))
        for tn, tx in kf.textures.items():
            if not tx.data:
                continue
            key = tn.lower()
            if multi_kn5:
                all_textures[f"k{kf_idx}:{key}"] = tx.data
            if key not in all_textures:
                all_textures[key] = tx.data
        for d in kf.dummies:
            if np.any(off != 0.0):
                d_copy = ac_kn5.Kn5DummyNode(d.name, d.parent_path, d.active, d.world_matrix.copy())
                d_copy.world_matrix[3, :3] += off
                all_dummies.append(d_copy)
            else:
                all_dummies.append(d)

    # External textures (runtime capture or author-supplied) replace the
    # placeholders a protected model carries when its payload stays encrypted.
    overrides = load_texture_overrides(texture_overrides)
    if overrides:
        replaced = 0
        for name_l, src in overrides.items():
            keys = [name_l] + [k for k in all_textures if k.endswith(f":{name_l}")]
            for key in keys:
                cur = all_textures.get(key)
                if cur is None or (len(cur) == 70 and cur.startswith(b"\x89PNG")):
                    try:
                        all_textures[key] = src.read_bytes()
                        replaced += 1
                    except OSError:
                        pass
        log(f"[CSP] texture overrides: {replaced} placeholder texture(s) replaced "
            f"from {texture_overrides}")

    # Every texture a material points at must be a real image: a 70 byte PNG
    # stub is what a protected model carries until its payload is decrypted.
    def _is_stub(payload: bytes) -> bool:
        return len(payload) == 70 and payload.startswith(b"\x89PNG")

    referenced: set[str] = set()
    for kf, _ in kn5_files:
        for mat in kf.materials:
            for tn in (mat.textures or {}).values():
                if tn:
                    referenced.add(str(tn).lower())
    missing_tex = sorted(
        name_l for name_l in referenced
        if any(_is_stub(all_textures[k]) for k in all_textures
               if k == name_l or k.endswith(f":{name_l}")))
    if missing_tex and not allow_missing_textures:
        raise RuntimeError(
            f"{len(missing_tex)} texture(s) are still placeholders and cannot be "
            f"decrypted offline: " + ", ".join(missing_tex[:12])
            + (" ..." if len(missing_tex) > 12 else "")
            + " | supply them with --texture-override <index.tsv|dir>, or pass "
              "--allow-missing-textures to convert with placeholder surfaces")
    if missing_tex:
        log(f"[CSP] WARNING: {len(missing_tex)} texture(s) stay placeholders: "
            + ", ".join(missing_tex[:12]) + (" ..." if len(missing_tex) > 12 else ""))

    # Load fast_lane.ai & surfaces.ini
    ai_cands = []
    if chosen_layout:
        ai_cands.append(track_dir / chosen_layout / "ai" / "fast_lane.ai")
    ai_cands.append(track_dir / "ai" / "fast_lane.ai")
    ai_cands.extend(sorted(track_dir.glob("*/ai/fast_lane.ai")))
    ai_spline: ac_kn5.AcAiSpline | None = None
    for acp in ai_cands:
        if acp.is_file():
            ai_spline = ac_kn5.parse_fast_lane_ai(acp)
            if ai_spline is not None:
                break

    # Trim closed-loop fast_lane.ai overshoot tails (e.g. fukuoka_wmmt5 records 66 extra pts / 103m past start line,
    # causing dist(p[-1],p[0])=103m > 80m to falsely trigger is_open_loop=True and create a reversed zigzag tail!).
    if ai_spline is not None and len(ai_spline.points) >= 200:
        _ap = ai_spline.points
        _d_end = float(np.linalg.norm(_ap[-1, [0, 2]] - _ap[0, [0, 2]]))
        if _d_end > 45.0:
            _win = min(2500, len(_ap) // 4)
            _tail = _ap[-_win:]
            _d_to_0 = np.hypot(_tail[:, 0] - _ap[0, 0], _tail[:, 2] - _ap[0, 2])
            _rel_i = int(np.argmin(_d_to_0))
            _bi = len(_ap) - _win + _rel_i
            if float(_d_to_0[_rel_i]) < 18.0 and _bi >= 120 and _bi < len(_ap) - 4:
                _t0 = _ap[min(5, len(_ap) - 1)] - _ap[0]
                _tb = _ap[_bi] - _ap[max(0, _bi - 5)]
                _l0 = float(np.linalg.norm(_t0[[0, 2]]))
                _lb = float(np.linalg.norm(_tb[[0, 2]]))
                if _l0 > 1e-3 and _lb > 1e-3:
                    _dot = float((_t0[0] * _tb[0] + _t0[2] * _tb[2]) / (_l0 * _lb))
                    if _dot > 0.70:
                        log(f"[AC->RR3 Track] Trimmed closed-loop fast_lane.ai overshoot tail: {len(_ap)} -> {_bi} pts (gap {_d_end:.1f}m -> {float(_d_to_0[_rel_i]):.2f}m, dot={_dot:.3f}).")
                        ai_spline = ac_kn5.AcAiSpline(
                            points=_ap[:_bi].copy(),
                            lengths=ai_spline.lengths[:_bi].copy(),
                            left_widths=ai_spline.left_widths[:_bi].copy(),
                            right_widths=ai_spline.right_widths[:_bi].copy(),
                        )

    # Guard against tracks whose fast_lane.ai is a bogus dummy loop buried far off/under the actual road geometry
    # (e.g. mountainstesttrack: fast_lane.ai is a 196m loop at y=66m, 494m below the real y=1143m mountain road!).
    if ai_spline is not None and len(ai_spline.points) >= 4:
        _road_probe_pts = []
        for _kf_p, _off_p in kn5_files:
            for _nm_p in _kf_p.meshes:
                _un = _nm_p.name.upper()
                if any(k in _un for k in ("ROAD", "ASPHALT", "TRACK", "TARMAC")) and len(_nm_p.positions) >= 3:
                    _pw = _nm_p.positions[::max(1, len(_nm_p.positions) // 64)] @ _nm_p.world_matrix[:3, :3].T + _nm_p.world_matrix[3, :3] + _off_p
                    _road_probe_pts.append(_pw.astype(np.float64))
        if _road_probe_pts:
            _rp_all = np.vstack(_road_probe_pts)
            _sp_sub = ai_spline.points[::max(1, len(ai_spline.points) // 32)]
            _min_d = float(np.min(np.linalg.norm(_rp_all[:, None, :] - _sp_sub[None, :, :], axis=2)))
            if _min_d > 80.0:
                log(f"[AC->RR3 Track] Discarded bogus fast_lane.ai (min dist to road={_min_d:.1f}m > 80m); synthesizing spline from road meshes.")
                ai_spline = None

    surface_rules = _parse_surface_rules(track_dir, chosen_layout)

    # Compute centering shift: center XZ around spline bounds and anchor Y at the START elevation
    # (AC_START_0 if present, else spline start) so downhill mountain stages (e.g. st_simingtk_lyz_down,
    # starting at +526m summit) spawn at Y~0m instead of +526m where RR3's spawn/physics init stalls!
    start_dummies = sorted(
        [
            (int(m.group(1)), d.world_pos)
            for d in all_dummies
            for m in (re.match(r"^AC_START_(\d+)$", d.name.upper()),)
            if m
        ],
        key=lambda pair: pair[0],
    )
    if ai_spline is not None and len(ai_spline.points) >= 4:
        cx = float(0.5 * (ai_spline.points[:, 0].min() + ai_spline.points[:, 0].max()))
        cz = float(0.5 * (ai_spline.points[:, 2].min() + ai_spline.points[:, 2].max()))
        cy = float(ai_spline.points[0, 1])
        # Only anchor cy to AC_START_0 if AC_START_0 actually lies on the AI road spline (within 25m XZ & 6m Y)!
        # Prevents bogus sky/off-map AC_START_0 dummies (e.g. mountainstesttrack +1068m high, hakone +13.2m overpass!)
        # from shifting the entire track 1km underground!
        if start_dummies:
            s0p = start_dummies[0][1]
            d2_s0 = (ai_spline.points[:, 0] - s0p[0]) ** 2 + (ai_spline.points[:, 2] - s0p[2]) ** 2
            ni_s0 = int(np.argmin(d2_s0))
            if float(d2_s0[ni_s0]) <= 25.0 * 25.0 and abs(float(s0p[1] - ai_spline.points[ni_s0, 1])) <= 6.0:
                cy = float(s0p[1])
        center_shift = np.array([cx, cy, cz], dtype=np.float64)
    elif start_dummies:
        dp = np.vstack([p for _, p in start_dummies])
        center_shift = np.array([float(dp[:, 0].mean()), float(dp[0, 1]), float(dp[:, 2].mean())], dtype=np.float64)
    else:
        # Fallback for tracks without fast_lane.ai or AC_START_* (e.g. guangzhou_gic with AC_PIT_0*):
        # center around AC_PIT_* dummies so coordinates stay near origin!
        pit_dummies = [d.world_pos for d in all_dummies if d.name.upper().startswith("AC_PIT_")]
        if pit_dummies:
            pp = np.vstack(pit_dummies)
            center_shift = np.array([float(pp[:, 0].mean()), float(pp[0, 1]), float(pp[:, 2].mean())], dtype=np.float64)
        else:
            center_shift = np.zeros(3, dtype=np.float64)

    # Extract start grid & finish line
    grid_pos, grid_yaws, start_fwd, time0_mid = _extract_start_grid_dummies(all_dummies, center_shift)

    # Extract physics collision meshes AND visual grouped buckets
    log("[AC->RR3 Track] Extracting visual geometry & physics collision surfaces...")
    phys_verts_list: list[np.ndarray] = []
    phys_tris_list: list[np.ndarray] = []
    phys_flags_list: list[np.ndarray] = []
    phys_mesh_names: list[str] = []
    phys_v_off = 0
    wall_phys_pts_list: list[np.ndarray] = []
    wall_vis_pts_list: list[np.ndarray] = []
    vis_ground_v_list: list[np.ndarray] = []
    vis_ground_t_list: list[np.ndarray] = []
    vis_ground_v_off = 0

    # Group visual sub-meshes by (tex_key, mat_index, alpha_blend, double_sided, tile_x, tile_z)
    vis_groups: dict[tuple[str, int, bool, bool, int, int], list[tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]]] = {}
    vis_prefix_by_mat = {0: "arc_ac", 1: "arc_ac", 2: "org_ac", 3: "arc_ac"}
    used_tex_keys: dict[str, tuple[int, bool]] = {}  # tex_key -> (ext_idx, needs_alpha_dxt5)
    tex_source_map: dict[str, tuple[str, float]] = {}  # tex_key -> (raw_tex_key, ac_exposure_gain)
    composite_tex_cache: dict[str, Image.Image] = {}  # pre-composited ksMultilayer / ksGrass images
    composite_uv_scale: dict[str, float] = {}  # optional real-world UV tiling multiplier for macro-UV road asphalt
    highres_tex_keys: set[str] = set()  # road/terrain composite textures encoded up to 1024px
    fallback_colors: dict[str, tuple[int, int, int, int]] = {}
    decoded_raw_cache: dict[str, Image.Image] = {}

    def _resolve_tex_key(kf_idx: int, tname: str) -> str:
        if not tname:
            return ""
        kl = tname.lower()
        if multi_kn5:
            ns = f"k{kf_idx}:{kl}"
            if ns in all_textures:
                return ns
        return kl if kl in all_textures else ""

    def _decode_raw_tex(tkey_l: str) -> Image.Image | None:
        if not tkey_l or tkey_l not in all_textures:
            return None
        if tkey_l not in decoded_raw_cache:
            if len(decoded_raw_cache) >= 16:
                decoded_raw_cache.clear()
            decoded_raw_cache[tkey_l] = m3g.decode_image_bytes(
                all_textures[tkey_l], filename_hint=tkey_l.split(":", 1)[-1], texconv_path=tc
            )
        return decoded_raw_cache[tkey_l]

    def _is_null_or_stub_tex(tkey_l: str) -> bool:
        if not tkey_l or tkey_l not in all_textures:
            return True
        bare = tkey_l.split(":", 1)[-1]
        if bare in ("null.dds", "null.png", "empty.dds", "nullb.dds", "null_b.dds"):
            return True
        raw_b = all_textures[tkey_l]
        return len(raw_b) == 70 and raw_b.startswith(b"\x89PNG")

    def _is_normal_or_map_tex_name(tkey_l: str) -> bool:
        bare = tkey_l.split(":", 1)[-1].lower()
        return bool(
            re.search(r"(?:^|[_\-\.])(nm\d*|nrm\d*|norm\d*|normal\d*|map\d*|maps\d*)(?:[_\-\.]|$)", bare)
            or bare.startswith("flat_nm")
            or bare.startswith("nrm-")
        )

    def _tile_detail_to(im: Image.Image, target_w: int, target_h: int, rep: int) -> np.ndarray:
        """Tile a detail texture rep x rep cleanly into (target_h, target_w, 3) float32 [0..1]."""
        r = max(1, min(8, int(rep)))
        cw = max(8, target_w // r)
        ch = max(8, target_h // r)
        tile = np.asarray(im.convert("RGB").resize((cw, ch), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
        tiled = np.tile(tile, (r + 1, r + 1, 1))[:target_h, :target_w, :]
        return tiled

    def _composite_multilayer_material(
        mat: ac_kn5.Kn5Material,
        kf_idx: int = 0,
        mesh_uvm: float = 0.0,
        is_road_mat: bool = False,
        mesh_span: float = 0.0,
        mat_total_verts: int = 0,
        mat_idx: int = 1,
    ) -> tuple[str, Image.Image, float] | None:
        """Bake AC ksMultilayer / ksMultilayer_fresnel_nm / ksMultilayer_objsp into a realistic RR3 RGB texture.

        CRITICAL: Always resizes txMask via m3g.resize_rgba_unpremultiplied() so Pillow's RGBA premultiply
        NEVER wipes R/G/B channels to (0,0,0) when Alpha (txDetailA weight) is 0 (fixed 484 materials across 51 tracks!).
        """
        sh_l = mat.shader.lower()
        diff_n = _resolve_tex_key(kf_idx, mat.textures.get("txDiffuse") or "")
        mask_n = _resolve_tex_key(kf_idx, mat.textures.get("txMask") or "")
        det_names = {ch: _resolve_tex_key(kf_idx, mat.textures.get(f"txDetail{ch}") or "") for ch in ("R", "G", "B", "A")}
        valid_dets = {
            ch: tn for ch, tn in det_names.items()
            if (not _is_null_or_stub_tex(tn)) and (not _is_normal_or_map_tex_name(tn))
        }
        if not valid_dets:
            return None

        is_objsp = "objsp" in sh_l
        # Bucket mesh_uvm cleanly so identical materials on road segments share one crisp composite texture!
        # Detect truly giant multi-km background terrain (> 1200 m/tile, i.e. mesh_uvm < 0.00083, OR
        # mesh_span > 1200 m with mesh_uvm < 0.004, e.g. LA Canyons 33km / Wicklow 10km / Holjes outer 8.9km)
        # and synthesize a crisp planar-projected detail tile.
        # Spatially-varied trackside satellite grounds (< 1200m, e.g. Kouvola 414m, Holjes 552m) MUST keep
        # their authentic grass-vs-dirt spatial UVs and upgrade to crisp 1024px + high-pass detail relief!
        _ml_combo_l = f"{mat.name} {diff_n}".lower()
        is_natural_terrain_mat = (mat_idx == 1) or (
            mat_idx == 3
            and any(
                k in _ml_combo_l
                for k in (
                    "grass", "grs", "terra", "terrain", "dirt", "gravel", "sand", "turf",
                    "soil", "meadow", "field", "bank", "hill", "ground", "earth", "mud", "lawn",
                )
            )
            and not any(k in _ml_combo_l for k in ("armco", "wall_", "conc", "vehic", "car", "tso", "build", "house", "roof", "fence", "sign"))
        )
        is_macro_terrain = (
            (not is_objsp)
            and (0.0 < mesh_uvm < 0.004)
            and ((mesh_uvm < 0.00083) or (mesh_span > 1200.0))
            and ((not is_road_mat) or mat.name.lower() == "background")
        )
        is_spatial_macro_uvm = (
            (not is_objsp)
            and (not is_macro_terrain)
            and (not is_road_mat)
            and is_natural_terrain_mat
            and (0.00083 <= mesh_uvm < 0.025)
        )
        is_hero_bank_uvm = (
            (not is_objsp)
            and (not is_macro_terrain)
            and (not is_road_mat)
            and is_natural_terrain_mat
            and (not is_spatial_macro_uvm)
            and (0.0 < mesh_uvm < 0.14)
            and (mat_total_verts >= 2000)
        )
        uvm_bucket = (
            "macro" if is_macro_terrain
            else ("sat1k" if is_spatial_macro_uvm else ("bank1k" if is_hero_bank_uvm else ("hi" if mesh_uvm <= 0.0 or mesh_uvm >= 0.18 else ("mid" if mesh_uvm >= 0.06 else "low"))))
        )
        sig = f"__ml_{sh_l}_{int(is_road_mat)}_{uvm_bucket}_{diff_n}_{mask_n}_{'_'.join(f'{k}:{v}' for k, v in sorted(valid_dets.items()))}"
        if sig in composite_tex_cache:
            return sig, composite_tex_cache[sig], composite_uv_scale.get(sig, 1.0)

        diff_im = _decode_raw_tex(diff_n) if not _is_null_or_stub_tex(diff_n) else None
        mask_im = _decode_raw_tex(mask_n) if not _is_null_or_stub_tex(mask_n) else None

        is_objsp = "objsp" in sh_l
        magic_p = mat.properties.get("magicMult")
        magic_mult = float(magic_p[0]) if magic_p is not None else 1.0
        magic_mult = max(0.65, min(2.50, magic_mult if magic_mult > 0.05 else 1.0))

        # Quick check on mask spatial variance across ALL 4 channels (R,G,B,A) using UNPREMULTIPLIED resize!
        mask_varying = False
        if mask_im is not None:
            m_probe = np.asarray(
                m3g.resize_rgba_unpremultiplied(mask_im, (128, 128), Image.Resampling.BILINEAR),
                dtype=np.float32,
            ) / 255.0
            mask_varying = float(m_probe[:, :, :4].std(axis=(0, 1)).max()) > 0.032

        # Upgrade uniform-mask road asphalt AND spatially-varied trackside satellite ground / hero grass-bank
        # composites (source >= 1024px) to crisp 1024px (1-3 textures per track, zero VRAM bloat!).
        diff_l_name = diff_n.split(":", 1)[-1].lower() if diff_n else ""
        mat_l_name = mat.name.lower()
        has_painted_markings = any(
            k in diff_l_name or k in mat_l_name
            for k in (
                "whiteline", "white_line", "yellowline", "yellow_line", "stripe", "dashed",
                "zebra", "crosswalk", "white", "yellow", "grid", "start", "pit", "mark",
                "logo", "text", "paint", "turf", "astro", "green", "red", "blue",
            )
        )
        # Never treat plain seamless asphalt named ROADLINE (e.g. st_zhejiang asph-new2.dds) as painted markings!
        diff_aspect = (max(diff_im.size) / max(1, min(diff_im.size))) if diff_im is not None else 1.0
        has_hd_diff = (diff_im is not None) and (max(diff_im.size) >= 1024)
        is_hi_detail_terrain = (is_spatial_macro_uvm or is_hero_bank_uvm) and has_hd_diff
        want_1k = (is_road_mat and not mask_varying and not has_painted_markings) or is_hi_detail_terrain
        res = 1024 if want_1k else min(512, max(256, max_tex_dim))
        mask_arr = (
            np.asarray(
                m3g.resize_rgba_unpremultiplied(mask_im, (res, res), Image.Resampling.BILINEAR),
                dtype=np.float32,
            ) / 255.0
            if mask_im is not None
            else None
        )

        uv_boost = 1.0

        if is_macro_terrain:
            # Ultra-macro world-spanning ksMultilayer terrain (e.g. LA Canyons terrain_01 spanning 33km in 0..1 UV,
            # or Wicklow 1GRASS4 Background spanning 10km with White01.dds in R and Grass01.dds in G!):
            # Blend real non-white txDetailR/G/B/A dirt/rock/grass tiles into a rich crisp 512px seamless texture
            # tinted by the natural palette from txDiffuse, and trigger world-space planar UV projection!
            non_white_dets = {
                ch: tn for ch, tn in valid_dets.items()
                if "white" not in tn.split(":", 1)[-1].lower()
            }
            use_dets = non_white_dets if non_white_dets else valid_dets
            w_ch = {"R": 0.45, "G": 0.35, "B": 0.20, "A": 0.25}
            if mask_arr is not None:
                m_means = [float(mask_arr[:, :, i].mean()) for i in range(4)]
                ms = sum(m_means[i] for i, ch in enumerate(("R", "G", "B", "A")) if ch in use_dets)
                if ms > 0.05:
                    for i, ch in enumerate(("R", "G", "B", "A")):
                        w_ch[ch] = (m_means[i] / ms) if ch in use_dets else 0.0
            accum = np.zeros((res, res, 3), dtype=np.float32)
            wsum = 0.0
            for ch in ("R", "G", "B", "A"):
                if ch not in use_dets:
                    continue
                dim = _decode_raw_tex(use_dets[ch])
                if dim is None:
                    continue
                rep_m = 2 if ch == "R" else (3 if ch == "G" else 2)
                tile_rgb = _tile_detail_to(dim, res, res, rep_m)
                accum += tile_rgb * w_ch[ch]
                wsum += w_ch[ch]
            if wsum > 0.05:
                det_blend = accum / wsum
            else:
                fb_im = _decode_raw_tex(next(iter(use_dets.values())))
                det_blend = _tile_detail_to(fb_im, res, res, 2) if fb_im is not None else np.full((res, res, 3), 0.28, dtype=np.float32)
            # Modulate gently with natural terrain tint from txDiffuse mean (never washed-out pastel white/mint!)
            if diff_im is not None:
                d_mean_rgb = np.asarray(diff_im.convert("RGB").resize((32, 32), Image.Resampling.BILINEAR), dtype=np.float32).mean(axis=(0, 1)) / 255.0
                d_l = float(d_mean_rgb[0] * 0.299 + d_mean_rgb[1] * 0.587 + d_mean_rgb[2] * 0.114)
                tint = np.clip(d_mean_rgb / max(d_l, 0.15), 0.78, 1.24)
                final_rgb = det_blend * tint[None, None, :]
            else:
                final_rgb = det_blend
            cur_l = float(final_rgb.mean())
            if cur_l > 0.30:
                final_rgb = final_rgb * (0.26 / cur_l)
            elif 0.02 < cur_l < 0.18:
                final_rgb = final_rgb * (0.24 / cur_l)
            out_im = Image.fromarray(np.clip(np.rint(final_rgb * 255.0), 0, 255).astype(np.uint8), mode="RGB")
            composite_tex_cache[sig] = out_im
            composite_uv_scale[sig] = -0.055  # Negative sentinel -> world-space planar UVs (18m/tile)
            return sig, out_im, -0.055

        if mask_varying and mask_arr is not None:
            # Case 1: Spatially varying macro splat map (grass/cliffs/sand/road lines/ksMultilayer_objsp buildings!)
            accum = np.zeros((res, res, 3), dtype=np.float32)
            wsum = np.zeros((res, res, 1), dtype=np.float32)
            ch_idx = {"R": 0, "G": 1, "B": 2, "A": 3}
            # Compute realistic detail tiling repeat from actual world-space uv/m (never 13m-wide grass blades!)
            if is_spatial_macro_uvm and res >= 1024:
                base_uvm_rep = 16
            elif is_hero_bank_uvm and res >= 1024:
                base_uvm_rep = max(10, min(16, int(round(1.0 / max(mesh_uvm, 0.065)))))
            else:
                base_uvm_rep = 4 if (mesh_uvm <= 0.0 or mesh_uvm >= 0.10) else max(6, min(12, int(round(0.24 / max(mesh_uvm, 0.015)))))
            for ch, tn in valid_dets.items():
                dim = _decode_raw_tex(tn)
                if dim is None:
                    continue
                w = mask_arr[:, :, ch_idx[ch] : ch_idx[ch] + 1]
                if ch == "A" and float(w.mean()) < 0.02:
                    continue
                mprop = mat.properties.get(f"mult{ch}")
                mv = float(mprop[0]) if mprop is not None else 0.0
                if is_objsp:
                    rep = 4 if mv <= 0.05 else max(2, min(6, int(round(mv * 3.0))))
                else:
                    mv_rep = 4 if mv <= 0.05 else max(3, min(8, int(round(mv * 4.0))))
                    rep = max(mv_rep, base_uvm_rep)
                det_rgb = _tile_detail_to(dim, res, res, rep)
                accum += w * det_rgb
                wsum += w

            # Pick fallback detail cleanly from primary RGB channel (never tarmac A for grass!)
            fb_ch = "R" if "R" in valid_dets else ("G" if "G" in valid_dets else next(iter(valid_dets.keys())))
            first_det_im = _decode_raw_tex(valid_dets[fb_ch])
            fallback_det = _tile_detail_to(first_det_im, res, res, base_uvm_rep) if first_det_im is not None else np.full((res, res, 3), 0.5, dtype=np.float32)
            det_blend = np.where(wsum > 0.04, accum / np.maximum(wsum, 0.04), fallback_det)
        else:
            # Case 2: Uniform/solid mask (e.g. red.dds / asph-mask5.dds on tiling racing asphalt!)
            dom_ch = "R"
            if mask_arr is not None:
                c_means = [float(mask_arr[:, :, i].mean()) for i in range(4)]
                avail = [(c_means[i], ch) for i, ch in enumerate(("R", "G", "B", "A")) if ch in valid_dets]
                # For grass/terrain, never let an A-channel asphalt override R/G grass if RGB has weight!
                if not is_road_mat and any(c > 0.04 for c, ch in avail if ch in ("R", "G", "B")):
                    rgb_avail = [(c, ch) for c, ch in avail if ch in ("R", "G", "B")]
                    dom_ch = max(rgb_avail)[1]
                elif avail and max(avail)[0] > 0.02:
                    dom_ch = max(avail)[1]
                elif "R" in valid_dets:
                    dom_ch = "R"
                else:
                    dom_ch = next(iter(valid_dets.keys()))
            elif "R" not in valid_dets:
                dom_ch = next(iter(valid_dets.keys()))
            dim = _decode_raw_tex(valid_dets[dom_ch])

            # Check whether this is a macro-UV seamless asphalt surface (e.g. uv/m = 0.015..0.12 = 8..67m/tile!)
            # Keep uv_boost <= 4x so even 16km mountain roads NEVER exceed int16 UV span > 15 (ZERO T-junction
            # edge cracks between road & stone curb!), while tiling txDetail 6x..8x inside 1024px for exact ~1.1m grain!
            # Skip UV boost on 1:4 rectangular road strips (e.g. st_zhejiang asph-new2.dds 1024x4096) so detail never aliases!
            if is_road_mat and not has_painted_markings and diff_aspect < 1.8 and 0.002 < mesh_uvm < 0.12 and diff_im is not None:
                d_probe = np.asarray(diff_im.convert("RGB").resize((128, 128), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
                d_chroma = float(np.abs(d_probe.max(axis=2) - d_probe.min(axis=2)).mean())
                d_std = float(d_probe.std())
                if d_chroma < 0.06 and d_std < 0.14:
                    uv_boost = float(max(2, min(4, int(round(0.10 / mesh_uvm)))))

            eff_uvm = mesh_uvm * uv_boost if mesh_uvm > 0.0 else 0.18
            # Target ~1.0m per pebble detail repeat so asphalt grain NEVER stretches into boulders,
            # while capping repeat on high-aspect rectangular strips to prevent DXT1 moire shimmer!
            if is_road_mat and not has_painted_markings:
                det_rep = 3 if diff_aspect >= 2.0 else max(5, min(8, int(round(1.0 / max(eff_uvm, 0.12)))))
            elif is_spatial_macro_uvm and res >= 1024:
                # Spatially-varied satellite ground maps (40m..1200m/tile, e.g. Kouvola 414m, Holjes 552m):
                # tile crisp txDetail 16x across 1024px (64px/tile) to break up smooth-plastic macro ground!
                det_rep = 16
            elif is_hero_bank_uvm and res >= 1024:
                # Prominent trackside grass/dirt transition banks (7m..40m/tile, e.g. grs_drt_trans 12.3m):
                # tile detail at ~1.0m real-world grain (rep=10..14) instead of clamped 5x mush!
                det_rep = max(10, min(14, int(round(1.0 / max(eff_uvm, 0.075)))))
            else:
                det_rep = max(1, min(6, int(round(1.0 / max(eff_uvm, 0.20)))))
            det_blend = (
                _tile_detail_to(dim, res, res, det_rep)
                if dim is not None
                else np.full((res, res, 3), 0.5, dtype=np.float32)
            )

        # Combine with txDiffuse macro/AO map matching AC's multiplicative multilayer color pipeline
        if diff_im is not None:
            diff_rgb = np.asarray(diff_im.convert("RGB").resize((res, res), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
            diff_mean = float(diff_rgb.mean())
            diff_std = float(diff_rgb.std())
            diff_chroma = float(np.abs(diff_rgb.max(axis=2) - diff_rgb.min(axis=2)).mean())
            is_rock_or_stone = any(k in diff_l_name or k in mat_l_name for k in ("rock", "stone", "cliff", "yanshi", "mount", "brick", "wall", "gravel"))

            is_loose_or_conc_road = any(
                k in diff_l_name or k in mat_l_name
                for k in ("dirt", "gravel", "grvl", "sand", "mud", "clay", "snow", "ice", "earth", "terra", "soil", "conc", "cement", "cobbl", "stone", "brick")
            )

            if is_road_mat and not has_painted_markings and not is_loose_or_conc_road:
                # Calibrated fine-aggregate racing asphalt (for BOTH uniform & wear-masked roads like Tsukuba 1ROAD_asp!):
                # Desaturate pebble noise & apply gentle high-frequency micro-aggregate modulation (~36% contrast)
                # over txDiffuse so tarmac looks like real fine-grained charcoal racing asphalt (NEVER pitch-black mud!).
                det_luma = det_blend[:, :, 0] * 0.299 + det_blend[:, :, 1] * 0.587 + det_blend[:, :, 2] * 0.114
                dl_mean = float(det_luma.mean())
                dl_std = max(float(det_luma.std()), 1e-4)
                # Normalize wildly high-contrast AC pebble detail maps (std=0.24!) to realistic fine aggregate (~0.085 std)
                gain_norm = min(1.0, 0.095 / dl_std)
                det_mod = np.clip(1.0 + (det_luma - dl_mean) * gain_norm * 1.45, 0.68, 1.32)
                # Keep asphalt deep, realistic dark charcoal motorsport tarmac (~0.14..0.19 under RR3 noon sun,
                # eliminating pale washed-out grey roads while preserving rubbered racing-line contrast!).
                base_asph = diff_rgb
                if diff_mean > 0.20:
                    base_asph = diff_rgb * (0.165 / diff_mean)
                elif diff_mean < 0.10:
                    base_asph = diff_rgb * (0.135 / max(diff_mean, 0.04))
                # Subtly calm any brownish/bluish cast in macro diffuse while preserving racing-line rubber hue
                asph_l = base_asph[:, :, 0:1] * 0.299 + base_asph[:, :, 1:2] * 0.587 + base_asph[:, :, 2:3] * 0.114
                base_asph = 0.65 * base_asph + 0.35 * asph_l
                final_rgb = base_asph * det_mod[:, :, None]
            elif is_rock_or_stone and mask_varying and diff_std > 0.075:
                # Natural mountain cliff / stone wall (e.g. Siming YANSHIBI mount_rocks_mid.dds):
                # Preserve real stone/rock crags from txDiffuse & blend gentle moss/earth variation from det_blend
                # instead of multiplying dark PAT_TERRA over rock and destroying all stone texture!
                det_l = det_blend[:, :, 0:1] * 0.299 + det_blend[:, :, 1:2] * 0.587 + det_blend[:, :, 2:3] * 0.114
                det_relief = np.clip(0.84 + (det_l - float(det_l.mean())) * 0.90, 0.62, 1.18)
                final_rgb = np.clip(diff_rgb * det_relief * 0.72 + det_blend * 0.28, 0.0, 0.78)
            elif diff_mean > 0.80 and diff_chroma < 0.05:
                # Near-white flat macro diffuse (e.g. Imola grass_NEW.dds RGB=228, Nordschleife grass.dds RGB=223,
                # trrain_dif1.dds RGB=255): use real splatted detail colors directly, gently shaded by macro diffuse!
                norm_d = np.clip(diff_rgb / max(diff_mean, 0.25), 0.65, 1.15)
                final_rgb = det_blend * norm_d
            elif is_hi_detail_terrain and diff_mean <= 0.80:
                # v0.88.0: Spatially-varied trackside satellite ground maps & hero grass-bank transitions
                # (e.g. Kouvola terra_unwrapped 414m & grs_drt_trans 12.3m, Holjes terra_man 552m):
                # preserve exact spatial grass-vs-dirt boundaries from txDiffuse while baking crisp
                # high-pass organic txDetail relief (grad 1.5..6 -> >= 14+) directly into 1024x1024!
                det_l = det_blend[:, :, 0] * 0.299 + det_blend[:, :, 1] * 0.587 + det_blend[:, :, 2] * 0.114
                dl_m = float(det_l.mean())
                dl_s = max(float(det_l.std()), 0.032)
                det_relief = np.clip(1.0 + (det_l - dl_m) * (0.28 / dl_s), 0.54, 1.48)
                det_chr = np.clip(det_blend / np.maximum(det_l[:, :, None], 0.12), 0.78, 1.24)
                base_g = diff_rgb * (0.85 + 0.15 * det_chr)
                # Keep natural meadow grass & earthy soil rich (never washed-out pale tan under RR3 noon sun!)
                bg_m = float(base_g.mean())
                if bg_m > 0.36:
                    base_g = base_g * (0.34 / bg_m)
                elif 0.02 < bg_m < 0.15:
                    base_g = base_g * min(1.85, 0.17 / bg_m)
                final_rgb = np.clip(base_g * det_relief[:, :, None], 0.0, 0.74)
            elif is_objsp:
                # ksMultilayer_objsp buildings: txDiffuse is baked dark greyscale AO (mean ~0.2..0.4);
                # lift AO gently so architectural concrete/wood/brick details stay crisp & bright!
                ao = np.power(np.clip(diff_rgb / max(diff_mean, 0.22) * 0.72, 0.15, 1.25), 0.75)
                final_rgb = det_blend * ao
            else:
                # Standard AC ksMultilayer: txDiffuse * det_blend calibrated for RR3's noon sun LUT
                det_mean = float(det_blend.mean())
                eff_mult = max(0.85, min(1.85, magic_mult * 0.92))
                if diff_mean < 0.45:
                    scale = 1.45 * eff_mult
                    final_rgb = diff_rgb * det_blend * scale
                    if det_mean < 0.28:
                        final_rgb = 0.68 * final_rgb + 0.32 * (diff_rgb * 0.78)
                else:
                    scale = 1.20 * eff_mult
                    final_rgb = diff_rgb * det_blend * scale
                    cap_lum = min(0.56, max(diff_mean, det_mean) * 0.92)
                    cur_mean = float(final_rgb.mean())
                    if cur_mean > cap_lum and cur_mean > 1e-4:
                        final_rgb = final_rgb * (cap_lum / cur_mean)
                # Prevent dark GTS/CSP grass & gravel detail maps (e.g. Tsukuba 279.png mean=0.16!)
                # from crushing into pitch-black chocolate mud under RR3's noon lightmap!
                cur_mean_post = float(final_rgb.mean())
                if 0.02 < cur_mean_post < 0.23:
                    lift_f = min(1.95, 0.25 / cur_mean_post)
                    final_rgb = np.clip(final_rgb * lift_f, 0.0, 0.72)
        else:
            final_rgb = det_blend

        out_im = Image.fromarray(np.clip(np.rint(final_rgb * 255.0), 0, 255).astype(np.uint8), mode="RGB")
        composite_tex_cache[sig] = out_im
        composite_uv_scale[sig] = uv_boost
        if want_1k:
            highres_tex_keys.add(sig)
        return sig, out_im, uv_boost

    def _composite_multimap_detail_material(
        mat: ac_kn5.Kn5Material,
        kf_idx: int = 0,
        mesh_uvm: float = 0.0,
        is_alpha: bool = False,
        mat_idx: int = 1,
        mat_total_verts: int = 0,
    ) -> tuple[str, Image.Image] | None:
        """Bake AC ksPerPixelMultiMap_NMDetail / ksPerPixelMultiMap(_AT) txDiffuse * txDetail.

        Fixes 64 near-white/flat sand traps, gravel traps, curbs, concrete walls & sand borders
        across 23 tracks (e.g. Road America SANDTRAP sand_base.dds RGB=255 + Gravel01B.dds,
        Imola Sand-16 + trap_detail.dds, Nordschleife SAND_new & sand_brd + sand-detail2.dds).
        """
        det_raw = mat.textures.get("txDetail") or ""
        if not det_raw:
            return None
        diff_n = _resolve_tex_key(kf_idx, mat.diffuse_texture or "")
        det_n = _resolve_tex_key(kf_idx, det_raw)
        if not det_n or _is_null_or_stub_tex(det_n) or det_n == diff_n or _is_normal_or_map_tex_name(det_n):
            return None
        det_bare = det_n.split(":", 1)[-1].lower()
        if det_bare in ("white.dds", "white1.dds", "white95.dds", "black.dds"):
            return None
        sig = f"__mmd_{int(is_alpha)}_{mat_idx}_{diff_n}_{det_n}"
        if sig in composite_tex_cache:
            return sig, composite_tex_cache[sig]
        diff_im = _decode_raw_tex(diff_n) if (diff_n and not _is_null_or_stub_tex(diff_n)) else None
        det_im = _decode_raw_tex(det_n)
        if det_im is None:
            return None
        # Only composite when txDiffuse is near-white/uniform OR material is sand/gravel/dirt/grass/curb/wall
        mat_c = f"{mat.name} {diff_n} {det_n}".lower()
        is_ground_or_wall = (mat_idx in (0, 1)) or any(
            k in mat_c for k in ("sand", "gravel", "trap", "dirt", "soil", "grass", "curb", "kerb", "wall", "conc", "armco", "grail", "bord", "brd")
        )
        if diff_im is not None:
            d_p = np.asarray(diff_im.convert("RGB").resize((64, 64), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
            d_mean = float(d_p.mean())
            d_std = float(d_p.std())
            is_flat_white = d_mean > 0.68 and d_std < 0.16
            if not is_flat_white and not is_ground_or_wall:
                return None
            det_p = np.asarray(det_im.convert("RGB").resize((64, 64), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
            if (not is_flat_white) and float(det_p.std()) < 0.035:
                return None
        else:
            is_flat_white = True

        # Keep opaque road asphalt (mat_idx==0) AND large macro/trackside terrain maps (mat_idx==1)
        # at crisp 1024px when source is >=1024px!
        is_hd_terr_mmd = (
            (mat_idx == 1)
            and (not is_alpha)
            and (diff_im is not None)
            and (max(diff_im.size) >= 1024)
            and (0.0 < mesh_uvm < 0.12)
            and (mat_total_verts >= 2000)
        )
        want_1k_mmd = ((mat_idx == 0) and (not is_alpha) and (diff_im is not None) and (max(diff_im.size) >= 1024)) or is_hd_terr_mmd
        res = 1024 if want_1k_mmd else min(512, max(256, max_tex_dim))
        uv_mp = mat.properties.get("detailUVMultiplier")
        det_uv_m = float(uv_mp[0]) if uv_mp is not None else 4.0
        if det_uv_m <= 0.5:
            det_uv_m = 4.0
        rep = max(2, min(8, int(round(det_uv_m if det_uv_m <= 8.0 else min(8.0, det_uv_m * 0.5)))))
        if is_hd_terr_mmd:
            rep = 14 if mesh_uvm < 0.025 else max(10, min(14, int(round(1.0 / max(mesh_uvm, 0.075)))))
        elif mesh_uvm > 0.0 and mesh_uvm < 0.08:
            rep = max(rep, 6)
        det_rgb = _tile_detail_to(det_im, res, res, rep)
        det_mean = float(det_rgb.mean())

        is_calibrated_tarmac_mmd = False
        if diff_im is not None:
            diff_rgb = np.asarray(diff_im.convert("RGB").resize((res, res), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
            diff_mean = float(diff_rgb.mean())
            diff_std = float(diff_rgb.std())
            diff_chroma = float(np.abs(diff_rgb.max(axis=2) - diff_rgb.min(axis=2)).mean())
            is_curb_or_marking_mmd = any(
                k in mat_c
                for k in ("curb", "kerb", "line", "stripe", "white", "yellow", "grid", "paint", "logo", "turf", "astro", "start")
            )
            is_loose_or_conc_mmd = any(
                k in mat_c
                for k in ("dirt", "gravel", "grvl", "sand", "mud", "clay", "snow", "ice", "earth", "terra", "soil", "conc", "cement", "cobbl", "stone", "brick")
            )
            if (
                mat_idx == 0
                and (not is_alpha)
                and (not is_flat_white)
                and (not is_curb_or_marking_mmd)
                and (not is_loose_or_conc_mmd)
                and diff_chroma < 0.11
            ):
                # v0.88.0: Match _composite_multilayer_material's calibrated charcoal motorsport tarmac
                # (fixes Seattle TarmacDarkAC/TarmacDarkPit/TarmacLightAC + 15 other ksPerPixelMultiMap_NMDetail
                # tracks whose bright noisy salt-and-pepper roads bypassed line-4758 darkening -> p50=[162,159,159]!).
                base_asph = diff_rgb
                if diff_std > 0.055:
                    # Compress harsh salt-and-pepper static noise while preserving tire-rubber lanes & macro tone
                    c_blend = 0.28 + 0.72 * min(1.0, 0.055 / max(diff_std, 1e-4))
                    base_asph = np.clip(diff_mean + (base_asph - diff_mean) * c_blend, 0.0, 1.0)
                b_mean = float(base_asph.mean())
                if b_mean > 0.195:
                    base_asph = base_asph * (0.175 / b_mean)
                elif b_mean < 0.10:
                    base_asph = base_asph * (0.135 / max(b_mean, 0.04))
                asph_l = base_asph[:, :, 0:1] * 0.299 + base_asph[:, :, 1:2] * 0.587 + base_asph[:, :, 2:3] * 0.114
                base_asph = 0.65 * base_asph + 0.35 * asph_l
                det_luma = det_rgb[:, :, 0] * 0.299 + det_rgb[:, :, 1] * 0.587 + det_rgb[:, :, 2] * 0.114
                dl_mean = float(det_luma.mean())
                dl_std = max(float(det_luma.std()), 1e-4)
                gain_norm = min(1.0, 0.085 / dl_std)
                det_mod = np.clip(1.0 + (det_luma - dl_mean) * gain_norm * 1.25, 0.72, 1.28)
                out_rgb = base_asph * det_mod[:, :, None]
                is_calibrated_tarmac_mmd = True
            elif is_flat_white:
                # Near-white base (e.g. sand_base.dds RGB=255 or sand_bord.dds RGB=218):
                # let real gravel/sand/stone detail drive the surface texture, tinted gently by diff_rgb!
                tint = np.clip(diff_rgb / max(float(diff_rgb.mean()), 0.35), 0.72, 1.12)
                out_rgb = det_rgb * tint * 0.90
            elif is_hd_terr_mmd and (not is_flat_white):
                # v0.88.0: High-pass organic detail relief for large macro/trackside terrain maps (mat_idx==1 @ 1024px)
                det_l = det_rgb[:, :, 0] * 0.299 + det_rgb[:, :, 1] * 0.587 + det_rgb[:, :, 2] * 0.114
                dl_m = float(det_l.mean())
                dl_s = max(float(det_l.std()), 0.032)
                det_relief = np.clip(1.0 + (det_l - dl_m) * (0.22 / dl_s), 0.62, 1.40)
                out_rgb = np.clip(diff_rgb * det_relief[:, :, None], 0.0, 0.78)
            else:
                # Textured base + micro grain detail (e.g. concrete wall / armco / curbs):
                # modulate diffuse cleanly around detail mean without over-darkening!
                norm_det = np.clip(det_rgb / max(det_mean, 0.25), 0.55, 1.38)
                out_rgb = diff_rgb * (0.45 + 0.55 * norm_det)
        else:
            out_rgb = det_rgb * 0.90

        # Smooth highlight rolloff so sand/gravel/concrete never blows out to flat chalky white
        cur_m = float(out_rgb.mean())
        if cur_m > 0.58:
            out_rgb = out_rgb * (0.56 / cur_m)
        elif (not is_calibrated_tarmac_mmd) and 0.02 < cur_m < 0.18:
            out_rgb = np.clip(out_rgb * min(1.8, 0.22 / cur_m), 0.0, 0.72)

        rgb_u8 = np.clip(np.rint(out_rgb * 255.0), 0, 255).astype(np.uint8)
        if is_alpha and diff_im is not None:
            # Preserve border/transition alpha channel WITHOUT premultiply corruption!
            if diff_im.mode in ("RGBA", "LA", "PA"):
                a_src = np.asarray(diff_im.getchannel("A").resize((res, res), Image.Resampling.LANCZOS), dtype=np.uint8)
                # Some AC sand_brd textures put alpha in txDetail alpha when txDiffuse alpha is 0!
                if int(a_src.max()) < 8 and det_im.mode in ("RGBA", "LA", "PA"):
                    a_src = np.asarray(det_im.getchannel("A").resize((res, res), Image.Resampling.LANCZOS), dtype=np.uint8)
            elif det_im.mode in ("RGBA", "LA", "PA"):
                a_src = np.asarray(det_im.getchannel("A").resize((res, res), Image.Resampling.LANCZOS), dtype=np.uint8)
            else:
                a_src = np.full((res, res), 255, dtype=np.uint8)
            out_im = Image.fromarray(np.dstack([rgb_u8, a_src]), mode="RGBA")
        else:
            out_im = Image.fromarray(rgb_u8, mode="RGB")
        composite_tex_cache[sig] = out_im
        if want_1k_mmd:
            highres_tex_keys.add(sig)
        return sig, out_im

    def _composite_ksgrass_billboard_material(mat: ac_kn5.Kn5Material, kf_idx: int) -> tuple[str, Image.Image] | None:
        """Harmonize alpha-cutout 3D grass tufts (ksGrass BBgrass3/8, bushes) with txVariation tint."""
        var_raw = mat.textures.get("txVariation") or ""
        diff_k = _resolve_tex_key(kf_idx, mat.diffuse_texture)
        var_k = _resolve_tex_key(kf_idx, var_raw)
        if not diff_k or not var_k or _is_null_or_stub_tex(diff_k) or _is_null_or_stub_tex(var_k):
            return None
        sig = f"__ksgbb_{diff_k}_{var_k}"
        if sig in composite_tex_cache:
            return sig, composite_tex_cache[sig]
        diff_im = _decode_raw_tex(diff_k)
        var_im = _decode_raw_tex(var_k)
        if diff_im is None or var_im is None:
            return None
        v_arr = np.asarray(var_im.convert("RGB").resize((64, 64), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
        v_mean = v_arr.mean(axis=(0, 1))
        v_lum = float(0.299 * v_mean[0] + 0.587 * v_mean[1] + 0.114 * v_mean[2])
        if v_lum < 0.08:
            return None
        # Compute gentle normalized hue tint from txVariation (keeps natural green balance!)
        tint = np.clip(v_mean / max(v_lum, 0.15), 0.78, 1.22)
        d_rgba = np.asarray(diff_im.convert("RGBA"), dtype=np.float32)
        d_rgb = (d_rgba[:, :, :3] / 255.0) * (0.65 + 0.35 * tint[None, None, :])
        d_a = d_rgba[:, :, 3]
        out_arr = np.dstack([np.clip(np.rint(d_rgb * 255.0), 0, 255).astype(np.uint8), np.clip(np.rint(d_a), 0, 255).astype(np.uint8)])
        out_im = Image.fromarray(out_arr, mode="RGBA")
        composite_tex_cache[sig] = out_im
        return sig, out_im

    coarse_gain_buckets = len(all_textures) > 200

    def _material_ac_gain(mat: ac_kn5.Kn5Material) -> float:
        """Convert AC's per-material (ksAmbient, ksDiffuse) into a calibrated RR3 daylight albedo gain.

        Quantized into clean buckets (0.64, 0.76, 0.88, 0.96) to prevent texture duplication while
        taming over-bright AC grass/concrete (e.g. pc_wantrack ka=0.2/kd=0.2, fugang_sari) and PBR shaders.
        """
        sh_l = mat.shader.lower()
        if "fupbr" in sh_l or "pbr" in sh_l:
            return 0.76  # PBR albedo maps expect linear-space tone mapping
        ka_p = mat.properties.get("ksAmbient")
        kd_p = mat.properties.get("ksDiffuse")
        if ka_p is None and kd_p is None:
            return 0.88
        ka = min(0.72, float(ka_p[0])) if ka_p is not None else 0.40
        kd = min(0.76, float(kd_p[0])) if kd_p is not None else 0.46
        ac_l = max(0.18, 0.45 * ka + 0.55 * kd)
        if coarse_gain_buckets:
            return 0.70 if ac_l < 0.34 else 0.88
        if ac_l < 0.28:
            return 0.64
        if ac_l < 0.44:
            return 0.76
        if ac_l < 0.62:
            return 0.88
        return 0.96

    # First quick check: count visible+renderable road meshes so we know isRenderable is safe on this track
    has_renderable_visuals = any(
        nd.active and nd.visible and nd.renderable
        for kf, _ in kn5_files
        for nd in kf.meshes
    )
    # Check whether this track has close-range (lod_in < 15m) visual meshes so we safely cull AC distant
    # low-LOD replacement meshes (e.g. Spa Object821 top-ext lod_in=680m burying asphalt, Laguna Seca
    # track_low_* lod_in=450m, Silverstone/Barcelona/RBR GR_LOW/GRAIL_LOW, AC_CREW_LODB!).
    has_lod0_visuals = any(
        nd.active and nd.visible and (nd.renderable or not has_renderable_visuals)
        and float(getattr(nd, "lod_in", 0.0) or 0.0) < 15.0
        for kf, _ in kn5_files
        for nd in kf.meshes
    )
    # Count raw visual verts BEFORE grouping so we can pick optimal tile_size_m for giant tracks (e.g. 25M-vert GCIC)
    raw_vis_est = sum(
        len(nd.positions)
        for kf, _ in kn5_files
        for nd in kf.meshes
        if nd.active and nd.visible and (nd.renderable or not has_renderable_visuals)
        and (not has_lod0_visuals or float(getattr(nd, "lod_in", 0.0) or 0.0) < 15.0)
    )
    eff_tile_size = tile_size_m
    if raw_vis_est > 8_000_000:
        eff_tile_size = max(tile_size_m, 650.0)
    elif raw_vis_est > 3_500_000:
        eff_tile_size = max(tile_size_m, 400.0)

    total_raw_vis_verts = 0
    group_arch_tier: dict[tuple[str, int, bool, bool, int, int], int] = {}
    group_is_tree: dict[tuple[str, int, bool, bool, int, int], bool] = {}
    group_is_grass_bb: dict[tuple[str, int, bool, bool, int, int], bool] = {}
    group_is_decal: dict[tuple[str, int, bool, bool, int, int], bool] = {}
    tex_alpha_opaque_cache: dict[str, bool] = {}

    def _is_tex_fully_opaque(rk: str) -> bool:
        if rk in tex_alpha_opaque_cache:
            return tex_alpha_opaque_cache[rk]
        im_p = _decode_raw_tex(rk)
        if im_p is None:
            tex_alpha_opaque_cache[rk] = False
            return False
        if im_p.mode not in ("RGBA", "LA", "PA"):
            tex_alpha_opaque_cache[rk] = True
            return True
        a_arr = np.asarray(im_p.getchannel("A").resize((64, 64), Image.Resampling.NEAREST), dtype=np.uint8)
        op = int(a_arr.min()) >= 240
        tex_alpha_opaque_cache[rk] = op
        return op

    def _composite_opaque_ksgrass_material(mat: ac_kn5.Kn5Material, kf_idx: int) -> tuple[str, Image.Image] | None:
        """Composite opaque AC ksGrass ground materials (e.g. Bahrain SAND/tarmac/tarmac_2/concrete_smooth)
        that combine txDiffuse (base tint/mask like white95/Nero) with txVariation (real sand/tarmac texture)."""
        var_raw = mat.textures.get("txVariation") or ""
        if not var_raw:
            return None
        diff_k = _resolve_tex_key(kf_idx, mat.diffuse_texture)
        var_k = _resolve_tex_key(kf_idx, var_raw)
        if not var_k or _is_null_or_stub_tex(var_k):
            return None
        sig = f"__ksg_{diff_k}_{var_k}"
        if sig in composite_tex_cache:
            return sig, composite_tex_cache[sig]
        var_im = _decode_raw_tex(var_k)
        if var_im is None:
            return None
        res = min(512, max(256, max_tex_dim))
        var_rgb = np.asarray(var_im.convert("RGB").resize((res, res), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
        diff_im = _decode_raw_tex(diff_k) if diff_k and not _is_null_or_stub_tex(diff_k) else None
        if diff_im is not None:
            diff_rgb = np.asarray(diff_im.convert("RGB").resize((res, res), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
            d_mean = float(diff_rgb.mean())
            d_chroma = float(np.abs(diff_rgb.max(axis=2) - diff_rgb.min(axis=2)).mean())
            if d_mean > 0.84 and d_chroma < 0.05:
                # Near-white base (e.g. white95.dds): use txVariation directly with subtle diffuse shading
                out_rgb = var_rgb * np.clip(diff_rgb / max(d_mean, 0.25), 0.72, 1.08)
            elif d_mean < 0.24:
                # Dark base tint (e.g. Nero.dds on tarmac_2): charcoal asphalt modulated by txVariation
                v_mean = max(float(var_rgb.mean()), 0.12)
                out_rgb = np.clip((diff_rgb * (0.28 / max(d_mean, 0.08))) * (var_rgb / v_mean), 0.0, 0.72)
            else:
                v_mean = max(float(var_rgb.mean()), 0.15)
                out_rgb = np.clip(diff_rgb * (0.55 + 0.45 * (var_rgb / v_mean)), 0.0, 0.74)
        else:
            out_rgb = var_rgb
        out_im = Image.fromarray(np.clip(np.rint(out_rgb * 255.0), 0, 255).astype(np.uint8), mode="RGB")
        composite_tex_cache[sig] = out_im
        return sig, out_im

    _ai_min_spl_y: float | None = None
    _ai_spl_span_y: float = 999.0
    if ai_spline is not None and len(ai_spline.points) >= 4:
        _sp_ref_y_all = ai_spline.points[:, 1].astype(np.float64) - float(center_shift[1])
        _ai_min_spl_y = float(_sp_ref_y_all.min())
        _ai_spl_span_y = float(_sp_ref_y_all.max() - _ai_min_spl_y)
    _subterrain_dropped_meshes = 0
    _subterrain_dropped_tris = 0

    for kf_idx, (kf, off) in enumerate(kn5_files):
        kn5_fname = kn5_specs[kf_idx][0].name if kf_idx < len(kn5_specs) else ""
        # Detect duplicate .HIGH. / .LOW. sibling LOD pairs inside the same KN5 (e.g. Road America
        # tiresx5.HIGH.033_SUB0 + tiresx5.LOW.033 totaling 920k duplicate vertices!). Strip trailing
        # _SUB\d+ before pairing so multi-material .HIGH._SUB0/1 pairs match .LOW cleanly!
        def _lod_pair_key(nname: str) -> tuple[str, str, str] | None:
            base = re.sub(r"_SUB\d+$", "", nname, flags=re.I)
            m_hi = re.match(r"^(.+?)\.HIGH(\.\d+.*)?$", base, re.I)
            if m_hi:
                return ("high", m_hi.group(1).lower(), (m_hi.group(2) or "").lower())
            m_lo = re.match(r"^(.+?)\.LOW(\.\d+.*)?$", base, re.I)
            if m_lo:
                return ("low", m_lo.group(1).lower(), (m_lo.group(2) or "").lower())
            return None

        _high_map: dict[tuple[str, str], int] = {}
        _low_map: dict[tuple[str, str], int] = {}
        _mat_vert_totals: dict[int, int] = {}
        for _n in kf.meshes:
            if not _n.active or not _n.visible:
                continue
            _mat_vert_totals[_n.material_id] = _mat_vert_totals.get(_n.material_id, 0) + len(_n.positions)
            lk = _lod_pair_key(_n.name)
            if lk is not None:
                kind, p1, p2 = lk
                if kind == "high":
                    _high_map[(p1, p2)] = _high_map.get((p1, p2), 0) + len(_n.positions)
                else:
                    _low_map[(p1, p2)] = _low_map.get((p1, p2), 0) + len(_n.positions)
        _lod_skip_names: set[str] = set()
        for _k_lod, _hi_v in _high_map.items():
            if _k_lod in _low_map:
                # Prefer .LOW. if .HIGH. is a dense >2k-vert prop stack (e.g. Road America tiresx5.HIGH.*)
                if _hi_v > 2000:
                    _lod_skip_names.add(f"high:{_k_lod[0]}|{_k_lod[1]}")
                else:
                    _lod_skip_names.add(f"low:{_k_lod[0]}|{_k_lod[1]}")

        for node in kf.meshes:
            if not node.active:
                continue
            if _lod_skip_names:
                lk = _lod_pair_key(node.name)
                if lk is not None and f"{lk[0]}:{lk[1]}|{lk[2]}" in _lod_skip_names:
                    continue
            if node.material_id < 0 or node.material_id >= len(kf.materials):
                continue
            mat = kf.materials[node.material_id]
            pw, nw = node.world_geometry()
            if len(pw) < 3 or len(node.indices) < 3:
                continue
            pw = (pw.astype(np.float64) + off - center_shift).astype(np.float32)
            idx = node.indices.astype(np.uint32)
            tri_cnt = len(idx) // 3
            idx = idx[: tri_cnt * 3].copy()
            if node.has_negative_det:
                t = idx.reshape(-1, 3)
                t[:, [1, 2]] = t[:, [2, 1]]
                idx = t.reshape(-1)

            # 1. Physics collision check (INCLUDES non-renderable invisible 1ROAD & 1WALL physics shells!)
            nu = node.name.upper()
            mat_l = mat.name.lower()
            sflag = _match_physics_surface_flag(node.name, mat.name, surface_rules)
            if sflag is not None:
                tris = idx.reshape(-1, 3)
                # Keep driveable ground triangles (face normal Y >= 0.40)
                e1 = pw[tris[:, 1]] - pw[tris[:, 0]]
                e2 = pw[tris[:, 2]] - pw[tris[:, 0]]
                fn = np.cross(e1, e2)
                fn_len = np.linalg.norm(fn, axis=1)
                up_mask = (fn_len > 1e-6) & ((np.abs(fn[:, 1]) / np.maximum(fn_len, 1e-6)) >= 0.40)
                if np.any(up_mask):
                    kept_t = tris[up_mask]
                    phys_verts_list.append(pw)
                    phys_tris_list.append(kept_t.astype(np.int64) + phys_v_off)
                    phys_flags_list.append(np.full(len(kept_t), sflag, dtype=np.uint16))
                    phys_mesh_names.append(node.name)
                    phys_v_off += len(pw)
            elif re.match(r"^\d*(WALL|BARRIER|COLL|GUARD|ARMCO|TIRE|TYRE)", nu):
                # Capture explicit AC physics guardrail/barrier colliders for exact FMC & spline outer boundaries!
                step_w = max(1, len(pw) // 400)
                wall_phys_pts_list.append(pw[::step_w])

            # 2. Visual geometry check — CRITICAL: honor KN5 isRenderable AND lod_in so invisible AC physics
            # colliders and distant >15m low-LOD overlay meshes (e.g. Spa Object821 top-ext lod_in=680m,
            # Laguna Seca track_low_*, Silverstone/Barcelona/RBR *_LOW, AC_CREW_*_LODB) NEVER render over close-up roads!
            if not node.visible:
                continue
            if has_renderable_visuals and not node.renderable:
                continue
            if has_lod0_visuals and float(getattr(node, "lod_in", 0.0) or 0.0) >= 15.0:
                continue
            tex_l_chk = (mat.diffuse_texture or "").lower()
            if any(tok in mat_l for tok in ("hidematerial", "physicsmesh", "ac_cubes", "invis", "norender", "collision", "collison", "wall_col", "col_wall")):
                continue
            if any(tok in tex_l_chk for tok in ("collision.", "collison.", "void.png", "void.dds")):
                continue
            if mat_l in ("void", "null", "none", "phy") and ("mist" in nu.lower() or tex_l_chk in ("", "void.png", "void.dds", "null.dds", "null.png")):
                continue
            if re.match(r"^\d*(WALL|COLL|PHYS|ROAD)", nu) and (mat_l in ("null", "none", "phy", "void") or tex_l_chk in ("", "null.dds", "null.png", "void.png", "void.dds")):
                continue
            nu_l = nu.lower()
            # Skip actual AC sky dome/sphere meshes & audio/mist helper spheres
            # (NEVER skyline/skybridge/skyscraper/horizon mountain rings like 1TREE_LINESUBSKY!)
            is_horizon_or_arch = any(
                k in nu_l or k in mat_l
                for k in ("skyline", "skybridge", "skyscraper", "hori", "mount", "tree", "trrian", "loufang", "bka")
            )
            if (
                "kssky" in mat.shader.lower()
                or "skydome" in mat_l
                or "skybox" in mat_l
                or (not is_horizon_or_arch and re.search(r"(^|[^a-z])sky(dome|box|sphere)?([^a-z]|$)", nu_l))
                or (not is_horizon_or_arch and re.search(r"(^|[^a-z])(dome|skysphere|sky_dome|sky_box)([^a-z]|$)", mat_l))
            ):
                continue  # RR3 uses its own calibrated sky dome!
            if "ksflags" in mat.shader.lower():
                span_f = float(np.linalg.norm(pw.max(axis=0) - pw.min(axis=0)))
                if span_f > 500.0:
                    continue  # Giant track-wide animated flag arrays stretch when statically decimated (e.g. rt_macau)
            if any(tok in nu for tok in ("AC_START", "AC_PIT", "AC_TIME", "AC_HOTLAP", "AC_AB_START", "AC_AB_FINISH", "AC_REVERB", "AC_AUDIO", "CAMERA_FACING")):
                continue  # Skip AC track-editor & ambient-audio sphere gizmos (e.g. Hakone 340m AC_AUDIO_AMBIENT spheres!)
            # Cull giant >5km distant horizon/skybox backdrop rings & giant ocean/sky planes (>10km span with few verts)
            # plus stray off-map outlier props >2.5km outside the active route bounding box (fixes 78 tracks >8192m shadows.bin cap!).
            mesh_xz_span = max(float(pw[:, 0].max() - pw[:, 0].min()), float(pw[:, 2].max() - pw[:, 2].min()))
            if mesh_xz_span > 5000.0:
                mesh_r = np.hypot(pw[:, 0], pw[:, 2])
                if float(np.percentile(mesh_r, 15)) > 1800.0 or (mesh_xz_span > 10000.0 and len(pw) < 2500):
                    continue
            if ai_spline is not None and len(ai_spline.points) >= 4:
                _sp_ref_x = ai_spline.points[:, 0] - center_shift[0]
                _sp_ref_z = ai_spline.points[:, 2] - center_shift[2]
                _sp_pad = 2400.0
                if (
                    float(pw[:, 0].max()) < float(_sp_ref_x.min()) - _sp_pad
                    or float(pw[:, 0].min()) > float(_sp_ref_x.max()) + _sp_pad
                    or float(pw[:, 2].max()) < float(_sp_ref_z.min()) - _sp_pad
                    or float(pw[:, 2].min()) > float(_sp_ref_z.max()) + _sp_pad
                ):
                    continue

            mat_idx, _pref, is_alpha, is_double = _classify_visual_track_mesh(node, mat)
            # Cross-check AC physics surface classification (1ROAD / surfaces.ini): promote genuinely
            # upward-facing driveable road meshes that lacked "road"/"asph" in their texture/material name
            # (fixes gb_denver_street_circuit 121/121 white road, ks_highlands, okutama_touge2, ottawapark, etc.!).
            if (not is_alpha) and mat_idx == 3 and len(nw) >= 6 and node.name and node.name[0].isdigit():
                _pflag = _match_physics_surface_flag(node.name, mat.name, surface_rules)
                if _pflag in (m3g.FMC_FLAG_ROAD, m3g.FMC_FLAG_KERB, m3g.FMC_FLAG_RUNOFF):
                    if float(np.median(np.abs(nw[:, 1]))) >= 0.65:
                        mat_idx = 0
                        is_double = True
            # Geometric surface-orientation guard: real roads (mat_idx==0) face upward (median |ny| >= 0.55).
            # Catches RTB/BTB vertical guardrails, poles & props whose material name accidentally contains
            # "road" (e.g. Irohazaka 540k-vert irob2019gr_roada925 guardrails & metpole.dds) so they NEVER
            # steal the road vertex budget and crush mountain hillsides into holes!
            if mat_idx == 0 and len(nw) >= 6:
                med_abs_ny = float(np.median(np.abs(nw[:, 1])))
                if med_abs_ny < 0.52:
                    mat_idx = 3

            # v0.88.0: Strip GT4/AC sub-terrain upside-down reflection-city meshes buried far below flat/city
            # circuits (e.g. Seattle's 309 mirrored skyscrapers at Y=-125m..-10m, Hanoi -134m, Fukuoka -300m).
            # Keeps mountain/canyon hillside valleys (spl_span_y > 75m) and real road/terrain (mat_idx 0/1) untouched!
            node_uvs = node.uvs
            if _ai_min_spl_y is not None and _ai_spl_span_y <= 75.0 and mat_idx in (2, 3, 4):
                _py_min = float(pw[:, 1].min())
                _py_max = float(pw[:, 1].max())
                if _py_max < _ai_min_spl_y - 8.0:
                    _subterrain_dropped_meshes += 1
                    _subterrain_dropped_tris += len(idx) // 3
                    continue
                if _py_min < _ai_min_spl_y - 10.0 and len(idx) >= 3:
                    _tris_st = idx.reshape(-1, 3)
                    _ty_v = pw[_tris_st, 1]
                    _ty_min = _ty_v.min(axis=1)
                    _ty_mean = _ty_v.mean(axis=1)
                    _ty_max = _ty_v.max(axis=1)
                    _drop_st = ((_ty_mean < _ai_min_spl_y - 6.0) & (_ty_max < _ai_min_spl_y - 1.5)) | (
                        (_ty_min < _ai_min_spl_y - 14.0) & (_ty_mean < _ai_min_spl_y - 3.5)
                    )
                    _keep_st = ~_drop_st
                    if not np.all(_keep_st):
                        _subterrain_dropped_tris += int((~_keep_st).sum())
                        _tris_st = _tris_st[_keep_st]
                        if len(_tris_st) == 0:
                            _subterrain_dropped_meshes += 1
                            continue
                        _u_st, _inv_st = np.unique(_tris_st, return_inverse=True)
                        pw = pw[_u_st]
                        nw = nw[_u_st]
                        node_uvs = node_uvs[_u_st]
                        idx = _inv_st.ravel().astype(np.uint32)
            tname = mat.diffuse_texture
            uv_scale = 1.0
            raw_tkey = ""
            sh_l_cur = mat.shader.lower()
            combo_cur = f"{node.name} {mat.name} {mat.shader} {tname}".lower()

            # 1) Opaque ksGrass ground variation materials (e.g. Bahrain tarmac/tarmac_2/SAND/concrete_smooth):
            #    When txDiffuse is 100% opaque (a_min >= 240) and txVariation is present, it is a solid ground
            #    surface, NOT alpha-cutout billboard grass! Composite txDiffuse * txVariation & route opaque!
            if "grass" in sh_l_cur and mat.textures.get("txVariation"):
                diff_probe_k = _resolve_tex_key(kf_idx, tname)
                if diff_probe_k and _is_tex_fully_opaque(diff_probe_k):
                    ksg_comp = _composite_opaque_ksgrass_material(mat, kf_idx)
                    if ksg_comp is not None:
                        raw_tkey, _ = ksg_comp
                        is_alpha = False
                        is_double = True
                        if any(k in combo_cur for k in ("tarmac", "asph", "road", "concrete", "runoff", "apron", "curb", "kerb")):
                            mat_idx = 0
                        else:
                            mat_idx = 1
            # 2) Non-blended ksPerPixelAT materials whose texture is actually 100% opaque (a_min >= 240, e.g.
            #    Las Vegas Cement004 / Pit01c2 / m_stone): keep in proper opaque world/road shader instead of mat_idx=2!
            if (
                is_alpha
                and mat.blend_mode == 0
                and not node.transparent
                and "tree" not in sh_l_cur
                and not any(k in combo_cur for k in ("tree", "leaf", "leaves", "foliage", "bush", "fence", "net", "wire", "crowd", "skid", "groove"))
            ):
                diff_probe_k = _resolve_tex_key(kf_idx, tname)
                if diff_probe_k and _is_tex_fully_opaque(diff_probe_k):
                    is_alpha = False
                    if any(k in combo_cur for k in ("road", "asph", "tarmac", "kerb", "curb", "runoff", "pitlane")):
                        mat_idx = 0
                    elif any(k in combo_cur for k in ("grass", "sand", "gravel", "terrain", "ground")):
                        mat_idx = 1
                    else:
                        mat_idx = 3

            arch_tier, is_tree_mesh, is_grass_bb_mesh = _classify_scenery_role(
                kn5_fname, node.name, mat.name, mat.shader, tname or "", mat_idx
            )
            # Protect Buyanbulak modular stepped concrete tunnel ribs (5cm vertical risers deleted by welding!)
            _nl_keep = node.name.lower()
            if "pithouse_sd" in _nl_keep or "1road_pithouse_sub0" in _nl_keep:
                is_alpha = False
                is_double = True
                if "pithouse_sd" in _nl_keep:
                    mat_idx = 3
                arch_tier = 9
            # Capture ground-level solid visual barriers & visual ground surfaces for exact FMC boundary/height sync!
            if mat_idx in (0, 1) and len(idx) >= 3:
                tris_vg = idx.reshape(-1, 3)
                e1_v = pw[tris_vg[:, 1]] - pw[tris_vg[:, 0]]
                e2_v = pw[tris_vg[:, 2]] - pw[tris_vg[:, 0]]
                fn_v = np.cross(e1_v, e2_v)
                fnl_v = np.linalg.norm(fn_v, axis=1)
                up_vg = (fnl_v > 1e-6) & ((np.abs(fn_v[:, 1]) / np.maximum(fnl_v, 1e-6)) >= 0.45)
                if np.any(up_vg):
                    vis_ground_v_list.append(pw)
                    vis_ground_t_list.append(tris_vg[up_vg].astype(np.int64) + vis_ground_v_off)
                    vis_ground_v_off += len(pw)
            elif mat_idx == 3 and any(
                k in combo_cur
                for k in ("armco", "guardrail", "grail", "viswall", "tirewall", "tyrewall", "tiresx", "tecpro", "safer", "jersey", "hulan", "concretewall", "pitwall", "pit_wall", "barrier", "wall")
            ):
                # Only sample near-vertical wall/barrier vertices (skip flat roofs/floors!)
                tris_wv = idx.reshape(-1, 3)
                step_wv = max(1, len(tris_wv) // 250)
                ts_wv = tris_wv[::step_wv]
                e1_w = pw[ts_wv[:, 1]] - pw[ts_wv[:, 0]]
                e2_w = pw[ts_wv[:, 2]] - pw[ts_wv[:, 0]]
                fn_w = np.cross(e1_w, e2_w)
                fnl_w = np.linalg.norm(fn_w, axis=1)
                vert_w = (fnl_w > 1e-6) & ((np.abs(fn_w[:, 1]) / np.maximum(fnl_w, 1e-6)) < 0.65)
                if np.any(vert_w):
                    wc = (pw[ts_wv[vert_w, 0]] + pw[ts_wv[vert_w, 1]] + pw[ts_wv[vert_w, 2]]) * (1.0 / 3.0)
                    wall_vis_pts_list.append(wc)

            # Soft alpha ground decals (skidmarks, rubber grooves, grass-blend strips, painted lines) MUST use
            # depthWrite=False (TRACK_COMPOSITING_DECAL) so transparent borders never punch Z-holes in the road!
            is_decal_mesh = bool(
                is_alpha
                and not is_tree_mesh
                and not is_grass_bb_mesh
                and not any(k in combo_cur for k in ("fence", "wire", "net", "crowd", "tree", "bush", "foliage"))
                and (
                    mat.blend_mode in (1, 2)
                    or "alpha" in sh_l_cur
                    or any(k in combo_cur for k in ("skid", "groove", "marb", "rubber", "blend", "transition", "wear", "tyres_add", "water", "decal", "line ", "brd", "bord"))
                )
            )

            # Composite AC ksMultilayer* shaders (grass, gravel, asphalt, white lines, ksMultilayer_objsp buildings!)
            _cur_mat_verts = _mat_vert_totals.get(node.material_id, len(pw))
            if not raw_tkey and "multilayer" in sh_l_cur:
                # Measure real-world mesh UV density (UV units per meter) on a fast triangle sample
                t_s = idx.reshape(-1, 3)
                step_u = max(1, len(t_s) // 256)
                ts_sub = t_s[::step_u]
                e_len = np.linalg.norm(pw[ts_sub[:, 1]] - pw[ts_sub[:, 0]], axis=1)
                uv_len = np.linalg.norm(node_uvs[ts_sub[:, 1]] - node_uvs[ts_sub[:, 0]], axis=1)
                ok_u = (e_len > 0.05) & np.isfinite(uv_len)
                mesh_uvm = float(np.median(uv_len[ok_u] / e_len[ok_u])) if np.any(ok_u) else 0.0
                comp = _composite_multilayer_material(
                    mat, kf_idx, mesh_uvm=mesh_uvm, is_road_mat=(mat_idx == 0),
                    mesh_span=mesh_xz_span, mat_total_verts=_cur_mat_verts, mat_idx=mat_idx,
                )
                if comp is not None:
                    raw_tkey, _comp_im, uv_scale = comp
            # Composite AC ksPerPixelMultiMap* with txDetail (fixes white sand_base.dds gravel traps, curbs & sand_brd!)
            if not raw_tkey and "multimap" in sh_l_cur and mat.textures.get("txDetail"):
                t_s = idx.reshape(-1, 3)
                step_u = max(1, len(t_s) // 128)
                ts_sub = t_s[::step_u]
                e_len = np.linalg.norm(pw[ts_sub[:, 1]] - pw[ts_sub[:, 0]], axis=1)
                uv_len = np.linalg.norm(node_uvs[ts_sub[:, 1]] - node_uvs[ts_sub[:, 0]], axis=1)
                ok_u = (e_len > 0.05) & np.isfinite(uv_len)
                mesh_uvm = float(np.median(uv_len[ok_u] / e_len[ok_u])) if np.any(ok_u) else 0.0
                mmd = _composite_multimap_detail_material(
                    mat, kf_idx, mesh_uvm=mesh_uvm, is_alpha=is_alpha,
                    mat_idx=mat_idx, mat_total_verts=_cur_mat_verts,
                )
                if mmd is not None:
                    raw_tkey, _ = mmd
            # Harmonize alpha-cutout ksGrass 3D grass tufts with txVariation
            if not raw_tkey and is_grass_bb_mesh and "grass" in sh_l_cur and mat.textures.get("txVariation"):
                gbb_comp = _composite_ksgrass_billboard_material(mat, kf_idx)
                if gbb_comp is not None:
                    raw_tkey, _ = gbb_comp
            if not raw_tkey:
                # Skip obvious AC editor helper textures (e.g. FRONTAL/TOP start gizmo arrow)
                if tname and any(tok in tname.lower() for tok in ("ac_start", "frontal", "gizmo", "helper_arrow")):
                    continue
                res_k = _resolve_tex_key(kf_idx, tname)
                raw_tkey = res_k if res_k else f"__mat_{mat_l}"

            # NEVER double-darken already-calibrated ksMultilayer / ksGrass composites with _material_ac_gain!
            mat_gain = 1.0 if raw_tkey in composite_tex_cache else _material_ac_gain(mat)
            tkey = raw_tkey if abs(mat_gain - 1.0) < 0.04 else f"{raw_tkey}__g{int(round(mat_gain * 100))}"
            if tkey not in tex_source_map:
                tex_source_map[tkey] = (raw_tkey, mat_gain)
            if raw_tkey.startswith("__mat_") and raw_tkey not in fallback_colors:
                fallback_colors[raw_tkey] = car_conv._material_fallback_rgba(mat)

            if tkey not in used_tex_keys:
                used_tex_keys[tkey] = (len(used_tex_keys), is_alpha)
            else:
                old_idx, old_a = used_tex_keys[tkey]
                if is_alpha and not old_a:
                    used_tex_keys[tkey] = (old_idx, True)
            # Keep 2K multi-tree foliage sprite atlases crisp (1024px instead of blurry 512px!)
            if is_tree_mesh and raw_tkey in all_textures and len(all_textures[raw_tkey]) > 250_000:
                highres_tex_keys.add(raw_tkey)

            # Guard against NaN/Inf vertices in occasional community AC track meshes
            if not np.all(np.isfinite(pw)):
                tris_f = idx.reshape(-1, 3)
                good_v = np.all(np.isfinite(pw), axis=1)
                good_t = good_v[tris_f[:, 0]] & good_v[tris_f[:, 1]] & good_v[tris_f[:, 2]]
                tris_f = tris_f[good_t]
                if len(tris_f) == 0:
                    continue
                uv_ok, inv_ok = np.unique(tris_f, return_inverse=True)
                pw = pw[uv_ok]
                nw = np.nan_to_num(nw[uv_ok], nan=0.0, posinf=0.0, neginf=0.0)
                uv_raw = np.nan_to_num(node_uvs[uv_ok].astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0)
                idx = inv_ok.ravel().astype(np.uint32)
            else:
                uv_raw = np.nan_to_num(node_uvs.astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0)

            # Spatial tiling: if a single giant scenery/fence mesh spans >250m (e.g. 2.2km Macau guardrails,
            # Shanghai main grandstand/barbed-wire boundaries), split triangles by triangle centroid tile (250m)
            # so decimation stays strictly local with zero cross-km vertex welding!
            if uv_scale < 0.0:
                ps_uv = abs(uv_scale)
                mesh_uv = np.stack([pw[:, 0] * ps_uv, pw[:, 2] * ps_uv], axis=1).astype(np.float32)
            elif abs(uv_scale - 1.0) > 1e-3:
                mesh_uv = uv_raw * uv_scale
            else:
                mesh_uv = uv_raw
            xz_span = max(float(pw[:, 0].max() - pw[:, 0].min()), float(pw[:, 2].max() - pw[:, 2].min()))
            split_tile = min(max(eff_tile_size, 250.0), 300.0)
            split_giant_ground = (mat_idx in (0, 1) and len(pw) > 12000 and xz_span > 900.0)
            if (mat_idx in (2, 3) and len(pw) > 2500 and xz_span > split_tile * 1.25) or split_giant_ground:
                cur_split_tile = 600.0 if split_giant_ground else split_tile
                tris_s = idx.reshape(-1, 3)
                tc_x = (pw[tris_s[:, 0], 0] + pw[tris_s[:, 1], 0] + pw[tris_s[:, 2], 0]) * (1.0 / 3.0)
                tc_z = (pw[tris_s[:, 0], 2] + pw[tris_s[:, 1], 2] + pw[tris_s[:, 2], 2]) * (1.0 / 3.0)
                if is_tree_mesh or is_grass_bb_mesh:
                    # Keep every multi-quad 3D tree / grass tuft 100% indivisible across 250m tile boundaries!
                    t_cc = _tree_3d_connected_components(pw, tris_s, tol=0.08)
                    u_cc, inv_cc = np.unique(t_cc, return_inverse=True)
                    n_cc = len(u_cc)
                    cc_cnt = np.bincount(inv_cc, minlength=n_cc).astype(np.float64)
                    cc_x = np.bincount(inv_cc, weights=tc_x, minlength=n_cc) / np.maximum(cc_cnt, 1.0)
                    cc_z = np.bincount(inv_cc, weights=tc_z, minlength=n_cc) / np.maximum(cc_cnt, 1.0)
                    ttx = np.floor(cc_x / cur_split_tile).astype(np.int64)[inv_cc]
                    ttz = np.floor(cc_z / cur_split_tile).astype(np.int64)[inv_cc]
                else:
                    ttx = np.floor(tc_x / cur_split_tile).astype(np.int64)
                    ttz = np.floor(tc_z / cur_split_tile).astype(np.int64)
                tile_keys = ttx * 100000 + ttz
                uniq_tk, inv_tk = np.unique(tile_keys, return_inverse=True)
                for ui, tk_val in enumerate(uniq_tk):
                    sel_t = tris_s[inv_tk == ui]
                    if len(sel_t) == 0:
                        continue
                    uv_i, inv_v = np.unique(sel_t, return_inverse=True)
                    tx_i = int(ttx[inv_tk == ui][0])
                    tz_i = int(ttz[inv_tk == ui][0])
                    gkey = (tkey, mat_idx, is_alpha, is_double, tx_i, tz_i)
                    vis_groups.setdefault(gkey, []).append(
                        (pw[uv_i], nw[uv_i], mesh_uv[uv_i], inv_v.ravel().astype(np.uint32))
                    )
                    group_arch_tier[gkey] = max(group_arch_tier.get(gkey, 0), arch_tier)
                    if is_tree_mesh:
                        group_is_tree[gkey] = True
                    if is_grass_bb_mesh:
                        group_is_grass_bb[gkey] = True
                    if is_decal_mesh:
                        group_is_decal[gkey] = True
                    total_raw_vis_verts += len(uv_i)
            else:
                cent = pw.mean(axis=0)
                # Group terrain meshes (mat_idx==1) into wider spatial tiles so continuous mountain
                # hillsides sharing the same material weld seamlessly instead of tearing at 250m seams!
                tile_sz_cur = (eff_tile_size * 2.5) if mat_idx == 1 else eff_tile_size
                tx = int(math.floor(float(cent[0]) / tile_sz_cur))
                tz = int(math.floor(float(cent[2]) / tile_sz_cur))
                gkey = (tkey, mat_idx, is_alpha, is_double, tx, tz)
                vis_groups.setdefault(gkey, []).append((pw, nw, mesh_uv, idx))
                group_arch_tier[gkey] = max(group_arch_tier.get(gkey, 0), arch_tier)
                if is_tree_mesh:
                    group_is_tree[gkey] = True
                if is_grass_bb_mesh:
                    group_is_grass_bb[gkey] = True
                if is_decal_mesh:
                    group_is_decal[gkey] = True
                total_raw_vis_verts += len(pw)

    if _subterrain_dropped_tris > 0:
        log(f"[AC->RR3 Track] Stripped {_subterrain_dropped_tris:,} sub-terrain reflection tris ({_subterrain_dropped_meshes} wholly buried meshes) below min spline Y.")
    if not vis_groups:
        raise RuntimeError(f"No renderable visual geometry found in track: {track_dir}")

    # Auto-Atlas Packing for giant photogrammetry tracks (>220 unique textures, e.g. GCIC with 3,200+ image_N.png tiles).
    # Packs non-tiling [0..1] opaque tiles into 4x4 (road) & 8x8 (scenery) 1024x1024 atlases so Switch VRAM stays <60 MB!
    # Auto-Atlas Packing for mega-tracks (>215 unique textures: GCIC, Macau, Shanghai NFS, Guangzhou GIC).
    # Pass 1: pack non-tiling [0..1] opaque tiles cleanly into 4x4 (road) & 8x8 (scenery) 1024x1024 atlases.
    # Pass 2: if STILL >215 textures (e.g. city circuits with hundreds of building/sign textures), pack the
    #         smallest-vertex opaque scenery textures (mat_idx==3) into 4x4 1024x1024 atlases using
    #         per-triangle UV wrap modulo 1 so Switch VRAM stays lean (<=220 tex, <=950 chunks)!
    if len(used_tex_keys) > 215:
        tkey_uv_ok: dict[str, bool] = {}
        tkey_tri_tiled: dict[str, bool] = {}
        tkey_is_road: dict[str, bool] = {}
        tkey_is_alpha: dict[str, bool] = {}
        tkey_verts: dict[str, int] = {}
        tkey_mats: dict[str, set[int]] = {}
        for (tk, mi, is_a, _dbl, _tx, _tz), parts in vis_groups.items():
            if is_a:
                tkey_is_alpha[tk] = True
                tkey_uv_ok[tk] = False
            if mi == 0:
                tkey_is_road[tk] = True
            tkey_mats.setdefault(tk, set()).add(mi)
            tkey_verts[tk] = tkey_verts.get(tk, 0) + sum(len(p) for p, _n, _uv, _i in parts)
            if not tkey_tri_tiled.get(tk, False):
                for _p, _n, uv_p, ii_p in parts:
                    if len(uv_p) > 0 and len(ii_p) >= 3:
                        tt_u = ii_p.reshape(-1, 3)
                        if (
                            float((uv_p[tt_u, 0].max(axis=1) - uv_p[tt_u, 0].min(axis=1)).max()) > 1.05
                            or float((uv_p[tt_u, 1].max(axis=1) - uv_p[tt_u, 1].min(axis=1)).max()) > 1.05
                        ):
                            tkey_tri_tiled[tk] = True
                            break
            if tkey_uv_ok.get(tk) is False:
                continue
            ok = True
            for _p, _n, uv_p, _ii in parts:
                if len(uv_p) > 0:
                    us = float(uv_p[:, 0].max() - uv_p[:, 0].min())
                    vs = float(uv_p[:, 1].max() - uv_p[:, 1].min())
                    if us > 1.20 or vs > 1.20:
                        ok = False
                        break
            tkey_uv_ok[tk] = ok

        packable_road = sorted([tk for tk, ok in tkey_uv_ok.items() if ok and tkey_is_road.get(tk)])
        # Exempt hero high-vertex building/sponsor textures (>=12k verts & >=1024px) from grid-atlas downscaling
        # so Tsukuba pit buildings & YOKOHAMA/ADVAN boards stay razor-sharp!
        hero_keep_tex = {
            tk for tk in used_tex_keys
            if tkey_verts.get(tk, 0) >= 12000 and len(all_textures.get(tex_source_map.get(tk, (tk, 1.0))[0], b"")) > 250_000
        }
        packable_scen = sorted([tk for tk, ok in tkey_uv_ok.items() if ok and not tkey_is_road.get(tk) and tk not in hero_keep_tex])
        est_after_p1 = len(used_tex_keys) - len(packable_road) - len(packable_scen) + math.ceil(len(packable_road) / 16) + math.ceil(len(packable_scen) / 64)
        packable_extra: list[str] = []
        packable_alpha: list[str] = []
        if est_after_p1 > 215:
            # Pass 2: Select lowest-vertex opaque non-road scenery textures until unique count <= 200
            # (prefer non-tiling textures first so tiled walls/barriers never get UV-clamped in an atlas!)
            already = set(packable_road) | set(packable_scen)
            cands = sorted(
                [
                    tk for tk in used_tex_keys
                    if tk not in already and not tkey_is_alpha.get(tk) and not tkey_is_road.get(tk)
                    and 0 not in tkey_mats.get(tk, set())
                ],
                key=lambda k: (1 if tkey_tri_tiled.get(k, False) else 0, tkey_verts.get(k, 0)),
            )
            need_drop = max(0, est_after_p1 - 200)
            # Each 16 packed textures replaces 16 -> 1 (net -15)
            n_pick = min(len(cands), int(math.ceil(need_drop * 16.0 / 15.0)))
            packable_extra = cands[:n_pick]

        est_after_p2 = est_after_p1 - len(packable_extra) + (math.ceil(len(packable_extra) / 16) if packable_extra else 0)
        if est_after_p2 > 215:
            # Pass 3: Pack lowest-vertex non-road ALPHA textures (preferring non-tiling textures first
            # so tiled catch fences stay standalone with crisp diamond wire!)
            already_all = set(packable_road) | set(packable_scen) | set(packable_extra)
            cands_a = sorted(
                [
                    tk for tk in used_tex_keys
                    if tk not in already_all and tkey_is_alpha.get(tk) and not tkey_is_road.get(tk)
                    and 0 not in tkey_mats.get(tk, set())
                ],
                key=lambda k: (1 if tkey_tri_tiled.get(k, False) else 0, tkey_verts.get(k, 0)),
            )
            need_drop_a = max(0, est_after_p2 - 200)
            n_pick_a = min(len(cands_a), int(math.ceil(need_drop_a * 16.0 / 15.0)))
            packable_alpha = cands_a[:n_pick_a]

        if len(packable_road) + len(packable_scen) >= 16 or len(packable_extra) >= 16 or len(packable_alpha) >= 16:
            log(
                f"[AC->RR3 Track] Packing {len(packable_road)} road + {len(packable_scen)} scenery + "
                f"{len(packable_extra)} wrapped-scenery + {len(packable_alpha)} alpha tiles into 1024x1024 atlases..."
            )
            atlas_remap: dict[str, tuple[str, float, float, float, float, bool, bool]] = {}  # old_tk -> (ak, u0, v0, uw, vh, per_tri_wrap, is_rgba)
            atlas_dim = 1024
            atlas_serial = 0

            def _build_grid_atlases(tk_list: list[str], grid_n: int, per_tri_wrap: bool = False, is_rgba: bool = False) -> None:
                nonlocal atlas_serial
                if not tk_list:
                    return
                per_sheet = grid_n * grid_n
                cell = atlas_dim // grid_n
                pad = 2
                inner = cell - 2 * pad
                for b0 in range(0, len(tk_list), per_sheet):
                    batch = tk_list[b0 : b0 + per_sheet]
                    ak = f"__atlas_{atlas_serial:03d}"
                    atlas_serial += 1
                    sheet = Image.new("RGBA" if is_rgba else "RGB", (atlas_dim, atlas_dim), (0, 0, 0, 0) if is_rgba else (96, 98, 96))
                    for slot_i, old_tk in enumerate(batch):
                        gx, gy = slot_i % grid_n, slot_i // grid_n
                        x0, y0 = gx * cell, gy * cell
                        raw_k, mg = tex_source_map.get(old_tk, (old_tk, 1.0))
                        im_src = composite_tex_cache.get(raw_k)
                        if im_src is None and raw_k in all_textures:
                            im_src = m3g.decode_image_bytes(all_textures[raw_k], filename_hint=raw_k.split(":", 1)[-1], texconv_path=tc)
                        if im_src is not None:
                            if is_rgba:
                                rgba_im = m3g.resize_rgba_unpremultiplied(im_src, (cell, cell), Image.Resampling.BILINEAR)
                                arr_rgba = np.asarray(rgba_im, dtype=np.float32) / 255.0
                                lum_m = float((0.299 * arr_rgba[:, :, 0] + 0.587 * arr_rgba[:, :, 1] + 0.114 * arr_rgba[:, :, 2]).mean())
                                eff_mg = max(mg, 1.0) if (lum_m < 0.24 and mg < 1.0) else mg
                                arr_rgb = arr_rgba[:, :, :3] * eff_mg
                                hi_t = arr_rgb > 0.50
                                if np.any(hi_t):
                                    arr_rgb[hi_t] = 0.50 + (arr_rgb[hi_t] - 0.50) / (1.0 + (arr_rgb[hi_t] - 0.50) * 5.2)
                                arr_rgba[:, :, :3] = arr_rgb
                                tile_full = Image.fromarray(np.clip(np.rint(arr_rgba * 255.0), 0, 255).astype(np.uint8), mode="RGBA")
                                tile_in = m3g.resize_rgba_unpremultiplied(tile_full, (inner, inner), Image.Resampling.LANCZOS)
                                tile_full.paste(tile_in, (pad, pad))
                                sheet.paste(tile_full, (x0, y0))
                            else:
                                arr_t = np.asarray(im_src.convert("RGB").resize((cell, cell), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
                                lum_m = float((0.299 * arr_t[:, :, 0] + 0.587 * arr_t[:, :, 1] + 0.114 * arr_t[:, :, 2]).mean())
                                eff_mg = max(mg, 1.0) if (lum_m < 0.24 and mg < 1.0) else mg
                                arr_t = arr_t * eff_mg
                                hi_t = arr_t > 0.50
                                if np.any(hi_t):
                                    arr_t[hi_t] = 0.50 + (arr_t[hi_t] - 0.50) / (1.0 + (arr_t[hi_t] - 0.50) * 5.2)
                                tile_full = Image.fromarray(np.clip(np.rint(arr_t * 255.0), 0, 255).astype(np.uint8), mode="RGB")
                                tile_in = tile_full.resize((inner, inner), Image.Resampling.LANCZOS)
                                tile_full.paste(tile_in, (pad, pad))
                                sheet.paste(tile_full, (x0, y0))
                        atlas_remap[old_tk] = (
                            ak,
                            (x0 + pad) / atlas_dim,
                            (y0 + pad) / atlas_dim,
                            inner / atlas_dim,
                            inner / atlas_dim,
                            per_tri_wrap,
                            is_rgba,
                        )
                    composite_tex_cache[ak] = sheet
                    tex_source_map[ak] = (ak, 1.0)
                    highres_tex_keys.add(ak)

            _build_grid_atlases(packable_road, grid_n=4, per_tri_wrap=False, is_rgba=False)
            # Keep scenery tiles at least 256px (4x4 in 1024px) unless mega-photogrammetry (>160 tiles)
            _build_grid_atlases(packable_scen, grid_n=8 if len(packable_scen) >= 160 else 4, per_tri_wrap=False, is_rgba=False)
            _build_grid_atlases(packable_extra, grid_n=4, per_tri_wrap=True, is_rgba=False)
            _build_grid_atlases(packable_alpha, grid_n=4, per_tri_wrap=True, is_rgba=True)

            # Rebuild vis_groups & used_tex_keys with remapped atlas UVs!
            new_vis_groups: dict[tuple[str, int, bool, bool, int, int], list[tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]]] = {}
            new_used: dict[str, tuple[int, bool]] = {}
            new_arch_tier: dict[tuple[str, int, bool, bool, int, int], int] = {}
            new_is_tree: dict[tuple[str, int, bool, bool, int, int], bool] = {}
            new_is_grass_bb: dict[tuple[str, int, bool, bool, int, int], bool] = {}
            new_is_decal: dict[tuple[str, int, bool, bool, int, int], bool] = {}
            for old_gk, parts in vis_groups.items():
                tk, mi, is_a, is_d, tx, tz = old_gk
                old_tier = group_arch_tier.get(old_gk, 1)
                old_tree = group_is_tree.get(old_gk, False)
                old_gbb = group_is_grass_bb.get(old_gk, False)
                old_decal = group_is_decal.get(old_gk, False)
                if tk in atlas_remap:
                    ak, u0, v0, uw, vh, do_tri_wrap, atlas_is_a = atlas_remap[tk]
                    remapped_parts = []
                    for pp, nn, uvp, ii in parts:
                        if len(uvp) > 0 and len(ii) >= 3:
                            u_min_p, u_max_p = float(uvp[:, 0].min()), float(uvp[:, 0].max())
                            v_min_p, v_max_p = float(uvp[:, 1].min()), float(uvp[:, 1].max())
                            if do_tri_wrap and ((u_max_p - u_min_p) > 1.15 or (v_max_p - v_min_p) > 1.15):
                                tris_w = ii.reshape(-1, 3)
                                tu = uvp[tris_w, 0]
                                tv = uvp[tris_w, 1]
                                su = np.floor(tu.mean(axis=1, keepdims=True))
                                sv = np.floor(tv.mean(axis=1, keepdims=True))
                                tu_w = np.clip(tu - su, 0.002, 0.998)
                                tv_w = np.clip(tv - sv, 0.002, 0.998)
                                big_u = (tu.max(axis=1) - tu.min(axis=1)) > 1.0
                                if np.any(big_u):
                                    tu_w[big_u] = np.clip(np.mod(tu[big_u], 1.0), 0.002, 0.998)
                                big_v = (tv.max(axis=1) - tv.min(axis=1)) > 1.0
                                if np.any(big_v):
                                    tv_w[big_v] = np.clip(np.mod(tv[big_v], 1.0), 0.002, 0.998)
                                flat_i = tris_w.reshape(-1)
                                pp = pp[flat_i]
                                nn = nn[flat_i]
                                uv_new = np.stack([u0 + tu_w.reshape(-1) * uw, v0 + tv_w.reshape(-1) * vh], axis=1).astype(np.float32)
                                ii = np.arange(len(flat_i), dtype=np.uint32)
                            else:
                                u_off = math.floor(0.5 * (u_min_p + u_max_p))
                                v_off = math.floor(0.5 * (v_min_p + v_max_p))
                                un = np.clip(uvp[:, 0] - u_off, 0.002, 0.998)
                                vn = np.clip(uvp[:, 1] - v_off, 0.002, 0.998)
                                uv_new = np.stack([u0 + un * uw, v0 + vn * vh], axis=1).astype(np.float32)
                        else:
                            uv_new = uvp
                        remapped_parts.append((pp, nn, uv_new, ii))
                    nk = (ak, mi, atlas_is_a, is_d, tx, tz)
                    new_vis_groups.setdefault(nk, []).extend(remapped_parts)
                    new_arch_tier[nk] = max(new_arch_tier.get(nk, 0), old_tier)
                    if old_tree:
                        new_is_tree[nk] = True
                    if old_gbb:
                        new_is_grass_bb[nk] = True
                    if old_decal:
                        new_is_decal[nk] = True
                    if ak not in new_used:
                        new_used[ak] = (len(new_used), atlas_is_a)
                    elif atlas_is_a and not new_used[ak][1]:
                        new_used[ak] = (new_used[ak][0], True)
                else:
                    nk = (tk, mi, is_a, is_d, tx, tz)
                    new_vis_groups.setdefault(nk, []).extend(parts)
                    new_arch_tier[nk] = max(new_arch_tier.get(nk, 0), old_tier)
                    if old_tree:
                        new_is_tree[nk] = True
                    if old_gbb:
                        new_is_grass_bb[nk] = True
                    if old_decal:
                        new_is_decal[nk] = True
                    if tk not in new_used:
                        new_used[tk] = (len(new_used), is_a)
                    elif is_a and not new_used[tk][1]:
                        new_used[tk] = (new_used[tk][0], True)
            vis_groups = new_vis_groups
            used_tex_keys = new_used
            group_arch_tier = new_arch_tier
            group_is_tree = new_is_tree
            group_is_grass_bb = new_is_grass_bb
            group_is_decal = new_is_decal
            total_raw_vis_verts = sum(sum(len(p) for p, _n, _u, _i in pts) for pts in vis_groups.values())

    # Chunk-count consolidation for mega-tracks (>820 spatial-material groups, e.g. guangzhou_gic, macau, acf_shanghainfs):
    # coarsen tile grid (2x -> 4x) for groups sharing the exact same (tkey, mat_idx, is_alpha, is_double)
    # so total emitted M3G chunks stay strictly <= 950 (lean draw calls & lean PVS on Switch)!
    if len(vis_groups) > 820:
        for div in (2, 4, 8):
            if len(vis_groups) <= 820:
                break
            merged_vg: dict[tuple[str, int, bool, bool, int, int], list[tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]]] = {}
            merged_at: dict[tuple[str, int, bool, bool, int, int], int] = {}
            merged_tr: dict[tuple[str, int, bool, bool, int, int], bool] = {}
            merged_gbb: dict[tuple[str, int, bool, bool, int, int], bool] = {}
            merged_dc: dict[tuple[str, int, bool, bool, int, int], bool] = {}
            for gk, parts in vis_groups.items():
                tk, mi, is_a, is_d, tx, tz = gk
                nk = (tk, mi, is_a, is_d, tx // div, tz // div)
                merged_vg.setdefault(nk, []).extend(parts)
                merged_at[nk] = max(merged_at.get(nk, 0), group_arch_tier.get(gk, 1))
                if group_is_tree.get(gk, False):
                    merged_tr[nk] = True
                if group_is_grass_bb.get(gk, False):
                    merged_gbb[nk] = True
                if group_is_decal.get(gk, False):
                    merged_dc[nk] = True
            vis_groups = merged_vg
            group_arch_tier = merged_at
            group_is_tree = merged_tr
            group_is_grass_bb = merged_gbb
            group_is_decal = merged_dc

    # Compute separate road, terrain, 3D grass billboard, and scenery budgets so NEITHER road/terrain NOR
    # guardrails/buildings ever get crushed by 1M+ bbGrass tuft verts!
    total_road_verts = sum(
        sum(len(p) for p, _n, _uv, _i in parts)
        for (_tk, mi, _ia, _id, _tx, _tz), parts in vis_groups.items()
        if mi == 0
    )
    total_terrain_verts = sum(
        sum(len(p) for p, _n, _uv, _i in parts)
        for (_tk, mi, _ia, _id, _tx, _tz), parts in vis_groups.items()
        if mi == 1
    )
    total_grass_bb_verts = sum(
        sum(len(p) for p, _n, _uv, _i in parts)
        for gk, parts in vis_groups.items()
        if group_is_grass_bb.get(gk, False)
    )
    grass_bb_budget = min(total_grass_bb_verts, 34000)
    grass_bb_scale = min(1.0, float(grass_bb_budget) / float(max(1, total_grass_bb_verts)))
    total_ground_verts = total_road_verts + total_terrain_verts
    total_other_verts = max(1, total_raw_vis_verts - total_ground_verts - total_grass_bb_verts)
    vert_budget_scale = min(1.0, float(max_total_verts) / max(float(total_raw_vis_verts), 1.0))
    _road_cap_frac = 0.36 if total_road_verts > 2_000_000 else 0.55
    if total_road_verts <= int(max_total_verts * _road_cap_frac):
        road_budget_scale = 1.0
    else:
        road_budget_scale = min(1.0, float(max_total_verts * _road_cap_frac) / float(max(1, total_road_verts)))
    rem_after_road = max(90000, max_total_verts - int(total_road_verts * road_budget_scale) - grass_bb_budget)
    if total_terrain_verts <= int(rem_after_road * 0.55):
        terrain_budget_scale = 1.0
    else:
        terrain_budget_scale = min(1.0, float(rem_after_road * 0.55) / float(max(1, total_terrain_verts)))
    rem_for_scenery = max(75000, rem_after_road - int(total_terrain_verts * terrain_budget_scale))
    other_budget_scale = min(1.0, float(rem_for_scenery) * 1.35 / float(total_other_verts))
    log(
        f"[AC->RR3 Track] Merged into {len(vis_groups)} spatial-material chunks "
        f"(raw={total_raw_vis_verts:,} verts [road={total_road_verts:,}, terrain={total_terrain_verts:,}, "
        f"grass_bb={total_grass_bb_verts:,}->{grass_bb_budget:,}], "
        f"road_scale={road_budget_scale:.2f}, terrain_scale={terrain_budget_scale:.2f}, "
        f"scenery_scale={other_budget_scale:.2f}, unique_tex={len(used_tex_keys)})"
    )

    # Build centerline spline FIRST so heavily-decimated photogrammetry tracks can also receive a
    # watertight dark-asphalt visual road underlay ribbon right beneath the road mesh!
    is_open_loop = False
    if ai_spline is not None and len(ai_spline.points) >= 8:
        sp_pts = ai_spline.points.astype(np.float64) - center_shift
        sp_lw = ai_spline.left_widths.astype(np.float64)
        sp_rw = ai_spline.right_widths.astype(np.float64)
        gap_m = float(np.linalg.norm(sp_pts[0] - sp_pts[-1]))
        is_open_loop = gap_m > 80.0
        if not is_open_loop:
            anchor = time0_mid if time0_mid is not None else sp_pts[0]
            sp_pts, sp_lw, sp_rw = _align_loop_to_start(sp_pts, sp_lw, sp_rw, anchor, start_fwd)
            # In RR3, start_spline[0] is the start/finish line JUST AHEAD of gridPosition 1 (P1),
            # so P1..P22 sit behind start_spline[0] on the start straight and rolling-start Hotlaps
            # spawn cleanly on the straight instead of in a pre-grid chicane (fixes ks_nordschleife
            # where AC_TIME_0 is at the exit of Hohenrain chicane 160m BEHIND AC_START_0!).
            if grid_pos and len(sp_pts) >= 16:
                d2_p1 = (sp_pts[:, 0] - grid_pos[0][0]) ** 2 + (sp_pts[:, 2] - grid_pos[0][2]) ** 2
                idx_p1 = int(np.argmin(d2_p1))
                # If P1 lies ahead of sp_pts[0] in the first 15% of the lap (>40m ahead), advance sp_pts[0]
                # to ~15m ahead of P1 so P1..P22 sit cleanly behind the start/finish line!
                if 0 < idx_p1 < max(4, int(len(sp_pts) * 0.15)):
                    seg_p1 = np.linalg.norm(np.diff(sp_pts[: idx_p1 + 1, [0, 2]], axis=0), axis=1)
                    if float(seg_p1.sum()) > 40.0:
                        # Advance ~15m past P1 along sp_pts
                        adv_idx = idx_p1
                        adv_d = 0.0
                        while adv_d < 15.0 and (adv_idx + 1) < len(sp_pts):
                            adv_d += float(math.hypot(sp_pts[adv_idx + 1, 0] - sp_pts[adv_idx, 0], sp_pts[adv_idx + 1, 2] - sp_pts[adv_idx, 2]))
                            adv_idx += 1
                        sp_pts = np.roll(sp_pts, -adv_idx, axis=0)
                        sp_lw = np.roll(sp_lw, -adv_idx)
                        sp_rw = np.roll(sp_rw, -adv_idx)
                        log(f"[AC->RR3 Track] Aligned start_spline[0] to +15m ahead of AC_START_0 (P1 was {float(seg_p1.sum()):.0f}m ahead of AC_TIME_0).")
        elif grid_pos:
            d_start = float(np.linalg.norm(sp_pts[0] - grid_pos[0]))
            d_end = float(np.linalg.norm(sp_pts[-1] - grid_pos[0]))
            if d_end < d_start:
                sp_pts = sp_pts[::-1].copy()
                sp_lw, sp_rw = sp_rw[::-1].copy(), sp_lw[::-1].copy()
    else:
        # First try tracing the REAL road centerline loop directly from AC 1ROAD physics meshes
        # (fixes guangzhou_gic 5racesurface+9ROAD99 & fugang_sari 1ROAD instead of falling back to a 502m circle!).
        cam0_pos = None
        cam_ini_cands = [
            track_dir / chosen_layout / "data" / "cameras.ini" if chosen_layout else track_dir / "data" / "cameras.ini",
            track_dir / "data" / "cameras.ini",
        ]
        for cp_ini in cam_ini_cands:
            if cp_ini.is_file():
                try:
                    parsed_cam = ac_kn5.parse_ac_ini(cp_ini.read_text(encoding="utf-8", errors="replace"))
                    p_str = parsed_cam.get("CAMERA_0", {}).get("POSITION", "")
                    vals = [float(x.strip()) for x in p_str.split(",") if x.strip()]
                    if len(vals) == 3:
                        cam0_pos = np.array(vals, dtype=np.float64) - center_shift
                        break
                except Exception:
                    pass
        pit_pos0 = None
        for d in all_dummies:
            if d.name.upper() == "AC_PIT_0":
                pit_pos0 = d.world_pos - center_shift
                break
        road_anchor = time0_mid if time0_mid is not None else (grid_pos[0] if grid_pos else (cam0_pos if cam0_pos is not None else pit_pos0))
        traced = _extract_centerline_from_road_mesh(
            phys_verts_list, phys_tris_list, phys_flags_list, road_anchor, start_fwd
        )
        if traced is None:
            traced = _extract_skeleton_circuit_loop(
                phys_verts_list, phys_tris_list, phys_flags_list, phys_mesh_names, road_anchor
            )
            if traced is not None:
                log(f"[AC->RR3 Track] Extracted real road centerline loop via 2D road-mask skeleton ({len(traced[0])} pts).")
        else:
            log(f"[AC->RR3 Track] Traced real road centerline loop from 1ROAD physics mesh ({len(traced[0])} pts).")
        if traced is not None:
            sp_pts, sp_lw, sp_rw = traced
            if road_anchor is not None:
                sp_pts, sp_lw, sp_rw = _align_loop_to_start(sp_pts, sp_lw, sp_rw, road_anchor, start_fwd)
        else:
            # Last-resort fallback loop when track has neither fast_lane.ai nor 1ROAD physics mesh
            base_p = grid_pos[0] if grid_pos else np.zeros(3, dtype=np.float64)
            fx, fz = (float(start_fwd[0]), float(start_fwd[2])) if start_fwd is not None else (0.0, -1.0)
            flen = math.hypot(fx, fz) or 1.0
            fx, fz = fx / flen, fz / flen
            lx, lz = fz, -fx
            r = 80.0
            cx_c, cz_c = base_p[0] + lx * r, base_p[2] + lz * r
            ang0 = math.atan2(base_p[2] - cz_c, base_p[0] - cx_c)
            sgn = 1.0 if (-math.sin(ang0) * fx + math.cos(ang0) * fz) >= 0.0 else -1.0
            ang = ang0 + sgn * np.linspace(0.0, 2.0 * math.pi, 64, endpoint=False)
            sp_pts = np.stack([cx_c + r * np.cos(ang), np.full_like(ang, base_p[1]), cz_c + r * np.sin(ang)], axis=1)
            sp_lw = np.full(len(sp_pts), 8.0)
            sp_rw = np.full(len(sp_pts), 8.0)

    # Auto-align sp_pts[:, 1] to REAL visual road surface BEFORE building visual underlays, shoulder
    # skirts, height-filtering physics tris, or building FMC!
    # Fixes tracks whose AC fast_lane.ai / synthetic spline floats 0.5m..11.5m above the visual road
    # (e.g. la_canyons_mt_wilson_downhill +0.53m, indianapolis_sp +11.5m, harugahara_touge +0.51m)!
    vis_g_v = np.vstack(vis_ground_v_list) if vis_ground_v_list else None
    vis_g_t = np.vstack(vis_ground_t_list) if vis_ground_t_list else None
    if vis_g_v is not None and vis_g_t is not None and len(vis_g_t) > 0 and len(sp_pts) >= 8:
        _vg0 = vis_g_v[vis_g_t[:, 0]]
        _vg1 = vis_g_v[vis_g_t[:, 1]]
        _vg2 = vis_g_v[vis_g_t[:, 2]]
        _fn_vg = np.cross(_vg1 - _vg0, _vg2 - _vg0)
        _fl_vg = np.linalg.norm(_fn_vg, axis=1)
        _hz_vg = (_fl_vg > 1e-5) & (np.abs(_fn_vg[:, 1]) > 0.45 * _fl_vg)
        if int(_hz_vg.sum()) > 10:
            _a0, _a1, _a2 = _vg0[_hz_vg], _vg1[_hz_vg], _vg2[_hz_vg]
            _vx0 = np.minimum(np.minimum(_a0[:, 0], _a1[:, 0]), _a2[:, 0])
            _vx1 = np.maximum(np.maximum(_a0[:, 0], _a1[:, 0]), _a2[:, 0])
            _vz0 = np.minimum(np.minimum(_a0[:, 2], _a1[:, 2]), _a2[:, 2])
            _vz1 = np.maximum(np.maximum(_a0[:, 2], _a1[:, 2]), _a2[:, 2])
            _probe_i = np.linspace(0, len(sp_pts) - 1, min(32, len(sp_pts)), dtype=int)
            _dy_list = []
            for _pi in _probe_i:
                _px, _py, _pz = float(sp_pts[_pi, 0]), float(sp_pts[_pi, 1]), float(sp_pts[_pi, 2])
                _m = (_vx0 <= _px + 0.05) & (_vx1 >= _px - 0.05) & (_vz0 <= _pz + 0.05) & (_vz1 >= _pz - 0.05)
                if not np.any(_m):
                    continue
                _b0, _b1, _b2 = _a0[_m], _a1[_m], _a2[_m]
                _abx, _abz = _b1[:, 0] - _b0[:, 0], _b1[:, 2] - _b0[:, 2]
                _acx, _acz = _b2[:, 0] - _b0[:, 0], _b2[:, 2] - _b0[:, 2]
                _det = _abx * _acz - _abz * _acx
                _ok = np.abs(_det) > 1e-6
                if not np.any(_ok):
                    continue
                _apx, _apz = _px - _b0[_ok, 0], _pz - _b0[_ok, 2]
                _u = (_apx * _acz[_ok] - _apz * _acx[_ok]) / _det[_ok]
                _v = (_abx[_ok] * _apz - _abz[_ok] * _apx) / _det[_ok]
                _in = (_u >= -0.02) & (_v >= -0.02) & (_u + _v <= 1.02)
                if not np.any(_in):
                    continue
                _ys = _b0[_ok][_in, 1] + _u[_in] * (_b1[_ok][_in, 1] - _b0[_ok][_in, 1]) + _v[_in] * (_b2[_ok][_in, 1] - _b0[_ok][_in, 1])
                _cand_y = _ys[np.abs(_ys - _py) < 40.0]
                if len(_cand_y) > 0:
                    _best_y = float(_cand_y[int(np.argmin(np.abs(_cand_y - _py)))])
                    _dy_list.append(_best_y - _py)
            if (
                len(_dy_list) >= 6
                and abs(float(np.median(_dy_list))) > 0.35
                and float(np.percentile(_dy_list, 75) - np.percentile(_dy_list, 25)) < 1.5
            ):
                _med_dy = float(np.median(_dy_list))
                log(f"[AC->RR3 Track] Auto-aligning spline Y to visual road (median delta={_med_dy:+.2f}m across {len(_dy_list)} stations)!")
                _new_y = sp_pts[:, 1].copy() + _med_dy
                for _i in range(len(sp_pts)):
                    _px, _py, _pz = float(sp_pts[_i, 0]), float(_new_y[_i]), float(sp_pts[_i, 2])
                    _m = (_vx0 <= _px + 0.05) & (_vx1 >= _px - 0.05) & (_vz0 <= _pz + 0.05) & (_vz1 >= _pz - 0.05)
                    if not np.any(_m):
                        continue
                    _b0, _b1, _b2 = _a0[_m], _a1[_m], _a2[_m]
                    _abx, _abz = _b1[:, 0] - _b0[:, 0], _b1[:, 2] - _b0[:, 2]
                    _acx, _acz = _b2[:, 0] - _b0[:, 0], _b2[:, 2] - _b0[:, 2]
                    _det = _abx * _acz - _abz * _acx
                    _ok = np.abs(_det) > 1e-6
                    if not np.any(_ok):
                        continue
                    _apx, _apz = _px - _b0[_ok, 0], _pz - _b0[_ok, 2]
                    _u = (_apx * _acz[_ok] - _apz * _acx[_ok]) / _det[_ok]
                    _v = (_abx[_ok] * _apz - _abz[_ok] * _apx) / _det[_ok]
                    _in = (_u >= -0.02) & (_v >= -0.02) & (_u + _v <= 1.02)
                    if not np.any(_in):
                        continue
                    _ys = _b0[_ok][_in, 1] + _u[_in] * (_b1[_ok][_in, 1] - _b0[_ok][_in, 1]) + _v[_in] * (_b2[_ok][_in, 1] - _b0[_ok][_in, 1])
                    _cand_y = _ys[np.abs(_ys - _py) < 8.0]
                    if len(_cand_y) > 0:
                        _new_y[_i] = float(_cand_y[int(np.argmin(np.abs(_cand_y - _py)))])
                sp_pts = sp_pts.copy()
                sp_pts[:, 1] = _new_y

    # Giant open-world/freeroam corridor culling (e.g. LA Canyons 42km valley when driving 11km Mt Wilson):
    # drop unseen spatial chunks far outside the active layout's route corridor BEFORE vertex budgeting so
    # the actual driven route stays crisp & watertight instead of triggering destructive Stage 7e 8m welding!
    if total_raw_vis_verts > 900_000 and len(sp_pts) >= 16:
        _corr_sp_xz = sp_pts[:: max(1, len(sp_pts) // 320)][:, [0, 2]]
        kept_vg = {}
        dropped_chunks = 0
        dropped_verts = 0
        for gk_c, parts_c in vis_groups.items():
            _tk_c, mi_c, _ia_c, _id_c, _tx_c, _tz_c = gk_c
            c_pts_c = np.vstack([p[:: max(1, len(p) // 16)][:, [0, 2]] for p, _n, _u, _i in parts_c if len(p) > 0])
            if len(c_pts_c) > 0:
                step_c = max(1, len(c_pts_c) // 48)
                sub_c = c_pts_c[::step_c]
                d2_c = (sub_c[:, 0:1] - _corr_sp_xz[None, :, 0]) ** 2 + (sub_c[:, 1:2] - _corr_sp_xz[None, :, 1]) ** 2
                d_min_c = float(np.sqrt(d2_c.min()))
                max_keep_d = 620.0 if mi_c == 1 else 450.0
                if d_min_c > max_keep_d:
                    dropped_chunks += 1
                    dropped_verts += sum(len(p) for p, _n, _u, _i in parts_c)
                    continue
            kept_vg[gk_c] = parts_c
        if dropped_chunks > 0 and kept_vg:
            vis_groups = kept_vg
            total_raw_vis_verts = sum(sum(len(p) for p, _n, _u, _i in pts) for pts in vis_groups.values())
            total_road_verts = sum(sum(len(p) for p, _n, _u, _i in pts) for (_tk, mi, _ia, _id, _tx, _tz), pts in vis_groups.items() if mi == 0)
            total_terrain_verts = sum(sum(len(p) for p, _n, _u, _i in pts) for (_tk, mi, _ia, _id, _tx, _tz), pts in vis_groups.items() if mi == 1)
            total_grass_bb_verts = sum(sum(len(p) for p, _n, _u, _i in pts) for gk, pts in vis_groups.items() if group_is_grass_bb.get(gk, False))
            grass_bb_budget = min(total_grass_bb_verts, 34000)
            grass_bb_scale = min(1.0, float(grass_bb_budget) / float(max(1, total_grass_bb_verts)))
            total_ground_verts = total_road_verts + total_terrain_verts
            total_other_verts = max(1, total_raw_vis_verts - total_ground_verts - total_grass_bb_verts)
            _road_cap_frac = 0.36 if total_road_verts > 2_000_000 else 0.55
            road_budget_scale = 1.0 if total_road_verts <= int(max_total_verts * _road_cap_frac) else min(1.0, float(max_total_verts * _road_cap_frac) / float(max(1, total_road_verts)))
            rem_after_road = max(90000, max_total_verts - int(total_road_verts * road_budget_scale) - grass_bb_budget)
            terrain_budget_scale = 1.0 if total_terrain_verts <= int(rem_after_road * 0.55) else min(1.0, float(rem_after_road * 0.55) / float(max(1, total_terrain_verts)))
            rem_for_scenery = max(75000, rem_after_road - int(total_terrain_verts * terrain_budget_scale))
            other_budget_scale = min(1.0, float(rem_for_scenery) * 1.35 / float(total_other_verts))
            log(f"[AC->RR3 Track] Corridor-culled {dropped_chunks} off-route chunks ({dropped_verts:,} verts); remaining raw={total_raw_vis_verts:,} verts (terrain_scale={terrain_budget_scale:.2f}).")

    # Add a watertight dark-asphalt visual road ribbon ONLY when road geometry was actually decimated
    # (road_budget_scale < 0.85) OR missing on partial-decrypt tracks (total_road_verts < 500).
    # Add a watertight dark-asphalt visual road ribbon when road geometry was decimated (road_budget_scale < 0.85),
    # missing (total_road_verts < 500), OR cracked/non-watertight in source KN5 (tris/verts < 1.45, e.g. glava-zete
    # teren_SUB3 with 30,498 tris / 33,517 verts where diagonal blue sky stripes punch through the asphalt!).
    # Never float a procedural ribbon over 100%-undecimated watertight AC asphalt (fixes st_simingtk_lyz_down!).
    total_road_tris = sum(sum(len(ii) // 3 for _p, _n, _u, ii in pts) for (_tk, mi, _ia, _id, _tx, _tz), pts in vis_groups.items() if mi == 0)
    is_missing_road = total_road_verts < 500
    is_cracked_road = (total_road_verts >= 500) and (total_road_tris < int(total_road_verts * 1.45))
    is_mega_seam_guard = (total_raw_vis_verts > 900_000) and (total_road_verts >= 500)
    if (road_budget_scale < 0.88 or is_missing_road or is_cracked_road or is_mega_seam_guard) and len(sp_pts) >= 8:
        vr_p, vr_n, vr_uv, vr_i = _build_visual_road_ribbon(
            sp_pts,
            sp_lw,
            sp_rw,
            closed=not is_open_loop,
            max_half_width=7.5 if is_missing_road else 0.0,
        )
        if not is_missing_road:
            # Tuck 6.5cm below visual road Y (zero z-fighting with opaque road on top; seals any road-edge seam!)
            vr_p[:, 1] -= 0.040
        else:
            vr_p[:, 1] += 0.015  # flush with spline surface when serving as primary visual road
        rb_tk = "__ac_road_underlay"
        composite_tex_cache[rb_tk] = _make_procedural_asphalt_tex(256)
        tex_source_map[rb_tk] = (rb_tk, 1.0)
        if rb_tk not in used_tex_keys:
            used_tex_keys[rb_tk] = (len(used_tex_keys), False)
        vis_groups[(rb_tk, 0, False, True, 0, 0)] = [(vr_p, vr_n, vr_uv, vr_i)]

    # Watertight roadside embankment/shoulder skirt for mountain/open-world routes:
    # seals any road-edge-to-terrain seams so blue sky NEVER peeks right beside the asphalt white line!
    if (is_open_loop or total_terrain_verts > 250_000) and len(sp_pts) >= 8:
        sk_p, sk_n, sk_uv, sk_i = _build_roadside_shoulder_skirt(
            sp_pts, sp_lw, sp_rw, closed=not is_open_loop
        )
        # Prefer the track's own macro terrain texture (exact color/grain match!) if present
        macro_tkey = next((k for k in composite_tex_cache if "_macro_" in k), None)
        sk_tk = "__ac_shoulder_skirt"
        if macro_tkey is not None:
            composite_tex_cache[sk_tk] = composite_tex_cache[macro_tkey]
        else:
            composite_tex_cache[sk_tk] = _make_procedural_canyon_earth_tex(256)
        tex_source_map[sk_tk] = (sk_tk, 1.0)
        if sk_tk not in used_tex_keys:
            used_tex_keys[sk_tk] = (len(used_tex_keys), False)
        vis_groups[(sk_tk, 1, False, True, 0, 0)] = [(sk_p, sk_n, sk_uv, sk_i)]

    # Build Track M3G mesh specs + exact 1-to-1 per-chunk AABBs for PVS.
    # Sort opaque road/ground groups FIRST, opaque scenery second, alpha-blended trees/fences last,
    # and run wrap_mesh_uvs_for_m3g() BEFORE split_mesh_spec() so PVS mesh indices match hatch.m3g 100%!
    track_meshes: list[m3g.M3gMeshSpec] = []
    mesh_aabbs: list[tuple[np.ndarray, np.ndarray]] = []
    mesh_tier_dmin: list[tuple[int, float]] = []
    chunk_id = 0

    # Pre-compute distance-to-spline & role priority weights for scenery/foliage chunks (mat_idx 2 & 3)
    # using full KN5+node+material+texture role classification (group_arch_tier & group_is_tree):
    # - Major architecture (pit buildings, grandstands, canopies, walls, glass facades) gets TOP priority
    #   and gentle UV-preserving decimation so buildings NEVER shred into Swiss-cheese holes!
    # - Trees/foliage (ksTree) NEVER get vertex-welded; they are thinned whole-tree cleanly!
    # - Dense micro-props (st_cerw pit crew, far barbed wire, crowds, rocksub) never starve the circuit!
    sp_sub_xz = sp_pts[:: max(1, len(sp_pts) // 400)][:, [0, 2]] if len(sp_pts) >= 4 else np.zeros((1, 2), dtype=np.float64)
    total_tree_verts = sum(sum(len(p) for p, _n, _u, _i in pts) for gk, pts in vis_groups.items() if group_is_tree.get(gk, False) and not group_is_grass_bb.get(gk, False))
    use_ded_tree_budget = total_tree_verts > 350_000
    tree_budget_cap = min(total_tree_verts, int(max_total_verts * 0.22)) if use_ded_tree_budget else total_tree_verts
    tree_budget_scale = (min(1.0, float(tree_budget_cap) / float(max(1, total_tree_verts))) if use_ded_tree_budget else 1.0)
    if use_ded_tree_budget:
        rem_for_scenery = max(75000, rem_for_scenery - tree_budget_cap)
        log(f"[AC->RR3 Track] Dedicated tree budget enabled: {total_tree_verts:,} -> {tree_budget_cap:,} verts (scale={tree_budget_scale:.3f}).")
    scenery_weights: dict[tuple[str, int, bool, bool, int, int], float] = {}
    scenery_dmin: dict[tuple[str, int, bool, bool, int, int], float] = {}
    terrain_dmed: dict[tuple[str, int, bool, bool, int, int], float] = {}
    weighted_scenery_verts = 0.0
    is_giant_scenery = total_other_verts > 500_000
    for gkey, parts in vis_groups.items():
        tk_g, mi_g, _ia_g, _id_g, _tx_g, _tz_g = gkey
        if mi_g not in (1, 2, 3) or group_is_grass_bb.get(gkey, False):
            continue
        if use_ded_tree_budget and group_is_tree.get(gkey, False):
            continue
        nv_g = sum(len(p) for p, _n, _uv, _i in parts)
        # Fast mean XZ from first vertices of parts
        c_pts_g = np.vstack([p[:: max(1, len(p) // 16)][:, [0, 2]] for p, _n, _uv, _i in parts if len(p) > 0])
        if len(c_pts_g) > 0:
            if mi_g == 1:
                # For terrain/shoulder strips (mat_idx==1), measure BOTH closest vertex (protects narrow
                # roadside shoulders like Irohazaka iro_cementside1) AND median distance (so giant 450m
                # mountain massif tiles on LA Canyons / Mountain Route still weld cleanly far from road!).
                step_t = max(1, len(c_pts_g) // 64)
                sub_t = c_pts_g[::step_t]
                d2_t = (sub_t[:, 0:1] - sp_sub_xz[None, :, 0]) ** 2 + (sub_t[:, 1:2] - sp_sub_xz[None, :, 1]) ** 2
                d_per_pt = np.sqrt(d2_t.min(axis=1))
                d_min = float(d_per_pt.min())
                scenery_dmin[gkey] = d_min
                terrain_dmed[gkey] = float(np.median(d_per_pt))
                continue
            cx_g, cz_g = float(c_pts_g[:, 0].mean()), float(c_pts_g[:, 1].mean())
            d_min = float(np.sqrt(((sp_sub_xz[:, 0] - cx_g) ** 2 + (sp_sub_xz[:, 1] - cz_g) ** 2).min()))
        else:
            d_min = 0.0
        scenery_dmin[gkey] = d_min
        if mi_g == 1:
            continue
        a_tier = group_arch_tier.get(gkey, 1)
        is_tr = group_is_tree.get(gkey, False)
        is_dc = group_is_decal.get(gkey, False)
        if is_dc:
            w_g = 6.0   # Road-to-grass/gravel transition border strips & skidmarks stay 100% crisp!
        elif is_giant_scenery and a_tier == 0 and d_min > 140.0:
            w_g = 0.0   # Cull far-field invisible micro-clutter (pit crew / spectators / distant cones / far RVs)
        elif is_giant_scenery and a_tier == 0:
            w_g = 0.20  # Near micro-props & ultra-dense 3D tire-cylinder stacks stay compact!
        elif a_tier == 2 and d_min <= 185.0:
            w_g = 8.0   # Guardrails, concrete walls, tire barriers, catch fences, pit buildings & sponsor signs!
        elif a_tier == 2:
            w_g = 2.6
        elif is_tr and d_min <= 115.0:
            w_g = 2.8   # Roadside trees stay lush & intact via whole-tree thinning
        elif is_tr:
            w_g = 0.90
        elif mi_g == 3 and d_min <= 45.0:
            w_g = 4.2   # Keep near-track buildings & overpasses sharp vs distant >150m scenery!
        elif mi_g == 3 and d_min <= 115.0:
            w_g = 2.4
        elif mi_g == 2 and d_min <= 95.0:
            w_g = 1.6
        elif d_min <= 220.0:
            w_g = 0.50
        else:
            w_g = 0.18
        scenery_weights[gkey] = w_g
        weighted_scenery_verts += float(nv_g) * w_g

    weighted_scenery_scale = min(1.0, float(rem_for_scenery) * 0.92 / max(weighted_scenery_verts, 1.0))

    def _wrap_track_mesh_uvs(
        spec_w: m3g.M3gMeshSpec,
        max_extra_tris: int = 4000,
        max_passes: int = 6,
    ) -> m3g.M3gMeshSpec:
        """Track-safe bounded UV bisection + 4-unit block wrap (prevents 200k-tri explosion on giant street walls)."""
        pos_w = np.asarray(spec_w.positions, dtype=np.float32).reshape(-1, 3)
        nrm_w = np.asarray(spec_w.normals, dtype=np.float32).reshape(-1, 3)
        uv0_w = np.asarray(spec_w.uv0, dtype=np.float32).reshape(-1, 2)
        idx_w = np.asarray(spec_w.indices, dtype=np.uint32).reshape(-1)
        tcnt = len(idx_w) // 3
        if tcnt == 0 or len(pos_w) < 3:
            return spec_w
        if not np.all(np.isfinite(uv0_w)):
            uv0_w = np.nan_to_num(uv0_w, nan=0.0, posinf=0.0, neginf=0.0)
        if float(np.max(np.abs(uv0_w))) <= 15.0:
            return spec_w
        tris_w = idx_w[: tcnt * 3].reshape(-1, 3)
        col_w = np.asarray(spec_w.colors, dtype=np.float32).reshape(-1, 3) if spec_w.colors is not None else None
        uv1_w = np.asarray(spec_w.uv1, dtype=np.float32).reshape(-1, 2) if spec_w.uv1 is not None else None
        tris_cap = min(tcnt + max_extra_tris, 32000)
        for _ in range(max_passes):
            ua = uv0_w[tris_w[:, 0], 0]; ub = uv0_w[tris_w[:, 1], 0]; uc = uv0_w[tris_w[:, 2], 0]
            va = uv0_w[tris_w[:, 0], 1]; vb = uv0_w[tris_w[:, 1], 1]; vc = uv0_w[tris_w[:, 2], 1]
            e0 = np.maximum(np.abs(ub - ua), np.abs(vb - va))
            e1 = np.maximum(np.abs(uc - ub), np.abs(vc - vb))
            e2 = np.maximum(np.abs(ua - uc), np.abs(va - vc))
            big = np.maximum(np.maximum(e0, e1), e2) > 12.0
            nb = int(big.sum())
            if nb == 0 or (len(tris_w) + nb > tris_cap):
                break
            keep_t = tris_w[~big]
            sub_t = tris_w[big]
            a, b, c = sub_t[:, 0], sub_t[:, 1], sub_t[:, 2]
            which = np.argmax(np.stack([e0[big], e1[big], e2[big]], axis=1), axis=1)
            ep0 = np.where(which == 0, a, np.where(which == 1, b, c))
            ep1 = np.where(which == 0, b, np.where(which == 1, c, a))
            lo = np.minimum(ep0, ep1).astype(np.uint64)
            hi = np.maximum(ep0, ep1).astype(np.uint64)
            _, ef, ei_u = np.unique((lo << np.uint64(32)) | hi, return_index=True, return_inverse=True)
            up0, up1 = ep0[ef], ep1[ef]
            base = len(pos_w)
            pos_w = np.vstack([pos_w, 0.5 * (pos_w[up0] + pos_w[up1])])
            nn = nrm_w[up0] + nrm_w[up1]
            nl = np.linalg.norm(nn, axis=1, keepdims=True)
            nrm_w = np.vstack([nrm_w, np.where(nl > 1e-6, nn / np.maximum(nl, 1e-6), np.array([0.0, 1.0, 0.0], dtype=np.float32))])
            uv0_w = np.vstack([uv0_w, 0.5 * (uv0_w[up0] + uv0_w[up1])])
            if col_w is not None:
                col_w = np.vstack([col_w, 0.5 * (col_w[up0] + col_w[up1])])
            if uv1_w is not None:
                uv1_w = np.vstack([uv1_w, 0.5 * (uv1_w[up0] + uv1_w[up1])])
            mid = (base + ei_u).astype(np.uint32)
            t1 = np.stack([a, np.where(which == 0, mid, b), np.where(which == 0, c, mid)], axis=1)
            t2 = np.stack([np.where(which == 1, a, mid), np.where(which == 1, mid, b), c], axis=1)
            tris_w = np.vstack([keep_t, t1, t2])
        # Vertex-consistent 16-unit UV block wrap: triangles whose 3 corners share the same per-vertex block keep
        # their shared vertices fully welded (zero duplication); only block-straddling triangles get a per-triangle
        # block (|uv| <= 8 + span/2 <= 14 < 15.99 int16 limit). Avoids the ~3x un-indexing blowup of 4-unit blocks.
        _B = 16.0
        vbu = np.rint(uv0_w[:, 0].astype(np.float64) / _B).astype(np.int64)
        vbv = np.rint(uv0_w[:, 1].astype(np.float64) / _B).astype(np.int64)
        same_u = (vbu[tris_w[:, 0]] == vbu[tris_w[:, 1]]) & (vbu[tris_w[:, 1]] == vbu[tris_w[:, 2]])
        same_v = (vbv[tris_w[:, 0]] == vbv[tris_w[:, 1]]) & (vbv[tris_w[:, 1]] == vbv[tris_w[:, 2]])
        tri_um = 0.5 * (uv0_w[tris_w, 0].min(axis=1) + uv0_w[tris_w, 0].max(axis=1)).astype(np.float64)
        tri_vm = 0.5 * (uv0_w[tris_w, 1].min(axis=1) + uv0_w[tris_w, 1].max(axis=1)).astype(np.float64)
        bu = np.where(same_u, vbu[tris_w[:, 0]], np.clip(np.rint(tri_um / _B), -1e12, 1e12).astype(np.int64)) * int(_B)
        bv = np.where(same_v, vbv[tris_w[:, 0]], np.clip(np.rint(tri_vm / _B), -1e12, 1e12).astype(np.int64)) * int(_B)
        fv = tris_w.reshape(-1).astype(np.int64)
        fbu, fbv = np.repeat(bu, 3), np.repeat(bv, 3)
        keys = np.ascontiguousarray(np.stack([fv, fbu, fbv], axis=1))
        dt_k = np.dtype((np.void, keys.dtype.itemsize * 3))
        _, fi, inv = np.unique(keys.view(dt_k).ravel(), return_index=True, return_inverse=True)
        uo = fv[fi]
        new_uv0 = (uv0_w[uo].astype(np.float64) - np.stack([fbu[fi].astype(np.float64), fbv[fi].astype(np.float64)], axis=1)).astype(np.float32)
        if float(np.max(np.abs(new_uv0))) > 15.2:
            new_uv0 = np.clip(new_uv0, -15.0, 15.0).astype(np.float32)
        return m3g.M3gMeshSpec(
            name=spec_w.name, mat_index=spec_w.mat_index,
            positions=pos_w[uo], normals=nrm_w[uo], uv0=new_uv0, indices=inv.astype(np.uint32),
            colors=col_w[uo] if col_w is not None else None,
            uv1=uv1_w[uo] if uv1_w is not None else None,
            ext_ref_index=spec_w.ext_ref_index, alpha_blend=spec_w.alpha_blend,
            double_sided=spec_w.double_sided, depth_write=spec_w.depth_write,
        )

    ordered_groups = sorted(
        vis_groups.items(),
        key=lambda kv: (2 if group_is_decal.get(kv[0], False) else (1 if kv[0][2] else 0), kv[0][1], kv[0][0], kv[0][4], kv[0][5]),
    )
    for gkey, parts in ordered_groups:
        tkey, mat_idx, is_alpha, is_double, tx, tz = gkey
        is_gbb = group_is_grass_bb.get(gkey, False)
        if mat_idx in (2, 3) and (not is_gbb) and scenery_weights.get(gkey, 1.0) <= 0.0:
            continue
        all_p, all_n, all_uv, all_i = [], [], [], []
        voff = 0
        for p, n, uv, ii in parts:
            all_p.append(p)
            all_n.append(n)
            all_uv.append(uv)
            all_i.append(ii + voff)
            voff += len(p)
        pos = np.vstack(all_p)
        nrm = np.vstack(all_n)
        uv = np.vstack(all_uv)
        idx = np.concatenate(all_i)

        # Keep roads, terrain, border decals & guardrails/architecture watertight; thin trees AND 3D grass
        # blades whole-cluster (ZERO vertex welding into stretched shards!) and NEVER area-prune walls/fences!
        a_tier = group_arch_tier.get(gkey, 1)
        is_tr = group_is_tree.get(gkey, False)
        is_decal_g = group_is_decal.get(gkey, False)
        n_groups = max(1, len(vis_groups))
        dyn_floor = max(120, min(1200, int(max_total_verts / (n_groups * 1.6))))
        if tkey in ("__ac_road_underlay", "__ac_shoulder_skirt") or a_tier == 9:
            chunk_cap = len(pos)
        elif mat_idx == 0:
            chunk_cap = min(22000, max(dyn_floor * 2, int(len(pos) * road_budget_scale)))
        elif mat_idx == 1:
            d_terr = scenery_dmin.get(gkey, 999.0)
            # Protect narrow roadside shoulders / embankments (within 22m of road & <4500 verts) at 100%
            # so welding NEVER collapses 2m-wide roadside strips into sky trenches!
            if d_terr <= 22.0 and len(pos) <= 4500:
                chunk_cap = len(pos)
            else:
                chunk_cap = min(22000, max(dyn_floor * 2, int(len(pos) * terrain_budget_scale)))
        elif is_gbb:
            # Dedicated roadside budget for 3D grass tufts / bushes (prevents 1.3M bbGrass from starving walls!)
            chunk_cap = min(14000, max(180, int(len(pos) * grass_bb_scale)))
        elif use_ded_tree_budget and is_tr:
            # Dedicated capped budget for massive >350k-vert 3D tree forests (e.g. Hong 2.87M trees)
            chunk_cap = min(14000, max(180, int(len(pos) * tree_budget_scale)))
        else:
            eff_sc_scale = min(1.0, weighted_scenery_scale * scenery_weights.get(gkey, 1.0))
            _is_compact_kart = len(sp_pts) >= 2 and float(np.linalg.norm(np.diff(sp_pts[:, [0, 2]], axis=0), axis=1).sum()) < 1500.0
            max_sc_cap = (34000 if (_is_compact_kart and a_tier == 2) else (24000 if (a_tier == 2 or is_decal_g) else 18000))
            chunk_cap = min(max_sc_cap, max(dyn_floor, int(len(pos) * eff_sc_scale)))
        if len(pos) > chunk_cap:
            if is_tr:
                # NEVER vertex-weld ksTree / foliage billboards! Thin whole intact trees instead!
                pos, nrm, uv, idx = _thin_whole_billboards(pos, nrm, uv, idx, chunk_cap, sp_sub_xz)
            elif is_gbb:
                # NEVER vertex-weld ksGrass 3D grass blades / bushes! Thin whole intact grass clusters near road!
                pos, nrm, uv, idx = _thin_whole_billboards(
                    pos, nrm, uv, idx, chunk_cap, sp_sub_xz,
                    cluster_size_m=1.4, band_edges=(18.0, 42.0, 85.0),
                )
            else:
                d_min_g = scenery_dmin.get(gkey, 0.0)
                use_wt_ground = False
                if mat_idx == 0:
                    stretch_lim, stretch_pad, max_c, allow_ap, use_wt_ground = 0.0, 0.0, 0.85, False, True
                elif mat_idx == 1:
                    # Near-road terrain/shoulders stay tight (max_cell=0.55m); mid hills 1.15m; huge distant
                    # mountain massifs stay watertight at 1.85m so 40km canyon maps never explode past 2M verts!
                    d_terr_med = terrain_dmed.get(gkey, d_min_g)
                    terr_cell = 0.55 if (d_min_g <= 28.0 and d_terr_med <= 42.0) else (1.15 if d_terr_med <= 75.0 else 1.85)
                    stretch_lim, stretch_pad, max_c, allow_ap, use_wt_ground = 0.0, 0.0, terr_cell, False, True
                elif is_decal_g:
                    stretch_lim, stretch_pad, max_c, allow_ap = 0.0, 0.0, 0.0, False
                elif a_tier == 2:
                    # Concrete walls, Armco guardrails, catch fences, pit buildings & sponsor signs:
                    # Tight max_cell=0.10m on compact kart circuits (<1.5km) and 0.28m elsewhere +
                    # allow_area_prune=False ensures 1m-tall walls/red-white kart barriers NEVER crush!
                    _kart_t2 = len(sp_pts) >= 2 and float(np.linalg.norm(np.diff(sp_pts[:, [0, 2]], axis=0), axis=1).sum()) < 1500.0
                    stretch_lim, stretch_pad, max_c, allow_ap = 2.40, 1.60, (0.10 if _kart_t2 else 0.28), False
                elif a_tier == 1:
                    # Generic-named roadside barriers/props (e.g. Tsukuba sm_* yellow foam barriers):
                    # Tight 0.34m weld radius near track (0.70m far) + ZERO area-pruning sawtooth!
                    max_c_t1 = 0.34 if d_min_g <= 115.0 else 0.70
                    stretch_lim, stretch_pad, max_c, allow_ap = 2.40, 1.60, max_c_t1, False
                else:
                    stretch_lim, stretch_pad, max_c, allow_ap = 1.60, 1.00, 0.55, True
                pos, nrm, uv, idx = car_conv.cluster_decimate_mesh(
                    pos, nrm, uv, idx,
                    max_verts=chunk_cap,
                    max_stretch_ratio=stretch_lim,
                    max_stretch_pad=stretch_pad,
                    max_cell=max_c,
                    allow_area_prune=allow_ap,
                    watertight_ground=use_wt_ground,
                )
        if len(idx) < 3:
            continue

        ext_idx, _ = used_tex_keys[tkey]
        pref = vis_prefix_by_mat.get(mat_idx, "arc_ac")
        # Directional sun-angle UV1 into our calibrated 1D lightmap LUT (matches RR3's `lightMap * 2.0`).
        # Produces natural 3D sun/shadow relief on barriers, grandstands, kerbs & hills without blowout.
        sun_dir = np.array([0.42, 0.76, 0.49], dtype=np.float32)
        sun_dir /= float(np.linalg.norm(sun_dir))
        n_len = np.linalg.norm(nrm, axis=1, keepdims=True)
        n_unit = np.where(n_len > 1e-5, nrm / np.maximum(n_len, 1e-5), np.array([[0.0, 1.0, 0.0]], dtype=np.float32))
        ndotl = np.clip(n_unit @ sun_dir, -1.0, 1.0)
        lm_u = np.clip(0.10 + 0.84 * (0.5 + 0.5 * ndotl), 0.03, 0.97).astype(np.float32)
        lm_uv1 = np.stack([lm_u, np.full_like(lm_u, 0.5)], axis=1)
        is_foliage_mat = is_tr or is_gbb
        spec = m3g.M3gMeshSpec(
            name=f"{pref}_{chunk_id:04d}",
            mat_index=(4 if (is_foliage_mat and is_alpha) else mat_idx),
            positions=pos,
            normals=nrm,
            uv0=uv,
            indices=idx,
            colors=None,
            uv1=lm_uv1,
            ext_ref_index=ext_idx,
            alpha_blend=is_alpha,
            double_sided=is_double,
            depth_write=(not is_decal_g and not (is_foliage_mat and is_alpha)),
        )
        wrapped = _wrap_track_mesh_uvs(spec, max_extra_tris=4000, max_passes=6)
        sub_dmin = scenery_dmin.get(gkey, 0.0)
        sub_tier = 9 if (tkey in ("__ac_road_underlay", "__ac_shoulder_skirt") or a_tier == 9) else (3 if (mat_idx in (0, 1) or is_decal_g or is_foliage_mat) else a_tier)
        for sub in m3g.split_mesh_spec(wrapped, m3g.MAX_M3G_SUBMESH_VERTS):
            track_meshes.append(sub)
            mesh_aabbs.append((sub.positions.min(axis=0).astype(np.float64), sub.positions.max(axis=0).astype(np.float64)))
            mesh_tier_dmin.append((sub_tier, sub_dmin))
        chunk_id += 1

    # Hard Switch VRAM vertex budget enforcement (strictly <= max_total_verts * 1.08, e.g. 560k):
    # Trim in strict priority stages so trackside guardrails, concrete walls, catch fences & sponsor boards
    # (tier=2, d_min <= 70m) NEVER get re-crushed with unbounded max_cell!
    hard_vert_cap = int(max_total_verts * 1.08)
    cur_built_verts = sum(len(m.positions) for m in track_meshes)
    if cur_built_verts > hard_vert_cap:
        def _trim_stage(predicate, trim_max_cell: float, trim_allow_ap: bool, target_cap: int) -> None:
            nonlocal track_meshes, mesh_aabbs, mesh_tier_dmin
            cur_v = sum(len(m.positions) for m in track_meshes)
            if cur_v <= target_cap:
                return
            cand_v = sum(len(m.positions) for m, md in zip(track_meshes, mesh_tier_dmin) if md[0] != 9 and predicate(m, md) and len(m.positions) > 350)
            if cand_v <= 0:
                return
            excess = cur_v - target_cap
            ratio = max(0.18, min(0.92, float(cand_v - excess * 1.08) / float(cand_v)))
            out_m: list[m3g.M3gMeshSpec] = []
            out_a: list[tuple[np.ndarray, np.ndarray]] = []
            out_md: list[tuple[int, float]] = []
            sun_d = np.array([0.42, 0.76, 0.49], dtype=np.float32)
            sun_d /= float(np.linalg.norm(sun_d))
            for sub, md in zip(track_meshes, mesh_tier_dmin):
                if md[0] != 9 and predicate(sub, md) and len(sub.positions) > 350:
                    new_cap = max(250, int(len(sub.positions) * ratio))
                    if new_cap < len(sub.positions):
                        p2, n2, uv2, i2 = car_conv.cluster_decimate_mesh(
                            sub.positions, sub.normals, sub.uv0, sub.indices,
                            max_verts=new_cap,
                            max_stretch_ratio=(0.0 if sub.mat_index in (0, 1) else 2.40),
                            max_stretch_pad=(0.0 if sub.mat_index in (0, 1) else 1.60),
                            max_cell=trim_max_cell,
                            allow_area_prune=trim_allow_ap,
                            watertight_ground=(sub.mat_index in (0, 1)),
                        )
                        if len(i2) < 3:
                            continue
                        nl2 = np.linalg.norm(n2, axis=1, keepdims=True)
                        nu2 = np.where(nl2 > 1e-5, n2 / np.maximum(nl2, 1e-5), np.array([[0.0, 1.0, 0.0]], dtype=np.float32))
                        lm_u2 = np.clip(0.10 + 0.84 * (0.5 + 0.5 * np.clip(nu2 @ sun_d, -1.0, 1.0)), 0.03, 0.97).astype(np.float32)
                        sub = m3g.M3gMeshSpec(
                            name=sub.name, mat_index=sub.mat_index, positions=p2, normals=n2, uv0=uv2, indices=i2,
                            colors=None, uv1=np.stack([lm_u2, np.full_like(lm_u2, 0.5)], axis=1),
                            ext_ref_index=sub.ext_ref_index, alpha_blend=sub.alpha_blend, double_sided=sub.double_sided,
                            depth_write=sub.depth_write,
                        )
                        # Bounded UV re-wrap AFTER welding (no vertex blowup, re-splits cleanly if needed)
                        sub = _wrap_track_mesh_uvs(sub, max_extra_tris=600, max_passes=2)
                for s_part in m3g.split_mesh_spec(sub, m3g.MAX_M3G_SUBMESH_VERTS):
                    out_m.append(s_part)
                    out_a.append((s_part.positions.min(axis=0).astype(np.float64), s_part.positions.max(axis=0).astype(np.float64)))
                    out_md.append(md)
            track_meshes, mesh_aabbs, mesh_tier_dmin = out_m, out_a, out_md

        # Stage 1: Trim distant tier=0 micro-clutter & distant tier=1 (>75m) first!
        # Keep near-track scenery (<=75m) strictly allow_area_prune=False so tunnel walls & city facades stay intact!
        _trim_stage(lambda m, md: m.mat_index in (2, 3) and (md[0] == 0 or md[0] == 1) and md[1] > 75.0, 1.20, True, hard_vert_cap)
        _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[0] == 0 and md[1] <= 75.0, 0.50, False, hard_vert_cap)
        # Stage 2: Trim near tier=1 (e.g. Tsukuba generic sm_* meshes) gently & watertight (max_cell=0.55m, NO area-prune!)
        _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[0] == 1, 0.55, False, hard_vert_cap)
        # Stage 3: Trim far tier=2 (>55m, e.g. 65k-vert distant Jeddah/Baku skyscrapers) watertight (max_cell=1.60m!)
        _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[0] == 2 and md[1] > 55.0, 1.60, False, hard_vert_cap)
        # Stage 4: Gentle 0.42m watertight weld on remaining scenery
        _trim_stage(lambda m, md: m.mat_index in (2, 3), 0.42, False, hard_vert_cap)
        # Stage 5 (mega 5M-10M city circuits only, e.g. Jeddah/Baku): keep Switch M3G strictly <= ~650k verts!
        _trim_stage(lambda m, md: m.mat_index in (2, 3), 0.85, False, int(hard_vert_cap * 1.15))
        # Stage 6 (extreme >1M-vert megatracks like LA Canyons / Paris Triomphe / Seattle): gently weld distant terrain
        # strictly watertight (zero holes!) so Switch M3G NEVER exceeds ~640k verts.
        _trim_stage(lambda m, md: m.mat_index == 1 and md[1] > 45.0, 4.0, False, int(hard_vert_cap * 1.15))
        # Stage 7 (Switch 4 GiB VRAM hard ceiling <= 620k verts for 20-72km megatracks like Mountain Route /
        # Ikebukuro / LA Canyons / Wicklow / Jeddah / Targa Florio): strictly watertight trim so Switch NEVER OOMs!
        mega_vram_cap = min(max(int(hard_vert_cap * 1.15), 560_000), 590_000)
        if sum(len(m.positions) for m in track_meshes) > mega_vram_cap:
            # 7a-far: Trim distant scenery (>50m) watertight up to 1.85m first; protect near-track tunnels & facades!
            _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[1] > 50.0, 1.85, False, mega_vram_cap)
            # 7a-near: Only if still over cap, gently weld near scenery (<=50m) with tight 0.45m cell (zero shredded walls!)
            _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[1] <= 50.0, 0.45, False, mega_vram_cap)
            # 7b: Trim large distant terrain chunks (>3500v, strictly protecting roadside shoulders & skirt!) watertight up to 4.5m
            _trim_stage(lambda m, md: m.mat_index == 1 and md[0] != 9 and md[1] > 30.0 and len(m.positions) > 3500, 4.5, False, mega_vram_cap)
            # 7c: Whole-tree thin dense foliage chunks (NEVER vertex-weld trees!) if megatrack is still over cap
            cur_v7 = sum(len(m.positions) for m in track_meshes)
            if cur_v7 > mega_vram_cap:
                fol_v = sum(len(m.positions) for m in track_meshes if m.mat_index == 4 and len(m.positions) > 800)
                if fol_v > 60_000:
                    f_ratio = max(0.25, min(0.85, float(fol_v - (cur_v7 - mega_vram_cap) * 0.65) / float(fol_v)))
                    out_m7, out_a7, out_md7 = [], [], []
                    sun_d7 = np.array([0.42, 0.76, 0.49], dtype=np.float32)
                    sun_d7 /= float(np.linalg.norm(sun_d7))
                    for sub, md in zip(track_meshes, mesh_tier_dmin):
                        if sub.mat_index == 4 and len(sub.positions) > 800:
                            nc = max(400, int(len(sub.positions) * f_ratio))
                            p2, n2, uv2, i2 = _thin_whole_billboards(sub.positions, sub.normals, sub.uv0, sub.indices, nc, sp_sub_xz)
                            if len(i2) < 3:
                                continue
                            nl2 = np.linalg.norm(n2, axis=1, keepdims=True)
                            nu2 = np.where(nl2 > 1e-5, n2 / np.maximum(nl2, 1e-5), np.array([[0.0, 1.0, 0.0]], dtype=np.float32))
                            lm_u2 = np.clip(0.10 + 0.84 * (0.5 + 0.5 * np.clip(nu2 @ sun_d7, -1.0, 1.0)), 0.03, 0.97).astype(np.float32)
                            sub = m3g.M3gMeshSpec(
                                name=sub.name, mat_index=sub.mat_index, positions=p2, normals=n2, uv0=uv2, indices=i2,
                                colors=None, uv1=np.stack([lm_u2, np.full_like(lm_u2, 0.5)], axis=1),
                                ext_ref_index=sub.ext_ref_index, alpha_blend=sub.alpha_blend, double_sided=sub.double_sided,
                                depth_write=sub.depth_write,
                            )
                        out_m7.append(sub)
                        out_a7.append((sub.positions.min(axis=0).astype(np.float64), sub.positions.max(axis=0).astype(np.float64)))
                        out_md7.append(md)
                    track_meshes, mesh_aabbs, mesh_tier_dmin = out_m7, out_a7, out_md7
            # Protect compact start-line pit/grandstand buildings (span <= 240m & <= 12k verts within 220m of sp_pts[0])
            # and mat_index==0 road asphalt from destructive welding! Giant >300m track-wide prop/pole/line mega-chunks
            # (e.g. Seattle 654k-vert mat=_48 spanning 650m) MUST NOT bypass Stage 7d/7f trimming!
            _sp0_x, _sp0_z = (float(sp_pts[0, 0]), float(sp_pts[0, 2])) if len(sp_pts) > 0 else (0.0, 0.0)
            def _far_from_start(m_s: m3g.M3gMeshSpec) -> bool:
                if len(m_s.positions) == 0:
                    return True
                b0 = m_s.positions.min(axis=0); b1 = m_s.positions.max(axis=0)
                span_m = max(float(b1[0] - b0[0]), float(b1[2] - b0[2]))
                if span_m > 240.0 or len(m_s.positions) > 12000:
                    return True
                return not (b0[0] <= _sp0_x + 220.0 and b1[0] >= _sp0_x - 220.0 and b0[2] <= _sp0_z + 220.0 and b1[2] >= _sp0_z - 220.0)

            # 7d: Trim distant scenery (>45m, far from start pits) and distant terrain FIRST; protect road meshes!
            _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[1] > 45.0 and _far_from_start(m), 3.8, False, mega_vram_cap)
            _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[1] <= 45.0 and _far_from_start(m), 0.65, False, mega_vram_cap)
            _trim_stage(lambda m, md: m.mat_index == 1 and md[0] != 9 and md[1] > 30.0 and len(m.positions) > 2000, 6.5, False, mega_vram_cap)
            _trim_stage(lambda m, md: m.mat_index in (1, 2, 3) and md[0] != 9 and md[1] > 30.0 and _far_from_start(m) and len(m.positions) > 1200, 8.0, False, int(mega_vram_cap * 1.05))
            # 7f: Canyon/touge terrain & dense roadside highway/prop mega-structures (d_min <= 45m, e.g. Topanga 554k terrain,
            #     Ikebukuro 821k elevated-highway mat3, Seattle 654k mat=_48 props, Mountain Route 734k roadside cliffs/walls):
            #     trim large scenery/terrain chunks watertight BEFORE ever touching mat_index==0 road asphalt!
            _trim_stage(lambda m, md: m.mat_index == 1 and md[0] != 9 and len(m.positions) > 8000, 1.6, False, mega_vram_cap)
            _trim_stage(lambda m, md: m.mat_index == 1 and md[0] != 9 and len(m.positions) > 8000, 3.0, False, int(mega_vram_cap * 1.05))
            _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[0] != 9 and _far_from_start(m) and len(m.positions) > 1200, 1.4, False, mega_vram_cap)
            _trim_stage(lambda m, md: m.mat_index in (2, 3) and md[0] != 9 and _far_from_start(m) and len(m.positions) > 800, 2.8, False, int(mega_vram_cap * 1.05))
            # Prune ultra-dense non-architecture prop mega-chunks (tier < 2, >4k verts, e.g. Seattle 654k cylindrical poles)
            # before ever welding road geometry so Switch VRAM stays strictly <= ~600k with 100% crisp roads & buildings!
            _trim_stage(lambda m, md: m.mat_index == 3 and md[0] < 2 and _far_from_start(m) and len(m.positions) > 4000, 0.85, True, mega_vram_cap)
            _trim_stage(lambda m, md: m.mat_index in (1, 2, 3) and md[0] != 9 and _far_from_start(m) and len(m.positions) > 800, 5.5, False, int(mega_vram_cap * 1.05))
            # Last-resort gentle <=0.55m road weld ONLY if mega-track still exceeds Switch VRAM cap after all scenery trims
            # (NEVER shrinks road edges by 1-2.5m into floor voids like pre-v0.43.8 3.4m/8.0m road welding!)
            _trim_stage(lambda m, md: m.mat_index == 0 and md[0] != 9 and len(m.positions) > 5000, 0.55, False, int(mega_vram_cap * 1.05))
        log(f"[AC->RR3 Track] Enforced Switch vertex cap: {cur_built_verts:,} -> {sum(len(m.positions) for m in track_meshes):,} verts.")

    # Prepare ExternalReference paths & encode textures
    ordered_tex_keys = [k for k, _ in sorted(used_tex_keys.items(), key=lambda kv: kv[1][0])]
    ext_ref_paths: list[str] = []
    tex_filenames: list[str] = []
    for ti, tkey in enumerate(ordered_tex_keys):
        stem = f"tex_{ti:03d}"
        tex_filenames.append(stem)
        ext_ref_paths.append(
            f"C:\\MobileDevelopment\\project_monet_artdev\\Tracks\\{donor_folder}\\resources\\acmod\\{stem}.psd"
        )

    # Build unified 100%-watertight wall-clipped corridor collision .fmc (aligned to real AC guardrails & ground Y!)
    log(f"[AC->RR3 Track] Building collision mesh (.fmc v3 & v2), spline (open_loop={is_open_loop}), PVS, minimap & grid...")
    wall_phys_arr = np.vstack(wall_phys_pts_list) if wall_phys_pts_list else None
    wall_vis_arr = np.vstack(wall_vis_pts_list) if wall_vis_pts_list else None
    wall_l, wall_r = _measure_track_wall_corridor(
        sp_pts, sp_lw, sp_rw, wall_phys_arr, wall_vis_arr, closed=not is_open_loop
    )
    log(
        f"[AC->RR3 Track] Measured real track guardrail corridor: "
        f"left=[{float(wall_l.min()):.1f}..{float(np.median(wall_l)):.1f}..{float(wall_l.max()):.1f}m], "
        f"right=[{float(wall_r.min()):.1f}..{float(np.median(wall_r)):.1f}..{float(wall_r.max()):.1f}m]"
    )

    # (vis_g_v / vis_g_t and sp_pts[:, 1] were already aligned to visual road surface above!)
    all_phys_v: np.ndarray | None = None
    all_phys_t: np.ndarray | None = None
    all_phys_f: np.ndarray | None = None
    if phys_verts_list:
        all_phys_v = np.vstack(phys_verts_list)
        all_phys_t = np.vstack(phys_tris_list)
        all_phys_f = np.concatenate(phys_flags_list)

        # Drop any physics triangle near the track centerline (<= 22m XZ) whose elevation differs
        # by > 5.5m from the track spline Y (eliminates underground planes & overhead gantry roofs).
        if len(sp_pts) >= 4 and len(all_phys_t) > 0:
            sp_sub = sp_pts[:: max(1, len(sp_pts) // 2000)]
            tri_c = (
                all_phys_v[all_phys_t[:, 0]]
                + all_phys_v[all_phys_t[:, 1]]
                + all_phys_v[all_phys_t[:, 2]]
            ) * (1.0 / 3.0)
            keep_h = np.ones(len(all_phys_t), dtype=bool)
            sx = sp_sub[:, 0].astype(np.float32)
            sy = sp_sub[:, 1].astype(np.float32)
            sz = sp_sub[:, 2].astype(np.float32)
            step_b = 4096
            for b0 in range(0, len(tri_c), step_b):
                c_b = tri_c[b0 : b0 + step_b]
                dx = c_b[:, 0:1] - sx[None, :]
                dz = c_b[:, 2:3] - sz[None, :]
                d2 = dx * dx + dz * dz
                ni = np.argmin(d2, axis=1)
                min_d2 = d2[np.arange(len(c_b)), ni]
                bad = (min_d2 < (22.0 * 22.0)) & (np.abs(c_b[:, 1] - sy[ni]) > 5.5)
                if np.any(bad):
                    keep_h[b0 : b0 + len(c_b)] = ~bad
            dropped_h = int((~keep_h).sum())
            if dropped_h > 0:
                log(f"[AC->RR3 Track] Filtered {dropped_h} bogus overhead/underground collision tris (>5.5m off spline Y).")
                all_phys_t = all_phys_t[keep_h]
                all_phys_f = all_phys_f[keep_h]

    comb_v, comb_t, comb_f = _build_unified_corridor_fmc(
        sp_pts, sp_lw, sp_rw, wall_l, wall_r,
        all_phys_v, all_phys_t, all_phys_f,
        vis_g_v, vis_g_t,
        closed=not is_open_loop,
    )

    fmc_v3 = m3g.build_fmc(comb_v, comb_t, comb_f, version=3)
    fmc_v2 = m3g.build_fmc(comb_v, comb_t, comb_f, version=2)

    # Sanitize bogus off-spline AC_START_* dummies when real fast_lane.ai exists!
    # Fixes tracks whose AC_START_0 sits 20m..1600m away from the drivable road spline or 13m..1068m off Y
    # (e.g. mountainstesttrack 1598m/+1068m, verzegnis 212m/-36m, ss_cabanette 173m, provinground 111m,
    # igidaepark 21m, hakone_inbound_downhill +13.2m) so cars NEVER spawn in the void or fall through collision!
    if ai_spline is not None and len(ai_spline.points) >= 8 and grid_pos:
        clean_pos: list[np.ndarray] = []
        clean_yaws: list[float] = []
        for gp, gy in zip(grid_pos, grid_yaws):
            d2_g = (sp_pts[:, 0] - gp[0]) ** 2 + (sp_pts[:, 2] - gp[2]) ** 2
            ni_g = int(np.argmin(d2_g))
            dist_g = math.sqrt(float(d2_g[ni_g]))
            dy_g = abs(float(gp[1] - sp_pts[ni_g, 1]))
            max_lat_ok = max(14.0, float(sp_lw[ni_g] + sp_rw[ni_g]))
            if dist_g <= max_lat_ok and dy_g <= 5.0:
                clean_pos.append(gp)
                clean_yaws.append(gy)
        if len(clean_pos) < len(grid_pos):
            log(f"[AC->RR3 Track] Discarded {len(grid_pos) - len(clean_pos)}/{len(grid_pos)} off-spline AC_START dummy(s); snapping cleanly to AI spline.")
        grid_pos, grid_yaws = clean_pos, clean_yaws

    # For open-loop point-to-point stages (touge/hillclimb/rally), ensure P0 (Solo Time Trial player spawn)
    # sits strictly >= 25m INSIDE the open-loop corridor ribbon (never at idx=0 back edge where cars can drop
    # off the end-cap or collide with start-line rally tents/rescue trucks like pineridgerally!).
    if is_open_loop and len(sp_pts) >= 16:
        seg_d = np.linalg.norm(np.diff(sp_pts[:, [0, 2]], axis=0), axis=1)
        cum_d = np.concatenate([[0.0], np.cumsum(seg_d)])
        safe_idx = int(np.searchsorted(cum_d, 28.0))
        safe_idx = max(4, min(len(sp_pts) - 4, safe_idx))
        need_open_reset = (not grid_pos)
        if grid_pos:
            d2_0 = (sp_pts[:, 0] - grid_pos[0][0]) ** 2 + (sp_pts[:, 2] - grid_pos[0][2]) ** 2
            ni_0 = int(np.argmin(d2_0))
            if cum_d[ni_0] < 24.0 or math.sqrt(float(d2_0[ni_0])) > max(3.5, 0.65 * min(float(sp_lw[ni_0]), float(sp_rw[ni_0]))):
                need_open_reset = True
        if need_open_reset:
            p0_s = sp_pts[safe_idx].copy()
            p1_s = sp_pts[min(len(sp_pts) - 1, safe_idx + 2)]
            fx_s, fz_s = float(p1_s[0] - p0_s[0]), float(p1_s[2] - p0_s[2])
            yaw_s0 = math.degrees(math.atan2(-fx_s, -fz_s))
            grid_pos = [p0_s]
            grid_yaws = [yaw_s0]
            log(f"[AC->RR3 Track] Anchored open-loop start spawn cleanly on spline at +{float(cum_d[safe_idx]):.1f}m (idx={safe_idx}).")

    # Build start grid EVT (fallback to spline start if no AC_START dummies)
    if not grid_pos:
        idx_s = min(8, len(sp_pts) - 2) if (is_open_loop and len(sp_pts) >= 12) else 0
        p0, p1 = sp_pts[idx_s], sp_pts[idx_s + 1]
        fx, fz = p1[0] - p0[0], p1[2] - p0[2]
        yaw0 = math.degrees(math.atan2(-fx, -fz))
        grid_pos = [p0.copy()]
        grid_yaws = [yaw0]

    # Enforce lateral pit-wall clearance AND validate start yaw ONLY when real fast_lane.ai exists!
    # (Tracks without fast_lane.ai like fugang_sari use a synthetic circle -> preserve authentic AC_START_0!)
    if ai_spline is not None and len(ai_spline.points) >= 8:
        grid_pos, grid_yaws = _enforce_grid_wall_clearance(
            grid_pos, grid_yaws, sp_pts, sp_lw, sp_rw, is_open_loop=is_open_loop, min_wall_margin=2.4
        )
    else:
        grid_yaws = [0.0 if math.isnan(y) else y for y in grid_yaws]

    # Snap grid Y onto exact road collision triangle directly beneath (x, z) + 0.10m clearance
    snapped_grid: list[np.ndarray] = []
    for gp in grid_pos:
        # Anchor Y reference near nearest spline Y so high/low dummy Y never snaps to wrong deck
        d2_sp = (sp_pts[:, 0] - gp[0]) ** 2 + (sp_pts[:, 2] - gp[2]) ** 2
        ref_gp = gp.copy()
        if len(sp_pts) > 0 and float(d2_sp.min()) < 900.0:
            ref_gp[1] = float(sp_pts[int(np.argmin(d2_sp)), 1])
        y_road = _snap_height_to_mesh(ref_gp, comb_v, comb_t, comb_f)
        # Safety clamp: never allow snapped Y to drift > 3.0m from road spline elevation!
        if abs(y_road - ref_gp[1]) > 3.0:
            y_road = ref_gp[1]
        snapped_grid.append(np.array([gp[0], y_road + 0.10, gp[2]], dtype=np.float64))

    # For open-loop point-to-point stages (e.g. st_simingtk_lyz_down, route_twisk), NEVER let build_evt
    # extrapolate missing slots 110m straight backward behind sp_pts[0] (which puts gridPosition 22
    # off the curving mountain road into the grass/cliff!). Keep ALL 22 slots strictly on the paved
    # road spline, placing gridPosition 22 (Solo Time Trial player spawn) right at snapped_grid[0]!
    if is_open_loop and len(snapped_grid) < 22 and len(sp_pts) >= 4:
        p0_s = snapped_grid[0].copy()
        y0_s = float(grid_yaws[0])
        while len(snapped_grid) < 21:
            k_slot = len(snapped_grid)
            si = min(len(sp_pts) - 2, k_slot * 3)
            sp_p = sp_pts[si]
            sp_n = sp_pts[si + 1]
            tx_s, tz_s = float(sp_n[0] - sp_p[0]), float(sp_n[2] - sp_p[2])
            yaw_s = math.degrees(math.atan2(-tx_s, -tz_s))
            y_s = _snap_height_to_mesh(sp_p, comb_v, comb_t, comb_f)
            if abs(y_s - float(sp_p[1])) > 3.0:
                y_s = float(sp_p[1])
            snapped_grid.append(np.array([sp_p[0], y_s + 0.10, sp_p[2]], dtype=np.float64))
            grid_yaws.append(yaw_s)
        snapped_grid.append(p0_s)
        grid_yaws.append(y0_s)
    elif (not is_open_loop) and len(snapped_grid) < 22 and len(sp_pts) >= 12:
        # For closed circuits with fewer than 22 AC_START_* dummies (e.g. guangzhou_gic, fugang_sari, kart tracks),
        # populate remaining starting grid slots cleanly ALONG the real closed spline behind the last dummy
        # (staggered 2-wide inside the paved asphalt edges) so 22-car Custom Cup AI races spawn 100% on tarmac!
        c_res, lw_res, rw_res, _ = m3g._resample_closed_loop(sp_pts, sp_lw, sp_rw, spacing_m=1.0)
        n_res = len(c_res)
        last_gp = snapped_grid[-1]
        d2_l = (c_res[:, 0] - last_gp[0]) ** 2 + (c_res[:, 2] - last_gp[2]) ** 2
        idx_last = int(np.argmin(d2_l))
        step_back = 7  # ~7m longitudinal stagger per car along spline
        k_add = 1
        while len(snapped_grid) < 22:
            si = (idx_last - k_add * step_back) % n_res
            sp_p = c_res[si]
            sp_prev = c_res[(si - 2) % n_res]
            sp_next = c_res[(si + 2) % n_res]
            tx_s, tz_s = float(sp_next[0] - sp_prev[0]), float(sp_next[2] - sp_prev[2])
            tlen_s = math.hypot(tx_s, tz_s) or 1.0
            lx_s, lz_s = tz_s / tlen_s, -tx_s / tlen_s
            yaw_s = math.degrees(math.atan2(-tx_s, -tz_s))
            lat_mag = min(1.8, max(0.0, 0.35 * min(float(lw_res[si]), float(rw_res[si])) - 0.8))
            lat = lat_mag if (len(snapped_grid) % 2 == 0) else -lat_mag
            gp_new = np.array([sp_p[0] + lx_s * lat, sp_p[1], sp_p[2] + lz_s * lat], dtype=np.float64)
            y_s = _snap_height_to_mesh(gp_new, comb_v, comb_t, comb_f)
            if abs(y_s - float(sp_p[1])) > 3.0:
                y_s = float(sp_p[1])
            gp_new[1] = y_s + 0.10
            snapped_grid.append(gp_new)
            grid_yaws.append(yaw_s)
            k_add += 1

    # On tight/short closed circuits (<1800m, e.g. kart tracks / Gothenburg street circuit), ensure
    # gridPosition 22 (Solo Time Trial player spawn, index 21) spawns cleanly centered on the P1 start straight
    # rather than 150m back inside a tight hairpin/chicane barrier!
    if (not is_open_loop) and len(snapped_grid) >= 22 and len(sp_pts) >= 12:
        loop_len_m = float(np.linalg.norm(np.diff(np.vstack([sp_pts[:, [0, 2]], sp_pts[0:1, [0, 2]]]), axis=0), axis=1).sum())
        if loop_len_m < 1800.0:
            snapped_grid[21] = snapped_grid[0].copy()
            grid_yaws[21] = float(grid_yaws[0])

    # FINAL 22-SLOT FMC + DIRECTION + HEIGHT GUARANTEE:
    # Verify EVERY SINGLE grid slot (0..21) sits strictly ON an actual FMC triangle, at exact road height
    # (y_fmc + 0.10m), and facing the forward spline direction (dot >= 0.70)!
    # Permanently eliminates brooklyn_park backwards P1, fukuoka/gunsai opposite-lane slots, and off-FMC AI grids!
    if len(sp_pts) >= 8 and len(comb_t) > 0:
        _fv0 = comb_v[comb_t[:, 0]]
        _fv1 = comb_v[comb_t[:, 1]]
        _fv2 = comb_v[comb_t[:, 2]]
        _fx0 = np.minimum(np.minimum(_fv0[:, 0], _fv1[:, 0]), _fv2[:, 0])
        _fx1 = np.maximum(np.maximum(_fv0[:, 0], _fv1[:, 0]), _fv2[:, 0])
        _fz0 = np.minimum(np.minimum(_fv0[:, 2], _fv1[:, 2]), _fv2[:, 2])
        _fz1 = np.maximum(np.maximum(_fv0[:, 2], _fv1[:, 2]), _fv2[:, 2])

        def _exact_fmc_hit(pt_chk: np.ndarray) -> float | None:
            px, py, pz = float(pt_chk[0]), float(pt_chk[1]), float(pt_chk[2])
            m = (_fx0 <= px + 1e-4) & (_fx1 >= px - 1e-4) & (_fz0 <= pz + 1e-4) & (_fz1 >= pz - 1e-4)
            if not np.any(m):
                return None
            a0, a1, a2 = _fv0[m], _fv1[m], _fv2[m]
            dx1, dz1 = a1[:, 0] - a0[:, 0], a1[:, 2] - a0[:, 2]
            dx2, dz2 = a2[:, 0] - a0[:, 0], a2[:, 2] - a0[:, 2]
            det = dx1 * dz2 - dz1 * dx2
            ok = np.abs(det) > 1e-8
            if not np.any(ok):
                return None
            qpx, qpz = px - a0[ok, 0], pz - a0[ok, 2]
            u = (qpx * dz2[ok] - qpz * dx2[ok]) / det[ok]
            v = (dx1[ok] * qpz - dz1[ok] * qpx) / det[ok]
            hit = (u >= -1e-3) & (v >= -1e-3) & (u + v <= 1.001)
            if not np.any(hit):
                return None
            ys = a0[ok][hit, 1] + u[hit] * (a1[ok][hit, 1] - a0[ok][hit, 1]) + v[hit] * (a2[ok][hit, 1] - a0[ok][hit, 1])
            return float(ys[int(np.argmin(np.abs(ys - py)))])

        if is_open_loop:
            _segs_g = np.linalg.norm(np.diff(sp_pts[:, [0, 2]], axis=0), axis=1)
            _cum_g = np.concatenate([[0.0], np.cumsum(_segs_g)])
            _tot_g = max(10.0, float(_cum_g[-1]))
            _n_g = max(32, min(4000, int(round(_tot_g / 2.0))))
            _sg = np.linspace(0.0, _tot_g, _n_g)
            _g_pts = np.column_stack([np.interp(_sg, _cum_g, sp_pts[:, ax]) for ax in range(3)])
            _g_lw = np.interp(_sg, _cum_g, sp_lw)
            _g_rw = np.interp(_sg, _cum_g, sp_rw)
            _g_prev = np.vstack([_g_pts[0:1], _g_pts[:-1]])
            _g_next = np.vstack([_g_pts[1:], _g_pts[-1:]])
        else:
            _g_pts, _g_lw, _g_rw, _ = m3g._resample_closed_loop(sp_pts, sp_lw, sp_rw, spacing_m=2.0)
            _g_prev = np.roll(_g_pts, 1, axis=0)
            _g_next = np.roll(_g_pts, -1, axis=0)
        _gtx = _g_next[:, 0] - _g_prev[:, 0]
        _gtz = _g_next[:, 2] - _g_prev[:, 2]
        _gtl = np.maximum(np.hypot(_gtx, _gtz), 1e-5)
        _gtx, _gtz = _gtx / _gtl, _gtz / _gtl

        while len(snapped_grid) < 22:
            snapped_grid.append(snapped_grid[-1].copy())
            grid_yaws.append(float(grid_yaws[-1]))

        _p0_idx = int(np.argmin((_g_pts[:, 0] - snapped_grid[0][0]) ** 2 + (_g_pts[:, 2] - snapped_grid[0][2]) ** 2 + 4.0 * (_g_pts[:, 1] - snapped_grid[0][1]) ** 2))
        _reloc_cnt = 0
        for gi in range(22):
            gp = snapped_grid[gi]
            gy = float(grid_yaws[gi])
            _rad = math.radians(gy)
            _fx, _fz = -math.sin(_rad), -math.cos(_rad)
            _d3 = (_g_pts[:, 0] - gp[0]) ** 2 + (_g_pts[:, 2] - gp[2]) ** 2 + 4.0 * (_g_pts[:, 1] - gp[1]) ** 2
            _dots = _fx * _gtx + _fz * _gtz
            _same = np.nonzero((_d3 < 225.0) & (_dots > 0.25))[0]
            _ni = int(_same[int(np.argmin(_d3[_same]))]) if len(_same) > 0 else int(np.argmin(_d3))
            _sp_yaw = math.degrees(math.atan2(-float(_gtx[_ni]), -float(_gtz[_ni])))
            _dot_best = float(_fx * _gtx[_ni] + _fz * _gtz[_ni])
            _fy = _exact_fmc_hit(gp)
            if _fy is not None and abs(float(gp[1]) - _fy) <= 0.35:
                if _dot_best < 0.70:
                    grid_yaws[gi] = _sp_yaw
                    _reloc_cnt += 1
                else:
                    snapped_grid[gi] = np.array([gp[0], _fy + 0.10, gp[2]], dtype=np.float64)
                continue
            if is_open_loop:
                if gi == 21:
                    _ti = max(2, min(len(_g_pts) - 2, _p0_idx))
                else:
                    _ti = max(2, min(len(_g_pts) - 2, _p0_idx + gi * 3))
            else:
                _ti = (_p0_idx - gi * 3) % len(_g_pts)
            _cand_p = _g_pts[_ti].copy()
            _lx_t, _lz_t = float(_gtz[_ti]), -float(_gtx[_ti])
            _lat_max = min(1.5, max(0.0, 0.30 * min(float(_g_lw[_ti]), float(_g_rw[_ti])) - 0.5))
            _lat_off = 0.0 if (gi == 0 or (is_open_loop and gi == 21)) else (_lat_max if (gi % 2 == 0) else -_lat_max)
            _cand_p[0] += _lx_t * _lat_off
            _cand_p[2] += _lz_t * _lat_off
            _cy = _exact_fmc_hit(_cand_p)
            if _cy is None:
                _cand_p = _g_pts[_ti].copy()
                _cy = _exact_fmc_hit(_cand_p)
            if _cy is not None:
                _cand_p[1] = _cy + 0.10
            else:
                _cand_p[1] = float(_g_pts[_ti, 1]) + 0.10
            snapped_grid[gi] = _cand_p
            grid_yaws[gi] = math.degrees(math.atan2(-float(_gtx[_ti]), -float(_gtz[_ti])))
            _reloc_cnt += 1
        if _reloc_cnt > 0:
            log(f"[AC->RR3 Track] Final 22-slot FMC/direction sanitizer corrected {_reloc_cnt}/22 grid slot(s).")

    intro_p = snapped_grid[0].copy()
    intro_p[1] += 2.2
    evt_bytes = m3g.build_evt(snapped_grid, grid_yaws, intro_pos_m3g=intro_p, intro_yaw_deg=grid_yaws[0], location_type=donor_evt)

    # Build visual M3G (already UV-wrapped & split so mesh indices match mesh_aabbs 1:1!), variation M3G, spline, PVS, minimap
    main_m3g_bytes = m3g.build_track_m3g(track_meshes, ext_ref_paths, TRACK_MATERIAL_NAMES, already_expanded=True)

    # Minimal 1-triangle buried variation M3G (replaces donor Brands Hatch cones/barriers cleanly)
    tiny_p = np.array([[0.0, -50.0, 0.0], [0.1, -50.0, 0.0], [0.0, -50.0, 0.1]], dtype=np.float32)
    tiny_n = np.array([[0.0, 1.0, 0.0]] * 3, dtype=np.float32)
    tiny_uv = np.array([[0.0, 0.0], [1.0, 0.0], [0.0, 1.0]], dtype=np.float32)
    var_m3g_bytes = m3g.build_track_m3g(
        [m3g.M3gMeshSpec("arc_ac_var_stub", 3, tiny_p, tiny_n, tiny_uv, np.array([0, 1, 2], dtype=np.uint16), ext_ref_index=0)],
        [ext_ref_paths[0]],
        TRACK_MATERIAL_NAMES,
    )

    fmc_guid = hashlib.md5(fmc_v3).hexdigest()
    # For open-loop point-to-point stages (e.g. st_simingtk_lyz_down), RR3 hotlap spawns slightly
    # behind start_spline[0] (wrapping to the last nodes start_spline[N-k]). Append a clean 48m
    # straight paved run-up tail behind sp_pts[0] (centered on road if asymmetric) before closing
    # the spline loop so start_spline[N-5..N-1] lies dead-center on the paved asphalt road instead
    # of on the diagonal return line from the finish!
    sp_pts_spl = sp_pts
    sp_lw_spl = sp_lw
    sp_rw_spl = sp_rw
    wall_l_spl = wall_l
    wall_r_spl = wall_r
    if is_open_loop and len(sp_pts) >= 6:
        t0 = sp_pts[min(5, len(sp_pts) - 1)] - sp_pts[0]
        t0_xz = math.hypot(float(t0[0]), float(t0[2])) or 1.0
        fx0, fz0 = float(t0[0]) / t0_xz, float(t0[2]) / t0_xz
        # Road-center lateral offset at start if fast_lane.ai is asymmetric
        idx_w0 = min(len(sp_pts) - 1, 2) if (float(sp_lw[0]) <= 2.1 and float(sp_rw[0]) <= 2.1) else 0
        lw0, rw0 = float(sp_lw[idx_w0]), float(sp_rw[idx_w0])
        lat_shift = 0.5 * (lw0 - rw0) if (abs(lw0 - rw0) > 2.2 and (lw0 + rw0) >= 7.0) else 0.0
        # NOTE: in AC/M3G coords, left = (+fz, -fx) when cross(up, fwd), shift toward wider side
        # Verify direction against road_center: sp_pts[0] is near right edge when lw > rw
        lx0, lz0 = fz0, -fx0
        p0_c = sp_pts[0].copy()
        p0_c[0] += lx0 * lat_shift
        p0_c[2] += lz0 * lat_shift
        tail_pts = []
        for dist_back in (48.0, 40.0, 32.0, 24.0, 16.0, 8.0):
            tp = np.array([p0_c[0] - fx0 * dist_back, p0_c[1], p0_c[2] - fz0 * dist_back], dtype=np.float64)
            tp[1] = _snap_height_to_mesh(tp, comb_v, comb_t, comb_f)
            tail_pts.append(tp)
        sp_pts_spl = np.vstack([sp_pts, np.array(tail_pts, dtype=np.float64)])
        sp_lw_spl = np.concatenate([sp_lw, np.full(len(tail_pts), max(4.5, 0.5 * (lw0 + rw0)))])
        sp_rw_spl = np.concatenate([sp_rw, np.full(len(tail_pts), max(4.5, 0.5 * (lw0 + rw0)))])
        wall_l_spl = np.concatenate([wall_l, np.full(len(tail_pts), float(wall_l[0]))])
        wall_r_spl = np.concatenate([wall_r, np.full(len(tail_pts), float(wall_r[0]))])
    spline_bytes = m3g.build_spline_v10(
        sp_pts_spl, sp_lw_spl, sp_rw_spl, guid_hex=fmc_guid,
        outer_left=wall_l_spl, outer_right=wall_r_spl,
    )
    pvs_bytes = m3g.build_pvs_v2(mesh_aabbs, cell_size=48.0, view_radius=950.0)
    minimap_bytes = m3g.build_minimap_m3g(sp_pts, half_width=14.0)

    # Write output package
    mod_root = pathlib.Path(output_root) / "mods" / "tracks" / final_mod_id
    depot_root = mod_root / "files" / ".depot"
    t_root = depot_root / "Tracks" / donor_folder
    if mod_root.exists():
        shutil.rmtree(mod_root)

    (t_root / "processed" / "high").mkdir(parents=True, exist_ok=True)
    (t_root / donor_var / "high").mkdir(parents=True, exist_ok=True)
    (t_root / "resources" / "acmod").mkdir(parents=True, exist_ok=True)
    # Create BOTH direct (Brands Hatch canonical) and noon/ lightmap & shadowmap directories
    for lm_dir in (
        t_root / "processed" / "high" / "lightmaps",
        t_root / "processed" / "high" / "noon" / "lightmaps",
        t_root / donor_var / "high" / "lightmaps",
        t_root / donor_var / "high" / "noon" / "lightmaps",
    ):
        lm_dir.mkdir(parents=True, exist_ok=True)
    for sm_dir in (
        t_root / "processed" / "high" / "shadowMaps",
        t_root / donor_var / "high" / "shadowMaps",
        t_root / donor_var / "high" / "noon" / "shadowMaps",
    ):
        sm_dir.mkdir(parents=True, exist_ok=True)
    (depot_root / "gamemodes").mkdir(parents=True, exist_ok=True)

    # Write binaries
    (t_root / "processed" / "high" / f"{donor_base}.m3g").write_bytes(main_m3g_bytes)
    (t_root / donor_var / "high" / f"{donor_base}_variation.m3g").write_bytes(var_m3g_bytes)
    (t_root / donor_var / f"{donor_base}.fmc").write_bytes(fmc_v3)
    (t_root / "processed" / f"{donor_base}.fmc").write_bytes(fmc_v2)
    (t_root / donor_var / f"{donor_base}.spline").write_bytes(spline_bytes)
    (t_root / donor_var / "high" / f"{donor_base}.pvs").write_bytes(pvs_bytes)
    (t_root / "processed" / "high" / f"{donor_base}.pvs").write_bytes(pvs_bytes)
    (t_root / donor_var / f"{donor_base}_minimap.m3g").write_bytes(minimap_bytes)
    (depot_root / "gamemodes" / f"{donor_evt}.evt").write_bytes(evt_bytes)

    # Calibrated directional sun-angle lightmap LUT tuned for RR3's `lightMap * 2.0` track shader
    # with exposure-neutral filmic acesNorm() (mean ~72 — realistic daylight contrast without chalky blowout!).
    sun_lut_lm = m3g.encode_sun_lut_lightmap_z_dds(
        size=64,
        shadow_rgb=(44, 50, 62),
        mid_rgb=(74, 76, 76),
        sun_rgb=(92, 92, 88),
        fmt="DXT1",
        texconv_path=tc,
    )
    for i in range(preset["lightmaps_var"]):
        (t_root / donor_var / "high" / "lightmaps" / f"sprites_{i}.dxt.dds.z").write_bytes(sun_lut_lm)
        (t_root / donor_var / "high" / "noon" / "lightmaps" / f"sprites_{i}.dxt.dds.z").write_bytes(sun_lut_lm)
    for i in range(0, preset["lightmaps_proc"] + 1):
        (t_root / "processed" / "high" / "lightmaps" / f"sprites_{i}.dxt.dds.z").write_bytes(sun_lut_lm)
        (t_root / "processed" / "high" / "noon" / "lightmaps" / f"sprites_{i}.dxt.dds.z").write_bytes(sun_lut_lm)

    # Full-world shadows.bin + all-lit white shadowMaps so cars & cockpits receive true 100% RR3
    # sunlight everywhere on the converted AC track (never falling outside Brands Hatch's 20 tiles!).
    max_abs_xz = 512.0
    for bmin_a, bmax_a in mesh_aabbs:
        max_abs_xz = max(
            max_abs_xz,
            abs(float(bmin_a[0])), abs(float(bmax_a[0])),
            abs(float(bmin_a[2])), abs(float(bmax_a[2])),
        )
    shadow_world_size = 2048.0
    while shadow_world_size < 2.0 * max_abs_xz + 256.0 and shadow_world_size < 8192.0:
        shadow_world_size *= 2.0
    shadows_bin = m3g.build_shadows_bin(world_size_m=shadow_world_size, grid_dim=4, num_textures=1)
    white_sm = m3g.encode_solid_z_dds((255, 255, 255, 255), size=64, fmt="DXT1", texconv_path=tc)
    for sm_dir in (
        t_root / "processed" / "high" / "shadowMaps",
        t_root / donor_var / "high" / "shadowMaps",
        t_root / donor_var / "high" / "noon" / "shadowMaps",
    ):
        (sm_dir / "shadows.bin").write_bytes(shadows_bin)
        for i in range(preset["shadowmaps"]):
            (sm_dir / f"shadows_{i}.dxt.dds.z").write_bytes(white_sm)

    # Identify textures used on opaque road asphalt (mat_idx==0) — both road-only AND shared road/curb/wall
    # textures — plus top hero standalone building facades (mat_idx==3, >=10k verts) so city architecture stays sharp!
    tkey_used_mats: dict[str, set[int]] = {}
    tkey_bldg_verts: dict[str, int] = {}
    for (tk_m, mi_m, is_a_m, _id_m, _tx_m, _tz_m), parts_m in vis_groups.items():
        if not is_a_m:
            tkey_used_mats.setdefault(tk_m, set()).add(mi_m)
            if mi_m == 3:
                tkey_bldg_verts[tk_m] = tkey_bldg_verts.get(tk_m, 0) + sum(len(p[0]) for p in parts_m)
    road_only_tkeys = {tk_m for tk_m, ms in tkey_used_mats.items() if ms == {0}}
    road_used_tkeys = {tk_m for tk_m, ms in tkey_used_mats.items() if 0 in ms}
    bldg_hero_tkeys = {
        tk_m for tk_m, _vc in sorted(
            ((k, v) for k, v in tkey_bldg_verts.items() if v >= 10000),
            key=lambda kv: -kv[1],
        )[:12]
    }

    # Encode all track textures to resources/acmod/tex_NNN.dxt.dds.z (streamed parallel decode+resize+grade+encode!
    # Pre-resizing to enc_max_dim BEFORE float32 numpy grading cuts peak RAM by 64x on 4K textures & avoids OOM!)
    decoded_raw_cache.clear()
    log(f"[AC->RR3 Track] Encoding {len(ordered_tex_keys)} track textures (max_dim={max_tex_dim})...")

    def _fit_max_dim(img: Image.Image, lim: int) -> Image.Image:
        w0, h0 = img.size
        m0 = max(w0, h0)
        if m0 <= lim:
            return img
        sc = float(lim) / float(m0)
        nw = max(4, int(round(w0 * sc)))
        nh = max(4, int(round(h0 * sc)))
        return img.resize((nw, nh), Image.Resampling.LANCZOS)

    def _process_and_encode_tex(ti: int) -> None:
        tkey = ordered_tex_keys[ti]
        _, needs_alpha = used_tex_keys[tkey]
        raw_tkey, mat_gain = tex_source_map.get(tkey, (tkey, 1.0))
        im: Image.Image | None = None
        if raw_tkey in composite_tex_cache:
            im = composite_tex_cache[raw_tkey]
            has_src = True
        else:
            raw_b = all_textures.get(raw_tkey)
            has_src = bool(raw_b)
            if has_src:
                im = m3g.decode_image_bytes(raw_b, filename_hint=raw_tkey.split(":", 1)[-1], texconv_path=tc)
                has_src = im is not None
        actual_needs_alpha = needs_alpha
        is_hi_road = (tkey in road_only_tkeys) and (not needs_alpha) and (im is not None and max(im.size) >= 1024)
        is_hi_bldg = (tkey in bldg_hero_tkeys) and (not needs_alpha) and (im is not None and max(im.size) >= 1024)
        enc_max_dim = max(max_tex_dim, 1024) if (raw_tkey in highres_tex_keys or is_hi_road or is_hi_bldg) else max_tex_dim
        if has_src and im is not None:
            if not needs_alpha:
                # Strip AC specular/mask alpha BEFORE resizing so alpha=0 pixels stay vivid RGB, then shrink to target dim!
                im_rgb = _fit_max_dim(im.convert("RGB"), enc_max_dim)
                arr = np.asarray(im_rgb, dtype=np.float32) / 255.0
                # Sanitize rFactor/AC chroma-key neon magenta (#FF00FF) placeholder or cutout borders
                _mag_m = (arr[:, :, 0] > 0.78) & (arr[:, :, 1] < 0.16) & (arr[:, :, 2] > 0.78)
                _mag_frac = float(_mag_m.mean())
                if _mag_frac > 0.85:
                    arr[:, :, 0] = 76.0 / 255.0
                    arr[:, :, 1] = 78.0 / 255.0
                    arr[:, :, 2] = 82.0 / 255.0
                elif _mag_frac > 0.02:
                    arr[_mag_m, 0] = 46.0 / 255.0
                    arr[_mag_m, 1] = 50.0 / 255.0
                    arr[_mag_m, 2] = 54.0 / 255.0
                lum_m = float((0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]).mean())
                chroma_m = float(np.abs(arr.max(axis=2) - arr.min(axis=2)).mean())
                rk_l = raw_tkey.lower()
                is_curb_or_marking = any(k in rk_l for k in ("curb", "kerb", "line", "stripe", "white", "yellow", "grid", "paint", "logo", "turf", "astro", "start"))
                is_loose_or_conc_tex = any(k in rk_l for k in ("dirt", "gravel", "grvl", "sand", "mud", "clay", "snow", "ice", "earth", "terra", "soil", "conc", "cement", "cobbl", "stone", "brick"))
                if tkey in road_only_tkeys and raw_tkey not in composite_tex_cache and not is_curb_or_marking and not is_loose_or_conc_tex and chroma_m < 0.11 and lum_m * mat_gain > 0.19:
                    eff_gain = 0.165 / max(lum_m, 0.10)
                elif tkey in road_used_tkeys and raw_tkey not in composite_tex_cache and not is_curb_or_marking and not is_loose_or_conc_tex and chroma_m < 0.11 and lum_m * mat_gain > 0.24:
                    eff_gain = 0.210 / max(lum_m, 0.10)
                elif 0.04 < lum_m < 0.09 and raw_tkey not in composite_tex_cache:
                    eff_gain = max(mat_gain, min(1.45, 0.130 / lum_m))
                elif lum_m < 0.24 and mat_gain < 1.0:
                    eff_gain = 1.0
                else:
                    eff_gain = mat_gain
                arr = arr * eff_gain
                # Calm overly bright neon-lime grass textures into natural motorsport turf
                _g_dom = (arr[:, :, 1] > arr[:, :, 0] + 0.16) & (arr[:, :, 1] > arr[:, :, 2] + 0.20) & (arr[:, :, 1] > 0.42)
                if float(_g_dom.mean()) > 0.12:
                    _gl = 0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]
                    arr[_g_dom, 0] = arr[_g_dom, 0] * 0.78 + _gl[_g_dom] * 0.22
                    arr[_g_dom, 1] = (arr[_g_dom, 1] * 0.78 + _gl[_g_dom] * 0.22) * 0.86
                    arr[_g_dom, 2] = arr[_g_dom, 2] * 0.78 + _gl[_g_dom] * 0.22
                # Smooth highlight roll-off above 0.50 prevents chalky concrete / white tent / wall blowout!
                hi = arr > 0.50
                if np.any(hi):
                    arr[hi] = 0.50 + (arr[hi] - 0.50) / (1.0 + (arr[hi] - 0.50) * 5.2)
                if tkey in road_used_tkeys and not is_curb_or_marking:
                    _p_sat = arr.max(axis=2) - arr.min(axis=2)
                    _p_lum = 0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]
                    _grey_w = np.clip((0.085 - _p_sat) / 0.055, 0.0, 1.0)
                    if float(_grey_w.mean()) > 0.15:
                        _keep_c = (1.0 - 0.80 * _grey_w)[:, :, None]
                        arr = _p_lum[:, :, None] + (arr - _p_lum[:, :, None]) * _keep_c
                im = Image.fromarray(np.clip(np.rint(arr * 255.0), 0, 255).astype(np.uint8), mode="RGB")
            else:
                im_rgba = _fit_max_dim(im.convert("RGBA"), enc_max_dim)
                rgba_arr = np.asarray(im_rgba, dtype=np.float32) / 255.0
                rgb_a = rgba_arr[:, :, :3]
                _alpha_low = rgba_arr[:, :, 3] < 0.08
                _mag_a = (rgb_a[:, :, 0] > 0.78) & (rgb_a[:, :, 1] < 0.16) & (rgb_a[:, :, 2] > 0.78)
                if np.any(_mag_a):
                    _opaque_ok = (~_alpha_low) & (~_mag_a)
                    if np.any(_opaque_ok):
                        _fill_rgb = rgb_a[_opaque_ok].mean(axis=0)
                    else:
                        _fill_rgb = np.array([0.22, 0.24, 0.26], dtype=np.float32)
                    rgb_a[_mag_a] = _fill_rgb
                    rgba_arr[_mag_a & (~_alpha_low), 3] = 0.0
                lum_m = float((0.299 * rgb_a[:, :, 0] + 0.587 * rgb_a[:, :, 1] + 0.114 * rgb_a[:, :, 2]).mean())
                eff_gain = 1.0 if (lum_m < 0.24 and mat_gain < 1.0) else mat_gain
                rgb_a = rgb_a * eff_gain
                # Calm neon-lime ksGrass tufts / glowing mint foliage billboards
                _g_dom_a = (rgb_a[:, :, 1] > rgb_a[:, :, 0] + 0.16) & (rgb_a[:, :, 1] > rgb_a[:, :, 2] + 0.20) & (rgb_a[:, :, 1] > 0.42)
                if float(_g_dom_a.mean()) > 0.08:
                    _gla = 0.299 * rgb_a[:, :, 0] + 0.587 * rgb_a[:, :, 1] + 0.114 * rgb_a[:, :, 2]
                    rgb_a[_g_dom_a, 0] = rgb_a[_g_dom_a, 0] * 0.78 + _gla[_g_dom_a] * 0.22
                    rgb_a[_g_dom_a, 1] = (rgb_a[_g_dom_a, 1] * 0.78 + _gla[_g_dom_a] * 0.22) * 0.85
                    rgb_a[_g_dom_a, 2] = rgb_a[_g_dom_a, 2] * 0.78 + _gla[_g_dom_a] * 0.22
                # Apply smooth highlight roll-off above 0.50 to ksPerPixelAT grandstands, tents & banners!
                hi_a = rgb_a > 0.50
                if np.any(hi_a):
                    rgb_a[hi_a] = 0.50 + (rgb_a[hi_a] - 0.50) / (1.0 + (rgb_a[hi_a] - 0.50) * 5.2)
                rgba_arr[:, :, :3] = rgb_a * 255.0
                rgba_arr[:, :, 3] = rgba_arr[:, :, 3] * 255.0
                a_ch = rgba_arr[:, :, 3]
                a_min_px = float(a_ch.min())
                a_max_px = float(a_ch.max())
                a_mean = float(a_ch.mean())
                _rgb_u8 = rgba_arr[:, :, :3]
                _blk_frac_a = float(((_rgb_u8[:, :, 0] < 16.0) & (_rgb_u8[:, :, 1] < 16.0) & (_rgb_u8[:, :, 2] < 16.0)).mean())
                if a_max_px < 12.0:
                    # Intentionally transparent/invisible shadow/proxy decal (e.g. glava-zete drvo_senka.dds a=[0,3],
                    # aspertsham durchsichtig.dds/tree_schatten.dds): NEVER promote to opaque DXT1 black rectangles!
                    actual_needs_alpha = True
                    im = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
                elif a_min_px >= 250.0 and _blk_frac_a < 0.12 and float(_rgb_u8.mean()) > 20.0:
                    # 100% opaque bright/textured alpha -> downgrade DXT5 to DXT1 (2x VRAM savings, zero black-quad risk!)
                    actual_needs_alpha = False
                    im = Image.fromarray(np.clip(np.rint(_rgb_u8), 0, 255).astype(np.uint8), mode="RGB")
                else:
                    if 5.0 < a_mean < 48.0:
                        rgba_arr[:, :, 3] = np.clip(a_ch * 1.45, 0.0, 255.0)
                    im = Image.fromarray(np.clip(np.rint(rgba_arr), 0, 255).astype(np.uint8), mode="RGBA")
        else:
            rgba = fallback_colors.get(raw_tkey, (140, 145, 150, 255))
            if abs(mat_gain - 1.0) >= 0.03:
                rgba = (
                    int(max(0, min(255, round(rgba[0] * mat_gain)))),
                    int(max(0, min(255, round(rgba[1] * mat_gain)))),
                    int(max(0, min(255, round(rgba[2] * mat_gain)))),
                    rgba[3],
                )
            im = Image.new("RGBA" if needs_alpha else "RGB", (32, 32), rgba if needs_alpha else rgba[:3])
        fmt = "DXT5" if actual_needs_alpha else "DXT1"
        z_tex_j = m3g.encode_image_to_z_dds(im, fmt=fmt, max_dim=enc_max_dim, texconv_path=tc)
        (t_root / "resources" / "acmod" / f"{tex_filenames[ti]}.dxt.dds.z").write_bytes(z_tex_j)

    if len(ordered_tex_keys) >= 4:
        import concurrent.futures as _cf_tex
        with _cf_tex.ThreadPoolExecutor(max_workers=min(4, len(ordered_tex_keys))) as _ex_tex:
            list(_ex_tex.map(_process_and_encode_tex, range(len(ordered_tex_keys))))
    else:
        for _ti in range(len(ordered_tex_keys)):
            _process_and_encode_tex(_ti)

    # Compute track lap length in meters
    seg_lens = np.linalg.norm(np.diff(np.vstack([sp_pts, sp_pts[0:1]])[:, [0, 2]], axis=0), axis=1)
    lap_len_m = float(seg_lens.sum())
    total_vis_verts = sum(len(m.positions) for m in track_meshes)
    total_vis_tris = sum(len(m.indices) // 3 for m in track_meshes)

    # Measure centerline gravel/dirt fraction from built FMC for v0.88.0 surface metadata
    import fix_ac_tracks_fmc_v0435 as _fmc_meta
    _meta_fmc_h = _fmc_meta._build_tri_hash(comb_v, comb_t, comb_f, cell_sz=12.0)
    _cl_tot = 0
    _cl_grav = 0
    for _sp_p in sp_pts[:: max(1, len(sp_pts) // 80)]:
        _, _fl_m = _fmc_meta._query_tri_hash(_meta_fmc_h, float(_sp_p[0]), float(_sp_p[2]), float(_sp_p[1]), max_dy=6.0)
        if _fl_m is not None:
            _cl_tot += 1
            if _fl_m == m3g.FMC_FLAG_GRAVEL:
                _cl_grav += 1
    _grav_pct = int(round(100.0 * _cl_grav / max(_cl_tot, 1)))
    _surf_meta = classify_track_surface_metadata(final_mod_id, display_name, _grav_pct)

    meta = {
        "type": "track",
        "id": final_mod_id,
        "name": display_name,
        "layout": chosen_layout or "default",
        "donor": donor,
        "donor_track_id": int(preset["track_id"]),
        "donor_folder": donor_folder,
        "source": track_dir.name,
        "surface": _surf_meta["surface"],
        "is_rally": _surf_meta["is_rally"],
        "gravel_pct": _surf_meta["gravel_pct"],
        "length_m": round(lap_len_m, 1),
        "chunks": len(track_meshes),
        "verts": int(total_vis_verts),
        "tris": int(total_vis_tris),
        "textures": len(ordered_tex_keys),
        "fmc_v3_bytes": len(fmc_v3),
        "created_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    }
    (mod_root / "mod.json").write_text(json.dumps(meta, indent=2, ensure_ascii=False), encoding="utf-8")
    # Emit 256x116 scenic + circuit-outline preview.png for the Switch v0.43.0 Graphical Track Browser
    try:
        ui_dir = track_dir / "ui"
        ui_search: list[pathlib.Path] = []
        if chosen_layout and (ui_dir / chosen_layout).is_dir():
            ui_search.append(ui_dir / chosen_layout)
        if ui_dir.is_dir():
            ui_search.append(ui_dir)
            for sub in sorted(ui_dir.iterdir()):
                if sub.is_dir() and sub not in ui_search:
                    ui_search.append(sub)
        prev_p = None
        outl_p = None
        for sd in ui_search:
            if prev_p is None:
                for nm in ("preview.png", "preview.jpg", "preview.jpeg"):
                    if (sd / nm).is_file():
                        prev_p = sd / nm
                        break
            if outl_p is None:
                for nm in ("outline.png", "outline.jpg"):
                    if (sd / nm).is_file():
                        outl_p = sd / nm
                        break
            if prev_p and outl_p:
                break
        base_p = None
        tw, th = 256, 116
        if prev_p is not None:
            try:
                base_p = ImageOps.fit(Image.open(prev_p).convert("RGB"), (tw, th),
                                      method=Image.Resampling.LANCZOS, centering=(0.5, 0.5))
            except Exception:
                base_p = None
        if base_p is not None:
            base_p = ImageEnhance.Contrast(base_p).enhance(1.06)
            rgba_p = base_p.convert("RGBA")
            grad_p = Image.new("RGBA", (tw, th), (0, 0, 0, 0))
            gd_p = ImageDraw.Draw(grad_p)
            for gy in range(67, th):
                t = (gy - 67) / float(th - 67)
                gd_p.line([(0, gy), (tw, gy)], fill=(8, 12, 20, int(255 * 0.42 * t * t)))
            rgba_p = Image.alpha_composite(rgba_p, grad_p)
            if outl_p is not None:
                try:
                    ol = Image.open(outl_p).convert("RGBA")
                    a0 = ol.split()[3]
                    amin, amax = a0.getextrema()
                    a_mask = None
                    if amax > 24:
                        if amin == amax == 255:
                            lum = ol.convert("L")
                            l_vals = list(lum.getdata())
                            bright = sum(1 for v in l_vals if v > 180) / max(1, len(l_vals))
                            a_mask = lum.point(lambda v: 0 if v > 215 else min(255, int((255 - v) * 1.4))) if bright > 0.65 else lum.point(lambda v: 0 if v < 36 else min(255, int(v * 1.4)))
                        else:
                            lo = amin + 8
                            span = max(1, amax - lo)
                            a_mask = a0.point(lambda v: 0 if v <= lo else min(255, int(((v - lo) / span) * 255)))
                    if a_mask is not None:
                        bb = a_mask.getbbox()
                        if bb:
                            a_mask = a_mask.crop(bb)
                            ow, oh = a_mask.size
                            if ow >= 8 and oh >= 8:
                                k = 5 if max(ow, oh) >= 480 else (3 if max(ow, oh) >= 180 else 1)
                                if k >= 3:
                                    a_mask = a_mask.filter(ImageFilter.MaxFilter(k))
                                bw, bh = 68, 52
                                sc = min((bw - 10) / ow, (bh - 10) / oh)
                                nw, nh = max(8, int(round(ow * sc))), max(8, int(round(oh * sc)))
                                a_sm = a_mask.resize((nw, nh), Image.Resampling.LANCZOS).point(
                                    lambda v: 0 if v < 18 else min(255, int(255.0 * ((v / 255.0) ** 0.55)))
                                )
                                if a_sm.getextrema()[1] > 40:
                                    pill = Image.new("RGBA", (tw, th), (0, 0, 0, 0))
                                    px0, py0, px1, py1 = tw - bw - 6, th - bh - 6, tw - 6, th - 6
                                    ImageDraw.Draw(pill).rounded_rectangle(
                                        [px0, py0, px1, py1], radius=7,
                                        fill=(10, 14, 24, 182), outline=(255, 255, 255, 72), width=1,
                                    )
                                    rgba_p = Image.alpha_composite(rgba_p, pill)
                                    white = Image.new("RGBA", (nw, nh), (245, 250, 255, 255))
                                    white.putalpha(a_sm)
                                    rgba_p.alpha_composite(white, (px0 + (bw - nw) // 2, py0 + (bh - nh) // 2))
                except Exception:
                    pass
            rgba_p.convert("RGB").save(mod_root / "preview.png", format="PNG", optimize=True)
        elif len(sp_pts) >= 4:
            # Synthesize a crisp 256x116 motorsport circuit-outline preview card when source lacks ui/preview.png
            tw, th = 256, 116
            card = Image.new("RGB", (tw, th), (14, 20, 32))
            cd = ImageDraw.Draw(card)
            for gy in range(th):
                t_g = gy / float(th - 1)
                cd.line([(0, gy), (tw, gy)], fill=(int(14 + 14 * t_g), int(22 + 18 * t_g), int(38 + 24 * t_g)))
            xs_p = sp_pts[:, 0]
            zs_p = sp_pts[:, 2]
            xmin_p, xmax_p = float(xs_p.min()), float(xs_p.max())
            zmin_p, zmax_p = float(zs_p.min()), float(zs_p.max())
            span_p = max(xmax_p - xmin_p, zmax_p - zmin_p, 1.0)
            sc_p = min((tw - 36) / max(xmax_p - xmin_p, 1e-3), (th - 28) / max(zmax_p - zmin_p, 1e-3))
            cx_p = 0.5 * (xmin_p + xmax_p)
            cz_p = 0.5 * (zmin_p + zmax_p)
            poly = [
                (tw * 0.5 + (float(x) - cx_p) * sc_p, th * 0.5 + (float(z) - cz_p) * sc_p)
                for x, z in zip(xs_p[:: max(1, len(xs_p) // 180)], zs_p[:: max(1, len(zs_p) // 180)])
            ]
            if not is_open_loop and len(poly) >= 3:
                poly.append(poly[0])
            if len(poly) >= 2:
                cd.line(poly, fill=(40, 110, 180), width=5)
                cd.line(poly, fill=(235, 245, 255), width=2)
                sx0, sy0 = poly[0]
                cd.ellipse([sx0 - 4, sy0 - 4, sx0 + 4, sy0 + 4], fill=(255, 200, 50), outline=(20, 24, 34))
            card.save(mod_root / "preview.png", format="PNG", optimize=True)
    except Exception:
        pass
    log(
        f"[AC->RR3 Track] DONE -> {mod_root}\n"
        f"  Track: {display_name} ({lap_len_m:.0f}m) | Donor: {donor} (ID {preset['track_id']})\n"
        f"  Visual: {len(track_meshes)} chunks, {total_vis_verts:,} verts, {total_vis_tris:,} tris, {len(ordered_tex_keys)} tex"
    )
    return meta


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Convert an Assetto Corsa track mod into an RR3 Switch track mod package.")
    ap.add_argument("source", type=pathlib.Path, help="Path to AC track directory or .kn5 file")
    ap.add_argument("-o", "--output", type=pathlib.Path, default=pathlib.Path("."), help="Output root (creates mods/tracks/<id>/)")
    ap.add_argument("--donor", default=DEFAULT_DONOR_TRACK, help=f"RR3 donor track slot (default: {DEFAULT_DONOR_TRACK})")
    ap.add_argument("--layout", default=None, help="Optional AC track layout name (e.g. EastTrack, gp)")
    ap.add_argument("--id", dest="mod_id", default=None, help="Custom mod ID (default: sanitized folder name)")
    ap.add_argument("--max-tex", type=int, default=1024, choices=(128, 256, 512, 1024), help="Max track texture dimension")
    ap.add_argument("--max-verts", type=int, default=450000, help="Target total visual vertex budget for Switch")
    args = ap.parse_args(argv)
    convert_ac_track(
        args.source,
        args.output,
        donor=args.donor,
        layout=args.layout,
        mod_id=args.mod_id,
        max_tex_dim=args.max_tex,
        max_total_verts=args.max_verts,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
