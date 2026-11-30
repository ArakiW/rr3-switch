"""Prepare the port's fallback profile without touching serialized saves."""

import argparse
from pathlib import Path
import struct
import tempfile


SIZE = 128
MAGIC = 0xABCF_FCBA
VOLUME_OFF = 8
CONTROL_OFF = 20
WHEEL_MANUAL = 7
FALLBACKS = (".depot/profile.dat", "apk/res/profile.dat", "doc/profile.dat")


def build(effects=100, music=50):
    profile = bytearray(SIZE)
    struct.pack_into("<I", profile, 0, MAGIC)
    struct.pack_into("<II", profile, VOLUME_OFF, effects, music)
    struct.pack_into("<I", profile, CONTROL_OFF, WHEEL_MANUAL)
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
    legacy = build(effects=0, music=0)
    current = build()
    for relative in FALLBACKS:
        path = args.app_root / relative
        if path.exists():
            if path.stat().st_size != SIZE or path.read_bytes() != legacy:
                continue
        elif args.repair_existing:
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        replace_profile(path, current)
        print(f"{relative}  effects=100 music=50")


if __name__ == "__main__":
    main()
