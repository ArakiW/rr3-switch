<div align="center">

# Real Racing 3 — Nintendo Switch Native Port

Reverse-engineering the Android build of Real Racing 3 into a native Horizon
OS program.

</div>

> This repository ships the port's source only. The game itself — its code and
> its data — comes from **your own copy of the application**. See
> [NOTICE.md](NOTICE.md).

English | [简体中文](README.md)

![Status](https://img.shields.io/badge/status-v0.24.0-brightgreen)
![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-red)
![Language](https://img.shields.io/badge/language-C%2B%2B-blue)
![License](https://img.shields.io/badge/license-MIT-blue)
![Repo](https://img.shields.io/badge/repo-source%20only-brightgreen)

---

## What works right now

**Sub-second boot splash, Simplified Chinese UI and HUD icons, Switch Ultra graphics preset (SimRigTV LODs + 190 shader features + iOS Pro lighting + native 1080p), custom driver profile name patch, controller/touchscreen/SixAxis gyro, HD Rumble, FMODEx + MP3 `audout` audio, and an in-game currency & Switch settings overlay are ready in `v0.24.0`.**

| | |
|---|---|
| Tribute boot splash & front end | ✅ (`splash_arakiw.png` presented `< 1 s`; warm-boot cache enabled) |
| Simplified Chinese UI, fonts & icons | ✅ (JNI refcount / `GlyphVector` pool fix, `r3_symbols.ttf` icon face, Horizon shared font) |
| Switch Ultra graphics & 1080p view | ✅ (SimRigTV base + `AAA-SimRigTV-MaxEffects.feats` 190 shaders + iOS Pro HDR/Planar/AO/DoF/Shadows; `2:SWITCH` hot-switch) |
| Custom driver profile name patch | ✅ (`player_name=` in `rr3-switch.conf` or `L + R + -` -> `2:SWITCH` -> `PLAYER NAME` via native `swkbd`) |
| Car select → multi-series races | ✅ (Le Mans, F1, Formula E, WRC Rally, GT3, NASCAR, Supercars, etc.) |
| Controller, touchscreen & SixAxis gyro | ✅ (Left stick / gyro tilt steer, `ZR` throttle, `ZL` brake, touchscreen, HD Rumble) |
| Music and SFX (`FMODEx` + `minimp3` + `audout`) | ✅ (WAV + streaming MP3 mixed into 48 kHz stereo Int16 `audout`; auto-suspends on sleep) |
| In-game Money Editor & Switch Settings | ✅ (`L + R + -` in main menu: live `R$` / Gold / `M$` edit & save + graphics/profile/hardware toggles) |
| Resolution & Applet lifecycle | ✅ (Docked `1080p` / Handheld `720p` auto switch, sleep/HOME resume & `swkbd` bridge) |
| A full lap driven by you, with working lap counter | ✅ |

The feature inventory is recorded in
[docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md).

## Installing it

1. Download **`rr3-native-rehost.nsp`** (`v0.24.0`: `50,891,480` bytes) from
   [Releases](https://github.com/ArakiW/rr3-switch/releases/latest)
2. Install it with an NSP installer (DBI / Tinfoil / Awoo / NSz, or hbloader with
   sigpatches). It installs as a title: open it straight from the Home menu
3. **The game's data is not in the package.** Build the seven external data
   volumes (`< 2 GiB` each, FAT32 & exFAT compatible) from your own data pack
   and place them in `/switch/rr3-native-rehost/data/` — see
   **[tools/README-hardware-test.md](tools/README-hardware-test.md)** §10.8
4. If you prefer NRO over NSP, unpack **`rr3-switch-app-20261202-v0.24.0.zip`**
   (`99,075,577` bytes: NSP, NRO, `rr3.romfs`, card configs, and installer
   scripts) from the same release over your SD root and launch via Homebrew Launcher
5. **Controls**:
   - **Driving**: Left Stick (or SixAxis gyro tilt when enabled) to steer, `ZR` throttle, `ZL` brake
   - **Camera / Pause / Popups**: `Y` or `-` cycles camera views, `+` pauses; press `A` / `B` / `ZR` or tap **OK** to dismiss the pre-race Driver Assists dialog
   - **In-game Switch Menu & Money Editor**: Press **`L + R + -`** on the main menu; use `L` / `R` to switch between **`CURRENCY`** (`R$`, Gold, `M$`, `M$` daily cap reset, `X` max preset, `A` save to profile) and **`SWITCH`** (HD Rumble level & test pulse, gyro steer enable/sensitivity/invert, resolution mode, `GRAPHICS` preset, and `PLAYER NAME` `swkbd` editor, saved to `rr3-switch.conf`)
   - **Exiting**: Use the Switch **HOME** button to close normally (`L + R + ZL + ZR + + + -` is emergency exit)

**What the package holds and what it does not** (measured on `v0.24.0` NSP):
the guest runtime (`libRealRacing3.so`, `libfmodex.so`, `libc++_shared.so`,
`libNimble.so`), UI fonts, `splash_arakiw.png`, and `.depot` text ARE in
the package (`36` files over `45,115,260` bytes in RomFS); **the game data (the
seven volumes) is NOT** — that is yours to build. See [NOTICE.md](NOTICE.md).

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

## What was fixed recently (`v0.24.0`)

- **Signature "Switch Ultra" graphics preset (default on)**: builds on the
  desktop `SimRigTV.plist` tier, injects the full `190`-entry
  `AAA-SimRigTV-MaxEffects.feats` shader feature mask (including `SPEC_FLAKES`
  and `DIRT`), and enables the iOS Pro lighting/material pipeline
  (`CAR_PLANAR_REFLECTION`, `CAR_AMBIENT_OCCLUSION`, interior + realtime car
  shadows, HDR post-process & auto-exposure, dynamic env-map blur, depth of
  field, anisotropic filtering, `2048` livery / `1024` decal & cubemap textures,
  `AA_LEVEL=4`, `MIPMAP_BIAS=-2.0`, `USE_PBR_WATER`, `USE_PAUSE_BLUR`) while
  preserving `AndroidHigh`'s safe 2D HUD layout; unlocks native `1920x1080`
  rendering, adds row 5 `GRAPHICS` (`SWITCH ULTRA` / `IOS PRO` / `STOCK / CFG`)
  in the `2:SWITCH` menu, and doubles shader/program cache capacity (`2048`
  entries / `32 MiB`).
- **Custom driver profile name patch**: intercepts the guest profile name
  getter and reads UTF-8 `player_name=` from `rr3-switch.conf` (falling back to
  stock `Guest` when blank), with live editing via row 6 `PLAYER NAME` in the
  `2:SWITCH` menu using native Horizon `swkbd`.
- **New Switch Home icon & adaptive NSP WSL packaging**: updates `icon.jpg` /
  `icon.bmp` with the custom Switch Real Racing 3 artwork and adds automatic
  runnable WSL distro detection (`-WslDistro`) to `tools/Pack-NativeSwitchNsp.ps1`.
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
<summary>Verification & build measurements for v0.24.0</summary>

- **NSP & RomFS verification** (`tools/verify-nsp-romfs.py`): `rr3-native-rehost.nsp`
  is `50,891,480` bytes; Program NCA section 1 holds a `45,118,396`-byte RomFS
  image with **`36` files / `45,115,260` bytes**, matching `native-switch/romfs/`
  byte-for-byte.
- **Host & contract test suite** (`native-switch/tests/test_*.py` + C++ host tests): **73 run, 0 failed**
  (covering `Switch Ultra` / `iOS Pro` profile & 190-feature `.feats` composition,
  `player_name` contract, `switch_platform`, `guest_currency`, mock `audout`, FMOD mixer PCM,
  streaming `minimp3`, JNI/GlyphVector pooling, fast-boot caching, and stutter gates).
- **Cloudcell JNI symbols** (`tools/check-cc-symbols.py`): **38 resolved, 16 known-absent, 0 unexpected**.
- **Eden 1080p `Switch Ultra` smoke run**: verified `1920x1080` docked NWindow view,
  `SwitchUltra` `.plist` (`6808/6808` B, 42 overrides) and `AAA-SimRigTV-MaxEffects.feats`
  (`10409/10409` B) substitution, `player_name` hook installation, 2,399 frames / 22,941
  draws with zero shader compile/link errors or unmapped memory faults.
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
- **Antigravity / Gemini** (Google DeepMind, `@gemini-code-assist`) — `v0.23.1–v0.24.0` audio backend, boot splash, Switch Ultra graphics & custom profile name, controls & currency overlay, icon/showcase assets & release maintenance

## Acknowledgements

- [devkitPro](https://devkitpro.org/) — the Switch toolchain
- [libnx](https://github.com/switchbrew/libnx) — the Switch homebrew library
- [Mesa](https://mesa3gl.org/) — OpenGL implementation
- [minimp3](https://github.com/lieff/minimp3) — streaming MP3 decoding (CC0 1.0)
- Everyone who sent feedback and hardware logs
