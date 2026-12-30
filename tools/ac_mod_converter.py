#!/usr/bin/env python3
"""Unified Assetto Corsa -> Real Racing 3 (Nintendo Switch) Mod Converter (CLI + GUI).

Usage:
  python ac_mod_converter.py car   <ac_car_dir>   -o <sdmc_rr3_dir> [--donor 2000_nissan_silvias15] [--activate]
  python ac_mod_converter.py track <ac_track_dir> -o <sdmc_rr3_dir> [--donor hatch-indy] [--layout ...] [--activate]
  python ac_mod_converter.py inspect <ac_mod_dir>
  python ac_mod_converter.py list-donors
  python ac_mod_converter.py gui     (default when invoked with no arguments)
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import sys
import threading
from typing import Any

_APP_VERSION = "v0.41.5"

# A build can be locked to a single asset type (see tools/build_ac_decoder_exes.py):
#   AC2RR3AppMode=car   -> this build only handles cars
#   AC2RR3AppMode=track -> this build only handles tracks
_APP_MODE = os.environ.get("AC2RR3AppMode", "").strip().lower()
if _APP_MODE not in ("car", "track"):
    _APP_MODE = ""
_APP_LOCKED = bool(_APP_MODE)
_PRODUCT_NAME = {"car": "AC2RR3CarDecoder",
                 "track": "AC2RR3TrackDecoder"}.get(_APP_MODE, "AC2RR3Converter")


def _resource_path(rel_name: str) -> pathlib.Path | None:
    """Resolve a bundled resource file (works both in PyInstaller onefile and from source)."""
    meipass = getattr(sys, "_MEIPASS", None)
    if meipass:
        p = pathlib.Path(meipass) / rel_name
        if p.is_file():
            return p
    if getattr(sys, "frozen", False):
        p = pathlib.Path(sys.executable).resolve().parent / rel_name
        if p.is_file():
            return p
    p = pathlib.Path(__file__).resolve().parent / rel_name
    return p if p.is_file() else None


def _default_output_dir() -> pathlib.Path:
    if getattr(sys, "frozen", False):
        return pathlib.Path(sys.executable).resolve().parent
    return pathlib.Path.cwd()


def _attach_parent_console_if_frozen() -> None:
    """When built as a Windows GUI (.exe --noconsole) but invoked with CLI arguments,
    bind stdout/stderr cleanly to either inherited pipe/file handles or the parent terminal."""
    if sys.platform != "win32" or not getattr(sys, "frozen", False):
        return
    if sys.stdout is not None and sys.stderr is not None:
        return
    try:
        import ctypes
        import msvcrt

        k32 = ctypes.windll.kernel32
        STD_OUTPUT_HANDLE = -11
        STD_ERROR_HANDLE = -12
        INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

        def _bind_std_handle(std_id: int):
            h = k32.GetStdHandle(std_id)
            if h and h != INVALID_HANDLE_VALUE:
                ft = k32.GetFileType(h)
                # FILE_TYPE_DISK (1) or FILE_TYPE_PIPE (3) -> redirected stdout/stderr!
                if ft in (1, 3):
                    fd = msvcrt.open_osfhandle(h, os.O_WRONLY)
                    return os.fdopen(fd, "w", encoding="utf-8", errors="replace", buffering=1)
            return None

        if sys.stdout is None:
            sys.stdout = _bind_std_handle(STD_OUTPUT_HANDLE)
        if sys.stderr is None:
            sys.stderr = _bind_std_handle(STD_ERROR_HANDLE)

        if sys.stdout is None or sys.stderr is None:
            ATTACH_PARENT_PROCESS = -1
            if k32.AttachConsole(ATTACH_PARENT_PROCESS):
                if sys.stdout is None:
                    sys.stdout = open("CONOUT$", "w", encoding="utf-8", errors="replace", buffering=1)
                if sys.stderr is None:
                    sys.stderr = open("CONOUT$", "w", encoding="utf-8", errors="replace", buffering=1)
    except Exception:
        pass


def _enable_windows_dpi_awareness() -> None:
    if sys.platform != "win32":
        return
    try:
        import ctypes
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except Exception:
            ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass


_TOOLS_DIR = pathlib.Path(__file__).resolve().parent
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))

import ac_kn5
import ac_kn5_csp
import ac_to_rr3_car as car_conv
import ac_to_rr3_track as track_conv
import rr3_m3g_io


def update_switch_conf_active_mod(sdmc_root: pathlib.Path, mod_type: str, mod_id: str) -> pathlib.Path:
    """Set active_car_mod or active_track_mod in <sdmc_root>/rr3-switch.conf."""
    conf_path = pathlib.Path(sdmc_root) / "rr3-switch.conf"
    key = "active_car_mod" if mod_type == "car" else "active_track_mod"
    lines: list[str] = []
    if conf_path.is_file():
        lines = conf_path.read_text(encoding="utf-8", errors="replace").splitlines()
    found = False
    new_lines: list[str] = []
    for line in lines:
        stripped = line.strip()
        if stripped.startswith(f"{key}=") or stripped.startswith(f"{key} ="):
            new_lines.append(f"{key}={mod_id}")
            found = True
        else:
            new_lines.append(line)
    if not found:
        new_lines.append(f"{key}={mod_id}")
    conf_path.parent.mkdir(parents=True, exist_ok=True)
    conf_path.write_text("\n".join(new_lines) + "\n", encoding="utf-8")
    return conf_path


def detect_ac_mod_kind(path: pathlib.Path) -> str:
    """Detect whether an AC directory is a 'car', 'track', or 'unknown'."""
    if path.is_file() and path.suffix.lower() == ".kn5":
        return "car" if (path.parent / "ui" / "ui_car.json").is_file() else "track"
    if (path / "ui" / "ui_car.json").is_file() or (path / "data.acd").is_file() or (path / "skins").is_dir():
        return "car"
    if (path / "ui" / "ui_track.json").is_file() or list(path.glob("models*.ini")) or (path / "ai" / "fast_lane.ai").is_file():
        return "track"
    if list(path.glob("ui/*/ui_track.json")):
        return "track"
    return "unknown"


def prepare_car_source(src: pathlib.Path, out_root: pathlib.Path,
                            log=print) -> tuple[pathlib.Path, pathlib.Path | None]:
    """Resolve an AC car source and decrypt it when CSP protection is present.

    Returns (car_dir, kn5_override). kn5_override is None for a plain model;
    for a protected model it points at the decrypted plain KN5, so the physics,
    skins and UI metadata still come from the original car folder.
    """
    src = pathlib.Path(src).resolve()
    if src.is_file() and src.suffix.lower() == ".kn5":
        car_dir, kn5_path = src.parent, src
    elif src.is_dir():
        car_dir = src
        kn5_path = car_conv.resolve_car_kn5(car_dir)
    else:
        raise FileNotFoundError(f"AC car source not found: {src}")

    envelope = ac_kn5_csp.detect_envelope_file(kn5_path)
    if envelope is None:
        return car_dir, None

    log(f"[CSP] 检测到受保护的模型 {kn5_path.name} (enc_version={envelope[1]})，开始解密...")
    cache = pathlib.Path(out_root) / ".csp_decrypt" / car_dir.name
    report, reused = ac_kn5_csp.decrypt_kn5_cached(kn5_path, out_dir=cache)
    if not report.rebuilt_kn5:
        raise RuntimeError("CSP 解密失败: " + "; ".join(report.notes))
    log(f"[CSP] 解密完成：贴图 {report.textures_recovered}/{report.textures_in_sidecar}，"
        f"网格 {report.meshes_patched}/{report.meshes_in_body}，"
        f"输出 {report.rebuilt_kn5}" + ("（复用缓存）" if reused else ""))
    return car_dir, pathlib.Path(report.rebuilt_kn5)


def inspect_ac_mod(path: pathlib.Path) -> dict[str, Any]:
    """Return structured metadata summary for an AC car or track mod folder."""
    p = path.resolve()
    kind = detect_ac_mod_kind(p)
    out: dict[str, Any] = {"path": str(p), "kind": kind}
    if kind == "car":
        ui = ac_kn5.read_ui_json(p / "ui" / "ui_car.json")
        skins = sorted([d.name for d in (p / "skins").iterdir() if d.is_dir()]) if (p / "skins").is_dir() else []
        data = ac_kn5.load_ac_car_data(p)
        kn5s = sorted([f.name for f in p.glob("*.kn5")])
        out.update({"name": ui.get("name", p.name), "brand": ui.get("brand", ""), "skins": skins, "kn5_files": kn5s, "data_entries": len(data)})
    elif kind == "track":
        layouts = track_conv.discover_ac_track_layouts(p)
        ui = ac_kn5.read_ui_json(p / "ui" / "ui_track.json")
        if not ui and layouts:
            ui = ac_kn5.read_ui_json(p / "ui" / layouts[0] / "ui_track.json")
        kn5s = sorted([f.name for f in p.glob("*.kn5")])
        out.update({"name": ui.get("name", p.name), "layouts": layouts, "kn5_files": kn5s})
    return out


def launch_gui(auto_close_ms: int = 0) -> int:
    """Launch interactive Windows/Desktop tkinter GUI for AC -> RR3 Mod Conversion."""
    _enable_windows_dpi_awareness()
    import tkinter as tk
    from tkinter import filedialog, messagebox, scrolledtext, ttk

    root = tk.Tk()
    _gui_title = {
        "car": "AC 赛车 MOD 解码 / 转换器",
        "track": "AC 赛道 MOD 解码 / 转换器",
    }.get(_APP_MODE, "AC -> RR3 Switch MOD 转换器 (Car & Track Converter)")
    root.title(f"{_gui_title} {_APP_VERSION}")
    root.geometry("800x640")
    root.minsize(720, 560)
    root.configure(bg="#151820")

    ico_path = _resource_path("ac_mod_converter.ico")
    if ico_path is not None:
        try:
            root.iconbitmap(str(ico_path))
        except Exception:
            pass

    style = ttk.Style(root)
    try:
        style.theme_use("clam")
    except Exception:
        pass
    style.configure("TFrame", background="#151820")
    style.configure("TLabel", background="#151820", foreground="#e6eaf2", font=("Microsoft YaHei UI", 10))
    style.configure("Sub.TLabel", background="#151820", foreground="#8fa3bf", font=("Microsoft YaHei UI", 9))
    style.configure("Header.TLabel", background="#151820", foreground="#7cc4ff", font=("Microsoft YaHei UI", 13, "bold"))
    style.configure("TButton", font=("Microsoft YaHei UI", 9))
    style.configure("Accent.TButton", font=("Microsoft YaHei UI", 10, "bold"))
    style.configure("TRadiobutton", background="#151820", foreground="#e6eaf2", font=("Microsoft YaHei UI", 10))
    style.configure("TCheckbutton", background="#151820", foreground="#e6eaf2", font=("Microsoft YaHei UI", 9))

    frm = ttk.Frame(root, padding=14)
    frm.pack(fill="both", expand=True)

    _gui_header = {
        "car": "Assetto Corsa (AC) 赛车 MOD -> Real Racing 3 Switch  解码 / 转换器",
        "track": "Assetto Corsa (AC) 赛道 MOD -> Real Racing 3 Switch  解码 / 转换器",
    }.get(_APP_MODE, "Assetto Corsa (AC) -> Real Racing 3 Switch MOD 转换器")
    ttk.Label(frm, text=f"{_gui_header}  {_APP_VERSION}", style="Header.TLabel").grid(
        row=0, column=0, columnspan=3, sticky="w", pady=(0, 2)
    )
    tc_found = rr3_m3g_io.find_texconv()
    tc_status = (
        f"DXT 纹理引擎: DirectXTex texconv.exe (硬件级 BC1/BC3/BC7 已内置就绪)"
        if tc_found
        else "DXT 纹理引擎: 内置纯 NumPy DXT1/DXT5 编码器"
    )
    ttk.Label(frm, text=tc_status, style="Sub.TLabel").grid(
        row=1, column=0, columnspan=3, sticky="w", pady=(0, 10)
    )

    mode_var = tk.StringVar(value=_APP_MODE or "car")
    src_var = tk.StringVar(value="")
    out_var = tk.StringVar(value=str(_default_output_dir()))
    donor_var = tk.StringVar(value=car_conv.DEFAULT_DONOR_CAR)
    variant_var = tk.StringVar(value="")
    tex_var = tk.StringVar(value="2048")
    activate_var = tk.BooleanVar(value=True)
    allow_partial_var = tk.BooleanVar(value=True)
    allow_missing_tex_var = tk.BooleanVar(value=True)
    approx_geom_var = tk.BooleanVar(value=True)
    tex_override_var = tk.StringVar(value="")
    salt_var = tk.StringVar(value="")

    # Row 2: Type selection
    ttk.Label(frm, text="转换类型:" if not _APP_LOCKED else "处理类型:").grid(row=2, column=0, sticky="w", pady=4)
    r_frm = ttk.Frame(frm)
    r_frm.grid(row=2, column=1, columnspan=2, sticky="w", pady=4)

    donor_combo = ttk.Combobox(frm, textvariable=donor_var, width=42, state="readonly")
    variant_label = ttk.Label(frm, text="涂装 / 布局:")
    variant_combo = ttk.Combobox(frm, textvariable=variant_var, width=42)

    def refresh_mode(*_):
        if mode_var.get() == "car":
            donor_combo["values"] = list(car_conv.DONOR_CAR_PRESETS.keys())
            donor_var.set(car_conv.DEFAULT_DONOR_CAR)
            tex_var.set("2048")
            variant_label.config(text="皮肤 (Skin):")
        else:
            donor_combo["values"] = list(track_conv.DONOR_TRACK_PRESETS.keys())
            donor_var.set(track_conv.DEFAULT_DONOR_TRACK)
            tex_var.set("512")
            variant_label.config(text="布局 (Layout):")
        if mode_var.get() == "track":
            trk_opt_frm.grid()
            trk_extra_frm.grid()
        else:
            trk_opt_frm.grid_remove()
            trk_extra_frm.grid_remove()

    if not _APP_LOCKED:
        ttk.Radiobutton(r_frm, text="车辆 MOD (AC Car)", variable=mode_var, value="car", command=refresh_mode).pack(side="left", padx=(0, 16))
        ttk.Radiobutton(r_frm, text="赛道 MOD (AC Track)", variable=mode_var, value="track", command=refresh_mode).pack(side="left")
    else:
        ttk.Label(r_frm, text=("赛车 MOD (AC Car)" if _APP_MODE == "car" else "赛道 MOD (AC Track)"),
                  style="Sub.TLabel").pack(side="left")

    # Row 3: Source folder
    def _find_ac_initial_dir() -> str:
        sub = "cars" if mode_var.get() == "car" else "tracks"
        for root_cand in (
            r"C:\Program Files (x86)\Steam\steamapps\common\assettocorsa\content",
            r"D:\SteamLibrary\steamapps\common\assettocorsa\content",
            r"E:\SteamLibrary\steamapps\common\assettocorsa\content",
            r"F:\SteamLibrary\steamapps\common\assettocorsa\content",
            r"G:\SteamLibrary\steamapps\common\assettocorsa\content",
        ):
            p = pathlib.Path(root_cand) / sub
            if p.is_dir():
                return str(p)
            if pathlib.Path(root_cand).is_dir():
                return root_cand
        return str(pathlib.Path.home())

    def browse_src():
        d = filedialog.askdirectory(title="选择 AC Car 或 Track 文件夹", initialdir=_find_ac_initial_dir())
        if not d:
            return
        src_var.set(d)
        info = inspect_ac_mod(pathlib.Path(d))
        if (not _APP_LOCKED and info["kind"] in ("car", "track")
                and info["kind"] != mode_var.get()):
            mode_var.set(info["kind"])
            refresh_mode()
        if info["kind"] == "car":
            skins = info.get("skins", [])
            variant_combo["values"] = skins
            variant_var.set(skins[0] if skins else "")
        elif info["kind"] == "track":
            lays = info.get("layouts", [])
            variant_combo["values"] = lays
            variant_var.set(lays[0] if lays else "")

    ttk.Label(frm, text="AC MOD 目录:").grid(row=3, column=0, sticky="w", pady=4)
    ttk.Entry(frm, textvariable=src_var, width=54).grid(row=3, column=1, sticky="ew", padx=6, pady=4)
    ttk.Button(frm, text="浏览...", command=browse_src).grid(row=3, column=2, pady=4)

    # Row 4: Output / SDMC folder
    def browse_out():
        d = filedialog.askdirectory(title="选择输出目录 (或 Switch SD卡 sdmc/switch/rr3-native-rehost)")
        if d:
            out_var.set(d)

    def browse_tex_override():
        d = filedialog.askdirectory(title="选择外部贴图覆盖目录（可选）")
        if d:
            tex_override_var.set(d)

    def open_out_dir():
        p = pathlib.Path(out_var.get().strip())
        if p.is_dir() and sys.platform == "win32":
            os.startfile(str(p))

    ttk.Label(frm, text="输出 / SD目录:").grid(row=4, column=0, sticky="w", pady=4)
    ttk.Entry(frm, textvariable=out_var, width=54).grid(row=4, column=1, sticky="ew", padx=6, pady=4)
    out_btns = ttk.Frame(frm)
    out_btns.grid(row=4, column=2, pady=4)
    ttk.Button(out_btns, text="浏览...", command=browse_out, width=7).pack(side="left", padx=(0, 4))
    ttk.Button(out_btns, text="打开", command=open_out_dir, width=5).pack(side="left")

    # Row 5: Donor slot
    ttk.Label(frm, text="RR3 替换槽位:").grid(row=5, column=0, sticky="w", pady=4)
    donor_combo.grid(row=5, column=1, sticky="ew", padx=6, pady=4)

    # Row 6: Skin / Layout
    variant_label.grid(row=6, column=0, sticky="w", pady=4)
    variant_combo.grid(row=6, column=1, sticky="ew", padx=6, pady=4)

    # Row 7: Texture resolution & auto-activate
    ttk.Label(frm, text="贴图最大尺寸:").grid(row=7, column=0, sticky="w", pady=4)
    opt_frm = ttk.Frame(frm)
    opt_frm.grid(row=7, column=1, columnspan=2, sticky="w", padx=6, pady=4)
    ttk.Combobox(opt_frm, textvariable=tex_var, values=["256", "512", "1024", "2048"], width=8, state="readonly").pack(side="left", padx=(0, 16))
    ttk.Checkbutton(opt_frm, text="转换完成后自动在 rr3-switch.conf 中激活此 MOD", variable=activate_var).pack(side="left")

    # Row 8: track-only switches for CSP-protected models
    trk_opt_frm = ttk.Frame(frm)
    trk_opt_frm.grid(row=8, column=0, columnspan=3, sticky="w", pady=4)
    ttk.Checkbutton(trk_opt_frm, text="允许部分模型解不开（缺失的模型不阻塞出包）",
                    variable=allow_partial_var).pack(side="left", padx=(0, 12))
    ttk.Checkbutton(trk_opt_frm, text="允许贴图缺失",
                    variable=allow_missing_tex_var).pack(side="left", padx=(0, 12))
    ttk.Checkbutton(trk_opt_frm, text="盐解不开时统计重建几何（近似，非解密）",
                    variable=approx_geom_var).pack(side="left")

    # Row 9: track-only extras
    trk_extra_frm = ttk.Frame(frm)
    trk_extra_frm.grid(row=9, column=0, columnspan=3, sticky="ew", pady=4)
    ttk.Label(trk_extra_frm, text="外部贴图覆盖 (TSV/目录):").pack(side="left")
    ttk.Entry(trk_extra_frm, textvariable=tex_override_var, width=34).pack(side="left", padx=6)
    ttk.Button(trk_extra_frm, text="浏览...", command=browse_tex_override, width=7).pack(side="left", padx=(0, 14))
    ttk.Label(trk_extra_frm, text="盐 salt 覆盖:").pack(side="left")
    ttk.Entry(trk_extra_frm, textvariable=salt_var, width=24).pack(side="left", padx=6)

    # Log output
    log_box = scrolledtext.ScrolledText(frm, height=14, bg="#0d1016", fg="#d7e3f4", font=("Consolas", 9))
    log_box.grid(row=11, column=0, columnspan=3, sticky="nsew", pady=(8, 0))
    frm.columnconfigure(1, weight=1)
    frm.rowconfigure(11, weight=1)

    def append_log(msg: str) -> None:
        root.after(0, lambda: (log_box.insert("end", msg + "\n"), log_box.see("end")))

    convert_btn = ttk.Button(frm, text="开始转换 (Convert)", style="Accent.TButton")

    def run_convert():
        src = pathlib.Path(src_var.get().strip())
        out = pathlib.Path(out_var.get().strip())
        if not src.exists():
            messagebox.showerror("错误", "请选择有效的 AC MOD 文件夹。")
            return
        convert_btn.config(state="disabled")
        log_box.delete("1.0", "end")

        def worker():
            try:
                max_tex = int(tex_var.get())
                v_arg = variant_var.get().strip() or None
                if mode_var.get() == "car":
                    car_dir, kn5_override = prepare_car_source(src, out, append_log)
                    meta = car_conv.convert_ac_car(
                        car_dir, out, donor=donor_var.get(), skin=v_arg, max_tex_dim=max_tex,
                        progress_cb=append_log, kn5_override=kn5_override
                    )
                else:
                    _ov = tex_override_var.get().strip()
                    _salt = salt_var.get().strip()
                    meta = track_conv.convert_ac_track(
                        src, out, donor=donor_var.get(), layout=v_arg, max_tex_dim=max_tex,
                        progress_cb=append_log,
                        texture_overrides=pathlib.Path(_ov) if _ov else None,
                        allow_missing_textures=allow_missing_tex_var.get(),
                        allow_partial_models=allow_partial_var.get(),
                        salt=_salt or None,
                        approximate_geometry=approx_geom_var.get(),
                    )
                if activate_var.get():
                    cf = update_switch_conf_active_mod(out, meta["type"], meta["id"])
                    append_log(f"[OK] 已自动写入激活配置: {cf}")
                append_log("\n=== 转换完成! 复制 mods/ 和 rr3-switch.conf 到 Switch SD:/switch/rr3-native-rehost/ 即可 ===")
                root.after(0, lambda: messagebox.showinfo("完成", f"转换成功!\nMOD ID: {meta['id']}\n名称: {meta['name']}"))
            except Exception as exc:
                import traceback
                append_log(f"[ERROR] {exc}\n{traceback.format_exc()}")
                root.after(0, lambda: messagebox.showerror("转换失败", str(exc)))
            finally:
                root.after(0, lambda: convert_btn.config(state="normal"))

        threading.Thread(target=worker, daemon=True).start()

    convert_btn.config(command=run_convert)
    convert_btn.grid(row=10, column=0, columnspan=3, sticky="ew", pady=(10, 4))
    refresh_mode()
    if auto_close_ms > 0:
        root.after(auto_close_ms, root.destroy)
    root.mainloop()
    return 0


def main(argv: list[str] | None = None) -> int:
    args_in = sys.argv[1:] if argv is None else argv
    if not args_in:
        return launch_gui()
    if args_in[0] != "gui":
        _attach_parent_console_if_frozen()

    ap = argparse.ArgumentParser(description=f"{_PRODUCT_NAME} {_APP_VERSION}")
    ap.add_argument("--version", action="version", version=f"{_PRODUCT_NAME} {_APP_VERSION}")
    sub = ap.add_subparsers(dest="cmd")

    p_car = sub.add_parser("car", help="Convert an AC car mod")
    p_car.add_argument("source", type=pathlib.Path)
    p_car.add_argument("-o", "--output", type=pathlib.Path, default=pathlib.Path("."))
    p_car.add_argument("--donor", default=car_conv.DEFAULT_DONOR_CAR)
    p_car.add_argument("--skin", default=None)
    p_car.add_argument("--id", dest="mod_id", default=None)
    p_car.add_argument("--max-tex", type=int, default=2048, choices=(256, 512, 1024, 2048))
    p_car.add_argument("--activate", action="store_true", help="Write active_car_mod=<id> into <output>/rr3-switch.conf")

    p_trk = sub.add_parser("track", help="Convert an AC track mod")
    p_trk.add_argument("source", type=pathlib.Path)
    p_trk.add_argument("-o", "--output", type=pathlib.Path, default=pathlib.Path("."))
    p_trk.add_argument("--donor", default=track_conv.DEFAULT_DONOR_TRACK)
    p_trk.add_argument("--layout", default=None)
    p_trk.add_argument("--id", dest="mod_id", default=None)
    p_trk.add_argument("--max-tex", type=int, default=512, choices=(128, 256, 512, 1024))
    p_trk.add_argument("--max-verts", type=int, default=450000)
    p_trk.add_argument("--activate", action="store_true", help="Write active_track_mod=<id> into <output>/rr3-switch.conf")
    p_trk.add_argument("--texture-override", default=None,
                        help="TSV index or folder with externally captured textures "
                             "for protected models whose payloads stay encrypted")
    p_trk.add_argument("--allow-missing-textures", action="store_true",
                        help="Convert even if some textures are still placeholders")
    p_trk.add_argument("--allow-partial-track", action="store_true",
                        help="Convert even if some protected KN5 models cannot be decrypted "
                             "(the track ships without those parts)")
    p_trk.add_argument("--salt", default=None,
                        help="Per-asset CSP salt override (default: derived from the asset folder)")
    p_trk.add_argument("--approximate-geometry", action="store_true",
                        help="When a protected model cannot be decrypted, rebuild its "
                             "vertex mask statistically from the protected body "
                             "(approximation, not decryption)")

    p_ins = sub.add_parser("inspect", help="Inspect an AC car or track mod folder")
    p_ins.add_argument("source", type=pathlib.Path)

    sub.add_parser("list-donors", help="List supported RR3 donor car & track slots")
    p_gui = sub.add_parser("gui", help="Launch graphical Windows converter UI")
    p_gui.add_argument("--smoke-ms", type=int, default=0, help=argparse.SUPPRESS)

    ns = ap.parse_args(args_in)
    if _APP_LOCKED and ns.cmd in ("car", "track") and ns.cmd != _APP_MODE:
        print(f"{_PRODUCT_NAME} {_APP_VERSION} 只处理 {_APP_MODE} 类型的资产，"
              f"收到的是 '{ns.cmd}'。")
        return 2
    if ns.cmd == "gui":
        return launch_gui(auto_close_ms=ns.smoke_ms)
    if ns.cmd == "list-donors":
        print("Car donors:")
        for k, v in car_conv.DONOR_CAR_PRESETS.items():
            print(f"  {k:36s} {v['display']}")
        print("Track donors:")
        for k, v in track_conv.DONOR_TRACK_PRESETS.items():
            print(f"  {k:36s} {v['display']}")
        return 0
    if ns.cmd == "inspect":
        print(json.dumps(inspect_ac_mod(ns.source), indent=2, ensure_ascii=False))
        return 0
    if ns.cmd == "car":
        car_dir, kn5_override = prepare_car_source(ns.source, ns.output)
        meta = car_conv.convert_ac_car(
            car_dir, ns.output, donor=ns.donor, skin=ns.skin, mod_id=ns.mod_id,
            max_tex_dim=ns.max_tex, kn5_override=kn5_override
        )
        if ns.activate:
            cf = update_switch_conf_active_mod(ns.output, "car", meta["id"])
            print(f"[OK] Activated car mod in {cf}")
        return 0
    if ns.cmd == "track":
        meta = track_conv.convert_ac_track(
            ns.source,
            ns.output,
            donor=ns.donor,
            layout=ns.layout,
            mod_id=ns.mod_id,
            max_tex_dim=ns.max_tex,
            max_total_verts=ns.max_verts,
            texture_overrides=(pathlib.Path(ns.texture_override)
                               if ns.texture_override else None),
            allow_missing_textures=ns.allow_missing_textures,
            allow_partial_models=ns.allow_partial_track,
            salt=ns.salt,
            approximate_geometry=ns.approximate_geometry,
        )
        if ns.activate:
            cf = update_switch_conf_active_mod(ns.output, "track", meta["id"])
            print(f"[OK] Activated track mod in {cf}")
        return 0
    ap.print_help()
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
