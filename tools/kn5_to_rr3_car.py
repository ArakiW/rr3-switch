#!/usr/bin/env python3
r"""Convert an Assetto Corsa car into a Real Racing 3 (Switch) car model.

The interesting case is a CSP-protected .kn5: Custom Shaders Patch ships such
cars with perturbed vertex data and placeholder textures. This tool decrypts
those files first (tools/ac_kn5_csp.py) and then hands the restored plain KN5
to the regular AC -> RR3 pipeline, so the result is a normal RR3 car mod
package:

    <output_root>/mods/cars/<mod_id>/
        mod.json
        files/.depot/vehicles/<donor>/...

Examples:
    python kn5_to_rr3_car.py "C:\AC\content\cars\my_car" -o "D:\rr3-sdmc"
    python kn5_to_rr3_car.py "C:\AC\content\cars\my_car\my_car.kn5" -o "D:\rr3-sdmc" --donor 2018_porsche_911_gt3_rs
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

TOOLS_DIR = pathlib.Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import ac_kn5_csp
import ac_to_rr3_car as car_conv


def resolve_source(source: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path]:
    """Return (car_dir, kn5_path) for an AC car folder or a single .kn5."""
    src = pathlib.Path(source).resolve()
    if src.is_file() and src.suffix.lower() == ".kn5":
        return src.parent, src
    if src.is_dir():
        return src, car_conv.resolve_car_kn5(src)
    raise FileNotFoundError(f"AC car source not found: {src}")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Convert an AC car (including CSP-encrypted KN5) into an RR3 Switch car model.")
    ap.add_argument("source", type=pathlib.Path, help="AC car folder or .kn5 file")
    ap.add_argument("-o", "--output", type=pathlib.Path, default=pathlib.Path("."),
                    help="output root (creates mods/cars/<id>/)")
    ap.add_argument("--donor", default=car_conv.DEFAULT_DONOR_CAR,
                    help=f"RR3 donor vehicle slot (default: {car_conv.DEFAULT_DONOR_CAR})")
    ap.add_argument("--skin", default=None, help="AC skin subfolder name")
    ap.add_argument("--id", dest="mod_id", default=None, help="custom mod id")
    ap.add_argument("--max-tex", type=int, default=2048, choices=(256, 512, 1024, 2048),
                    help="max exterior atlas resolution")
    ap.add_argument("--cache-dir", default=None,
                    help="where decrypted KN5/textures are kept (default: <output>/.csp_decrypt/<car>)")
    ap.add_argument("--salt", default=None, help="force the per-car CSP salt")
    ap.add_argument("--no-decrypt", action="store_true",
                    help="fail instead of decrypting a protected KN5")
    ap.add_argument("--decrypt-only", action="store_true",
                    help="only decrypt; do not build the RR3 package")
    ap.add_argument("--json", action="store_true", help="print a JSON report")
    args = ap.parse_args(argv)

    car_dir, kn5_path = resolve_source(args.source)
    report: ac_kn5_csp.DecryptReport | None = None
    override: pathlib.Path | None = None

    envelope = ac_kn5_csp.detect_envelope_file(kn5_path)
    if envelope is not None:
        if args.no_decrypt:
            print(f"[KN5->RR3] {kn5_path} is CSP protected (enc_version={envelope[1]}) "
                  f"and --no-decrypt was given.", file=sys.stderr)
            return 2
        cache = (pathlib.Path(args.cache_dir) if args.cache_dir
                 else pathlib.Path(args.output) / ".csp_decrypt" / car_dir.name)
        print(f"[KN5->RR3] CSP protected model detected: {kn5_path.name} "
              f"(enc_version={envelope[1]}), decrypting into {cache}")
        report = ac_kn5_csp.decrypt_kn5(kn5_path, out_dir=cache, salt=args.salt)
        if not report.rebuilt_kn5:
            print(report.summary(), file=sys.stderr)
            print("[KN5->RR3] decryption failed; no RR3 package was written.", file=sys.stderr)
            return 1
        override = pathlib.Path(report.rebuilt_kn5)
        kn5_path = override
    else:
        print(f"[KN5->RR3] {kn5_path.name} is a plain KN5, no decryption needed")

    if args.decrypt_only:
        if args.json:
            print(json.dumps(report.__dict__ if report else {}, indent=2, ensure_ascii=False))
        elif report:
            print(report.summary())
        return 0

    meta = car_conv.convert_ac_car(
        car_dir, args.output, donor=args.donor, skin=args.skin, mod_id=args.mod_id,
        max_tex_dim=args.max_tex, kn5_override=override,
    )

    if args.json:
        print(json.dumps({"conversion": meta,
                          "decryption": report.__dict__ if report else None},
                         indent=2, ensure_ascii=False, default=str))
    else:
        print(f"[KN5->RR3] DONE: {meta['name']} -> {meta['id']} "
              f"(LOD_A {meta['verts_lod_a']:,} verts / {meta['tris_lod_a']:,} tris)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
