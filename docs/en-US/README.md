# Real Racing 3 Switch Port — English Documentation (`v0.40.0`)

> For the main English project overview, release highlights, controls, and quick-start install guide, see **[README_EN.md](../../README_EN.md)**.

## Project Overview

This project ports Android ARM64 Real Racing 3 to Nintendo Switch Horizon OS as a native libnx NRO and installable Home-menu NSP.

### Current Capabilities (`v0.40.0`)

- Sub-second early boot splash (`splash_arakiw.png`) and full front-end menu
- Full Simplified Chinese & English UI, icon glyphs (`r3_symbols.ttf`), and custom body decals (`r3_decals.ttf`)
- Multi-series offline racing (Le Mans, F1, Formula E, WRC Rally, GT3, NASCAR, Supercars, etc.) + Real Racing Archive 14.0.1 offline patches & optional Full Unlock toggle
- **Custom Cup Race Mode** (configurable laps `1–10`, AI opponents `1–21`, starting grid position `P1–P22`) and **Standalone Time Trial** with 3-sector telemetry HUD & local PB records
- **Real-time 3D rearview mirror reflection pipeline** (fixed Mesa/deko3d 6-face cubemap FBO rendering + `RENDER_CARS_IN_CUBEMAP=true`)
- **Assetto Corsa (AC) Car & Track MOD hot-loader** (`mods/cars/`, `mods/tracks/`) paired with `tools/ac_mod_converter.py` / `AC2RR3Converter-v0.40.0.exe`
- **Real Racing Next PBR Visual Studio (`4:NEXT GFX`)**, `Switch Ultra` / `ULTRA+ (EXP)` presets, FXAA 3.11 + 3D-only FP16 AMD FidelityFX CAS, and optional user-built HD vehicle/track/model RomFS overrides
- Joy-Con, Pro Controller, PS5 DualSense analog triggers, Joy-Con Wheel, SixAxis gyro, touchscreen, HD Rumble, manual sequential shifting, FMODEx + MP3 `audout` audio, and native + extended SD video recording
- Clean HOME-menu sleep/resume and safe exit

### Compliance Constraints

- No DRM bypass or account forgery
- Source-only repository: no EA copyrighted game binaries or data volumes committed
- Offline / single-player only
- See [NOTICE.md](../../NOTICE.md) for full licensing and boundary details

---

## Technical Architecture

### 4-DSO Dynamic Loader (`multi_dso_linker.cpp`)

Loads the four Android ARM64 shared libraries directly under Horizon OS (supporting NSP `CodeMemory`, NRO `ModuleCode`, and emulator heap mappings) with pre-seal `.text` and RELRO vtable hooks:

| DSO | Description |
|-----|-------------|
| `libc++_shared.so` | Android C++ standard library |
| `libNimble.so` | EA Nimble framework |
| `libfmodex.so` | FMOD audio engine (bridged to Horizon `audout` + `minimp3`) |
| `libRealRacing3.so` | Main game logic |

### JNI Bridge & VFS Path Remapping

- Emulates the Android JNI environment (233 `JNIEnv` slots, Cloudcell callbacks, lifecycle, input, `swkbd`, and GLES2/EGL interposition)
- Maps Android paths to FAT32-safe (`< 2 GiB`) Switch RomFS volumes and SD overlays in priority order:
  1. Active AC Mod overlay (`sdmc:/switch/rr3-native-rehost/mods/cars|tracks/<id>/files/...`)
  2. Optional user-built HD enhancement packs (`hd-vehicles-*.romfs`, `hd-tracks.romfs`, `hd-models-*.romfs`)
  3. Seven base external data volumes (`core.romfs`, `gui-hd.romfs`, `gui-sd.romfs`, `tracks.romfs`, `vehicles-classic/mid/modern.romfs`)

---

## Build Guide

### Requirements

- Windows 10/11
- devkitPro (`devkitA64` + `libnx`)
- Python 3.10+ (for contract tests and AC MOD converter tooling)

### Build & Test Steps

```powershell
# 1. Build NRO + NSP (full RomFS; pass -CleanLoader for source-only bootstrap RomFS)
powershell -File tools/Build-NativeSwitch.ps1

# 2. Verify NSP RomFS & run contract tests (86/86 Python + host C++ suites)
py tools/verify-nsp-romfs.py native-switch/rr3-native-rehost.nsp
py tools/check-cc-symbols.py

# 3. Build standalone Windows AC -> RR3 converter executable (optional)
py tools/build_ac_converter_exe.py
```

### Deploy to Switch

1. Place the seven user-built base data volumes (`< 2 GiB` each) and any optional HD packs into `sdmc:/switch/rr3-native-rehost/data/`:
   ```
   sdmc:/switch/rr3-native-rehost/
   ├── rr3-native-rehost.nro
   ├── rr3.romfs
   ├── data/
   │   ├── core.romfs
   │   ├── gui-hd.romfs
   │   ├── gui-sd.romfs
   │   ├── tracks.romfs
   │   ├── vehicles-classic.romfs
   │   ├── vehicles-mid.romfs
   │   ├── vehicles-modern.romfs
   │   └── [optional hd-vehicles-1/2, hd-vehicles-patch, hd-tracks, hd-models-1/2.romfs]
   └── mods/
       ├── cars/<mod_id>/
       └── tracks/<mod_id>/
   ```
2. Install `rr3-native-rehost.nsp` with DBI / Awoo / Tinfoil and launch directly from the Switch Home menu (or launch `rr3-native-rehost.nro` via Homebrew Launcher).
3. Press **`L + R + -`** in-game to open the 5-tab overlay (`1:CURRENCY`, `2:SWITCH`, `3:CONTROLS`, `4:NEXT GFX`, `5:RACE & MODS`).

---

## Debugging & Logs

| File | Description |
|------|-------------|
| `sdmc:/switch/rr3-native-rehost.guest-view.log` | Guest View, shaders, physics, Custom Cup grid hook & telemetry log |
| `sdmc:/switch/rr3-native-rehost.guest-boot.progress` | Boot & DSO loader progress |
| `sdmc:/switch/rr3-native-rehost.loader-report.txt` | Loader memory & relocation report |

For detailed controller setup on PC emulators (Eden), see [docs/CONTROLLER-ON-PC.md](../CONTROLLER-ON-PC.md). For AC mod conversion internals, see [docs/KN5_CSP_TO_RR3_MOD.md](../KN5_CSP_TO_RR3_MOD.md).
