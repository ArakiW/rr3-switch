<div align="center">

# Real Racing 3 — Nintendo Switch Native Port

[![Ko-fi](https://img.shields.io/badge/Ko--fi-Buy%20me%20a%20Cold%20Cola-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/arakiw)

Reverse-engineering the Android build of Real Racing 3 into a native Horizon
OS program.

</div>

> This repository ships the port's source only. The game itself — its code and
> its data — comes from **your own copy of the application**. See
> [NOTICE.md](NOTICE.md).

English | [简体中文](README.md)

![Status](https://img.shields.io/badge/status-v0.88.0-brightgreen)
![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-red)
![Language](https://img.shields.io/badge/language-C%2B%2B-blue)
![License](https://img.shields.io/badge/license-MIT-blue)
![Repo](https://img.shields.io/badge/repo-source%20only-brightgreen)

---

## What works right now

**Full dynamic weather (rain, wind, thunder, sunset, night sky), multi-layer windshield raindrops & dual wipers, dual-path wet-road SSR, per-wheel FMC surface grip & 4-tier drift physics, full Chase/NFS19/Cockpit camera sliders, 242 AC cars + 305 AC tracks with pre-baked PVS & quad-lingual catalog, 7-slot GBA-style save manager, 4-language `L + R + -` overlay with instant `mod_thumbs.bin` 4×3 visual picker, RAM-backed 3-engine fonts + O(1) HUD glyph cache (`post_ms` `48–73 ms → 1–2 ms`), 20 MiB streaming decompression cap, and Cortex-A57 low-level upgrades (`order.ld` 22.07 KiB L1I slab, 5.28× FMOD mixer, `armDCacheClean`, GCC 16.1 flags, Core-3 shield, `edits.bin` hot-patch overlay, and dual-control + `1×1 Scissor` benchmark hooks) are ready in `v0.88.0` (93/93 tests passing).**

| | |
|---|---|
| Tribute boot splash & front end | ✅ (`splash_arakiw.png` presented `< 1 s`; warm-boot cache enabled) |
| Simplified Chinese UI, icons & custom decals | ✅ (JNI refcount / `GlyphVector` pool fix, `r3_symbols.ttf` icon face, `r3_decals.ttf` body-livery decal fix, vinyl layer cap `50 → 2333`, Horizon shared CJK font) |
| Real-time 3D rearview mirror reflection pipeline | ✅ (Fixed Mesa/deko3d 6-face cubemap FBO faces `1..5` via 2D proxy blit, `ShaderFamily::CarMirror` zero-tint guard, and `RENDER_CARS_IN_CUBEMAP=true` — live 3D reflections of circuits and trailing AI cars in left, right, and center mirrors) |
| Custom Cup Race Mode (`P1–P22`) & Solo Time Trial | ✅ (`L + R + -` → `5:RACE & MODS`: switch between `Custom Cup`, `Hotlap`, and `1-Lap TT`; choose laps `1–10`, AI opponents `1–21`, and exact starting grid position `P1–P22` via pre-seal vtable hooks; live 3-sector delta HUD & local PB records) |
| Assetto Corsa (AC) Car & Track MOD Hot-Loader + Converter | ✅ (Zero-restart hot-mount from `mods/cars/` & `mods/tracks/` with real AC physics bridge; standalone `AC2RR3Converter-v0.40.0.exe` / `tools/ac_mod_converter.py` supporting `.kn5`, authorized CSP decryption, real-time 3D mirrors, OEM infotainment screens, Switch-compliant track budgets, 2D skeleton spline extraction & 22-car grids) |
| `4:NEXT GFX` PBR Visual Studio & `Switch Ultra` / `ULTRA+ (EXP)` | ✅ (Calibrated GT7-style clearcoat, metallic flake, Fresnel glass, PCF soft shadows, wet/damp road micro-glint, tire smoke particles, fixed Photo Mode 4-pass DOF & two-finger pan, FXAA 3.11 + 3D-only FP16 AMD CAS, optional user-built HD vehicle/track/model RomFS packs) |
| Real Racing Archive 14.0.1 & optional Full Unlock | ✅ (20 always-on engine/QoL patches: 12-element optical lens flare, MSAA pairing, delisted NASCAR/Daytona expiry clear, free offline Store IAP; optional 29-patch `Full Unlock` toggle in `2:SWITCH`, default OFF to preserve linear career progression) |
| Controls, PS5 triggers, Manual Shift & Recording | ✅ (PS5 DualSense linear analog throttle/brake triggers, custom button remapping, SimRig/eSports manual sequential shift `L`/`R`, right-stick linear pedal, Joy-Con Wheel mode, SixAxis gyro, HD Rumble, native 30s Album capture + extended SD MKV recording via `grc:d`) |
| Music and SFX (`FMODEx` + `minimp3` + `audout`) | ✅ (WAV + streaming MP3 mixed into 48 kHz stereo Int16 `audout`; auto-suspends on sleep) |
| Bilingual 5-Tab In-Game Overlay (`L + R + -`) | ✅ (`1:CURRENCY`, `2:SWITCH`, `3:CONTROLS`, `4:NEXT GFX`, `5:RACE & MODS` — English & Simplified Chinese, persisted to `rr3-switch.conf`) |
| Resolution, Applet lifecycle & Profile tools | ✅ (Docked `1080p` / Handheld `720p` auto switch, sleep/HOME resume, `swkbd` custom driver name, `DISMISS TUTORIAL`, one-click `RESET SAVE` with auto-backup) |

The feature inventory is recorded in
[docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md).

## Installing it

1. Download **`rr3-native-rehost.nsp`** (`v0.88.0` standalone app binary: `74,599,640` bytes, SHA-256 `D0CB2F7005A54F4A3B570B1A6ADA5CA716118DF8FDBEBB22C0BA93BA42C97C1E`) from
   [Releases](https://github.com/ArakiW/rr3-switch/releases/latest)
2. Install it with an NSP installer (DBI / Tinfoil / Awoo / NSz, or hbloader with
   sigpatches). It installs as a title: open it straight from the Home menu.
   *(Upgrading from an earlier version? Make sure to reinstall `rr3-native-rehost.nsp` and overwrite `rr3-native-rehost.nro` so the v0.40.0 real-time 3D mirror pipeline and pre-seal Custom Cup grid hooks are active.)*
3. **The game's data is not in the package.** Build the seven external base data
   volumes (`< 2 GiB` each, FAT32 & exFAT compatible) from your own data pack
   and place them in `/switch/rr3-native-rehost/data/` — see
   **[tools/README-hardware-test.md](tools/README-hardware-test.md)** §10.8.
   Optionally place user-built HD enhancement volumes (`< 2 GiB` each) into the
   same `data/` folder for automatic hot-mounting:
   - `hd-vehicles-1.romfs` + `hd-vehicles-2.romfs` + `hd-vehicles-patch.romfs` (`tools/build_hd_vehicles_romfs.py`, `tools/build_hd_vehicles_v2_patch.py`)
   - `hd-tracks.romfs` (`tools/build_hd_tracks_romfs.py`)
   - `hd-models-1.romfs` + `hd-models-2.romfs` (`tools/build_hd_models_romfs.py`)
4. If you prefer NRO over NSP, unpack **`rr3-switch-app-20261213-v0.40.0.zip`**
   (`100,136,442` bytes: NSP, NRO, `rr3.romfs`, card configs, and installer
   scripts) over your SD root and launch via Homebrew Launcher.
5. **Converting Assetto Corsa Mods (optional PC tool)**: run
   `tools/ac_mod_converter.py` (or the standalone Windows executable
   `AC2RR3Converter-v0.40.0.exe`, `39,286,962` bytes) to convert your own AC
   cars and tracks into `/switch/rr3-native-rehost/mods/cars/` and
   `/switch/rr3-native-rehost/mods/tracks/`. See [docs/KN5_CSP_TO_RR3_MOD.md](docs/KN5_CSP_TO_RR3_MOD.md).
6. **Controls & 5-Tab In-Game Overlay (`L + R + -`)**:
   - **Driving**: Left Stick (or SixAxis gyro / Joy-Con Wheel tilt) to steer, `ZR` throttle, `ZL` brake (full linear analog triggers supported on PS5 DualSense / analog controllers; optional right-stick linear pedal & manual sequential shift `L`/`R`)
   - **Camera / Pause / Popups**: `Y` cycles camera views (customizable), `B` rear view, `+` pauses; press `A` / `B` / `ZR` or tap **OK** to dismiss pre-race Driver Assists dialogs
   - **In-Game 5-Tab Overlay**: Press **`L + R + -`** anywhere in menus or races; use `L` / `R` to switch tabs:
     - **`1:CURRENCY`**: live `R$` / Gold / `M$` edit, `M$` daily cap reset, career/race reward multiplier (`1x–100x`), driver level/Fame, max preset (`X`), save (`A`)
     - **`2:SWITCH`**: language toggle (`EN`/`ZH`), HD Rumble, SixAxis gyro, resolution mode, `GRAPHICS` preset (`Switch Ultra` / `ULTRA+ (EXP)` / `iOS Pro`), live FP16 `SHARPEN (CAS)`, `PLAYER NAME` (`swkbd`), **Archive 14.0.1 Full Unlock toggle** (default OFF), video capture duration, `DISMISS TUTORIAL (UNSTUCK)`, `RESET SAVE` (with auto-backup), and live mounted HD pack status
     - **`3:CONTROLS`**: manual sequential transmission, right-stick linear pedal, Joy-Con Wheel mode, steering deadzone & curve, and full button remapping
     - **`4:NEXT GFX`**: live PBR visual studio (look preset, ACES tonemapping, bloom, clearcoat, track surface wet/damp/dry, fake GI, metallic PBR, SSAO, SSR, FXAA 3.11, tire smoke)
     - **`5:RACE & MODS`**: launch **Custom Cup** (`laps 1–10`, `AI 1–21`, **`starting grid P1–P22`**), **Continuous Hotlap**, or **1-Lap Time Trial** on any stock or AC MOD track with any stock or AC MOD car; rescan mods, toggle telemetry HUD, restart race, or return to main menu
   - **Exiting**: Use the Switch **HOME** button to close normally (`L + R + ZL + ZR + + + -` is emergency exit)

**What the package holds and what it does not** (measured on `v0.40.0` NSP):
the guest runtime (`libRealRacing3.so`, `libfmodex.so`, `libc++_shared.so`,
`libNimble.so`), UI & decal fonts (`r3_symbols.ttf`, `r3_decals.ttf`, etc.),
`splash_arakiw.png`, and `.depot` text ARE in the package (`37` files over
`45,427,640` bytes in RomFS); **the game data (the seven base volumes, optional
HD packs, and any user-converted AC mods) is NOT** — that is yours to build.
See [NOTICE.md](NOTICE.md).

The full procedure — which files to place, split volumes, small-card option,
and logs — is in **[tools/README-hardware-test.md](tools/README-hardware-test.md)**.

By default **you drive** (`autopilot = 0`). To watch the attract mode drive,
set `autopilot = 1` in `rr3-gamepad.txt`.

## Building

```powershell
powershell -File tools\Build-NativeSwitch.ps1              # build (full: guest runtime + RomFS)
powershell -File tools\Build-NativeSwitch.ps1 -CleanLoader  # build (clean: no EA guest files in RomFS)
powershell -File .build\gate.ps1                           # build + contract checks
py tools\build_ac_converter_exe.py                         # build standalone Windows AC2RR3Converter exe
```

Requires devkitPro devkitA64 and libnx (plus the `Pack-NativeSwitchNsp.ps1` toolchain when packing an NSP).

**Two builds, two release shapes:**

- The **clean build** (`-CleanLoader`) stages only redistributable bootstrap files
  (`libc++_shared.so`, the OFL Chinese bootstrap face & licence text, and
  `splash_arakiw.png`) into RomFS; guest binaries and game fonts are loaded from
  the SD card.
- The **default build** stages the guest runtime, interface/decal faces, and
  `.depot` text into RomFS as well. **The published NSP uses this default build**,
  because the NSP packager requires `libRealRacing3.so` inside RomFS.

**Neither build carries the game data**: the seven base data volumes (and any
optional HD packs or AC mods) are built by the user from their own assets.

## What's New (`v0.28.0 → v0.40.0`)

### `v0.40.0` — Real-Time 3D Mirrors, Custom Cup Grid (`P1–P22`) & Full AC Mod Compliance
- **True real-time 3D rearview mirror reflection pipeline (`guest_view_trace.cpp`, `next_shaders.cpp`, `guest_settings.cpp`, `ac_to_rr3_car.py`)**:
  - Solved black cubemap faces `1..5` on Switch Mesa/deko3d/Eden by routing off-face cubemap FBO rendering through a 2D proxy FBO + `glCopyTexSubImage2D` blit, added a zero-tint safeguard (`ShaderFamily::CarMirror = 9`) for `mirror.fsh`, and enabled `RENDER_CARS_IN_CUBEMAP=true`.
  - Upgraded the AC car converter to merge left, right, and center mirror glass into RR3's unconditionally rendered `LOD_A_INT_MIRROR_GLASS_mm_int` slot with pre-compensated optical normals (including Chinese pinyin `jingzi`/`houshi` mesh matching) — live races now reflect track grandstands, sky, and trailing 3D AI race cars in both side and interior mirrors.
- **Systemic AC car cockpit, stalk & infotainment screen fixes (`tools/ac_to_rr3_car.py`)**:
  - Rescued side-mirror stalks/bases into the first two guaranteed-rendered cockpit chunks (`<= 2` `_mm_int` chunks across all tested cars) and raised double-sided backing limits on `LOD_A_INT_MIRROR_LEFT/RIGHT_mm_ext` so painted outer mirror housings never render hollow or vanish.
  - Added `_repair_partial_black_screen_holes()` to automatically patch pure-black CSP Lua holes on OEM infotainment displays and 1024px priority UV-panel packing so both instrument clusters and center screens stay sharp and uncropped.
- **Strict Switch compliance & 2D skeleton circuit extraction for AC tracks (`tools/ac_to_rr3_track.py`, `tools/rr3_m3g_io.py`)**:
  - Enforced strict Switch hardware budgets across converted tracks (`<= 610k` verts, `<= 240` textures via opaque + Pass-3 4×4 RGBA alpha atlas packing, `<= 1150` chunks, `<= 2.4 MB` PVS with dynamic `build_pvs_v2` byte-budgeting, zero stretched road/terrain triangles, and automatic 22-car `gridPosition` completion).
  - Added a 2D morphological thinning skeleton (`_zhang_suen_thin`) + longest-cycle circuit loop extractor + degenerate zero-dummy rejection so tracks lacking valid `fast_lane.ai` splines recover their exact real-world loop length instead of falling back to synthetic circles.
- **Custom Cup Race Mode with selectable Starting Grid Position `P1–P22` (`timetrial_mode.cpp`, `multi_dso_linker.cpp`, `guest_currency.cpp`)**:
  - Upgraded `L + R + -` Tab 5 to **`5:RACE & MODS`**, adding **Custom Cup (`mode=2`)** alongside Continuous Hotlap and 1-Lap Time Trial, with configurable Laps (`1/2/3/5/8/10`), AI Opponents (`1–21`), and **Starting Grid Position (`P1` Pole through `P22`)**, persisted in `rr3-switch.conf`.
  - Installed pre-seal vtable hooks on `RuleSet_StandardGrid` (`0x1EA6DA0`/`0x1EA6DA8`) and `RuleSet_MachineLearningGrid` (`0x1E48418`/`0x1E48420`) directly before RELRO sealing in `multi_dso_linker.cpp` (working cleanly across NSP `CodeMemory`, NRO `ModuleCode`, and emulator heap paths), aligning physical grid placement, `RaceStandings`, and RR3's live position HUD.

### `v0.33.0 – v0.39.0` — AC → RR3 Mod Pipeline, Standalone Time Trial & Visual Realism
- **Assetto Corsa → RR3 Switch Mod Converter (`tools/ac_mod_converter.py`, `AC2RR3Converter-v0.40.0.exe`)**: full GUI + CLI converter for `.kn5` cars (with authorized CSP decryption via `ac_kn5_csp.py`, `data.acd` physics bridge, `skins/`, clearcoat `_mask` channel calibration, outward-normal optical glass & visible interior, Stock Silvia S15-matched natural cockpit FOV without fisheye or clipped door cards) and `.kn5` tracks (UV-preserving decimation, whole-tree billboard thinning, major architecture/grandstand protection, seamless 1024px asphalt & mountain rock detail, `.fmc` collision mesh & `shadows.bin` v2).
- **Zero-restart Mod Overlay & Standalone Time Trial (`mod_manager.cpp`, `timetrial_mode.cpp`)**: VFS-level mod overlay (`mods/cars/` & `mods/tracks/`) prioritized before HD RomFS packs, real-time AC car performance bridging (`topSpeed`, `accel`, `brake`, `grip`), and standalone Time Trial with 3-sector telemetry HUD and JSON PB records.

### `v0.28.0 – v0.32.0` — Next PBR Visual Studio, Archive 14.0.1, HD Tracks/Models & Controls
- **Real Racing Next PBR Visual Studio (`4:NEXT GFX`, `next_shaders.cpp`)**: calibrated GT7-inspired clearcoat & metallic flake reflections, zero-haze Fresnel glass, high-contrast road shading (removing blue sky veil tint), PCF soft shadows, enhanced tire smoke particles (`guest_particles.cpp`), and built-in FXAA 3.11 ahead of FP16 CAS.
- **Photo Mode, Decal, Camera & Stability Fixes**: fixed Photo Mode 4-pass Depth of Field (`ShaderFamily::PhotoDof`) and two-finger pan gesture, fixed custom vinyl decal mojibake and missing car-body rendering (`r3_decals.ttf`), fixed Porsche 911 GT3 RS bumper camera clipping, and added optional user-built HD track (`hd-tracks.romfs`) & HD vehicle model (`hd-models-1/2.romfs`) hot-mount pipelines.
- **Real Racing Archive 14.0.1 & Progression Control (`rra_260815_patches.hpp`)**: curated 20 always-on engine/QoL patches (12-element optical lens flare, MSAA pairing, delisted NASCAR/Daytona expiry clears, free offline Store IAP, vinyl cap `50 → 2333`) plus an optional 29-patch **Full Unlock** toggle in `2:SWITCH` (default OFF so players can choose linear career progression or instant full garage).
- **Controls, PS5 Analog Triggers & Video Capture (`guest_input.cpp`, `switch_recorder.cpp`)**: added PS5 DualSense linear analog throttle/brake recognition, full custom keymap (`3:CONTROLS`), SimRig/eSports manual sequential transmission, right-stick linear pedal, Joy-Con Wheel orientation, career reward multipliers (`1x–100x`), bilingual EN/ZH overlay, native 30s Album capture, and extended SD MKV recording via `grc:d`.

<details>
<summary>Earlier milestone highlights (`v0.23.1 – v0.27.2`)</summary>

- **`v0.27.2`**: Fixed post-race Cloudcell callback stack overflow (`alertPumpWorker` & `kJavaSideThreadStackSize` raised to `256 KiB`, `applyVolumeFirstAssetOrder` marked `[[gnu::noinline]]`); 3-layer F1 tutorial spotlight (`CALLOUT_F1_GROUP`) softlock fix; Tegra X1 FPS optimization & 3D-only FP16 AMD FidelityFX CAS; removed `ApmCpuBoostMode_FastLoad` to prevent `76.8 MHz` GPU lock on OC-patched Switches; fixed inverted `CAR_LOD_MAPPING_*` thresholds (`0` = locked `A / Mip 0`) and added optional 547-car `hd-vehicles-*.romfs` mounting.
- **`v0.26.0`**: Added two-step confirmed one-click `RESET SAVE (NEW GAME + BACKUP)` in `2:SWITCH` with write-lock protection and `256 KiB` minimum guest pthread stack.
- **`v0.24.0`**: Signature `Switch Ultra` preset (`SimRigTV.plist` + all 190 `AAA-SimRigTV-MaxEffects.feats` shader features + native docked `1080p`), live UTF-8 `player_name=` editing via `swkbd`, and custom Switch Home icon.
- **`v0.23.1`**: FMODEx WAV + streaming `minimp3` audio mixer outputting 48 kHz stereo Int16 PCM via Horizon `audout`; Simplified Chinese UI/HUD icon font fixes (`r3_symbols.ttf`); sub-second `splash_arakiw.png` early boot splash & initial `L + R + -` overlay.

</details>

<details>
<summary>Verification & build measurements for v0.40.0</summary>

- **NSP & RomFS verification** (`tools/verify-nsp-romfs.py`): `rr3-native-rehost.nsp` is `51,402,456` bytes (`SHA256: F47D7E855C22C9A7...`); Program NCA (`300e4eecb2605a6b1ab1f86f4f093e38.nca`, `51,231,232` B) section 1 holds a `45,430,828`-byte RomFS image with **`37` files / `45,427,640` bytes**, matching `native-switch/romfs/` byte-for-byte.
- **App-only NRO/NSP archive**: `rr3-switch-app-20261213-v0.40.0.zip` (`100,136,442` bytes; `rr3-native-rehost.nro` = `56,405,991` B, `SHA256: 39085631CBC75164...`).
- **Standalone Windows AC converter**: `AC2RR3Converter-v0.40.0.exe` (`39,286,962` bytes / `37.47 MiB`, `SHA256: E51E36CF...5D1183D`; CLI `list-donors` smoke test exit code `0`).
- **Host & contract test suite** (`native-switch/tests/test_*.py` + compiled C++ shader/settings/audio self-tests): **`86 / 86` passed (0 failed)** — including `test_release_artifact.py` (`NRO/NACP 0.40.0`), `test_dashboard_contract.py`, `test_timetrial_mode_contract.py` (Custom Cup + pre-seal grid hook), `test_next_visuals_contract.py` (real RR3 GLSL dump verification including `ShaderFamily::CarMirror` and `PhotoDof`), `test_ac_mod_converter.py` (9/9 unit tests covering real-time `car_mirror`, pinyin mirror matching, screen black-hole repair, and track compliance), `test_rra_260815_patches_contract.py`, `test_decal_render_contract.py`, and `test_photomode_dof_contract.py`.
- **Cloudcell JNI symbols** (`tools/check-cc-symbols.py`): **38 resolved, 16 known-absent, 0 unexpected**.
- **Live 1080p Eden `v0.40.0` verification**:
  - Verified `preseal-custom-grid-hook patched=4` and live Custom Cup grid placement (`P1/12` Shanghai NFS, `P4/12` Macau Guia with 3 starting lights + 3 AI ahead + 2 trailing AI cars reflected inside the left mirror, `P8/16` Shanghai F1 and stock Brands Hatch Indy).
  - Visually inspected real-time 3D left & center rearview mirrors, solid mirror stalks & housings, zero-black-hole HyperOS & 1024px uncropped dual OEM displays, and full compliance across all **48/48** audited AC tracks (`0` budget/spline violations, `22` grid slots each) and **38/38** upgraded AC cars (`0` errors, `<= 2` cockpit `_mm_int` chunks).
- Earlier hardware crash, condition-variable, pursuit, and texture logs remain documented in [docs/OPEN-ISSUES.md](docs/OPEN-ISSUES.md).

</details>

## Layout

```
native-switch/          the native port (libnx + Mesa)
  source/               C++ sources (loader, GLES/Next PBR, audio, input, mods, Custom Race/TT)
  include/              headers
  tests/                contract tests (host self-tests + 86 Python suites)
  card/                 the control scripts that ship on the card
tools/                  build/deploy scripts, AC -> RR3 converter, HD pack builders, device guide
docs/                   documentation (see below)
reverse/                reverse-engineering material (not a release artefact)
dist/                   packaged deliverables (not committed)
```

## Documentation

| Document | What it holds |
|---|---|
| [docs/OPEN-ISSUES.md](docs/OPEN-ISSUES.md) | **the main handoff**: located issues, measured numbers, open items |
| [docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md) | the feature matrix |
| [docs/KN5_CSP_TO_RR3_MOD.md](docs/KN5_CSP_TO_RR3_MOD.md) | Assetto Corsa `.kn5` / CSP → RR3 Switch MOD converter technical guide |
| [docs/CONTROLLER-ON-PC.md](docs/CONTROLLER-ON-PC.md) | controller setup guide for PC emulator testing |
| [tools/README-hardware-test.md](tools/README-hardware-test.md) | the device install and verification guide (Chinese) |
| [PORT_PROGRESS.md](PORT_PROGRESS.md) | the round-by-round timeline |
| [REVERSE_ENGINEERING.md](REVERSE_ENGINEERING.md) | method and results of the reverse engineering |
| [NOTICE.md](NOTICE.md) | third-party code and licences, and the compliance boundary |

## Licence

The port is released under the **MIT Licence** (see [LICENSE](LICENSE)); the
third-party components and their terms are listed in [NOTICE.md](NOTICE.md).
The game itself is © Electronic Arts; the repository contains none of its
content. **The published NSP carries the guest runtime** (`libRealRacing3.so`
and the rest, taken by the user from their own copy of the application) **and
not the game data** — the seven base data volumes, optional HD packs, and any
user-converted AC mods are built by the user from their own assets. See
[NOTICE.md](NOTICE.md).

## Contributors

- **[ArakiW](https://github.com/ArakiW)** — Project creator & maintainer
- **Claude** (`@claude`) — Early reverse engineering, frame-loop & shim integration
- **Antigravity / Gemini** (Google DeepMind, `@gemini-code-assist`) — `v0.23.1–v0.40.0` audio backend, boot splash, Switch Ultra / ULTRA+ & Next PBR Visual Studio, real-time 3D rearview mirror cubemap pipeline, Custom Cup race mode (`P1–P22` pre-seal grid hooks) & Standalone Time Trial, AC → RR3 car/track MOD converter & hot-loader, Archive 14.0.1 patches, PS5 analog triggers / manual shift / video recording, Photo Mode DOF & decal fixes, hardware optimizations & release maintenance

## Acknowledgements

- [devkitPro](https://devkitpro.org/) — the Switch toolchain
- [libnx](https://github.com/switchbrew/libnx) — the Switch homebrew library
- [Mesa](https://mesa3gl.org/) — OpenGL implementation
- [minimp3](https://github.com/lieff/minimp3) — streaming MP3 decoding (CC0 1.0)
- Everyone who sent feedback and hardware logs

## Support

This project is 100% free and open source (tips are purely voluntary and buy no game files or extra perks). If you enjoy the port, you can buy me a cold cola on Ko-fi:

[![Ko-fi](https://img.shields.io/badge/Ko--fi-Buy%20me%20a%20Cold%20Cola-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/arakiw)
