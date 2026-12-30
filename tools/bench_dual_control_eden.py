#!/usr/bin/env python3
"""Dual-control Eden benchmark & smoke runner (tlou-nx nothing + EXTRA_WORK methodology).

Runs the locally built `native-switch/rr3-native-rehost.nro` (or `.nsp`) inside
the isolated `E:\\Eden-rr3` emulator in strictly muted, minimized/offscreen mode
across three arms:
  1. baseline       (no rr3-bench.conf)
  2. nothing        (rr3-bench.conf: extra_work_us=0  — negative control)
  3. extra_work     (rr3-bench.conf: extra_work_us=N  — positive control, default 5000 us)

Optionally also runs an `edits.bin` read-time VFS hot-patch live smoke check
by staging a temporary CRC32-verified `edits.bin` patching an actual boot-read
file (no-op same-byte patch with verify_expect_crc=True so gameplay is 100%
unchanged while proving live `edits-bin-load` + `edits-bin-hit`!).

Always kills ONLY its own Eden PID, restores `qt-config.ini`, removes temporary
`rr3-bench.conf` / `edits.bin`, and never modifies shipping `dist/` NSPs.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict, List

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import build_edits_bin  # noqa: E402

CENSUS_RE = re.compile(
    r"frame=(?P<frame>\d+)\s+.*?"
    r"fmst=0x(?P<fmst>[0-9a-fA-F]+)\s+snd=(?P<snd>\d+)\s+str=(?P<str>\d+)\s+ch=(?P<ch>\d+).*?"
    r"tt=(?P<tt>\d+)\s+tr=(?P<tr>\d+)\s+ts=(?P<ts>\d+)\s+tp=(?P<tp>\d+)\s+timing=2.*?"
    r"input_ms=(?P<input_ms>\d+)\s+pre_ms=(?P<pre_ms>\d+)\s+post_ms=(?P<post_ms>\d+)"
)


def patch_qt_config_muted(ini_path: Path) -> bytes | None:
    if not ini_path.exists():
        return None
    orig = ini_path.read_bytes()
    text = orig.decode("utf-8", errors="replace")

    def set_kv(src: str, key: str, value: str) -> str:
        pat = re.compile(rf"(?m)^{re.escape(key)}\s*=.*$")
        if pat.search(src):
            return pat.sub(lambda _: f"{key}={value}", src)
        return src

    text = set_kv(text, r"audio_muted", "true")
    text = set_kv(text, r"audio_muted\default", "false")
    text = set_kv(text, r"volume", "0")
    text = set_kv(text, r"volume\default", "false")
    text = set_kv(text, r"confirmStop", "0")
    text = set_kv(text, r"confirmStop\default", "false")
    ini_path.write_bytes(text.encode("utf-8"))
    return orig


def parse_guest_log(log_path: Path) -> Dict[str, Any]:
    if not log_path.exists():
        return {
            "exists": False,
            "lines": 0,
            "samples": [],
            "bench_control": [],
            "edits_load": [],
            "edits_hits": [],
            "exceptions": [],
        }
    text = log_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    samples: List[Dict[str, int]] = []
    bench_control: List[str] = []
    edits_load: List[str] = []
    edits_hits: List[str] = []
    exceptions: List[str] = []
    fmod_selftest = None

    for line in lines:
        if "phase=bench-control" in line:
            bench_control.append(line.strip())
        if "phase=edits-bin-load" in line:
            edits_load.append(line.strip())
        if "phase=edits-bin-hit" in line:
            edits_hits.append(line.strip())
        if "phase=fmod-shim-selftest" in line:
            fmod_selftest = line.strip()
        if any(tok in line for tok in ("exception", "SIGSEGV", "abort", "panic")):
            if "selftest" not in line and "guard" not in line and "phase=touch-hw-init" not in line:
                exceptions.append(line.strip())
        m = CENSUS_RE.search(line)
        if m:
            samples.append(
                {
                    "frame": int(m.group("frame")),
                    "fmst": int(m.group("fmst"), 16),
                    "snd": int(m.group("snd")),
                    "ch": int(m.group("ch")),
                    "tt": int(m.group("tt")),
                    "tr": int(m.group("tr")),
                    "ts": int(m.group("ts")),
                    "tp": int(m.group("tp")),
                    "input_ms": int(m.group("input_ms")),
                    "pre_ms": int(m.group("pre_ms")),
                    "post_ms": int(m.group("post_ms")),
                }
            )
    return {
        "exists": True,
        "lines": len(lines),
        "samples": samples,
        "bench_control": bench_control,
        "edits_load": edits_load,
        "edits_hits": edits_hits,
        "fmod_selftest": fmod_selftest,
        "exceptions": exceptions,
    }


def summarize_samples(samples: List[Dict[str, int]], warmup_frames: int) -> Dict[str, Any]:
    steady = [s for s in samples if s["frame"] >= warmup_frames]
    if not steady:
        steady = samples
    if not steady:
        return {"count": 0}

    def stats(key: str) -> Dict[str, float]:
        vals = [float(s[key]) for s in steady]
        return {
            "mean": round(statistics.mean(vals), 3),
            "median": round(statistics.median(vals), 3),
            "min": round(min(vals), 3),
            "max": round(max(vals), 3),
        }

    return {
        "count": len(steady),
        "max_frame": max(s["frame"] for s in samples),
        "fmst_hex": hex(steady[-1]["fmst"]),
        "sounds": steady[-1]["snd"],
        "channels": steady[-1]["ch"],
        "post_ms": stats("post_ms"),
        "tp_ms": stats("tp"),
        "tt_ms": stats("tt"),
        "tr_ms": stats("tr"),
        "pre_ms": stats("pre_ms"),
    }


def run_eden_arm(
    eden_exe: Path,
    target_app: Path,
    log_path: Path,
    eden_log_path: Path,
    duration_s: float,
    min_frame: int,
    arm_name: str,
) -> Dict[str, Any]:
    if log_path.exists():
        log_path.unlink()

    si = subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow = 7  # SW_SHOWMINNOACTIVE — minimized without stealing focus

    t0 = time.monotonic()
    proc = subprocess.Popen(
        [str(eden_exe), "-g", str(target_app)],
        cwd=str(eden_exe.parent),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        startupinfo=si,
    )
    try:
        deadline = t0 + duration_s
        reached_min = False
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                break
            if log_path.exists():
                parsed = parse_guest_log(log_path)
                if parsed["samples"] and parsed["samples"][-1]["frame"] >= min_frame:
                    # Collect 3 more seconds of steady-state census samples once past min_frame
                    if not reached_min:
                        reached_min = True
                        deadline = min(deadline, time.monotonic() + 6.0)
            time.sleep(0.5)
    finally:
        if proc.poll() is None:
            subprocess.run(
                ["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        time.sleep(0.5)

    elapsed = round(time.monotonic() - t0, 2)
    parsed = parse_guest_log(log_path)
    eden_crash = False
    if eden_log_path.exists():
        tail = eden_log_path.read_text(encoding="utf-8", errors="replace")[-8192:]
        if "Segmentation fault" in tail or "Access violation" in tail:
            eden_crash = True
    return {
        "arm": arm_name,
        "elapsed_s": elapsed,
        "exit_code": proc.returncode,
        "eden_crash": eden_crash,
        "parsed": parsed,
    }


def stage_noop_edits_bin(sd_root: Path, edits_path: Path) -> str | None:
    """Create a CRC-verified non-destructive edits.bin patching 16 identical bytes of a known boot file."""
    candidates = [
        ("files/.depot/langs.utf8", sd_root / "switch/rr3-native-rehost/files/.depot/langs.utf8"),
        ("files/.depot/langs.utf8", sd_root / "switch/rr3-native-rehost/.depot/langs.utf8"),
        ("files/.depot/asset_list_updates.txt", sd_root / "switch/rr3-native-rehost/files/.depot/asset_list_updates.txt"),
        ("files/.depot/asset_list_updates.txt", sd_root / "switch/rr3-native-rehost/.depot/asset_list_updates.txt"),
    ]
    for guest_rel, disk_path in candidates:
        if disk_path.exists() and disk_path.stat().st_size >= 16:
            head = disk_path.read_bytes()[:16]
            spec = build_edits_bin.EditSpec(
                path=guest_rel,
                file_offset=0,
                data=head,
                replace_file=False,
                expect_bytes=head,
            )
            blob = build_edits_bin.build_edits_blob([spec])
            edits_path.write_bytes(blob)
            return guest_rel

    # Fallback: synthetic virtual replacement file probed by RR3 or boot config
    # Patch files/.depot/langs.utf8 only if found; otherwise replace a benign config probe
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description="Isolated Eden dual-control benchmark & smoke QA")
    ap.add_argument("--eden-root", type=Path, default=Path(r"E:\Eden-rr3"))
    ap.add_argument("--eden-exe", type=Path, default=None)
    ap.add_argument("--app", type=Path, default=REPO_ROOT / "native-switch" / "rr3-native-rehost.nro")
    ap.add_argument("--extra-work-us", type=int, default=5000)
    ap.add_argument("--duration", type=float, default=38.0)
    ap.add_argument("--min-frame", type=int, default=240)
    ap.add_argument("--warmup-frames", type=int, default=60)
    ap.add_argument("--test-edits-bin", action="store_true", default=True)
    ap.add_argument("--no-edits-bin", dest="test_edits_bin", action="store_false")
    ap.add_argument("--json-out", type=Path, default=None)
    args = ap.parse_args()

    eden_exe = args.eden_exe or (args.eden_root / "eden-rr3.exe")
    if not eden_exe.exists():
        eden_exe = args.eden_root / "eden.exe"
    if not eden_exe.exists():
        print(f"ERROR: Eden executable not found under {args.eden_root}", file=sys.stderr)
        return 2
    if not args.app.exists():
        print(f"ERROR: Target app not found: {args.app}", file=sys.stderr)
        return 2

    sd_root = args.eden_root / "user" / "sdmc"
    switch_dir = sd_root / "switch"
    app_dir = switch_dir / "rr3-native-rehost"
    log_path = switch_dir / "rr3-native-rehost.guest-view.log"
    eden_log = args.eden_root / "user" / "log" / "eden_log.txt"
    qt_ini = args.eden_root / "user" / "config" / "qt-config.ini"
    bench_conf = switch_dir / "rr3-bench.conf"
    edits_bin = app_dir / "edits.bin"

    orig_qt_ini = patch_qt_config_muted(qt_ini)
    orig_bench = bench_conf.read_bytes() if bench_conf.exists() else None
    orig_edits = edits_bin.read_bytes() if edits_bin.exists() else None
    orig_nro = (app_dir / "rr3-native-rehost.nro").read_bytes() if (
        args.app.suffix.lower() == ".nro" and (app_dir / "rr3-native-rehost.nro").exists()
    ) else None

    results: Dict[str, Any] = {
        "eden_exe": str(eden_exe),
        "app": str(args.app),
        "extra_work_us": args.extra_work_us,
        "arms": {},
    }

    try:
        # Clean state for baseline
        if bench_conf.exists():
            bench_conf.unlink()
        if edits_bin.exists():
            edits_bin.unlink()

        # Copy NRO into SD app dir if launching NRO so any self-reference sees the fresh build
        launch_target = args.app
        if args.app.suffix.lower() == ".nro":
            shutil.copy2(args.app, app_dir / "rr3-native-rehost.nro")
            launch_target = app_dir / "rr3-native-rehost.nro"

        # Arm 1: baseline (+ optional non-destructive edits.bin verification on Arm 1b or Arm 2)
        print("[1/3] Running baseline arm...")
        r_base = run_eden_arm(
            eden_exe, launch_target, log_path, eden_log, args.duration, args.min_frame, "baseline"
        )
        results["arms"]["baseline"] = {
            "elapsed_s": r_base["elapsed_s"],
            "eden_crash": r_base["eden_crash"],
            "fmod_selftest": r_base["parsed"].get("fmod_selftest"),
            "exceptions": r_base["parsed"]["exceptions"],
            "summary": summarize_samples(r_base["parsed"]["samples"], args.warmup_frames),
        }

        # Arm 2: negative control (`nothing`: extra_work_us=0) + optional live edits.bin check
        print("[2/3] Running negative control (nothing: extra_work_us=0)...")
        bench_conf.write_text("extra_work_us=0\n", encoding="utf-8")
        staged_edit_target = None
        if args.test_edits_bin:
            staged_edit_target = stage_noop_edits_bin(sd_root, edits_bin)
        r_nothing = run_eden_arm(
            eden_exe, launch_target, log_path, eden_log, args.duration, args.min_frame, "nothing"
        )
        if edits_bin.exists():
            edits_bin.unlink()
        results["arms"]["nothing"] = {
            "elapsed_s": r_nothing["elapsed_s"],
            "eden_crash": r_nothing["eden_crash"],
            "bench_control": r_nothing["parsed"]["bench_control"],
            "edits_target": staged_edit_target,
            "edits_load": r_nothing["parsed"]["edits_load"],
            "edits_hits": r_nothing["parsed"]["edits_hits"][:5],
            "exceptions": r_nothing["parsed"]["exceptions"],
            "summary": summarize_samples(r_nothing["parsed"]["samples"], args.warmup_frames),
        }

        # Arm 3: positive control (`EXTRA_WORK`: extra_work_us=N)
        print(f"[3/3] Running positive control (EXTRA_WORK: extra_work_us={args.extra_work_us})...")
        bench_conf.write_text(f"extra_work_us={args.extra_work_us}\n", encoding="utf-8")
        r_extra = run_eden_arm(
            eden_exe, launch_target, log_path, eden_log, args.duration, args.min_frame, "extra_work"
        )
        results["arms"]["extra_work"] = {
            "elapsed_s": r_extra["elapsed_s"],
            "eden_crash": r_extra["eden_crash"],
            "bench_control": r_extra["parsed"]["bench_control"],
            "exceptions": r_extra["parsed"]["exceptions"],
            "summary": summarize_samples(r_extra["parsed"]["samples"], args.warmup_frames),
        }

        # Statistical verdict
        s_base = results["arms"]["baseline"]["summary"]
        s_noth = results["arms"]["nothing"]["summary"]
        s_extr = results["arms"]["extra_work"]["summary"]
        expected_ms = args.extra_work_us / 1000.0
        verdict: Dict[str, Any] = {"expected_delta_ms": expected_ms}
        if s_base.get("count", 0) > 0 and s_noth.get("count", 0) > 0 and s_extr.get("count", 0) > 0:
            delta_nothing_post = round(s_noth["post_ms"]["median"] - s_base["post_ms"]["median"], 3)
            delta_extra_post = round(s_extr["post_ms"]["median"] - s_base["post_ms"]["median"], 3)
            delta_extra_tp = round(s_extr["tp_ms"]["median"] - s_base["tp_ms"]["median"], 3)
            noise_ok = abs(delta_nothing_post) <= 1.5
            sensitivity_ok = delta_extra_post >= expected_ms * 0.65
            verdict.update(
                {
                    "delta_nothing_post_ms": delta_nothing_post,
                    "delta_extra_post_ms": delta_extra_post,
                    "delta_extra_tp_ms": delta_extra_tp,
                    "negative_control_pass": noise_ok,
                    "positive_control_pass": sensitivity_ok,
                    "harness_calibrated": noise_ok and sensitivity_ok,
                }
            )
        else:
            verdict["harness_calibrated"] = False
            verdict["error"] = "insufficient_census_samples"
        results["verdict"] = verdict
    finally:
        # Strict cleanup: always restore original configs & remove temporary test files
        if orig_qt_ini is not None:
            qt_ini.write_bytes(orig_qt_ini)
        if orig_bench is not None:
            bench_conf.write_bytes(orig_bench)
        elif bench_conf.exists():
            bench_conf.unlink()
        if orig_edits is not None:
            edits_bin.write_bytes(orig_edits)
        elif edits_bin.exists():
            edits_bin.unlink()
        if orig_nro is not None:
            (app_dir / "rr3-native-rehost.nro").write_bytes(orig_nro)

    out_text = json.dumps(results, indent=2, ensure_ascii=False)
    print(out_text)
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(out_text, encoding="utf-8")

    ok = bool(results.get("verdict", {}).get("harness_calibrated", False))
    for arm_data in results["arms"].values():
        if arm_data.get("eden_crash") or arm_data.get("exceptions"):
            ok = False
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
