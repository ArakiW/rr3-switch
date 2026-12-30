"""Prepare the port's fallback profile without touching serialized saves."""

import argparse
from pathlib import Path
import struct
import tempfile


SIZE = 128
LEGACY_MAGIC = 0xABCF_FCBA
STOCK_VERSION = 13
VOLUME_OFF = 8
CONTROL_OFF = 20
WHEEL_MANUAL = 7
FALLBACKS = (".depot/profile.dat", "apk/res/profile.dat", "doc/profile.dat")


def build_legacy_poisoned(effects=100, music=50):
    """Exact byte layout of the older zero-filled fallback profiles."""
    profile = bytearray(SIZE)
    struct.pack_into("<I", profile, 0, LEGACY_MAGIC)
    struct.pack_into("<II", profile, VOLUME_OFF, effects, music)
    struct.pack_into("<I", profile, CONTROL_OFF, WHEEL_MANUAL)
    return bytes(profile)


def build(effects=100, music=50):
    """Build a stock-compatible PlayerProfile prefix (CGlobal+0x10ca4, 128 B).

    Matches RR3's own PlayerProfile::ResetToDefaults (0x12f0fcc) so legacy
    profile.dat migration (0x13a51fc) keeps native HUD, minimap, opacity,
    camera shake, and sensitivity defaults intact instead of zeroing them.
    """
    profile = bytearray(SIZE)
    struct.pack_into("<I", profile, 0, STOCK_VERSION)
    struct.pack_into("<II", profile, VOLUME_OFF, effects, music)
    profile[17] = 1  # horizonTiltOn
    profile[18] = 1  # steeringAssistOn
    struct.pack_into("<I", profile, CONTROL_OFF, WHEEL_MANUAL)
    profile[32] = 1  # quickRaceOpponentsEnabled
    struct.pack_into("<I", profile, 36, 3)  # quickRaceLapCount
    struct.pack_into("<fff", profile, 44, 1.0, 0.5, 0.5)  # brake/accel/touch sens
    profile[72] = 1  # bGhostRacingEnabled
    profile[73] = 1  # bHudVisible
    profile[74] = 1  # tractionAssist
    profile[80] = 1  # bSplitScreenBackground
    profile[100] = 1  # bShowTSMNames
    profile[101] = 1  # bShowTSMAvatars
    profile[102] = 1  # bShowRaceInfo
    profile[103] = 1  # bShowMinimap
    struct.pack_into("<I", profile, 108, 102)  # nMinimapOpacity (stock 0x66)
    profile[115] = 1  # bMapZoom
    profile[116] = 1  # bAutoContrast
    profile[117] = 1  # bCameraShake
    profile[118] = 1  # bGracefulResumeOn
    profile[119] = 1  # bGradualResumeOn
    struct.pack_into("<I", profile, 120, 2)  # nSteeringAssist
    return bytes(profile)


def replace_profile(path, profile):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
    try:
        temporary.write_bytes(profile)
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app_root", type=Path, help="rr3-native-rehost folder on the SD card")
    parser.add_argument("--repair-existing", action="store_true", help="Leave absent fallback files alone")
    args = parser.parse_args()
    if not args.app_root.is_dir():
        parser.error("app_root must be an existing directory")
    legacy_variants = {
        build_legacy_poisoned(effects=0, music=0),
        build_legacy_poisoned(effects=100, music=50),
    }
    current = build()
    for relative in FALLBACKS:
        path = args.app_root / relative
        if path.exists():
            if path.stat().st_size != SIZE or path.read_bytes() not in legacy_variants:
                continue
        elif args.repair_existing:
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        replace_profile(path, current)
        print(f"{relative}  version=13 effects=100 music=50 hud=on minimap=on")


if __name__ == "__main__":
    main()
