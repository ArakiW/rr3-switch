"""Regression tests for v0.43.0 Graphical Car & Track Browser UI + Thumbnail Pipeline."""

from pathlib import Path
import unittest

REPO = Path(__file__).resolve().parents[2]


class TestV0430VisualPicker(unittest.TestCase):
    def test_picker_canvas_and_grid_contract(self):
        src = (REPO / "native-switch" / "source" / "guest_currency.cpp").read_text("utf-8")
        for tok in (
            "#include <png.h>",
            "kPickerW = 1160",
            "kPickerH = 660",
            "kPickerCols = 4",
            "kPickerRows = 3",
            "kPickerPerPage = kPickerCols * kPickerRows",
            "kPickerThumbW = 256",
            "kPickerThumbH = 116",
            "kMaxPickerThumbCache = 64",
            "loadThumbPng256x116",
            "clearPickerThumbCache",
            "paintProceduralStockCarThumb",
            "paintProceduralStockTrackThumb",
            "paintVisualPicker",
            "openVisualPicker",
            "closeVisualPicker",
            "equipSelectedPickerItem",
            "drawTextClippedPx",
            "getCachedGlyph",
            "loadThumbFromPack",
            "decodeDxt1Thumb256x116",
            "g_overlayTex[2]",
            "switchPlatformSetDeferredSave",
        ):
            self.assertIn(tok, src, f"Missing visual picker token: {tok}")
        # Never include <mutex> or instantiate std::mutex in guest_currency.cpp (Horizon OS libnx safety rule)
        self.assertNotIn("#include <mutex>", src)
        code_only = "\n".join(ln.split("//", 1)[0] for ln in src.splitlines())
        self.assertNotIn("std::mutex", code_only)

    def test_prebaked_dxt1_thumb_pack_integrity(self):
        import struct
        pack = REPO / "native-switch" / "romfs" / "ui" / "mod_thumbs.bin"
        self.assertTrue(pack.is_file(), "Missing prebaked mod_thumbs.bin")
        with pack.open("rb") as f:
            hdr = f.read(16)
        magic, ver, cnt, tw, th = struct.unpack("<4sIIHH", hdr)
        self.assertEqual(magic, b"RR3T")
        self.assertEqual(ver, 1)
        self.assertGreaterEqual(cnt, 500)
        self.assertEqual((tw, th), (256, 116))
        expected_min_sz = ((16 + cnt * 16 + 63) & ~63) + cnt * 14848
        self.assertEqual(pack.stat().st_size, expected_min_sz)

    def test_four_language_picker_labels(self):
        src = (REPO / "native-switch" / "source" / "guest_currency.cpp").read_text("utf-8")
        for tok in (
            "车辆图形浏览器",
            "車輛圖形瀏覽器",
            "CAR VISUAL BROWSER",
            "車両ビジュアル選択",
            "赛道图形浏览器",
            "賽道圖形瀏覽器",
            "TRACK VISUAL BROWSER",
            "コースビジュアル選択",
            "装备并立即发车",
            "Equip & Race",
        ):
            self.assertIn(tok, src, f"Missing localized picker string: {tok}")

    def test_config_overlay_picker_keys(self):
        hdr = (REPO / "native-switch" / "include" / "rr3" / "guest_currency.hpp").read_text("utf-8")
        for tok in (
            "overlayPicker",
            "overlayPickerCat",
            "overlayPickerPage",
            '"overlay_picker"',
            '"overlay_picker_cat"',
            '"overlay_picker_page"',
        ):
            self.assertIn(tok, hdr, f"Missing picker config key: {tok}")

    def test_mod_manager_parses_brand(self):
        hdr = (REPO / "native-switch" / "include" / "rr3" / "mod_manager.hpp").read_text("utf-8")
        src = (REPO / "native-switch" / "source" / "mod_manager.cpp").read_text("utf-8")
        self.assertIn("char brand[32]", hdr)
        self.assertIn('extractJsonString(jsonBuf, "brand", info.brand', src)

    def test_converters_emit_preview_png(self):
        car_py = (REPO / "tools" / "ac_to_rr3_car.py").read_text("utf-8")
        trk_py = (REPO / "tools" / "ac_to_rr3_track.py").read_text("utf-8")
        self.assertIn('mod_root / "preview.png"', car_py)
        self.assertIn("(256, 116)", car_py)
        self.assertIn('mod_root / "preview.png"', trk_py)
        self.assertIn("256, 116", trk_py)

    def test_allinone_nsp_unified_romfs_and_mod_manager_contract(self):
        gfs = (REPO / "native-switch" / "source" / "guest_filesystem.cpp").read_text("utf-8")
        mm = (REPO / "native-switch" / "source" / "mod_manager.cpp").read_text("utf-8")
        for tok in (
            'kEmbeddedDataRoot = "romfs:/rr3data"',
            "gUnifiedRomfsData",
            "unified-nsp-romfs",
            "kShippedUnified",
            "rr3-unified-nsp-bootcache-v2",
            'embeddedSeg[] = ":/rr3data/files/.depot/vehicles/"',
        ):
            self.assertIn(tok, gfs)
        for tok in ('kRomfsCarModsDir = "romfs:/mods/cars"', 'kRomfsTrackModsDir = "romfs:/mods/tracks"', "appendUnique"):
            self.assertIn(tok, mm)

    def test_version_alignment_at_least_0_43_0(self):
        import re
        ver = (REPO / "native-switch" / "include" / "rr3" / "version.hpp").read_text("utf-8")
        mk = (REPO / "native-switch" / "Makefile").read_text("utf-8")
        nmeta = (REPO / "native-switch" / "rr3.nmeta").read_text("utf-8")
        m = re.search(r'#define RR3_PORT_VERSION "(\d+)\.(\d+)\.(\d+)"', ver)
        self.assertIsNotNone(m)
        v_str = f"{m.group(1)}.{m.group(2)}.{m.group(3)}"
        v_tup = tuple(int(m.group(i)) for i in (1, 2, 3))
        self.assertGreaterEqual(v_tup, (0, 43, 0))
        self.assertIn(f"APP_VERSION := {v_str}", mk)
        self.assertIn(f"<DisplayVersion>{v_str}</DisplayVersion>", nmeta)


if __name__ == "__main__":
    unittest.main()
