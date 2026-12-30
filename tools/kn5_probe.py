#!/usr/bin/env python3
"""Probe Assetto Corsa KN5 files: CSP encryption envelope, version, texture stubs, mesh stats.

Usage:
  python kn5_probe.py <path> [<path> ...]      # file or directory (recursive for *.kn5)
  python kn5_probe.py --json <path> [...]
"""
from __future__ import annotations

import json
import pathlib
import sys

CSP_MARKER = b"__AC_SHADERS_PATCH_KN5ENC_v1__"
KN5_MAGIC = b"sc6969"

_TOOLS = pathlib.Path(__file__).resolve().parent
if str(_TOOLS) not in sys.path:
    sys.path.insert(0, str(_TOOLS))


def _probe_bytes(data: bytes) -> dict:
    info = {
        "size": len(data),
        "magic": data[:6].decode("latin-1", "replace"),
        "csp_marker_at": data.find(CSP_MARKER),
        "dds_count": data.count(b"DDS "),
        "png_count": data.count(b"\x89PNG"),
    }
    idx = info["csp_marker_at"]
    if idx >= 0:
        info["csp_ctx_hex"] = data[idx:idx + 128].hex()
    if info["magic"] == KN5_MAGIC.decode():
        try:
            import ac_kn5

            kn5 = ac_kn5.parse_kn5(data, load_textures=False)
            stub = sum(
                1 for t in kn5.textures.values()
                if len(t.data) == 70 and t.data.startswith(b"\x89PNG")
            )
            info.update({
                "version": kn5.version,
                "textures": len(kn5.textures),
                "materials": len(kn5.materials),
                "meshes": len(kn5.meshes),
                "verts": int(sum(m.positions.shape[0] for m in kn5.meshes)),
                "tris": int(sum(m.indices.size // 3 for m in kn5.meshes)),
                "stub_textures": stub,
            })
        except Exception as exc:  # parse failure is itself a finding
            info["parse_error"] = f"{type(exc).__name__}: {exc}"
    return info


def main(argv: list[str]) -> int:
    as_json = False
    paths: list[str] = []
    for a in argv:
        if a == "--json":
            as_json = True
        else:
            paths.append(a)
    files: list[pathlib.Path] = []
    for a in paths:
        p = pathlib.Path(a)
        if p.is_dir():
            files += sorted(p.rglob("*.kn5"))
        elif p.is_file():
            files.append(p)
    for p in files:
        rec = {"path": str(p)}
        try:
            rec.update(_probe_bytes(p.read_bytes()))
        except Exception as exc:
            rec["error"] = f"{type(exc).__name__}: {exc}"
        if as_json:
            print(json.dumps(rec, ensure_ascii=False))
        else:
            keys = [k for k in rec if k != "path"]
            print(str(p))
            for k in keys:
                print(f"    {k}: {rec[k]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
