
"""Build the two standalone decoders.

    dist/AC2RR3TrackDecoder-v0.35.0.exe   ->  AC 赛道 MOD 解码 / 转换
    dist/AC2RR3CarDecoder-v0.35.0.exe     ->  AC 赛车 MOD 解码 / 转换

Both come from the same converter code as tools/ac_mod_converter.py, but each
build is locked to a single asset type through the AC2RR3AppMode environment
variable, so every executable is a dedicated tool rather than a combined
converter. The CSP decryptor (ac_kn5_csp) and the key table are bundled, so
the decoders work on CSP-protected assets with no Python installed.

Usage:
    py -3 tools/build_ac_decoder_exes.py
"""

from __future__ import annotations

import hashlib
import pathlib
import shutil
import subprocess
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
DIST_DIR = REPO_ROOT / "dist"
BUILD_ROOT = REPO_ROOT / ".build" / "pyinstaller-ac-decoders"
ICO_PATH = TOOLS_DIR / "ac_mod_converter.ico"
KEY_TABLE_PATH = TOOLS_DIR / "csp_key_table.json"
TEXCONV_PATH = REPO_ROOT / ".tools" / "hd-upscale" / "texconv.exe"

APP_VERSION = "v0.35.0"
VERSION_TUPLE = (0, 35, 0, 0)

TARGETS = [
    {"mode": "track", "name": "AC2RR3TrackDecoder",
     "desc": "Assetto Corsa track MOD -> Real Racing 3 Switch decoder/converter"},
    {"mode": "car", "name": "AC2RR3CarDecoder",
     "desc": "Assetto Corsa car MOD -> Real Racing 3 Switch decoder/converter"},
]

EXCLUDED = (
    "matplotlib", "scipy", "pandas", "IPython", "jupyter", "notebook",
    "PyQt5", "PyQt6", "PySide6", "wx", "pytest", "sphinx", "pillow_heif",
    "numpy.testing",
)


def generate_app_icon(path: pathlib.Path) -> pathlib.Path:
    """Reuse the converter icon if it already exists, else make a simple one."""
    if path.is_file():
        return path
    path.parent.mkdir(parents=True, exist_ok=True)
    try:
        from PIL import Image, ImageDraw
    except Exception:
        return path
    size = 256
    img = Image.new("RGBA", (size, size), (21, 24, 32, 255))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle((8, 8, size - 8, size - 8), radius=36, fill=(32, 84, 140, 255))
    d.polygon([(48, 168), (96, 168), (140, 96), (184, 96), (150, 168), (200, 168),
               (140, 60)], fill=(124, 196, 255, 255))
    img.save(path, format="ICO", sizes=[(256, 256), (128, 128), (64, 64), (32, 32), (16, 16)])
    return path


def write_version_file(path: pathlib.Path, product: str, desc: str) -> pathlib.Path:
    v_str = ".".join(str(x) for x in VERSION_TUPLE)
    content = f"""VSVersionInfo(
  ffi=FixedFileInfo(
    filevers={VERSION_TUPLE},
    prodvers={VERSION_TUPLE},
    mask=0x3f,
    flags=0x0,
    OS=0x40004,
    fileType=0x1,
    subtype=0x0,
    date=(0, 0)
  ),
  kids=[
    StringFileInfo([
      StringTable(
        '040904B0',
        [StringStruct('CompanyName', 'RR3 Switch Project'),
         StringStruct('FileDescription', '{desc}'),
         StringStruct('FileVersion', '{v_str}'),
         StringStruct('InternalName', '{product}'),
         StringStruct('OriginalFilename', '{product}-{APP_VERSION}.exe'),
         StringStruct('ProductName', 'AC to RR3 Switch MOD Decoder'),
         StringStruct('ProductVersion', '{APP_VERSION}')])
    ]),
    VarFileInfo([VarStruct('Translation', [1033, 1200])])
  ]
)
"""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def write_entry(path: pathlib.Path, mode: str) -> pathlib.Path:
    """PyInstaller entry point: the mode must be set before the import."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "import os\n"
        "import sys\n"
        f"os.environ['AC2RR3AppMode'] = {mode!r}\n"
        f"sys.path.insert(0, {str(TOOLS_DIR)!r})\n"
        "import ac_mod_converter\n"
        "raise SystemExit(ac_mod_converter.main())\n",
        encoding="utf-8")
    return path


def build_one(target: dict) -> pathlib.Path:
    mode = target["mode"]
    name = target["name"]
    work = BUILD_ROOT / mode
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)
    DIST_DIR.mkdir(parents=True, exist_ok=True)

    entry = write_entry(work / f"{name}_entry.py", mode)
    ver_file = write_version_file(work / "version_info.txt", name, target["desc"])

    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm", "--clean", "--onefile", "--windowed",
        "--name", name,
        "--distpath", str(work / "out"),
        "--workpath", str(work / "work"),
        "--specpath", str(work),
        "--paths", str(TOOLS_DIR),
        "--icon", str(ICO_PATH),
        "--version-file", str(ver_file),
        "--add-data", f"{ICO_PATH};.",
        "--add-data", f"{KEY_TABLE_PATH};.",
        "--hidden-import", "ac_kn5",
        "--hidden-import", "ac_kn5_csp",
        "--hidden-import", "csp_mask_solver",
        "--hidden-import", "rr3_m3g_io",
        "--hidden-import", "ac_to_rr3_car",
        "--hidden-import", "ac_to_rr3_track",
    ]
    if TEXCONV_PATH.is_file():
        cmd.extend(["--add-binary", f"{TEXCONV_PATH};."])
    for mod in EXCLUDED:
        cmd.extend(["--exclude-module", mod])
    cmd.append(str(entry))

    print(f"[build] {name} ({mode}) ...", flush=True)
    res = subprocess.run(cmd, cwd=str(REPO_ROOT))
    if res.returncode != 0:
        raise SystemExit(f"PyInstaller failed for {name}: exit {res.returncode}")

    built = work / "out" / f"{name}.exe"
    if not built.is_file():
        raise SystemExit(f"expected output missing: {built}")
    out = DIST_DIR / f"{name}-{APP_VERSION}.exe"
    shutil.copy2(built, out)

    h = hashlib.sha256()
    with open(out, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    print(f"[done] {out.name}  {out.stat().st_size:,} B  sha256={h.hexdigest().upper()[:16]}", flush=True)
    return out


def main() -> int:
    generate_app_icon(ICO_PATH)
    for target in TARGETS:
        build_one(target)
    print("\n[DONE] two standalone decoders built:")
    for target in TARGETS:
        p = DIST_DIR / f"{target['name']}-{APP_VERSION}.exe"
        print(f"  {p}  {p.stat().st_size:,} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
