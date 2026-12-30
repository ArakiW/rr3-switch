#!/usr/bin/env python3
"""Build a self-contained Windows .exe for the AC -> RR3 Switch Mod Converter.

Produces:
  - tools/ac_mod_converter.ico
  - dist/AC2RR3Converter-v0.41.5.exe  (single-file Windows GUI + CLI executable with bundled texconv.exe)

Usage:
  py tools/build_ac_converter_exe.py
"""

from __future__ import annotations

import hashlib
import os
import pathlib
import shutil
import subprocess
import sys

from PIL import Image, ImageDraw, ImageFont

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
DIST_DIR = REPO_ROOT / "dist"
BUILD_WORK = REPO_ROOT / ".build" / "pyinstaller-ac-converter"

APP_NAME = "AC2RR3Converter"
APP_VERSION = "v0.41.5"
VERSION_TUPLE = (0, 41, 5, 0)
OUT_EXE = DIST_DIR / f"{APP_NAME}-{APP_VERSION}.exe"
ICO_PATH = TOOLS_DIR / "ac_mod_converter.ico"
KEY_TABLE_PATH = TOOLS_DIR / "csp_key_table.json"   # CSP decryption key material
TEXCONV_PATH = REPO_ROOT / ".tools" / "hd-upscale" / "texconv.exe"


def _load_bold_font(size: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    for p in (
        r"C:\Windows\Fonts\segoeuib.ttf",
        r"C:\Windows\Fonts\arialbd.ttf",
        r"C:\Windows\Fonts\msyhbd.ttc",
        r"C:\Windows\Fonts\segoeui.ttf",
    ):
        if os.path.isfile(p):
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                pass
    return ImageFont.load_default()


def generate_app_icon(out_ico: pathlib.Path) -> pathlib.Path:
    """Render a crisp 256x256 motorsport badge icon and save multi-size Windows .ico."""
    sz = 512  # Supersample 2x for crisp anti-aliased edges
    im = Image.new("RGBA", (sz, sz), (0, 0, 0, 0))
    dr = ImageDraw.Draw(im)

    # Rounded dark carbon shield background
    pad = 24
    dr.rounded_rectangle([pad, pad, sz - pad, sz - pad], radius=96, fill=(18, 24, 34, 255), outline=(56, 189, 248, 255), width=14)

    # Diagonal racing stripes (Ferrari red + Le Mans gold + Switch cyan accent)
    dr.polygon([(pad + 60, sz - pad - 14), (pad + 170, sz - pad - 14), (sz - pad - 14, pad + 170), (sz - pad - 14, pad + 60)], fill=(220, 38, 38, 210))
    dr.polygon([(pad + 190, sz - pad - 14), (pad + 245, sz - pad - 14), (sz - pad - 14, pad + 245), (sz - pad - 14, pad + 190)], fill=(250, 204, 21, 215))

    # Inner dark panel for high-contrast typography
    dr.rounded_rectangle([58, 72, sz - 58, sz - 72], radius=56, fill=(15, 20, 30, 225), outline=(71, 85, 105, 190), width=6)

    f_top = _load_bold_font(124)
    f_mid = _load_bold_font(62)
    f_bot = _load_bold_font(128)

    # "AC" (bright white/cyan)
    tb1 = dr.textbbox((0, 0), "AC", font=f_top)
    w1 = tb1[2] - tb1[0]
    dr.text(((sz - w1) // 2, 86), "AC", font=f_top, fill=(241, 245, 249, 255))

    # "MOD ->" divider pill
    dr.rounded_rectangle([128, 222, sz - 128, 290], radius=32, fill=(220, 38, 38, 255))
    tb2 = dr.textbbox((0, 0), "MOD", font=f_mid)
    w2 = tb2[2] - tb2[0]
    dr.text(((sz - w2) // 2, 220), "MOD", font=f_mid, fill=(255, 255, 255, 255))

    # "RR3" (vivid racing gold/cyan)
    tb3 = dr.textbbox((0, 0), "RR3", font=f_bot)
    w3 = tb3[2] - tb3[0]
    dr.text(((sz - w3) // 2, 294), "RR3", font=f_bot, fill=(56, 189, 248, 255))

    im256 = im.resize((256, 256), Image.Resampling.LANCZOS)
    out_ico.parent.mkdir(parents=True, exist_ok=True)
    im256.save(
        out_ico,
        format="ICO",
        sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)],
    )
    print(f"[icon] Generated {out_ico} ({out_ico.stat().st_size:,} B)")
    return out_ico


def write_version_file(path: pathlib.Path) -> pathlib.Path:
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
        [
          StringStruct('CompanyName', 'RR3 Switch Rehost'),
          StringStruct('FileDescription', 'Assetto Corsa -> Real Racing 3 Switch Car & Track MOD Converter'),
          StringStruct('FileVersion', '{v_str}'),
          StringStruct('InternalName', '{APP_NAME}'),
          StringStruct('OriginalFilename', '{APP_NAME}-{APP_VERSION}.exe'),
          StringStruct('ProductName', 'AC to RR3 Switch MOD Converter'),
          StringStruct('ProductVersion', '{APP_VERSION}')
        ]
      )
    ]),
    VarFileInfo([VarStruct('Translation', [1033, 1200])])
  ]
)
"""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def main() -> int:
    generate_app_icon(ICO_PATH)

    if BUILD_WORK.exists():
        shutil.rmtree(BUILD_WORK)
    BUILD_WORK.mkdir(parents=True, exist_ok=True)
    DIST_DIR.mkdir(parents=True, exist_ok=True)

    ver_file = write_version_file(BUILD_WORK / "version_info.txt")

    cmd = [
        sys.executable,
        "-m",
        "PyInstaller",
        "--noconfirm",
        "--clean",
        "--onefile",
        "--windowed",
        "--name", APP_NAME,
        "--distpath", str(BUILD_WORK / "out"),
        "--workpath", str(BUILD_WORK / "work"),
        "--specpath", str(BUILD_WORK),
        "--paths", str(TOOLS_DIR),
        "--icon", str(ICO_PATH),
        "--version-file", str(ver_file),
        "--add-data", f"{ICO_PATH};.",
        "--hidden-import", "ac_kn5",
        "--hidden-import", "ac_kn5_csp",
        "--hidden-import", "csp_mask_solver",
        "--hidden-import", "rr3_m3g_io",
        "--hidden-import", "ac_to_rr3_car",
        "--hidden-import", "ac_to_rr3_track",
        "--add-data", f"{KEY_TABLE_PATH};.",
    ]

    if TEXCONV_PATH.is_file():
        print(f"[build] Bundling DirectXTex {TEXCONV_PATH.name} ({TEXCONV_PATH.stat().st_size:,} B)")
        cmd.extend(["--add-binary", f"{TEXCONV_PATH};."])
    else:
        print("[warn] texconv.exe not found; exe will use built-in NumPy DXT encoder fallback")

    for mod in (
        "matplotlib",
        "scipy",
        "pandas",
        "IPython",
        "jupyter",
        "notebook",
        "PyQt5",
        "PyQt6",
        "PySide6",
        "wx",
        "pytest",
        "sphinx",
        "pillow_heif",
        "numpy.testing",
    ):
        cmd.extend(["--exclude-module", mod])

    cmd.append(str(TOOLS_DIR / "ac_mod_converter.py"))

    print("[build] Running PyInstaller...")
    res = subprocess.run(cmd, cwd=str(REPO_ROOT))
    if res.returncode != 0:
        print(f"[ERROR] PyInstaller failed with exit code {res.returncode}")
        return res.returncode

    built_exe = BUILD_WORK / "out" / f"{APP_NAME}.exe"
    if not built_exe.is_file():
        print(f"[ERROR] Expected output missing: {built_exe}")
        return 1

    shutil.copy2(built_exe, OUT_EXE)

    h = hashlib.sha256()
    with open(OUT_EXE, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)

    print(f"\n[DONE] Built standalone Windows executable:")
    print(f"  Path   : {OUT_EXE}")
    print(f"  Size   : {OUT_EXE.stat().st_size:,} bytes ({OUT_EXE.stat().st_size / (1024 * 1024):.2f} MiB)")
    print(f"  SHA256 : {h.hexdigest().upper()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
