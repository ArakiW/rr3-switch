#!/usr/bin/env python3
"""Contract tests for v0.28.2 Daytona/NASCAR un-expiry, FMOD null-handle & pool safety, and clean rr3-ui.txt."""

from pathlib import Path
import re
import struct
import unittest

REPO = Path(__file__).resolve().parents[2]
MAIN_SO = REPO / "native-switch" / "romfs" / "libRealRacing3.so"
LINKER_CPP = REPO / "native-switch" / "source" / "multi_dso_linker.cpp"
FMOD_CPP = REPO / "native-switch" / "source" / "fmod_shim.cpp"
RR3_UI_TXT = REPO / "native-switch" / "card" / "rr3-ui.txt"


class DaytonaNascarAndFmodSafetyContractTest(unittest.TestCase):
    def test_librealracing3_car_expiry_instructions_pinned(self):
        data = MAIN_SO.read_bytes()
        # Car::Load (0xC65508): str x8, [x20, #784] (Car::m_ExpiryTime)
        load_word = struct.unpack_from("<I", data, 0xC65508)[0]
        self.assertEqual(
            load_word,
            0xF9018A88,
            f"Expected str x8, [x20, #784] (0xF9018A88) at 0xC65508, got 0x{load_word:08x}",
        )
        # Car::IsExpired (0xC67084): ldr x8, [x0, #784]
        is_exp_word = struct.unpack_from("<I", data, 0xC67084)[0]
        self.assertEqual(
            is_exp_word,
            0xF9418808,
            f"Expected ldr x8, [x0, #784] (0xF9418808) at 0xC67084, got 0x{is_exp_word:08x}",
        )

    def test_preseal_car_expiry_patch_in_multi_dso_linker(self):
        src = LINKER_CPP.read_text(encoding="utf-8")
        self.assertIn("kCarExpiryPatchVa = 0xC65508ULL", src)
        self.assertIn("kCarExpiryOriginal = 0xF9018A88U", src)
        self.assertIn("kCarExpiryPatched = 0xF9018A9FU", src)
        self.assertIn('"car-expiry-patch-applied"', src)
        # Hardware invariant: applyMainGamePreSealPatches must never invoke armICacheInvalidate.
        fn_start = src.index("void applyMainGamePreSealPatches(")
        fn_end = src.index("bool lifecycleTarget(", fn_start)
        fn_code = "\n".join(
            l.split("//")[0] for l in src[fn_start:fn_end].splitlines()
        )
        self.assertNotIn("armICacheInvalidate(", fn_code)
        # Regression: no raw NUL byte in multi_dso_linker.cpp
        self.assertNotIn(b"\x00", LINKER_CPP.read_bytes())

    def test_fmod_all_instance_apis_null_guarded_and_pools_expanded(self):
        src = FMOD_CPP.read_text(encoding="utf-8")
        # Pool sizes expanded for 20-43 car races & multi-race sessions.
        for name, min_val in (
            ("kMaxSounds", 1024),
            ("kMaxDsps", 1024),
            ("kMaxChannelGroups", 256),
            ("kMaxChannels", 1024),
            ("kMaxConnections", 2048),
            ("kMaxQueue", 1024),
        ):
            m = re.search(rf"constexpr\s+(?:unsigned\s+int|size_t)\s+{name}\s*=\s*(\d+)", src)
            self.assertIsNotNone(m, f"Missing pool constant {name}")
            self.assertGreaterEqual(int(m.group(1)), min_val, f"{name} too small")

        # Voice stealing must exist in allocChannel()
        alloc_idx = src.index("Channel* allocChannel(")
        alloc_body = src[alloc_idx:alloc_idx + 1800]
        self.assertIn("victim", alloc_body, "allocChannel() missing voice-stealing fallback")
        self.assertIn("serial", alloc_body, "allocChannel() voice stealing must check serial age")

        # Every instance FMOD entry point must check self == nullptr before dereferencing.
        pattern = re.compile(
            r"FMOD_RESULT\s+(fmod(?:System|ChannelGroup|DSP|Sound|Channel)[A-Za-z0-9_]+)\s*\([^{;]*\*?\s*self\b[^{;]*\)\s*\{",
            re.DOTALL,
        )
        matches = list(pattern.finditer(src))
        self.assertGreaterEqual(len(matches), 51, f"Expected >=51 instance FMOD APIs, found {len(matches)}")
        for m in matches:
            fn = m.group(1)
            head = src[m.end():m.end() + 420]
            self.assertIn(
                "self == nullptr",
                head,
                f"FMOD API {fn} missing null-handle guard near function entry",
            )
            self.assertIn(
                "FMOD_ERR_INVALID_HANDLE",
                head,
                f"FMOD API {fn} does not return FMOD_ERR_INVALID_HANDLE on nullptr",
            )

    def test_shipped_rr3_ui_txt_has_no_active_requests(self):
        lines = RR3_UI_TXT.read_text(encoding="utf-8").splitlines()
        active = [
            (i + 1, l.strip())
            for i, l in enumerate(lines)
            if l.strip() and not l.strip().startswith("#")
        ]
        self.assertEqual(
            active,
            [],
            f"native-switch/card/rr3-ui.txt must have no active requests by default, found: {active}",
        )


if __name__ == "__main__":
    unittest.main()
