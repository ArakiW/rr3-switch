#!/usr/bin/env python3
"""Contract and behavior tests for native HUD profile repair & stencil FBO."""

from pathlib import Path
import importlib.util
import struct
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
GUEST_VIEW_PROBE = REPO_ROOT / "native-switch" / "source" / "guest_view_probe.cpp"
MAKE_PROFILE = REPO_ROOT / "tools" / "make-player-profile.py"


def load_make_profile_module():
    spec = importlib.util.spec_from_file_location("make_player_profile", MAKE_PROFILE)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class HudProfileRepairContractTest(unittest.TestCase):
    def test_guest_view_probe_repairs_poisoned_legacy_profile_once(self):
        src = GUEST_VIEW_PROBE.read_text(encoding="utf-8")
        self.assertIn("void ensureDefaultHudProfileSettings(uint64_t frames)", src)
        self.assertIn("ensureDefaultHudProfileSettings(frames);", src)
        self.assertIn("0xABCFFCBAu", src)
        # Stock PlayerProfile version 13 + HUD/minimap/opacity fields at exact CGlobal+0x10ca4 offsets
        self.assertIn("settingsPtr + 0ULL) = 13;", src)
        self.assertIn("settingsPtr + 73ULL) = 1u;", src)
        self.assertIn("settingsPtr + 100ULL) = 1u;", src)
        self.assertIn("settingsPtr + 101ULL) = 1u;", src)
        self.assertIn("settingsPtr + 102ULL) = 1u;", src)
        self.assertIn("settingsPtr + 103ULL) = 1u;", src)
        self.assertIn("settingsPtr + 108ULL) = 102;", src)
        self.assertIn("cglobal + 0x113ACULL) = 1u;", src)
        # Safety: must bounds-check via flReadable before touching CGlobal or SaveManager
        self.assertIn("flReadable(cglobal, 0x11400ULL)", src)
        self.assertIn("flReadable(saveMgr, 40ULL)", src)
        self.assertIn('"hud-profile-repair"', src)

    def test_hd_target_attaches_depth24_stencil8_with_fallback(self):
        src = GUEST_VIEW_PROBE.read_text(encoding="utf-8")
        self.assertIn("kDepth24Stencil8Oes = 0x88F0u", src)
        self.assertIn("GL_STENCIL_ATTACHMENT", src)
        self.assertIn("GL_DEPTH_COMPONENT16", src)

    def test_make_player_profile_emits_stock_v13_hud_defaults(self):
        mod = load_make_profile_module()
        data = mod.build()
        self.assertEqual(len(data), 128)
        version, lang, sfx, music = struct.unpack_from("<4I", data, 0)
        self.assertEqual(version, 13)
        self.assertEqual(lang, 0)
        self.assertEqual(sfx, 100)
        self.assertEqual(music, 50)
        self.assertEqual(struct.unpack_from("<I", data, 20)[0], 7)  # WHEEL_MANUAL
        self.assertEqual(data[72], 1)   # bGhostRacingEnabled
        self.assertEqual(data[73], 1)   # bHudVisible
        self.assertEqual(data[100], 1)  # bShowTSMNames
        self.assertEqual(data[101], 1)  # bShowTSMAvatars
        self.assertEqual(data[102], 1)  # bShowRaceInfo
        self.assertEqual(data[103], 1)  # bShowMinimap
        self.assertEqual(struct.unpack_from("<I", data, 108)[0], 102)  # nMinimapOpacity
        self.assertEqual(data[115], 1)  # bMapZoom
        self.assertEqual(data[116], 1)  # bAutoContrast
        self.assertEqual(data[117], 1)  # bCameraShake
        self.assertEqual(data[118], 1)  # bGracefulResumeOn
        self.assertEqual(data[119], 1)  # bGradualResumeOn
        self.assertEqual(struct.unpack_from("<I", data, 120)[0], 2)  # nSteeringAssist

    def test_make_player_profile_repairs_both_legacy_poisoned_variants(self):
        mod = load_make_profile_module()
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            p_old = root / ".depot" / "profile.dat"
            p_mid = root / "apk" / "res" / "profile.dat"
            p_custom = root / "doc" / "profile.dat"
            for p in (p_old, p_mid, p_custom):
                p.parent.mkdir(parents=True, exist_ok=True)
            p_old.write_bytes(mod.build_legacy_poisoned(effects=0, music=0))
            p_mid.write_bytes(mod.build_legacy_poisoned(effects=100, music=50))
            custom_bytes = b"CUSTOM_USER_PROFILE" + b"\x00" * (128 - 19)
            p_custom.write_bytes(custom_bytes)

            import sys
            old_argv = sys.argv
            try:
                sys.argv = ["make-player-profile.py", str(root), "--repair-existing"]
                mod.main()
            finally:
                sys.argv = old_argv

            expected = mod.build()
            self.assertEqual(p_old.read_bytes(), expected)
            self.assertEqual(p_mid.read_bytes(), expected)
            # Custom non-legacy profile must never be clobbered
            self.assertEqual(p_custom.read_bytes(), custom_bytes)


if __name__ == "__main__":
    unittest.main()
