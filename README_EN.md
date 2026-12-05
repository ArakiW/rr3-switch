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

![Status](https://img.shields.io/badge/status-v0.27.2-brightgreen)
![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-red)
![Language](https://img.shields.io/badge/language-C%2B%2B-blue)
![License](https://img.shields.io/badge/license-MIT-blue)
![Repo](https://img.shields.io/badge/repo-source%20only-brightgreen)

---

## What works right now

**Sub-second boot splash, Simplified Chinese UI and HUD icons, Switch optimized graphics (`Switch Ultra` & `ULTRA+ (EXP)` with crisp `A, 0` player/garage/menu car LODs, 190 shader features, HDR/shadows/AO, 8x/16x AF, 3D-only FP16 AMD FidelityFX CAS sharpening, optional 547-car AI super-res `hd-vehicles-*.romfs` mount, and native 1080p), F1 tutorial spotlight softlock fix, deep-I/O stack crash fix, custom driver profile name patch, one-click save reset with auto-backup, controller/touchscreen/SixAxis gyro, HD Rumble, FMODEx + MP3 `audout` audio, and an in-game currency & Switch settings overlay are ready in `v0.27.2`.**

| | |
|---|---|
| Tribute boot splash & front end | ✅ (`splash_arakiw.png` presented `< 1 s`; warm-boot cache enabled) |
| Simplified Chinese UI, fonts & icons | ✅ (JNI refcount / `GlyphVector` pool fix, `r3_symbols.ttf` icon face, Horizon shared font) |
| Switch Ultra / ULTRA+ (EXP), CAS & HD Cars | ✅ (Fixed inverted `CAR_LOD_MAPPING` thresholds; `8x`/`16x` AF/trilinear; `ULTRA+ (EXP)` locks vehicle mipmaps & player/garage/menu LODs to `A, 0` + 4K livery/2K decal; 3D-only FP16 `SHARPEN (CAS)` + optional 547-car AI-upscaled `hd-vehicles-*.romfs` hot-mount) |
| Custom driver profile name patch | ✅ (`player_name=` in `rr3-switch.conf` or `L + R + -` -> `2:SWITCH` -> `PLAYER NAME` via native `swkbd`) |
| Car select → multi-series races | ✅ (Le Mans, F1, Formula E, WRC Rally, GT3, NASCAR, Supercars, etc.) |
| Controller, touchscreen & SixAxis gyro | ✅ (Left stick / gyro tilt steer, `ZR` throttle, `ZL` brake, touchscreen, HD Rumble) |
| Music and SFX (`FMODEx` + `minimp3` + `audout`) | ✅ (WAV + streaming MP3 mixed into 48 kHz stereo Int16 `audout`; auto-suspends on sleep) |
| In-game Money Editor & Switch Settings | ✅ (`L + R + -` in main menu: live `R$` / Gold / `M$` edit & save + graphics/profile/hardware toggles + one-click `RESET SAVE`) |
| Resolution & Applet lifecycle | ✅ (Docked `1080p` / Handheld `720p` auto switch, sleep/HOME resume & `swkbd` bridge) |
| A full lap driven by you, with working lap counter | ✅ |

The feature inventory is recorded in
[docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md).

## Installing it

1. Download **`rr3-native-rehost.nsp`** (`v0.27.2`: `50,907,352` bytes) from
   [Releases](https://github.com/ArakiW/rr3-switch/releases/latest)
2. Install it with an NSP installer (DBI / Tinfoil / Awoo / NSz, or hbloader with
   sigpatches). It installs as a title: open it straight from the Home menu
3. **The game's data is not in the package.** Build the seven external data
   volumes (`< 2 GiB` each, FAT32 & exFAT compatible) from your own data pack
   and place them in `/switch/rr3-native-rehost/data/` — see
   **[tools/README-hardware-test.md](tools/README-hardware-test.md)** §10.8.
   Optionally drop user-built `hd-vehicles-1.romfs` + `hd-vehicles-2.romfs`
   (`< 2 GiB` each, see `tools/build_hd_vehicles_romfs.py`) into the same `data/`
   folder for automatic `rr3hd0:`/`rr3hd1:` 2K vehicle liveries and 1K/2K badges
4. If you prefer NRO over NSP, unpack **`rr3-switch-app-20261205-v0.27.2.zip`**
   (`98,502,896` bytes: NSP, NRO, `rr3.romfs`, card configs, and installer
   scripts) from the same release over your SD root and launch via Homebrew Launcher
5. **Controls**:
   - **Driving**: Left Stick (or SixAxis gyro tilt when enabled) to steer, `ZR` throttle, `ZL` brake
   - **Camera / Pause / Popups**: `Y` or `-` cycles camera views, `+` pauses; press `A` / `B` / `ZR` or tap **OK** to dismiss the pre-race Driver Assists dialog
   - **In-game Switch Menu & Money Editor**: Press **`L + R + -`** on the main menu; use `L` / `R` to switch between **`CURRENCY`** (`R$`, Gold, `M$`, `M$` daily cap reset, `X` max preset, `A` save to profile) and **`SWITCH`** (HD Rumble level & test pulse, gyro steer enable/sensitivity/invert, resolution mode, `GRAPHICS` preset, live **`SHARPEN (CAS)`** contrast-adaptive sharpening, `PLAYER NAME` `swkbd` editor, **`DISMISS TUTORIAL (UNSTUCK)`** manual spotlight escape hatch, and **`RESET SAVE`** with auto-backup, saved to `rr3-switch.conf`, with a live green `HD CAR TEXTURE PACK: ACTIVE (rr3hd)` indicator)
   - **Exiting**: Use the Switch **HOME** button to close normally (`L + R + ZL + ZR + + + -` is emergency exit)

**What the package holds and what it does not** (measured on `v0.27.2` NSP):
the guest runtime (`libRealRacing3.so`, `libfmodex.so`, `libc++_shared.so`,
`libNimble.so`), UI fonts, `splash_arakiw.png`, and `.depot` text ARE in
the package (`36` files over `45,115,260` bytes in RomFS); **the game data (the
seven base volumes and optional HD vehicle packs) is NOT** — that is yours to build. See [NOTICE.md](NOTICE.md).

The full procedure -- which files to place, split volumes, small-card option,
and logs -- is in **[tools/README-hardware-test.md](tools/README-hardware-test.md)**.

By default **you drive** (`autopilot = 0`). To watch the attract mode drive,
set `autopilot = 1` in `rr3-gamepad.txt`.

## Building

```powershell
powershell -File tools\Build-NativeSwitch.ps1              # build (full: guest runtime + RomFS)
powershell -File tools\Build-NativeSwitch.ps1 -CleanLoader  # build (clean: no EA guest files in RomFS)
powershell -File .build\gate.ps1                           # build + contract checks
```

Requires devkitPro devkitA64 and libnx (plus the `Pack-NativeSwitchNsp.ps1` toolchain when packing an NSP).

**Two builds, two release shapes:**

- The **clean build** (`-CleanLoader`) stages only redistributable bootstrap files
  (`libc++_shared.so`, the OFL Chinese bootstrap face & licence text, and
  `splash_arakiw.png`) into RomFS; guest binaries and game fonts are loaded from
  the SD card.
- The **default build** stages the guest runtime, interface faces, and `.depot`
  text into RomFS as well. **The published NSP uses this default build**, because
  the NSP packager requires `libRealRacing3.so` inside RomFS.

**Neither build carries the game data**: the seven data volumes are built by the
user from their own data pack.

## What was fixed recently (`v0.27.2`)

- **Post-race Cloudcell callback stack overflow crash fix (`v0.27.2` hotfix)**: diagnosed real-hardware crash on `ResultsContainer.gui` after finishing a race — `alertPumpWorker` still carried a legacy `16 KiB` (`0x4000`) stack and overflowed by 464 B into the unmapped guard page (`data-abort`) when a deferred guest callback invoked `guestMkdir` → `resolvePathImpl` (whose prologue had grown to `8,272 B` because GCC inlined `applyVolumeFirstAssetOrder`'s 5.5 KiB path buffers). Raised both `kAlertPumpStackSize` and `kJavaSideThreadStackSize` to **`256 KiB` (`0x40000`)** and marked `applyVolumeFirstAssetOrder` `[[gnu::noinline]]`, cutting `resolvePathImpl`'s frame from `8,272 B` to **`2,640 B`** (`0xa50`).
- **Fresh-career F1 tutorial spotlight (`CALLOUT_F1_GROUP`) softlock fix (`v0.27.2`)**: disassembling `CareerGroupScreen::populate`/`onExit` and `RookieChampionshipManager::ShowSpotlight`/`HideSpotlight` (`0x1384a94`) proved that leaving `CareerGroupScreen` clears all 200 group cards (including the highlighted F1 card) without hiding the global spotlight overlay, leaving `EventMapScreen` permanently dimmed and touch-locked behind the red glove. Implemented a 3-layer fix: (1) suppress Switch `B` (Android Back) while a healthy mandatory tutorial spotlight is active; (2) automatically detect orphaned spotlights / detached targets and invoke `HideSpotlight` + `SetVisible(0)`; (3) add a manual **`DISMISS TUTORIAL (UNSTUCK)`** button in `L + R + -` → `2:SWITCH`.
- **Real-Switch FPS optimization without sacrificing crisp car liveries (`v0.27.2`)**:
  - **Eliminated hidden Tegra X1 GPU waste**: `Switch Ultra` keeps player/garage/menu LOD-A + Mip-0 car badges/liveries, HDR, shadows, AO, and PBR water while cutting expensive invisible passes (`CUBE_MAP_DIMENSIONS` `1024→256`, `ENV_MAP_DYNAMIC_BLUR=false`, `RENDER_CARS_IN_CUBEMAP=false`, `CAR_PLANAR_REFLECTION=false`, `DEPTH_OF_FIELD_ALLOWED=false`, `PARTICLE_CAST_SHADOW=false`, smart distant opponent/wheel/driver geometry LODs, and `8x` AF skipping FBO/small textures). `ULTRA+ (EXP)` keeps `4096` livery/`2048` decal, `2048x1536` UI atlas, planar reflections, and `16x` AF while optimizing cubemaps (`1024→512`, dynamic blur & DoF off) and far-distance cubemap/opponent geometry LODs.
  - **CAS & GL/CPU hot-path speedups**: gated `applyCasSharpenPass` on per-frame `glDrawElements` delta > 0 (eliminating `glCopyTexSubImage2D` + 5-tap pass on pure 2D menu frames) and switched CAS color math to FP16 `mediump`; added inline `gfxTextProbeAnyEnabled()` fast-path across `glVertexAttribPointer`/`glBindBuffer`/`glUseProgram`/`glDrawArrays`; retired `guest_teardown_repair` stack walks once menus/races start; cached `bionicUsleep` load bias and stripped UTF-8 BOM in `rr3-touch.txt`.
- **Real-hardware clock & 76.8 MHz GPU throttle fix (`v0.27.1`)**: removed all `appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad)` calls and explicitly enforce `ApmCpuBoostMode_Normal` throughout boot, menus, and races. Fixes the issue where `FastLoad` triggered aggressive CPU/EMC boost profiles on OC-patched Switches and throttled GPU down to `76.8 MHz` — especially after `RESET SAVE`, where skipping the main menu straight into the tutorial race previously left `FastLoad` permanently stuck on. Standard stock clocks and full GPU frequency (384 MHz handheld / 768 MHz docked) now apply everywhere, leaving optional OC to the user's `sys-clk`.

- **Switch ceiling-maxed graphics overhaul (fixed `CAR_LOD_MAPPING` thresholds, live AMD CAS sharpening, and optional 547-car AI super-res texture mount)**:
  - **Fixed inverted `CAR_LOD_MAPPING_*` LOD thresholds**: disassembling `CarLodMapping::evaluate` (`0x117858c`) proved the guest picks the first entry with `round(screenCoverage * 10000) >= threshold` (**lower threshold = higher quality; `0` = permanently locked LOD `A` / Mip `0`**). `Switch Ultra` now unlocks `CAR_LOD_MAPPING_GARAGE` (`A, 6`), high-res opponent mipmaps (`A, 200`), and host **`16x` AF + trilinear filtering**; `ULTRA+ (EXP)` locks all 10 `CAR_LOD_MAPPING_*` tables to **`A, 0`**, raises `CUSTOMISATION_LIVERY_TEXTURE_SIZE=4096`, `CUSTOMISATION_DECAL_TEXTURE_SIZE=2048`, `MIPMAP_BIAS=-2.5`, `PIXEL_THRESHOLD_NORMAL=1`, and `PROP_MIN_COVERAGE=0.0001`.
  - **Live AMD FidelityFX CAS (5-tap Contrast-Adaptive Sharpening in core GLES2)**: added `cas_sharpen.cpp` with full GL state save/restore right before overlay composition and `eglSwapBuffers`, controlled live via `2:SWITCH` row 7 **`SHARPEN (CAS)`** (`OFF` / `LOW (CAS)` / `HIGH (CAS)`, default `LOW`, persisted to `cas_sharpen=` in `rr3-switch.conf`).
  - **Optional split-volume HD vehicle texture override (`rr3hd:` / `rr3hd0:` / `rr3hd1:` / `rr3hd2:`) + 547-car upscaler script**: `guest_filesystem.cpp` auto-mounts optional `< 2 GiB` RomFS overrides (`hd-vehicles-1.romfs` + `hd-vehicles-2.romfs`, plus single `hd-vehicles.romfs` or loose `data/hd-vehicles/`) exclusively for `files/.depot/vehicles/*.dxt.dds.z` with zero MD5 mismatch and zero SD overhead (`tools/build_hd_vehicles_romfs.py` builds 2K DXT1 liveries, 1K/2K DXT5 alpha badges, 1K wheels, and 2K interiors with full Fant mipmap chains); `2:SWITCH` displays a green `HD CAR TEXTURE PACK: ACTIVE (rr3hd)` status line when mounted.
- **One-click Save Reset (`RESET SAVE`) & deep-I/O stack guard crash fix (`v0.26.0`)**: keeps two-step confirmed **`RESET SAVE (NEW GAME + BACKUP)`** at the bottom of `2:SWITCH` (auto-backing up `doc/` and `.depot/*.bak` to `/switch/rr3-native-rehost/save/reset-backup/` with write-lock protection) and the `256 KiB` minimum guest pthread stack (`kHostMinimumStackSize`) with `96 B` `resolvePath` stack frame.
- **Signature "Switch Ultra" preset & custom profile name (`v0.24.0`)**: builds
  on desktop `SimRigTV.plist` + all `190` `AAA-SimRigTV-MaxEffects.feats`
  shader features + iOS Pro HDR/planar/AO/shadow lighting, unlocks native
  `1920x1080` docked rendering, adds live UTF-8 `player_name=` editing via
  native `swkbd`, and ships the custom Switch Home icon.
- **FMODEx audio mixer + streaming MP3 (`minimp3`) -> Horizon `audout`**:
  added WAV mixing and streaming MP3 playback outputting 48 kHz stereo Int16 PCM
  via `0x1000`-aligned `audout` buffers, with automatic suspend/mute on sleep or HOME.
- **Simplified Chinese UI, HUD icons & garage performance bars**: fixed JNI
  fake-object refcounting and `GlyphVector` state recycling, added UTF-16
  `GetStringLength`/`GetStringChars` JNI slots, loaded Horizon shared CJK fonts
  plus the genuine `125,764`-byte `r3_symbols.ttf`, and unlocked the guest's menu
  `usleep` throttle at `0x12af100`.
- **Sub-second boot splash, warm-boot cache & stutter cleanup**: `presentEarlyBootSplash()`
  renders `romfs:/ui/splash_arakiw.png` (`< 1 s`), pre-merges local updates with
  warm-boot stamps and `stat` caches, distributes worker pthreads across CPU cores,
  and adds the `L + R + -` currency & Switch hardware settings overlay.

<details>
<summary>Verification & build measurements for v0.27.2</summary>

- **NSP & RomFS verification** (`tools/verify-nsp-romfs.py`): `rr3-native-rehost.nsp`
  is `50,907,352` bytes (SHA256 `4A05E0B51BD6415C...`); Program NCA section 1 holds a `45,118,396`-byte RomFS
  image with **`36` files / `45,115,260` bytes**, matching `native-switch/romfs/`
  byte-for-byte.
- **Host & contract test suite** (`native-switch/tests/test_*.py` + C++ host tests): **73 / 73 passed (0 failed)**,
  covering `kAlertPumpStackSize`/`kJavaSideThreadStackSize` `256 KiB` stack safety & `applyVolumeFirstAssetOrder` `noinline`, `CALLOUT_F1_GROUP` 3-layer tutorial guard, `USE_PAUSE_BLUR=true` track-HDR regression guard, `A, 0` LOD overrides, dual-tier `8x`/`16x` AF/trilinear, `cas_sharpen=` config roundtrip,
  split `hd-vehicles-1.romfs`/`hd-vehicles-2.romfs` mounts, `RESET SAVE` auto-backup & write-lock,
  `Switch Ultra` / `ULTRA+ (EXP)` / `iOS Pro` profile & 190-feature `.feats` composition,
  `kHostMinimumStackSize`, `player_name`, `switch_platform`, `guest_currency`, and audio/stutter gates.
- **Cloudcell JNI symbols & stack frames** (`tools/check-cc-symbols.py` + `objdump`): **38 resolved, 16 known-absent, 0 unexpected**; `resolvePath` = `96 B`, `resolvePathImpl` = `2,640 B` (`0xa50`), `tryWriteHdVehicleTexturePath` = `96 B`.
- **Live Eden 1080p `v0.27.2` full 547-car split HD pack + `ULTRA+ (EXP)` + `CAS HIGH` verification**:
  mounted both `< 2 GiB` volumes `hd-vehicles-1.romfs` (`1,965,275,108` B, `rr3hd0:` `rc=0x00000000`)
  and `hd-vehicles-2.romfs` (`1,788,129,372` B, `rr3hd1:` `rc=0x00000000`), verified `fsTest=1fff`,
  `gfx-exp-aniso` `applied=16.0`, zero MD5 errors, zero crashes, pixel-locked 60fps 4-car F1/Safety Photo Mode +
  Laguna Seca 2021 Porsche 911 GT3 on-track exterior & cockpit HDR rendering, and visually verified the
  11-row `2:SWITCH` menu with golden `DISMISS TUTORIAL (UNSTUCK)` and green `HD CAR TEXTURE PACK: ACTIVE (rr3hd)` banner.
- Earlier hardware crash, condition-variable, pursuit, and texture logs remain documented in [docs/OPEN-ISSUES.md](docs/OPEN-ISSUES.md).

</details>

## Layout

```
native-switch/          the native port (libnx + Mesa)
  source/               C++ sources
  include/              headers
  tests/                contract tests (host self-tests + Python)
  card/                 the control scripts that ship on the card
tools/                  build and deployment scripts, the device guide
docs/                  documentation (see below)
reverse/                reverse-engineering material (not a release artefact)
dist/                   packaged deliverables (not committed)
```

## Documentation

| Document | What it holds |
|---|---|
| [docs/OPEN-ISSUES.md](docs/OPEN-ISSUES.md) | **the main handoff**: located issues, measured numbers, open items |
| [docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md) | the feature matrix |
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
not the game data** -- the seven data volumes are built by the user from their
own data pack. See [NOTICE.md](NOTICE.md).

## Contributors

- **[ArakiW](https://github.com/ArakiW)** — Project creator & maintainer
- **Claude** (`@claude`) — Early reverse engineering, frame-loop & shim integration
- **Antigravity / Gemini** (Google DeepMind, `@gemini-code-assist`) — `v0.23.1–v0.27.2` audio backend, boot splash, Switch Ultra / ULTRA+ ceiling graphics (LOD fix, 3D-only FP16 AMD CAS sharpening, 547-car AI super-res mount), real-Switch FPS optimization, 3-layer F1 tutorial softlock fix, stock-clock & stack overflow fix, one-click save reset, custom profile name, controls & currency overlay, icon/showcase assets & release maintenance

## Acknowledgements

- [devkitPro](https://devkitpro.org/) — the Switch toolchain
- [libnx](https://github.com/switchbrew/libnx) — the Switch homebrew library
- [Mesa](https://mesa3gl.org/) — OpenGL implementation
- [minimp3](https://github.com/lieff/minimp3) — streaming MP3 decoding (CC0 1.0)
- Everyone who sent feedback and hardware logs

## Support

This project is 100% free and open source (tips are purely voluntary and buy no game files or extra perks). If you enjoy the port, you can buy me a cold cola on Ko-fi:

[![Ko-fi](https://img.shields.io/badge/Ko--fi-Buy%20me%20a%20Cold%20Cola-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/arakiw)
