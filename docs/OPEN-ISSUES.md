# Real Racing 3 閳?Nintendo Switch: Open Issues & Handoff

> Snapshot: 2026-11-04 (emulator: Eden 閳?runs q135 閳?q144)
> Repo: `https://github.com/ArakiW/rr3-switch`
> Machine-readable companions: `docs/FEATURE-MATRIX.md` (feature matrix),
> `PORT_PROGRESS.md` (chronological log), `tools/README-hardware-test.md` (device install & test guide)

---

## 0. Bottom line

**The console has now got as far as the front end.** Five hardware crashes
have been located and fixed, each one of the same family: the port touched
something (a guest pointer, a mapped page) without checking that it was still
valid. The fifth one, at 19:45 on 2026-11-03, is fixed in the build described
below.

**And on 2026-11-04 the port ran a REAL RACE for 4,200 frames** (q142) 閳?the
first time any archived round has got that far. That round is what turned the
remaining work from guesswork into measurement, and it moved the whole
diagnosis:

* **The race starts on its own** 閳?the port's own red-glove follower presses
  the race button at (1105, 695), which is the button the guest scissors every
  frame as `glScissor x=994 y=667 w=187 h=53`. The touch script was never the
  problem.
* **The pursuit's error was not "a bit off": it swung to 鍗? rad (180鎺?** in
  63 of 141 samples, while the car was **2 m from the line** with the target
  **20 m ahead**. That is only possible if the car's direction of travel had
  reversed 閳?and the cause was in the port: the side of the line the
  look-ahead point was taken from was **re-decided every frame** from the
  car's instantaneous heading, so a momentary reversal moved the target to the
  other side of the car, the controller saw two flips at once and slammed full
  lock, and the car drove backwards (6,581 units of progress lost between two
  samples). **Fixed**: the direction is now **locked for the race** and decided
  once from a windowed motion vector, and the throttle is let go when the car
  is facing the wrong way (鎼?.10). Unit-tested: 22 checks, all ok.
* **"3閳?.5 fps" was the menu phase, not the game.** Every healthy round uses
  **1.39閳?.56 cores of CPU** and the frame rate still varies 4.9鑴?閳?so the
  difference is **waiting**, not computing. q142, which spent most of its time
  in the race, did **11.44 fps with a smaller log** (鎼?.12). The CPU is flat,
  so the next lever is the wait, and the guest-thread census 閳?the port's own
  instrument that touches the guest's threads every 4 s, with a kill switch
  that **has never been run** 閳?is being A/B'd now.
* **The port's own log was 31 % repetitive** (33,643 `glyph-face` + 31,315
  `map-app` lines, 504 lines/second, one `fflush` each) because both dedup
  tables were smaller than the number of distinct keys. Both are fixed
  (鎼?.11). The effect on the frame rate is **not yet measured** 閳?the port's
  probes have already been excluded twice by measurement, so this is stated as
  a suspicion and not as a result.

**閳?閳?AND THE MOST IMPORTANT FINDING OF THE ROUND CAME FROM THE USER, NOT
FROM THE CODE**: *"you never actually let me take over the controls, so of
course you cannot complete a lap 閳?that is not the car being stuck; those are
two completely different directions."*

**閳?閳?HE WAS RIGHT, AND THE CODE CONFIRMED IT.** Every round this project
has ever run measured **the port's own autopilot**, because the card's
`autopilot = 1` and the closed loop owned the steering, the throttle and the
brake. Worse:

* **`autopilot = 0` did not switch anything** 閳?the setting only governed
  the physical-controller path, and the script path was overridden by the
  loop with no mode check at all (MEASURED: the control round, card set to
  `autopilot = 0` with the old code, still shows `drive engaged 201/208`);
* **the shipped package ships the experiment script**, and while a script is
  active the physical controller is ignored *entirely* 閳?so **on a console
  the player's own controller was dead**, and the script held the throttle
  down from frame 600;
* **the scripted path had no instrument at all**, which is why the question
  could not be answered from the logs.

All three are fixed (鎼?.14), and the first round with the fix shows the
script's own axis reaching the guest with `loop_steered=0`.

**閳?THE PORT'S OWN OVERHEAD IS NOT THE BLACK SCREEN.** MEASURED (q146, a new
per-frame instrument on the existing census line: `tt` the whole frame, `tr`
the guest's render call, `tp` the port's own work, `ts` the present):

| | menu phase | race phase |
|---|---|---|
| the port's own work | **0.1 %** (median 1 ms) | **1.0 %** (median 0 ms) |
| the guest's render | 99.0 % | 90.2 % |
| the present | 0.9 % | 8.8 % |

閳?The menu's slowness on Eden is **the guest's own ARM64 code being
emulated** 閳?both the guest and the port's Mesa are ARM64 binaries. **閳?Eden's 4.8 fps says nothing about the console**, and the console's black
screen is much more likely to be the **boot phase**, which the port does
control.

**Three things are left before delivery**, one of which only the user can do:

1. **Install the newest NRO on the console and boot** (鎼?.1) 閳?the crash
   fixes are only proven on the emulator so far, and the new build carries
   the per-frame instrument that turns the console's black screen into a
   directly answerable question.
2. **Drive it** 閳?with the input path fixed, the player's controller owns
   the car. The lap counter is the autopilot's problem (鎼?.14), not the
   port's.
3. **The splash overflow** (鎼?.2) 閳?the chain is measured down to the
   engine's own matrix; what is left is which matrix it sets up for the 2D
   pass.

**What this round added, measured:**

* the release archive was **stale** (1480 bytes off the package) and the
  packager now fingerprints it (鎼?.8);
* the first ten black seconds were **2.6 MB of unnecessary writes**, and the
  pass is now 2.33x faster with the three costs separated for the first time
  (鎼?.3);
* the port's `renderToTexture()` did not scale the glyphs the way the guest's
  Java says it must (鎼?.7) 閳?a real divergence, now fixed, and **measured to
  be unused**: the guest never calls it;
* **"laps = -1" is not a counter**: the car drove 5.08 % of a lap because
  the pursuit was aiming **behind** the car and the line fit could pick the
  **mirror** of the track's centre line (鎼?.9), and because the direction
  was re-decided **every frame** (鎼?.10). Both fixed and unit-tested, and
  the car now reaches **10.35 %** (鎼?.10);
* **the player could not drive at all** (鎼?.14) 閳?the single most important
  fix of the round, and it came from the user pointing out that the tests
  had never handed the controls over;
* the **census** (the port's own instrument that samples the guest's threads
  every 4 s) is **not** the frame-rate lever but costs 9 % of the CPU (鎼?.12);
* the track's spline holds a **racing line** the port was not following, and
  the port now measures how far the car is from it (鎼?.13).

---

## 1. Status table

| # | Issue | State | Evidence |
|---|---|---|---|
| 1 | Console crash on launch (black screen 閳?Atmosph鐚玶e "software closed") | **Fixed, awaiting device** | 鎼?.1閳ユ拃?.6; five crashes, all the same family |
| 2 | UI missing characters (icons became letters, and too small) | **Fixed, measured** | q124: icons drawn at the game's own size |
| 3 | Hang (120 s) after opening the icon font | **Fixed, measured** | q123 hang 閳?q124 clean, A/B'd |
| 4 | Font cache had only 6 slots (silently dropped faces) | **Fixed** | source + contract test |
| 5 | `substituted=` log field was always 1 (measured nothing) | **Fixed** | q124 log |
| 6 | 10,546 loose files on the card; slow to copy / slow to scan | **Fixed** | 10,546 閳?186 files, 9.58 GiB |
| 7 | Installer exit code reported failure; mini profile deleted the manifest | **Fixed** | previous round |
| 8 | Mapping file truncated at 8 KiB (9,021 B 閳?8,191 B) | **Fixed** | previous round |
| 9 | The release archive was stale (1480 B off the package) | **Fixed, measured** | 鎼?.8; fingerprint + rebuild + byte-for-byte join check |
| 10 | `renderToTexture` did not scale the glyphs (and had no log line) | **Fixed, measured** | 鎼?.7; q133: 0 calls, so no pixel changed 閳?a latent fix |
| 11 | Splash title overflows the screen (1398 px of the line off-screen) | **Characterised, not fixed** | 鎼?.7 / 鎼?.2; the engine's own matrix overshoots by 1.525鑴?|
| 12 | First 10 s of black screen before the guest appears | **Largely fixed** | 鎼?.3; q134: 6,628 ms 閳?2,843 ms, 2.6 MB no longer written |
| 11 | Pure pursuit cannot hold the line (lap count 閳?) | **Root cause found and fixed, twice** | 鎼?.9 + 鎼?.10; layer 1: the look-ahead was behind the car (up to 210/210) and the fit could pick the mirror. Layer 2 (found in a REAL race, q142): the side of the line was re-decided every frame, so the target jumped to the car's other side and the controller drove it backwards. Both fixed, unit-tested (22 checks) |
| 12 | The game never starts a race | **Fixed 閳?and it was never the touch script** | 鎼?.10; the port's own red-glove follower presses the race button at (1105,695), the rectangle the guest scissors every frame. q142 ran 4,200 frames of race |
| 13 | The black screen (the guest's 83-frame load at 3閳?.5 fps) | **Not solved; the rate is a PHASE measurement** | 鎼?.12; 3閳?.5 fps is the MENU phase, the race phase does 11.44 fps, and the CPU is flat at 1.39閳?.56 cores in every round 閳?the difference is waiting. The census A/B is running |
| 14 | The port's own log was 31 % repetitive (504 lines/s, one fflush each) | **Fixed; the frame-rate effect NOT measured** | 鎼?.11; the `glyph-face` dedup table held 8 (face,size) pairs and the guest asks for 7 faces at dozens of sizes, and `map-app` had no dedup at all |
| 15 | Deliverables (app zip / full package / 4 volumes) + commit | **Rebuilt, and stale again** | 鎼?.5; the NRO in the package, the app zip and on the card are the same file 閳?but every build since has made them stale, so the rebuild has to be the LAST step |

---

## 2. Issues located and fixed

### 2.1 Console crash: a surfaceless early EGL context is illegal on the console's NVN driver

**Symptom**: black screen on the console; ~10 s later the system reports
"the software was closed because an error occurred".

**Localisation (by byte count, not by feel)**

| | Console log | Emulator log |
|---|---|---|
| Size at the crash | 292,710 B / 1,175 lines | 295,222 B at t=10 s |
| Difference | 閳?| **0.8%** |

閳?The console died at the **same point** as the emulator at t=10 s. Line-by-line
diff: both logs agree up to `phase=guest-frame-selftest verdict=SELFTEST_PASS`
(which was the console's last line); the emulator's next lines are
`phase=census-arm` 閳?`phase=gl-ctx-early`.

閳?**The console never made a single EGL call.** The cause is
`ensureEarlyGuestGlContext()` at
`native-switch/source/guest_view_probe.cpp:9904`, which calls
`eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)` 閳?a
**surfaceless context**. That is legal on Mesa's software rasteriser and a
**kernel fault on the console's NVN driver**.

**Fix (remove the reason the probe exists, rather than making it survive)**

* `native-switch/source/gfx/gfx_gles.cpp` 閳?`__wrap_glGetString` answers
  **from the host** when `eglGetCurrentContext() == EGL_NO_CONTEXT`:
  `GL_VERSION = "OpenGL ES 3.2 Mesa 20.1.0-rc3"`,
  `GL_RENDERER = "PowerVR Rogue GE8320 (Mesa 20.1.0-rc3)"`,
  `GL_VENDOR = "Imagination Technologies"`, GLSL `OpenGL ES GLSL ES 3.20`.
  閳跨媴绗?The null backend's `kGlVersion` must **not** be used here: it says
  `"OpenGL ES 2.0"`, and `major = 2` makes the guest's GL assert guard at
  `0x14851e8` (`major < 3`) **silently return for the rest of the run**.
* `native-switch/source/gfx/gfx_backend.cpp` 閳?`earlyGlContext` default
  **true 閳?false** (`glctxearly=1` restores the old behaviour for an A/B).

**Measured (q121, archive `20261102-172615-eden-rr3-q121-no-early-gl`)**

```
phase=gl-ctx-early   ... disabled by conf
phase=view-egl-init-begin -> view-egl-init-ok -> view-egl-surface-ok
   -> view-egl-context-ok -> view-egl-current-ok
```

閳?the first EGL call is now the guest's own windowed surface, which is what the
NVN driver supports.

---

### 2.2 Missing characters: the icon font was being drawn as a text face (main fix this round)

**Reported symptom**: the top bar's `MS 500,000` / `RS 22,141,500` 閳?which should
be the game's **currency icons** 閳?came out as letters, and the wrong size.

**An older conclusion was falsified first** (it was written into the source
comments and `PORT_PROGRESS.md`; measurement now disproves it):

* 閴?Old claim: *"the guest lays out a whole English paragraph with
  `r3_symbols.ttf` (the tips text `If you want to race in the real world閳ヮ泦), and
  the port draws it **2.048鑴?too big** (upem 2048 姊?1000)"* 閳?**wrong on every
  count**.
* 閴?Measured: the tips paragraph uses `ConduitITCPro-Medium.otf`, opened **1:1**
  and laid out **1:1**; **2,812 text draws per run, zero substitutions**.
* **Why the old claim was wrong**: it was read out of a *"six log lines after a
  marker line"* window. **Six lines is not a request boundary** 閳?the window ran
  into the **next** request and attributed its font to the previous one.
  The correct boundary is
  `jni-utf163` (the string) 閳?`cc-dispatch 閳?init` 閳?`glyph-face` (primary face)
  閳?`glyph-face` (fallback) 閳?`glyph-vector init` (the result).

**Paired by request boundary, the truth is**:

* The guest asks for `r3_symbols.ttf` **18 times per run**, and **every single
  one of them is a one-character draw**;
* those characters are **not letters, they are the game's icon art** (render the
  font to a sheet and it is obvious): `U+0029` a trophy, `U+002C` a stack of
  cash, `U+0031` the game's own devil logo, `U+0111` the RR3 logo, `U+0056` a
  shock absorber. The contour counts say it too: `'o'` has **54 contours** and an
  ink box of 1.671鑴?.985 em 閳?that is a drawing, not a letter.
* The measured code points and sizes:

  | Code point | Size | What it is (measured from the rendered font) |
  |---|---|---|
  | U+0031 | 175 / 122 | the game logo |
  | U+0030 | 87 | wide art |
  | U+0038 / U+0039 | 52 / 35 | art |
  | U+0056 | 105 | shock absorber |
  | U+0068 / U+0069 / U+006A | 52 / 52 / 35 | art |
  | U+007B / U+007C / U+007D | 35 | brace art |
  | U+00BD | 52 | art |
  | U+00C5 / U+00C7 | 52,35 / 35 | art |
  | U+00CB | 17 | wide coin bar |
  | U+010E | 35 | house + car |

* The port used to answer those requests with `ConduitITCPro-Regular`, so
  `U+00CB` came out as a K with an accent, `U+0111` as a d with a stroke and
  `U+0056` as a plain `V`; **and every icon was 2.3閳?.8鑴?too small** (the icon
  art is 1.00閳?.22 em wide; the letter that replaced it is 0.21閳?.52 em):

  | Draw | With the substitution (wrong) | With the real icon font (right) |
  |---|---|---|
  | U+00CB @17 px | 6 鑴?13 px | **104 鑴?17 px** |
  | U+0031 @175 px | 58 鑴?112 px | **343 鑴?487 px** |
  | U+0056 @105 px | 47 鑴?68 px | **110 鑴?97 px** |

  閳?**"missing characters" and "the icons are the wrong size" are the same bug.**

**閳跨媴绗?Two files share that name, and they are not the same font:**

| Source | Size | sha256 (first 16) | Note |
|---|---|---|---|
| `rr3core:/files/.depot/r3_symbols.ttf` | **125,764 B** | `86AA06830C1EBA9D` | **the one the guest really maps** 閴?|
| `sdmc:/閳?.depot/r3_symbols.ttf` | 72,468 B | `1EE7223E3E5B11A8` | the card's loose copy 閳?**a different font** 閴?|

They disagree on the glyph at several code points 閳?**the build gates on the
size** and refuses the wrong one (a wrong icon font looks like a broken UI and is
very hard to trace back to the file).

**Changes made this round**

| File | Change |
|---|---|
| `native-switch/source/jni_compat/classes/glyph_vector.cpp` | `kGameFaces` gains `{"r3_symbols.ttf", "romfs:/ui/r3_symbols.ttf"}`; `kNonTextFaces` loses it (only `r3_decals.ttf` stays); the source comments are rewritten from the measurements |
| `tools/Build-NativeSwitch.ps1` | stages the icon font into the romfs and **checks it against 125,764 B**; a mismatch is refused and printed |
| `native-switch/source/gfx/gfx_backend.cpp` + `include/rr3/gfx_backend.hpp` | new `iconfont=0/1` switch (default **1**) so the same binary can A/B |
| `native-switch/tests/test_font_faces.py` | contract rewritten: the icon font must be opened **under its own name**, the 16 icon code points must all have glyphs in it, their ink must really be wider than Conduit's (otherwise the change did nothing), and the build must carry the size gate |

---

### 2.3 Hang after opening the icon font: the guest's `sscanf` has no bound

**Symptom**: q123 (`iconfont=1`) 閳?the log stopped at **1.62 MB / 4 frames**, and
no new frame appeared for 120 s.

**A/B (same binary, same card, one key in the conf file changed)**

| Run | Configuration | Result |
|---|---|---|
| q123 | `iconfont=1` (icon font on) | **hang**: log stops at 1.62 MB, 4 frames |
| q123b | `iconfont=0` (old behaviour) | clean: **3,000 frames / 202,361 log lines / 305 s** |
| q124 | `iconfont=1` + bounded `sscanf` | clean: **3,120 frames / 35 MB of log / 305 s** |

閳?The icon font is the **trigger**, but it stepped on an **older** bug.

**Where it hangs**: the port's sampler reports `pc_img=host-nro pc_off=0x5ea1c0`;
resolving that offset against the host NRO's symbol table gives
**`__svfscanf_r`** (newlib's `sscanf`) 閳?and both samples landed inside it.
閳?**the guest thread is stuck inside the host libc's `sscanf`.**

**Why**: `symbol_resolver.cpp` has `RR3_BIND(sscanf)` 閳?bound straight to the
host's newlib, so it walks guest memory with **no bound at all**. This is the
same shape as q89's hang in `_strtoul_l` (that round bounded
`strtol/strtoul/strtod`; **`sscanf` was the one that was missed**).

**Fix** (`native-switch/source/guest_strto.cpp`,
`native-switch/include/rr3/guest_strto.hpp`, `native-switch/source/symbol_resolver.cpp`):
new `guestSscanf` copies **both the input string and the format string** out
under a readability check (512-byte cap) and the host parser only ever sees the
copies. **The log line is written before the parse** 閳?a diagnostic that runs
after the call is worthless when the call is the thing that never returns.

**The log kept the scene** (1,005 lines):

```
phase=guest-scanf-bounded ... input=truncated in_len=512 fmt=ok fmt_len=16
   in_head=4646545F464F4E545F4249474E554D424552533C3139350D0A4646545F ...
   fmt_text=[%[A-Z0-9_],%d]
```

閳?that input is the guest's **font/shader definition file**
(`#SEC:MAX_IMAGES:24`, `FFT_FONT_BIGNUMBERS,195`, 閳? and the format is a
**scanset**, `%[A-Z0-9_]`. `in_len=512` means **there is no NUL in those 512
bytes** 閳?newlib's scanset keeps matching across unterminated memory until it
runs into the heap's end 閳?that was the 120 s.

閳?The bounded copy caps the scan at 512 bytes **without changing the answer**
(the token itself is far shorter than the window), which is the same rule the
rest of `guest_strto` follows: **a bound must not change the answer**.

---

### 2.4 The font cache had only 6 slots (faces were dropped silently)

`glyph_vector.cpp` had `kFaceSlots = 6`, while the guest names **14** faces
(`Conduit` 鑴?, `Eurostile` 鑴?, `HelveticaNeueBold`, `LCD`, `minion_pro_italic`,
`myriadp0`) **plus the CJK fallback plus the icon font = 16**.

**A short cache does not fail loudly**: `openFace()` returns `nullptr` and the
text is **silently** drawn with the Conduit fallback 閳?the UI quietly loses the
face the guest asked for. 閳?**now 16.**

### 2.5 The `substituted=` log field was always 1

It compared the **guest's card path** against the **romfs path**, which never
match, so every line claimed a substitution 閳?including the lines where the
guest's own face was opened verbatim. **A field that is always 1 measures
nothing.** 閳?it now compares **file names**; in the q124 log
`face=romfs:/ui/r3_symbols.ttf substituted=0` 閴?
### 2.6 The fifth console crash (19:45): a null pointer in the guest, handed over by the port

The console now gets as far as the front end: the guest's image is mapped
(`dlgate: bias=0x18361f3000`), EGL completes, and the Cloudcell stack is live
(`CC: [1] POST request [https://connect-dev-ss.cloudcell.com:443/time]`).

**The crash** (`crash-000001a77b06589b.txt`)

    handler=0x87d3f19c0   pc=0x1837ed7370   lr=0x87d40de54
    far=0x28   esr=0x92000005   (data abort, translation fault, level 1)

`pc` is inside the guest image (0x18361F3000 + 0x1AE4370) and `far` is exactly
**NULL + 0x28** 閳?the guest dereferenced a null pointer. `lr` is in the host,
and `addr2line` against the matching `.elf` (base = handler 閳?`nm(__libnx_exception_handler)` = 0x87d36f000, lr offset 0x9ee54) says
`http_post(閳?{lambda()#1}` 閳?**`deliverServerTime`** 閳?`operator()`.

So the fault is inside the delivery of the `/time` answer, and the last host
line before it is the port's own probe:

    phase=cc-probe ordinal=370149934272 ... worker unreadable

The `cc-srvtime-body` line that follows every successful body delivery is
**absent**, so the fault is in the header callback.

**Why the port said "unreadable"** 閳?and this is the part that explains every
"the console and the emulator disagree" in the HTTP area:

| | Console | Eden |
|---|---|---|
| guest image bias | 0x18361F3000 | 0x2106880000 |
| guest worker object | 0x562EA7C4C0 | 0x2113D42280 |
| distance above the image | **259 GiB** (0x4E2CC44C0) | 122 MB |

`guestReadable()` only accepted `[bias 閳?4 GiB, bias + 4 GiB)`, so the port
declared a perfectly good guest object unreadable 閳?**and then handed that
pointer to the guest's native `headerCallback` anyway.** On Eden the same
worker is inside the window and the probe prints its vtable.

The host's own addresses are **below** the image on both machines (host
objects 0x87e1147b0 and 0x80e209c0, host stack 0x6d20958940) and the guest's
heap is **above** it, so a symmetric window cannot tell them apart.

**The fix**

1. `guestReadable()`'s window is now **asymmetric**: the lower bound stays at
   4 GiB (it is what keeps the probe out of the host's address space 閳?archive
   20261021-072048-eden-srvtime4) and the upper bound is 512 GiB, which
   covers the guest's heap on the console.
2. Every hand-off of `req->callback` to the guest now goes through
   `ccprobe::guestWorkerAlive()`: the worker must still be readable, or the
   delivery is skipped and the refusal is logged as `cc-worker-dead`.
   Seven call sites: the auth answer, the sync answer, the asset answer, the
   /time body, the /time header, the /time completion and the error callback.

**THE A/B THAT CLOSES THE CHAIN** (same card, same emulator, one key changed)

| Build | `iconfont` | Result |
|---|---|---|
| `aa3e2ed0` | 0 (old behaviour) | **3,000 frames / 305 s** 閳?clean |
| `f118e3b8` | 1 (icon font on) | **hang**: 4 frames, log stops at 1.62 MB |
| `249c9f02` (this build) | 1 (icon font on) | **1,560 PNGs / 305 s** 閳?clean |

閳?the icon font is what exposed the crash, and the worker gate + the
asymmetric window are what fixed it. The shipping configuration (icon font
ON) is the one that is measured clean.

Gate: BUILD 0, INPUTS 0, SYMBOLS 0, tests **39/39**.

---

### 2.7 The splash title overflows the screen 閳?and the port's `renderToTexture` never scaled the glyphs

**This is the "Version 1" / "font size is wrong" family. It reproduces on the
emulator, so it needs no console to investigate.**

#### What is on the screen

The splash's big line is **guest text**, not artwork:

```
jni-utf163  閳?text=Player ID: CCDI123456789 / CCRR123456789      (40 characters)
glyph-face  req=閳?ConduitITCPro-Bold.otf  size=140.0  substituted=0
glyph-vector method=init textLen=40 size=140.0 boundsW=2421.0 boundsH=125.0
glyph-vector method=createTexture boundsW=2421.0 texId=260 texW=4096 texH=128
```

The port measures the string at **2421 px**, and the font's ground truth agrees
with it (`tools/conduit_width_truth.py`: 17,383 font units at upem 1000 閳?**2433.6 px** at size 140; the 0.5 % difference is the ink box vs the advance).
**閳?the port measures correctly.**

Pixel measurement of the rendered frame (`tools/splash_measure.py`, q132
`frame-000120.png`, 1280鑴?20):

```
band y 271..391 (h=121)  x 257..1279  ->  TOUCHES THE RIGHT EDGE (column 1279)
```

The title's ink starts at x=257 and is cut off at the screen edge. 1023 px of
the 2421 px string are visible 閳?**~1398 px of the line are off-screen.**

#### Where the engine's idea and the port's idea disagree

The engine put the line's left edge at 257. A string of width *w* centred on a
1280-px screen starts at `(1280 閳?w)/2`, so the engine believes the line is
**~766 px** wide. The same string measured at **size 42 is 719 px** 閳?and the
guest *also* asks for that size (`glyph-vector 閳?size=42.0 boundsW=719.0`).
The 2421/766 ratio is **3.16**, and 140/42 is **3.33**.

So the engine laid the line out for the *small* variant and the port drew the
*large* one, or something scaled by ~1/3.2 was expected and did not happen.

#### The port's bug

`native-switch/source/jni_compat/classes/glyph_vector.cpp`, `gv_renderToTexture()`.

The guest's own Java is the contract (`reverse/java/sources/com/firemint/
realracing/GlyphVector.java`):

```java
public boolean renderToTexture(int i, int i2, int i3, float f) {
    閳?    float fWidth = (i2 - (this.m_bounds.width() * f)) * 0.5f;
    canvas.translate(fWidth - (rect.left * f),
                     ((f2 - (rect.height() * f)) * 0.5f) - (this.m_bounds.top * f));
    canvas.scale(f, f);                 // <-- the glyphs are scaled by f
    canvas.drawText(this.m_text, 0.0f, 0.0f, this.m_paint);
}
```

The port used `scale` **only** to compute the origin and then rasterised the
glyphs at their full size:

```cpp
const float originX = (w - facade->boundsW * scale) * 0.5f;   // origin used scale
rasterizeLine(face, 閳? state->widthScale, originX, originY, 閳?; // glyphs did NOT
```

閳?**text drawn through that path came out 1/f too big** 閳?exactly the 3.2鑴?disagreement above. Two further divergences from the Java were in the same
function: the port centred by the **ascent** instead of the **ink box**, and it
put the **ink-left** where the Java puts the **pen**.

Worse, **that path had no log line at all** (`renderToTexture` never reached
`guestViewWideLog`), so a wrong answer there was invisible 閳?which is why the
icon-font investigation had to walk the whole chain before landing here.

**Fixed 2026-11-03** (`gv_renderToTexture`): the glyphs are rendered at
`textSize * f`, the ink box is centred horizontally and vertically, and the pen
is placed at `inkLeft + offsetX * f`. A `glyph-rtt` log line now records every
call (`texId, w, h, scale, size, boundsW/H, inkW/H, penX, baselineY, text`), so
the path is observable for the first time.

**MEASURED (q133): the guest NEVER CALLS `renderToTexture`** 閳?0 `glyph-rtt`
lines in a 23.5 MB log, and the same 218/214 `text-quad` lines with the same
33/35 over-wide quads in q132 and q133. **閳?this fix is a latent contract
correction, NOT the cause of the splash overflow, and it did not change a
single pixel on screen.** It is recorded here because it was a real divergence
from the guest's Java, and because the reason it took so long to find is the
one worth keeping: *the path had no log line, so it was invisible.*

**閳?The remaining lead (measured, not guessed)**: the overflow is in the
engine's own matrix, not in the text. The `text-quad` probe records the
vertex data and the resulting NDC:

```
a_Position: v0=(0,1022) 閳?v2=(0,0)                 <- the full-screen quad
a_Position: v0=(1021,472) 閳?v2=(0,0)
  ndc= v0=(1.2168,-1.0000) 閳?v2=(-1.2168,-1.0000)  rect=-138,0,1557,720
```

閳?a quad whose vertices are 0..1021 px wide comes out **1557 px** wide and
**starts 138 px off the left edge** 閳?the guest's own matrix overshoots the
1280-px viewport by 1.525x, symmetrically. Other quads in the same frame map
1:1 (`a_Position 257..731` 閳?`ndc -0.5984..0.1422`), so the engine uses two
different matrices. The next reading is which matrix the guest sets up for the
2D UI pass, and what it derives it from.

#### Ruled out with measurements (so they are not re-derived)

| Candidate | Measurement | Verdict |
|---|---|---|
| The icon font | q123b (`iconfont=0`) and q132 (`iconfont=1`) produce the **identical** `size=140 閳?boundsW=2421.0` | not the cause |
| A wrong font FILE | the romfs copy and the guest's own APK copy of `ConduitITCPro-Bold.otf` are the **same 130,400 bytes, same sha256** (`CABB8BE8閳ヮ泦) | not the cause |
| The screen size | the guest prints `Res base: 1280x720` and `nScreenSize = 1280x720` 閳?the same as the framebuffer | not the cause |
| The device profile | **q61 already measured this**: writing `EXPECTED_SCREEN_*` changed the profile (`changed=2 written=1`) and the font sizes **did not move**; the sizes come from a fixed table (14/28/42/56/70/84/98/140) | not the cause |
| Another face | `tools/face_width_scan.py` measured the string in all 18 staged faces at size 140: the narrowest is 2367 px, none is ~766 | not the cause |

**閳?The device profile's `EXPECTED_SCREEN_WIDTH = 480` / `HEIGHT = 320` are a
red herring for the font size** (q61), even though they are what the game's
`AndroidHigh.plist` really contains. The profile is built by the port's own
settings layer (`settings-profile 閳?base=rr3core:/files/.depot/eds/
AndroidHigh.plist 閳?bytes=6808/6808 changed=1`), and the guest's own dump
confirms it reads `EXPECTED_SCREEN_WIDTH = 480`.

### 2.8 The release archive was stale: `pack-zip.ps1` reused an existing zip

`tools/閳?.build/pack-zip.ps1` had `if (Test-Path $outZip) { 閳?} else { zip }`:
**an existing archive was reused without checking it against the package.** The
2026-11-03 repack shipped an archive that was **1480 bytes** off the package:

```
README-hardware-test.md   zip=27,062   pkg=29,969   (+2,907)
switch/rr3-gfx.conf       zip=3,975    pkg=2,548    (閳?,427)
```

The size gate caught it (`the archive holds 11459500064 bytes but the package
holds 11459501544`), which is how it was found 閳?but the failure came **after**
a whole repack cycle.

**Fixed 2026-11-03**: the archive is now fingerprinted against the package it
was built from (file list + sizes + timestamps, hashed) and a mismatching
archive is **rebuilt** rather than reused; the fingerprint is written only after
a successful build, so an interrupted run leaves none and the next run rebuilds.
`pack-zip.ps1` also takes a `-Stamp` now (its paths were hard-wired to
20261102, which is how a repack could write next to the previous day's
deliverables), and `.build/run-repack.ps1` chains the whole deliverable set in
one go: archive 閳?parts 閳?app zip 閳?join check.

---

## 3. Conclusions that were falsified (recorded so they are not re-derived)

| Old conclusion | Measurement | Why it was wrong |
|---|---|---|
| "The guest lays out a whole English paragraph with the symbol font, so the port draws it 2.048鑴?too big" | The paragraph uses Conduit 1:1; 2,812 text draws per run, zero substitutions | a log window that crossed a request boundary 閳?misattribution |
| "q122's blank dialog was caused by the symbol font" | q122 opened the card's **72,468-byte** file, which is a **different font** | same name, different content |
| "The icons are half the size because upem 2048 vs 1000" | A ratio does not describe a size error; the real cause was the **face being swapped** (different glyphs entirely) | a ratio mistaken for a size error |
| "The splash title is 1455 px wide because the symbol font's advance is 10.4 em at size 140" | The string is drawn with **ConduitITCPro-Bold**; the font's real advance for it is 2433.6 px at size 140 (`conduit_width_truth.py`). 1455 px is the width of a *different* element | a number from another measurement |
| "The splash line is drawn too big because the device profile says EXPECTED_SCREEN 480鑴?20" | **q61 already measured this**: the profile was rewritten (`changed=2 written=1`) and the font sizes did not move. The sizes come from a fixed table | a plausible cause that was already falsified |
| "The splash artwork is scaled too wide" | The overflowing line is **guest text** (`Player ID: CCDI123456789 / CCRR123456789`), measured with a texture id, a bounds width and a pixel band | the artwork was blamed for a text bug |
| "The port's text probe caps the frame rate (a linear scan per draw)" | The scan was real (up to 4096 entries x ~90,000 draws a frame) and is now a hash, but **q137 with the fix did not get faster** (q134 960 / q136 840 / q137 閳?frames per 306 s). The PNG capture was measured too, and it is not the cost either | a plausible cause, measured and falsified |
| "The game got 6x slower" | The October round that showed 23 fps spent most of its 1206 s **in the race**; the November rounds spend it in the **menu**. Different phases, so the numbers are not comparable | two different phases compared as if they were the same |
| "The game runs at 3閳?.5 fps" | That was the **menu** phase. MEASURED 2026-11-04 (q142): the same build, the same card and the same ~1.44 cores of CPU produced **4,680 frames in 409 s = 11.44 fps**, because most of that round was **in the race**. The CPU cores are the same in both phases (1.44閳?.56 in every healthy round), so the phase difference is a difference in **waiting**, not in computing | one phase's rate was quoted as the game's rate |
| "The pursuit fix is verified 閳?the last sample's error was 0.0391 rad" | A **single** sample is not a measurement. MEASURED (q142): over the 141 samples the error ranged from **閳?.05 to +3.03 rad**, and **63 of 141** samples were more than 1 rad off. The good sample was the tail of a series that had been oscillating | one sample read as the distribution |
| "The port's own probes cost the frame rate (glyph-face / map-app)" | The volume is real (33,643 + 31,315 lines = **31 %** of a 45 MB log, one `fflush` each) but **no A/B has been run** on the log-volume cut yet, and the port's probes were **already excluded** by two measured A/Bs (PNG capture, glyph-texture hash) | a plausible cause, not yet a measurement 閳?stated as a suspicion, not a result |

---

### 2.10 The look-ahead point moved to the OTHER SIDE of the car, because the direction was re-decided every frame

**Measured 2026-11-04 (q142, archive `20261104-145617-eden-rr3-q142-corners`).**
This is the first round in which the game ran a **real race for thousands of
frames**, so the pursuit could finally be measured instead of inferred.

**The race started on its own.** MEASURED: the port's own red-glove follower
pressed the race button 閳?
```
phase=ui-press 閳?kind=orange x=1105 y=695 area=8180 w=326 h=45   (frame 420)
```

閳?which is the button the guest scissors every frame as
`glScissor x=994 y=667 w=187 h=53`. **閳?The race-start path was never the
touch script.** (The script's own frame-450 tap was still on the card in that
round, which is why the earlier rounds appeared to start "by accident".)

**What the pursuit did over the race** (141 samples, frames 570..4770):

| Measure | Value |
|---|---|
| frames of race | 4,200 |
| distance covered | 91,810 spline units = **5.08 %** of a lap (the lap is 1,806,336) |
| pursuit error `perr` | **閳?.05 閳?+3.03 rad** (63 of 141 samples worse than 1 rad) |
| lateral residual `lres` | 閳?**2.00 m** 閳?the car was ON the line |
| distance to the look-ahead point | 16閳?3 m |
| best / worst | `best=3.98`, `stalls=6`, `flips=3` |

**閳?The car was on the line and the target was 20 m away, and the error was
still 180鎺?** A car 2 m from the line with a target 20 m ahead cannot have a
180鎺?error: the angle is bounded by `atan(2/20) 閳?6鎺砢. **閳?The only way to get
180鎺?is that the car's own direction of travel had reversed.**

**And the reason is in the source.** `raceLineTarget()` decided which side of
the line to take the look-ahead point from **on every single frame**, using
the car's instantaneous heading:

```cpp
int step = 1;
if (headingX != 0.0 || headingY != 0.0) {
    ...
    if (backward > forward) { step = -1; }   // <- re-decided EVERY frame
}
```

閳?the closed loop, all of it visible in q142's samples:

1. the car is nudged and its direction of travel reverses for a moment;
2. `step` flips, so **the look-ahead point jumps to the other side of the
   car**;
3. the error the controller sees is now the sum of two flips (the heading's
   and the target's) 閳?the samples go `+0.44 閳?閳?.05 閳?+2.99 閳?閳?.73 rad`
   from one 30-frame sample to the next;
4. the controller saturates the steering (`steer = 鍗?.0`, full lock) and the
   throttle is on;
5. the car swings past the target, **drives backwards** 閳?q142: it LOST
   6,581 units of progress between frames 2010 and 2040 閳?which reverses the
   heading, which repeats step 1.

**閳?The track does not change direction while the car drives on it, so the
decision belongs to the RACE, not to the frame.**

**Fixed (this round), in three parts:**

1. **The direction is locked.** `raceLineTarget()` takes the direction as an
   in/out argument: 0 means "not decided yet", and a non-zero value is held
   for the whole race. The caller owns the lock, so the function stays free
   of hidden state and the host self-test can exercise it directly.
2. **The one decision is made from a WINDOWED motion vector** 閳?the car's
   displacement over the whole 48-sample position ring 閳?not from the
   instantaneous heading. A single-frame wobble cannot reverse it. The lock
   is reset when the track changes (`splineGeneration`).
3. **The throttle is let go when the error is more than ~86鎺?** A car that is
   spun or facing back down the track has to turn around, and full throttle at
   full lock turns a turn-around into a spin. The brake stays off, because the
   guest reverses only when the brake is held **and** the throttle is let go 閳?   and a car that reverses here is the loop above.

**Unit test** (`tests/host/race_line_selftest.cpp`, 22 checks, all ok): three
new ones prove the lock 閳?*the direction is decided and reported back*, *the
lock is not changed by a reversed heading*, and *a locked race keeps the
target on the same side of the car*.

**閳?MEASURED, in the next round (q143, the same build with the census off):**

| Measure | q142 (before) | q143 (after) |
|---|---|---|
| samples with the target behind the car (\|perr\| > 1 rad) | **63 of 141 = 45 %** | **21 of 160 = 13 %** |
| distance covered | 91,810 units = **5.08 %** of a lap | 156,244 units = **8.65 %** |
| frames of race | 4,200 | **4,770** |
| stalls | 6 | 4 |

閳?**The lock works**: the look-ahead point stopped jumping to the other side
of the car, and the car drove 70 % further around the lap. **And it is not
enough**: the car still does not finish a lap.

**閳?AND THE NEXT BOTTLENECK IS NOW VISIBLE, and it is not the pursuit.**
MEASURED (q143): the car reached its best at **frame ~1,830** (161,757 units
= 8.95 %) and then **stopped for good**. From frame ~2,700 to the end of the
round (2,700 frames) the guest's own **spline node index stood at 319** and
the distance moved by **10 units per 30 frames** 閳?about 1.3 mm a frame, with
the throttle on and the pursuit's error small and steady. **The car is pinned
against a barrier**, and the port's recovery (which fires 4 times in the whole
round) does not free it.

閳?The pursuit's error is now good enough (13 % of samples off, and the car is
2 m from the line), so the next thing to fix is the **stuck car**: the
recovery needs an EXIT rather than a reference-point reset, and the stall
detector has to notice a car that is pinned while the pursuit keeps asking it
to turn.

**閳?FIXED AND MEASURED (q145, the next build).** The discriminator is the
car's own **POSITION**, not the progress meter: the progress metric has a
one-metre granularity, so a car crawling at less than a metre a second and a
car pressed against a barrier look exactly the same to it. A crawling car's
position changes; a pinned car's does not. So the test is *"the world
position has not moved by a metre for 1,200 frames"*, and it also requires
that the car has **already made progress in this race** 閳?otherwise the start
sequence's hold at the grid is a pinned car too. The recovery then fires at
most once per 1,200 frames, so it cannot become a recovery loop.

| Measure | q143 (pinned) | q145 (fixed) |
|---|---|---|
| frames of race | 4,770 | **5,760** |
| distance covered | 8.65 % of a lap | **10.35 %** |
| recoveries fired | 4 | **10** |
| frames in the round | 5,410 | **6,240** |

閳?**The car is no longer pinned.** The progress curve used to flat-line at
92,871 for 2,700 frames; it now oscillates and climbs
(93,872 閳?130,177 閳?177,324 閳?162,471 閳?186,921), i.e. the car gets free and
drives on.

**閳?BUT THE LAP COUNTER IS STILL 閳?, AND NOW THE REASON IS CLEAR.** The car
is at 10.35 % of a lap and spends **41.5 % of the race in a recovery** 閳?the
brake was held in **80 of 193 samples** and the recovery fired **10 times**.
At the rate it makes progress when it is NOT stuck (178 units a frame) a lap
is ~10,000 frames; at the rate it actually manages it is ~56,000 frames.
**閳?The next lever is not the pursuit
any more, it is the quality of the line following** 閳?the look-ahead distance
(20 m), the steering gain, and how much of the track the car can actually
hold. The car is on the line to within 2 m, but it is still hitting the
barriers.

### 2.11 The port's own log was 31 % repetitive, and the deduplication tables were too small

**Measured 2026-11-04 (q142).** The guest-view log was 45.2 MB / 205,983 lines
in 409 s 閳?**504 lines a second**, each one an `fprintf` plus an `fflush` on
the emulated card (the log writer does not `fsync`; that was moved off the
card in an earlier round). The volume is not the game's: it is the port's own
probes.

| Phase | Lines | Share |
|---|---|---|
| `glyph-face` | 33,643 | 16 % |
| `map-app` | 31,315 | 15 % |
| `jni-void` + `cc-dispatch` + `jni-utf163` | 50,878 | 25 % |

**Both of the big two were the same line repeated**, and both dedup tables
were too small for the number of distinct keys:

* `glyph-face` kept **8** (face, size) pairs. The guest names **7 faces at
  dozens of sizes each**, so the table thrashed and the dedup never fired:
  16,823 of the 33,643 lines were the same CJK bootstrap face at some size.
* `map-app` had **no** dedup at all: the guest resolves the same paths over
  and over.

**Fixed**: the `glyph-face` table is now 4096 slots keyed by a 64-bit hash of
the (face, size) pair, and `map-app` gets a 2048-slot hash set of the paths
already reported. The information is kept (every distinct pair and path is
still logged once); the repetition is gone.

**閳?What this has NOT yet proved**: that the log volume was costing frame
rate. The port's probes have already been excluded twice by measurement (the
PNG capture, the glyph-texture hash), and the log writer does not `fsync`. The
honest statement is that this is a **large, cheap, safe reduction of the
port's own overhead**, and its effect on the frame rate is **not yet
measured**.

### 2.12 The frame rate is a PHASE measurement, and the CPU is the same in both phases

**Measured 2026-11-04, over every archived round of 2026-11-03/04** (one
instrument: `run-summary.txt` + `eden-cpu-series.csv`, so every round is read
the same way):

| Round | Wall | Frames | fps | CPU cores | ms CPU/frame | Log |
|---|---|---|---|---|---|---|
| q132 | 306 s | 1,560 | 5.10 | 1.47 | 276 | 49.1 MB |
| q133 | 306 s | 720 | 2.35 | 1.50 | 613 | 47.3 MB |
| q134 | 306 s | 960 | 3.14 | 1.47 | 450 | 51.8 MB |
| q136 | 307 s | 840 | 2.74 | 1.49 | 523 | 51.9 MB |
| q137 | 306 s | 1,080 | 3.53 | 1.54 | 419 | 52.8 MB |
| q138 | 612 s | 2,760 | 4.51 | 1.44 | 314 | 130.3 MB |
| q140 | 610 s | 2,640 | 4.33 | 1.39 | 316 | 124.9 MB |
| q141 | 606 s | 2,280 | 3.76 | 1.56 | 407 | 114.3 MB |
| **q142** | **409 s** | **4,680** | **11.44** | **1.44** | **122** | **43.1 MB** |

**閳?Every healthy round uses 1.39閳?.56 cores of CPU, and the frame rate
varies 4.9鑴?across the same builds.** Since the CPU is flat, the extra time
per frame is **waiting**, not computing. And q142 閳?the one round that spent
most of its time **in a race** 閳?is 3鑴?faster than the menu rounds with a
**smaller** log (43.1 MB vs 51.8 MB).

**閳?Two conclusions, one of them a correction:**

* the black screen's "3閳?.5 fps" is the **menu** phase; the game in a race
  does 11.4 fps on Eden;
* **any frame-rate comparison has to name its phase.** The October 23 fps and
  the November 3.9 fps were the same mistake twice.

**閳?The next measurement is a paired A/B on the one switch that was never
tried**: the guest-thread census, which sweeps and samples the guest's threads
every 4 s and has a kill switch (`census=off` in
`sdmc:/switch/rr3-census.conf`) that **has never been run**. The census
A/B is running with the pursuit fix in the same build, as two rounds that
differ in that file and in nothing else.

**閳?MEASURED (the pair is in: q143 census=off, q144 census=on 閳?the same
build `330cd54d`, the same card, the same scripts, 405 s each):**

| | census=off | census=on | difference |
|---|---|---|---|
| frames | 5,410 | 5,481 | **+1.3 %** |
| log bytes | 34,085,625 | 35,856,215 | +5.2 % |
| CPU cores | 1.299 | 1.416 | **+9.0 %** |
| CPU seconds | 513.3 | 559.5 | +9.0 % |

**閳?THE CENSUS IS NOT THE FRAME-RATE LEVER.** +1.3 % of frames is inside the
noise, and it does not perturb the driving either (the share of samples with
the look-ahead point behind the car was 13 % with the census off and 14 %
with it on). What it does cost is **~9 % of the CPU** and ~5 % of the log 閳?worth switching off for the console, not worth calling a fix.

**閳?AND THE PNG CAPTURE IS EXCLUDED A THIRD TIME, AND CLEANLY.** The probe
conf says `pngfrom=1300`, and q143's race started at frame 630 閳?so the
**menu** phase, the slow phase, captured **no PNG at all**, and the menu
still ran at 4.8 fps.

**閳?THE PHASE SPLIT, measured from the two new rounds** (the race starts at
the frame the guest reports the RaceMetrics object):

| Phase | Frame rate on Eden |
|---|---|
| menu (the front end) | **4.8 fps** |
| race | **15閳?7 fps** |

閳?**閳?The next instrument is a per-frame HOST TIMESTAMP**, because the frame
rate is now known to be phase-dependent while the CPU is flat, and nothing
in the logs says *what* the frame is waiting for. The three candidates that
remain are the guest's own 2D UI work (1,200 controls in the tree, 82 face
opens a second, 76 asset resolutions a second), the port's per-frame control
walk, and the host's own present path.

**閳?閳?AND THE INSTRUMENT ANSWERED IT (q146).** The port's per-frame census
line now carries the frame's three costs 閳?`tt` (the whole frame), `tr` (the
guest's render call), `tp` (the port's own work) and `ts` (the present,
`eglSwapBuffers`) 閳?on the **existing** line, so the instrument costs no
extra log writes and cannot change the thing it measures.

| | menu phase (630 frames) | race phase (6,278 frames) |
|---|---|---|
| the whole frame | mean 546 ms, **median 107 ms** | mean 43 ms, **median 29 ms** |
| of which: the guest's render | **99.0 %** | **90.2 %** |
| of which: **the port's own work** | **0.1 %** (median 1 ms) | **1.0 %** (median 0 ms) |
| of which: the present | 0.9 % | 8.8 % |
| implied frame rate (median) | **9.3 fps** | **34.5 fps** |

**閳?THE PORT IS NOT WHAT MAKES THE MENU SLOW.** Its own per-frame work is
0.6 ms out of a 546 ms frame. And the frame time is not spread out: **37 of
1,767 frames took more than a second, and those 37 frames are 69 % of the
run's frame time** (271.3 s of 395.9 s). The longest was 49.9 s 閳?and it
holds 502 string-to-number conversions, 49 path resolutions and 15 stats:
**the guest loading and parsing assets inside its own render call**. The
port's own work in that frame was **1 ms**.

**閳?AND IT IS NOT THE PORT'S FILESYSTEM LAYER EITHER**: the bulk-read path
served the 4.2 MB base asset list in **10 ms** (421 MB/s), and the whole
run's bulk reads were 5 calls and **25 ms**.

**閳?閳?SO THE MENU'S SLOWNESS ON EDEN IS THE GUEST'S OWN ARM64 CODE BEING
EMULATED.** Both the guest *and* the port's Mesa are ARM64 binaries, so on
Eden both of them run through an x86 emulator; on a console they are native.
**閳?Eden's 4.8 fps is a statement about Eden, not a forecast of the console.**
The console's black screen is therefore much more likely to be the **boot
phase** 閳?which the port does control 閳?than the frame rate. The boot
phase's own cost is already measured: the asset-list rewrite is 0 bytes
written and 2,843 ms, and what is left is reading 1235 lists and 386 cached
files on *every* boot, which a cache key could skip entirely.

**閳?閳?AND THE INSTRUMENT IS WHAT THE CONSOLE NEEDS.** With `tt/tr/ts/tp` in
the console's own log, the console's black screen becomes a DIRECTLY
answerable question: is the long frame the guest's own work or the port's?
Eden could not answer that, because Eden's guest is emulated and the
console's is not.

### 2.13 The track's spline holds a RACING LINE, and the port is following the wrong one

**Measured 2026-11-04 (Spa, from the port's own `spline-open` line):**

```
phase=spline-open 閳?chunks=3
  | centre_spline nodes=441 loop=112270.0 spanX=27466 spanY=28797
  | start_spline   nodes=882 loop=112030.5 spanX=27439 spanY=28797
  | ai_spline      nodes=882 loop=111197.5 spanX=27299 spanY=28921
```

**閳?The file holds THREE lines, and the port follows the wrong one.**
`centre_spline` is the geometric middle of the track. `ai_spline` is the line
the AI cars drive 閳?the **racing line** 閳?and it is **67.0 m shorter a lap**
(7,016.9 m 閳?6,949.8 m), because it cuts the corners.

**How far apart are they** (`tools/spline_chunks.py`, the same container
format the port decodes):

| | metres |
|---|---|
| median | **2.92 m** |
| p90 | **4.62 m** |
| max | **8.25 m** |

**閳?And the car is on the CENTRE line, not the racing line.** The port's own
`lres` (the lateral residual to the line it is following) is **閳?2.01 m** in
every sample of q145 閳?so the car is on the centre line, and the centre line
is 2閳? m from the racing line. A car following the centre line drives on the
**outside** of every corner.

**閳?That is a candidate explanation for the ten barrier hits a race** 閳?and
the car spends **41.5 %** of the race in a recovery (the brake held in 80 of
193 samples). But it is a **hypothesis**, and it was measured wrong once
already: a first attempt to re-derive the transform in Python gave a residual
of **19.22 m** where the port's own fit gives **閳?2.01 m**, so that
analysis's numbers were void and were thrown away rather than reported.

**閳?So the port now MEASURES it instead of arguing about it.** Two
instruments, both pure instrumentation, no change to the driving:

* **`rres`** 閳?the car's distance from the `ai_spline` chunk, in the same
  frame and with the same transform as the line the car IS following
  (`raceLineDistanceToChunk()` in `source/race_line.cpp`). If `rres` sits at
  2閳? m while the car is running, it is on the wrong line and switching the
  chunk is the fix. If `rres` is near zero, it is already on the racing line
  and the barrier hits have some other cause.
* **the frame's three costs** 閳?`tt` (the whole frame), `tr` (the guest's
  render call), `tp` (the port's own work) and `ts` (the present,
  `eglSwapBuffers`), on the existing per-frame census line, so the
  instrument costs no extra log writes.

**閳?MEASURED (q146, the port's own `rres`):**

```
frame=5640  line=1  lres=1.97  rres=10.50
frame=5670  line=1  lres=1.97  rres= 9.81
frame=5700  line=1  lres=1.97  rres= 9.17
frame=5730  line=1  lres=1.97  rres=11.38
```

閳?**The car was 1.97 m from the centre line and 9閳?1 m from the racing
line.** It was on the wrong line, and the distance is bigger than the
centre閳敂acing deviation measured in the stored frame (2.92 m median),
because the car's path also contains its reversals and its excursions off
the line, so its *instantaneous* distance from the centre line is larger
than the fit's mean residual. **閳?The switch is worth making.**

**閳?THE SWITCHING IS NOT A ONE-LINE CHANGE, and the reason is the fit.** The
fit aligns the centre line onto the car's path, so the moment the car drives
the racing line the fit would follow it there and **pull the racing line
with it** 閳?the two would swap places and the car would drive the centre
line again, offset by up to 8 m. The transform is a property of the TRACK,
not of where the car is, so:

* the **fit** keeps using `centre_spline` 閳?it is the reference that says
  where the track IS;
* the **target** moves to `ai_spline` when the file has one;
* the **transform is LOCKED** once the fit settles (the same variant and an
  offset that moved less than a metre), and released when the track changes.

**閳?MEASURED (q147, with the switch on):** `rres` went from 9閳?1 m to
**0.32 m** 閳?the car really was on the racing line 閳?and the time spent
reversing fell from **41.5 % to 13.7 %** of the race (three times fewer
barrier hits). **BUT the net lap progress went from 10.35 % to 5.14 %**,
because the pursuit's error became a constant **0.7 rad (40鎺?**: a 20 m
look-ahead overshoots the racing line's sharper apexes, so the car crabbed
along the line instead of driving it.

**閳?閳?SO THE SWITCH IS REVERTED for now, and the reason is NOT that the
racing line is wrong.** It is that the look-ahead has to be tuned for the
racing line before the switch is worth having 閳?and that tuning is the
AUTOPILOT's problem, which is a different problem (鎼?.14). The `rres`
instrument stays, so the autopilot's line quality is measurable from now on.

### 2.14 THE AUTOPILOT AND THE PORT ARE TWO DIFFERENT QUESTIONS

**This is the most important correction of the round, and it came from the
user, not from the code.**

Every round so far ran with **`autopilot = 1`** in the card's
`rr3-gamepad.txt`, which means:

```
auto   the port's own loop owns the throttle, the brake and the steering
       axis -- the human's inputs are OVERWRITTEN before they reach the
       guest
assist the human owns every control they are touching, and the loop fills
       in only the ones they are leaving alone
manual the port does not touch the car at all
```

**閳?閳?SO EVERY MEASUREMENT OF "THE LAP COUNTER" SO FAR HAS BEEN A
MEASUREMENT OF THE AUTOPILOT'S DRIVING.** The car could not complete a lap
because the port's own pure-pursuit controller cannot drive a lap 閳?which is
a quality problem in ONE optional feature, and says nothing about whether
the port is PLAYABLE. The two were being measured as if they were one thing.

**閳?AND THE HUMAN PATH HAS NEVER BEEN PROVEN TO MOVE THE CAR AT ALL.** The
port has the mapping (`rr3-gamepad.txt`: 22 bindings, the guest's own button
and axis ordinals) and the scripted pad (`rr3-pad.txt`, the timeline that
injects `lx=`, `rt=`, `b=` at given frames), and the shipped pad script
holds the accelerator from frame 600 閳?but with `autopilot = 1` the guest's
steering axis was overwritten by the loop every single frame. **Nobody ever
checked whether the human's stick reaches the car.**

**閳?閳?SO THE MEASUREMENT IS NOW THE HUMAN ONE**, and it is three separate
observations in one round (`autopilot = 0`, the card's pad script becomes a
weave that holds the accelerator and alternates the steering axis):

| # | Question | Instrument |
|---|---|---|
| 1 | does the human's input reach the guest at all? | the port's `gamepad-state` line: `lx` (what was asked for) against `guest_lx` (what the guest got) |
| 2 | does the human's throttle reach the car? | the guest's own car speed rising while BTN_A is held |
| 3 | does the human's steering reach the car? | the car's path curving when `lx` changes |

**閳?閳?AND IF THEY DO, THE SHIPPED DEFAULT CHANGES.** A game port in which
the port drives the car and ignores the human is not a playable port, so
`autopilot = 0` (the human drives) is the shipping default and `auto` is the
opt-in attract mode 閳?**but only after the human path is measured**, because
shipping `manual` on an unproven input path would make the console
unplayable in a different way.

閳?The new files: `native-switch/card/rr3-pad-manual.txt` (the weave),
`.build/deploy-manual-control.ps1` (the card switch, with a backup so it can
be undone) and `.build/run-manual-round.ps1` (the gate, the switch and the
round, in that order).

**閳?閳?AND THE CODE SAYS THE SAME THING, IN THREE PLACES.** The port has TWO
input paths, and the split was not where anyone would guess:

```cpp
if (scriptDrives) {
    // THE SCRIPT DRIVES THE GUEST.  The physical pad is ignored ONLY
    // while nobody is using it.
    ...
} else {
    // THE PHYSICAL CONTROLLER, THROUGH THE MAPPING.
    // libnx -> canonical inputs -> the mapping on the card -> the guest
    ...
}
```

**THE THREE DEFECTS, ALL FOUND IN THE SAME PLACE:**

1. **`autopilot` governed only the PHYSICAL path.** The script path was
   overridden by the closed loop no matter what the setting said:

   ```cpp
   if (driving) {
       scripted.leftX = drive.steer;                 // the script's own axis
       if (drive.throttle) scripted.buttons |= (1u << kBtnA);
       if (drive.brake)    scripted.buttons |= (1u << kBtnX);
   }
   ```

   閳?**With `autopilot = 0` the port still wrote its own steering into the
   script's axis and forced its own throttle.** The setting was a switch that
   did not switch anything on the path the experiments actually used.

2. **THE SHIPPED PACKAGE SHIPS THE EXPERIMENT SCRIPT, AND IT BLOCKED THE
   PLAYER.** `rr3-pad.txt` is in the release tree, and while a script is
   active the physical controller is ignored *entirely*. 閳?**On a console
   with the shipped package, the player's own controller was dead.** The
   script owned every button and every axis.

3. **THE SCRIPTED PATH HAD NO INSTRUMENT.** `logGamepadState()` 閳?the line
   that reports what was asked for against what the guest got 閳?was only
   called on the physical path. 閳?A round whose script drove the guest had
   **no instrument at all**, which is exactly why "did the human's input
   reach the car?" could not be answered.

**閳?ALL THREE ARE FIXED:**

* the `autopilot` mode now governs **both** paths: `auto` the loop owns the
  car, `assist` the human wins on every control they are actually using,
  `manual` the port does not touch the car at all;
* **the script yields to the human**: it drives only while nobody is using a
  physical controller 閳?a stick off its deadzone, a trigger pulled, a button
  held. Inside an emulator there is no controller, so every experiment keeps
  working exactly as before; on a console the player's stick takes over the
  moment it moves;
* the scripted path has **its own instrument** (`scripted-state`): what the
  script asked for, what the guest got, whether the closed loop overrode the
  steering, and whether a physical controller took over.

**閳?閳?AND MEASURED (q149, the card at `autopilot = 0`, the weave script
holding the accelerator and alternating the steering axis):**

```
f= 300 mode=0 lx_script=0.000 lx_guest=0.000 btn=0x0000 loop_steered=0 phys=0
f= 600 mode=0 lx_script=0.000 lx_guest=0.000 btn=0x0001 loop_steered=0 phys=0
f= 900 mode=0 lx_script=0.500 lx_guest=0.500 btn=0x0001 loop_steered=0 phys=0
...                                     (24 consecutive samples, all the same)
f=7200 mode=0 lx_script=0.000 lx_guest=0.000 btn=0x0001 loop_steered=0 phys=0
```

閳?**In every one of the 24 samples the axis the script asked for is the axis
the guest got, the accelerator is the accelerator, and the closed loop did
NOT overwrite either.** Under the old code that value was the autopilot's
steering and nothing in the log said so.

**閳?閳?AND THE CAR ANSWERED.** The guest's own distance and speed, with the
human's input as the only source of control:

```
f=750  total=   632  speed= 1750   (the accelerator took effect)
f=780  total=  9116  speed= 5840
f=960  total= 20910  speed= 5879
f=1290 total= 58924  speed= 6464
```

and the step between samples **alternates between ~1.5 m and ~23閳?3 m** 閳?the
car is accelerating on the straights and scrubbing on the turns, i.e. the
**steering axis is reaching the car and turning it**.

閳?**閳?THE PORT IS PLAYABLE. The lap counter's 閳? was the AUTOPILOT's
quality problem, and the autopilot is an attract mode, not the game.**

**閳?閳?SO THE SHIPPING DEFAULT CHANGES.** The release tree now ships
`autopilot = 0` (the player owns the car) and a `rr3-pad.txt` with **no
events** 閳?the console's file must not hold the accelerator, because a held
accelerator takes the throttle away from the player again. The experiment
scripts (`rr3-pad-manual.txt`, the weave, and `rr3-pad-autopilot.txt`, the
confirm-then-throttle one) stay in the repository and are NOT in the
packager's list.

**閳?AND THE SHIPPED DEFAULT IS ONLY HONEST ONCE THE PATH IS MEASURED**,
which is what q149 did.

---

### 2.9 "laps = -1" is not a counter: the look-ahead point was BEHIND the car

**This is the biggest functional finding of the round, and it is measured.**

### What the counter actually says

The guest's own `RuleSet_RaceMetrics` object reports the lap counter, and the
port reads it. MEASURED in the best archived round (q11, 1206 s, 27,720
frames):

```
phase=race-metrics 閳?ok=1 lapsOk=1 lapsWhy=none 閳?laps=-1 topspeed=7742
```

閳?**the guest itself reports `laps = -1`, at 77 m/s (279 km/h).** The port is
not miscounting; the car never crosses the line.

**THE SCALE IS CALIBRATED** from three rounds that agree exactly: one lap is
**1,806,336 spline units** (`lapd=` is the same in q8, q10 and q11). The car's
best distance ever was **208,864 units = 11.6 % of a lap** (q11); most rounds
stopped at **125,841 units = 7.0 %**.

**閳?The real symptom is "the car drives 7-12 % of a lap and then stops", not
"the counter is wrong".** A census of all 153 archived rounds
(`tools/lap_census.py`) found **no round that ever reported a completed lap**.

### Why the car stops: the pursuit was aiming BACKWARDS

The port's pure-pursuit controller aims at a look-ahead point on the fitted
racing line (`raceLineTarget`). The engine's own error 閳?the signed angle
from the car's heading to that point 閳?is logged per sample. MEASURED over
the archived rounds (`tools/pursuit_convergence.py`):

| round | pursuit ON | target BEHIND the car (error 閳?180鎺? |
|---|---|---|
| q119 | 210 | **210 (100 %)** |
| q121 | 113 | 71 (62.8 %) |
| q116 | 133 | 21 (15.8 %) |
| q115 | 4 | 3 (75 %) |

閳?**the look-ahead point was behind the car, so the controller steered the
wrong way, the car left the track at the first corner, and the recovery
deadlock (no progress 閳?reverse 閳?no heading 閳?no pursuit) took over.**

**WHY THE TARGET WAS BEHIND: the residual cannot tell a curve from its mirror
image.** The fit searches 8 axis variants 鑴?a scale grid and keeps the
smallest residual; over the 48 metres of the car's own path, a curve and its
reflection agree to within centimetres, so the MIRROR can win. And the fit
says nothing about the DIRECTION, because a closed loop traversed backwards
has the same shape. The fitted variant also **changed mid-run** (q121 saw six
different values in one round), and every change moved the look-ahead point
to the mirror image: a full-lock steering kick in the wrong direction.

閳?Two defects, both fixed:

1. **The look-ahead direction** 閳?`raceLineTarget()` walked the spline's node
   order, which does not necessarily run the way the car drives. It now takes
   the car's heading and walks the way the car is going. The unit test
   (`tests/host/race_line_selftest.cpp`) proves it: the same call with the
   opposite heading puts the target on the opposite side of the car.
2. **The variant** 閳?the fit now applies a **handedness test**: the car's own
   path is part of the line, so the line bends the way the car bends, and a
   mirror bends the other way. The mirrored candidates are dropped. If the
   test rejects everything, the unfiltered winner is used 閳?the line is then
   exactly as good as it was before, and no worse.

**閳?The next measurement is the one that decides it**: the pursuit's error
should sit near zero instead of at 180鎺? and the car's distance should pass
12 % of a lap.

### A measurement that was WRONG and is recorded so it is not repeated

A first version of the convergence analysis compared the MAGNITUDE of the
error and concluded "the steering makes it worse" 閳?and that conclusion was
an artefact of the **angle wrapping at 鍗よ熀**. The wrap-aware fit
(`tools/pursuit_slope.py`) gives `d(error) = 閳?.340 鑴?steer` (R铏?= 0.166) for
the same data: the sign was RIGHT all along. The wrap is why the raw
comparison said the opposite.

### What blocks the measurement: the race never starts

MEASURED (q135, 611 s, 2400 frames): the game goes splash 閳?menu 閳?race
intro cinematic 閳?**"select car"** 閳?black 閳?back to the menu. The race
metrics object is never found, so there is no race to count laps in.

**THE COORDINATE WAS NEVER WRONG.** MEASURED (q138): the guest scissors the
race button every frame as `glScissor x=994 y=667 w=187 h=53`, so the orange
button is at (994..1181, 667..720), centre about (1087, 693). The script's
coordinate (1114, 698) is inside it, and the tap was delivered and **accepted**
by the guest (`touch-inject 閳?guest{gx=1114 gy=698 down=1}`).

**THE FRAME WAS WRONG, and that is the whole story.** The taps are frame
indexed and the race button's tap sits at script frame **5500**; the menu
phase runs at about **3閳?.5 fps**, so a 600 s round only reaches frame ~2700
and the script's last entry (frame 13440) needs about **80 minutes**. The tap
that starts the race therefore never fired.

閳?Fixed by putting the tap where the button is actually up. The screen
timeline (the `ui-ctl` lines) shows the game **cycling** through the
car-select screen 閳?360..660, 780..1080, 1380..1470, 1890..2160, 2340..2580 閳?with gaps where no screen is up at all, and a tap in a gap does nothing. The
shipped script has **one** tap, at frame 450: MEASURED (q138) the race starts on
its own at about frame 510, so a later tap would land in the race screen and
press whatever is there.

**閳?The taps that land DURING a race are not harmless.** The round with the
taps spread over the whole run (q139) stopped at 600 frames, while the same
build with one tap (q138, 2760 frames) and the same taps without the pursuit
fix (q140, 2640 frames) both ran to the end.

**閳?AND THE RACE DID START, ONCE, FOR THE FIRST TIME** (q138, frame 510):

```
phase=race-state 閳?gm_ok=1 metrics=1
    cls=27RuleSetModifier_RaceMetrics vptr_ok=1 mres=0x3f mfail=none
    laps=4294967295 lapd=1314816 snode=433 thr=1
```

閳?the guest's own RaceMetrics object was found and its members resolved, for
the first time in any archived round, and the throttle was on. **But that
sample has `line=0 lres=0 perr=0 pur=0 drive=0`** 閳?the line is not fitted
yet and the pursuit has not taken over. **閳?The pursuit fix is unit-tested but
NOT yet measured in a race.** That is the next measurement, and it needs a
round where the race runs for more than a few hundred frames.

**閳?THE PRINCIPLED WAY, still open**: the port can press a control by the id
the guest itself gives it (`rr3-ui.txt`, no frame budget). The race button's
id has not been read out yet, because **the `ui-ctl` log line is truncated** 閳?it carries 1193 controls and only 44 fit, so the button was never in the log.

---

## 4. Still open / not started (in priority order)

### 4.1 P0 閳?Verify the crash fixes on the console (needs the user)

**The console has been sent five logs so far and every one of them found a
crash** (鎼?.1閳ユ拃?.6). The newest build has all five fixes in it; it has been
run on the emulator (q132, gate 39/39) but **not on the console**.

**Install the newest NRO and boot.** The build output is
`native-switch/rr3-native-rehost.nro`; the hash of the build that went to the
emulator card was `249c9f02閳ヮ泦. **Keep the `.elf` of every NRO you send to the
console** 閳?the crash reports only resolve against the exact build.

Please send back:

1. `sdmc:/switch/rr3-native-rehost.guest-view.log`
2. **`sdmc:/switch/rr3-native-rehost.crash-early.txt`** 閳?the early-crash
   register dump (it is what found crash #5)
3. the **newest** `sdmc:/atmosphere/crash_reports/*.log`, if one was written
4. what was on screen and roughly after how many seconds it closed
5. how it was launched (Album applet / holding R on a game / a forwarder) 閳?   that decides the heap size

**How to read the result**

| Last log line | Meaning |
|---|---|
| `cc-worker-dead` | the guest had already released the worker; the delivery was dropped instead of faulting 閳?the fix worked |
| `cc-srvtime: header delivered, completed with status 200` | the /time answer landed; the guest is past the 19:45 crash |
| `view-egl-surface-ok` 閳?`context-ok` 閳?`current-ok` | the EGL sequence is fine (it has been fine since crash #4) |
| anything else | the `crash-early.txt` dump plus `addr2line` against the matching `.elf` names the function directly |

**The recipe that works** (it is how crash #5 was located):

```bash
B=.tools/devkitPro/msys64/opt/devkitpro/devkitA64/bin
# base = handler - (nm address of __libnx_exception_handler); offset = pc - base
$B/aarch64-none-elf-nm -C native-switch/rr3-native-rehost.elf | grep " __libnx_exception_handler"
$B/aarch64-none-elf-addr2line -f -C -i -e native-switch/rr3-native-rehost.elf 0x<offset>
```

> The earlier console logs ended at
> `phase=guest-frame-selftest verdict=SELFTEST_PASS`, and `teardown-repair.log`
> ended at `verdict=TEARDOWN_REPAIR_PASS` 閳?the startup self-tests themselves
> passed every time. The crashes were always **after** the self-tests.

### 4.2 P1 閳?The splash's "Version 1" is clipped off the right edge

**Re-characterised on 2026-11-03 閳?the full chain is in 鎼?.7.** The line that
overflows is **guest text**, not artwork:

```
"Player ID: CCDI123456789 / CCRR123456789"   (40 characters, Conduit Bold, size 140)
```

閳?the port measures it at 2421 px (ground truth 2433.6 px 閳?the port is right),
the engine puts its left edge at 257, and the 1280-px screen cuts it at the
right edge with ~1398 px of the line off-screen.

The **"Version 1" wordmark itself** is still not in any `text=` line and not in
the port's source, so *that* string does come out of the splash artwork 閳?but
the artwork is not the cause of the overflow: the neighbouring guest text
overflows in exactly the same way, and it is the guest text that was measured.

**What was fixed**: the port's `renderToTexture()` did not scale the glyphs by
the guest's scale factor, so text drawn through that path came out 1/f too big
(鎼?.7). That path had **no log line at all**, which is why this took a whole
chain of measurements to find.

**What is still open**: whether the splash line's *size request* (140, the
largest entry of the guest's fixed table 14/28/42/56/70/84/98/140) is what the
game intends on a 1280-px screen. The guest asks for the same string at
**size 42** as well (719 px 閳?that one fits), and the engine's own layout put
the large one where a ~766-px line would go. The next reading is the
`glyph-rtt` log line and the `text-quad` geometry of the two variants; if the
engine still draws the large one after the `renderToTexture` fix, the
remaining lever is the **view size** (`view=WxH` in `rr3-screen.txt`), which
also moves the guest's layout and therefore the touch script's pixel
coordinates.

### 4.3 P2 閳?The first 10 seconds are black

**Largely fixed on 2026-11-03 (q134) 閳?see the numbers below.** What was left is
the port's own Chinese loading screen, which is off (`nofb=1`) because it fights
the guest's EGL surface for the same NWindow. Enabling it requires the
framebuffer and the guest's surface to stop fighting 閳?**separate piece of
work**.

**The guest's own asset-list rewrite was the black screen's real cost.**
MEASURED on Eden (q132):

```
assetlist-rewrite-all-begin  lists=1235 overrides=8649
assetlist-rewrite-all        lists_touched=386 lists_written=386
  entries_rewritten=2992 bytes=2610656 ms=6628
```

386 of 1235 lists are rewritten, 2.6 MB is written, and the write is **a
temporary file, a remove and a rename per list** 閳?three filesystem metadata
operations on a slow card. On the console that is 33..41 s of black screen.

**Fixed (q134): the pass now compares the content it would write with the
content the card already has, and writes nothing when they are the same.** The
content is deterministic, so after the first boot it always is. Measured on
Eden, same card, same build otherwise:

```
assetlist-rewrite-all  lists_touched=386 lists_written=0 lists_unchanged=386
  bytes=0 bytes_skipped=2610656 ms=2843
  read_ms=564 rewrite_ms=5 write_ms=0
```

閳?**6,628 ms 閳?2,843 ms on Eden (2.33x), and 2,610,656 bytes are no longer
written.** The three costs are now separated in the log for the first time:
**reading the 1235 source lists is 564 ms, rewriting them is 5 ms, and the
writing was the other ~6,000 ms.** On the console, where the write is 5..6x
slower than Eden's, that is the bulk of the 33..41 s.

**What is left**: the pass still reads 1235 lists and 386 cached files on every
boot (~2.8 s on Eden). The GUI base list already has a cache key for exactly
this (`assetlist-rewrite-gui 閳?cached=1 key=閳ヮ泦); the same key could cover the
whole pass and skip it entirely on an unchanged card.

### 4.4 P3 閳?Pure pursuit cannot hold the line (lap count 閳?)

**Re-characterised twice 閳?鎼?.9 (layer 1) and 鎼?.10 (layer 2, found in a real
race). It is NOT a gain to tune.**

The symptom is that the car drives a few per cent of a lap and then stops; the
guest's own lap counter says `-1` because the car never crosses the line.

| Layer | Defect | Status |
|---|---|---|
| 1 | the look-ahead point was **behind the car** (up to 210 of 210 samples) | fixed 閳?the direction follows the car's heading |
| 1 | the line fit could pick the **mirror** of the centre line (the residual cannot tell a curve from its reflection) | fixed 閳?the fit now applies a handedness test, with a fallback to the unfiltered winner |
| 2 | the side of the line the target was taken from was **re-decided every frame** from the car's instantaneous heading | fixed 閳?the direction is **locked for the race** and decided once from a windowed motion vector |

**MEASURED in the first real race (q142, 4,200 frames of race):** the car
reached **5.08 %** of a lap and stopped; the pursuit error swung between
**閳?.05 and +3.03 rad** in 63 of 141 samples; the lateral residual was
**閳?2.00 m** and the target was **16閳?3 m** away. That combination is only
possible if the car's direction of travel had reversed 閳?and the port was
making it reverse (鎼?.10).

**閳?The measurement that decides it is running**: `perr` should stay inside
鍗? rad for the whole race instead of swinging to 鍗?, and the distance should
pass the 5.08 % it stopped at.

**MEASURED (q143, the next round):** the look-ahead point stopped jumping to
the other side of the car 閳?**45 % 閳?13 %** of the samples had the target
behind it 閳?and the car drove **70 % further** (5.08 % 閳?8.65 % of a lap).
**閳?The pursuit is no longer the bottleneck.**

**閳?THE BOTTLENECK WAS A STUCK CAR, and it is fixed (q145).** MEASURED (q143):
the car reached its best at frame ~1,830 and then stopped for good. From frame
~2,700 to the end of the round the guest's own **spline node index stood at
319** and the distance moved by **10 units per 30 frames** (~1.3 mm a frame),
with the throttle on and the pursuit's error small and steady. The car was
**pinned against a barrier**, and the recovery 閳?which fires 4 times in the
whole round 閳?did not free it, because the stall test does not recover a car
that is **on the racing line** (the rule from q117: "a car on the line that
is not advancing is being HELD or it is CRAWLING"), and the pinned car's
lateral residual was 2.07 m 閳?inside the 3 m exemption.

**FIXED (q145)**: the discriminator is the car's own **position**, not the
progress meter. MEASURED: the race grew from 4,770 to **5,760 frames**, the
distance from 8.65 % to **10.35 %** of a lap, and the recoveries from 4 to
**10** 閳?the car gets free and drives on instead of flat-lining.

閳?**The lap counter is still 閳?, and now the reason is clear**: the car
spends **41.5 % of the race in a recovery** (the brake held in 80 of 193
samples; the recovery fired 10 times). At the rate it makes
progress when it is not stuck (178 units a frame) a lap is ~10,000 frames; at
the rate it actually manages, ~56,000. **閳?The next lever is the quality of
the line following** 閳?the look-ahead distance (20 m), the steering gain, and
how much of the track the car can hold. The car is on the line to within 2 m
and still hits the barriers.

閳?The **recovery needs an EXIT**, not a reference-point reset 閳?resetting
makes the car spin on the spot (already noted, and now the blocking item).

Known directions (**none done yet**):

* `steergain` / look-ahead point: steering gain and the aim point need to be
  tuned per corner;

### 4.5 P4 閳?Deliverables and commit (**rebuilt on 2026-11-04**)

| Artefact | Size | Notes |
|---|---|---|
| `dist/rr3-switch-20261104/` | 190 files / 10.67 GiB | the card tree is **185 files / 9.58 GiB** |
| `dist/rr3-switch-app-20261104.zip` | 45.4 MiB | app only, 18 entries |
| `dist/rr3-switch-20261104.zip` | 7.89 GiB | 237 entries = 190 files + 46 directories |
| `dist/parts-20261104/*.001閳?04` | 2 + 2 + 2 + 1.89 GiB | concatenated = the archive **byte for byte** |

* **The NRO in the package, in the app zip and on the emulator card are all
  the same file** 閳?`5515158395016D65閳ヮ泦 閳?and `.build/rebuild-deliverables.ps1`
  PROVES it (it hashes all three and refuses to finish if they differ). The
  build is **byte-reproducible**: the gate rebuilds it from the same tree and
  gets the same sha256.
* **The parts join to the archive byte for byte**, sha256
  `a6cb20b470ba70c50b3f17777f3ff2986b00339f1732bed9419629816c547ece` for
  both the joined parts and the archive.
* **THE SHIPPING INPUTS ARE CHECKED, NOT ASSUMED.** The rebuild refuses to
  finish unless the package's `rr3-gamepad.txt` and `rr3-pad.txt` are
  byte-for-byte the repository's copies, the gamepad file says
  `autopilot = 0` 閳?**the player owns the car** 閳?and the pad file has **no
  event lines**, because a shipped script that holds the accelerator takes the
  throttle away from the player.
* **THE PACKAGER USED TO REVERSE ITS OWN RULE.** Its comment said the
  control scripts come from the repository, but its ORDER copied the card's
  copies over them 閳?and the card carried the *experiment* pad script, so
  the release tree would have shipped a script that holds the throttle. The
  order is fixed (the repository's copies go last) and the check above stops
  it from coming back.
* **THE JOIN CHECK WAS PROVING THE WRONG DELIVERABLE, and that is fixed.**
  The packers took a `-Stamp` argument and `join_check.py` did not: its paths
  had 20261103 written into them, so the 20261104 rebuild proved that the OLD
  parts joined to the OLD archive and said nothing about the ones it had just
  written. The checker now takes the stamp, derives every path from it, and
  refuses to run when the parts or the archive it was asked about are not
  there.
* **The archive fingerprint caught a partial zip TWICE** in this round: the
  build was interrupted once (leaving a 2.69 GiB fragment of a 7.89 GiB
  archive) and the packer reported "existing zip: 2.69 GiB is STALE (package
  changed) -- rebuilding" and rebuilt it. The fingerprint is only written
  after a successful build, so an interrupted run never leaves one.
* The 20261103 deliverables were removed (they carried an older NRO).
* **`git commit` must use `-F <file>`** 閳?`-m` and `-F` are mutually
  exclusive.
* **THE BUILD IS BYTE-REPRODUCIBLE.** MEASURED (2026-11-04): the gate rebuilds
  the NRO from the same tree and gets **the same sha256**
  (`5515158395016D65閳ヮ泦). That is what makes the four-way cross-proof
  (鎼?.5) meaningful: the NRO in the package, in the app zip, on the card and
  in the build output are not four copies of "something like the build", they
  are the same file, and any rebuild from the same commit reproduces it.

---

## 5. Numbers at a glance

| Metric | Value | Source |
|---|---|---|
| Faces the guest names | 16 (14 + CJK + icon) | `rr3-font-report.json` + log |
| Symbol-font requests / run | **18, every one a single character** | q123b log |
| Text draws / run (zero substitutions) | 2,812 | q123b log |
| Icon size error with the substitution | 2.3閳?.8鑴?too small | `font_truth.py` / `icon_change.py` |
| Two files named `r3_symbols.ttf` | 125,764 B (right) / 72,468 B (wrong) | sha256 `86AA0683閳ヮ泦 / `1EE7223E閳ヮ泦 |
| `sscanf` calls / run | 1,069 (1,005 of them with a truncated input) | q124 log |
| q123 (hang) | 4 frames / log stops at 1.62 MB | `20261103-011044-閳ヮ洍123-icon-font` |
| q123b (control, clean) | 3,000 frames / 305 s / 202,361 lines | `20261103-011940-閳ヮ洍123b-iconfont-off` |
| q124 (after the fix, clean) | 3,120 frames / 305 s / 35 MB | `20261103-012508-閳ヮ洍124-iconfont-scanfbounded` |
| Files on the card | **186** (was 10,546) | `make-package-v2.ps1` |
| Size on the card | **9.58 GiB** (was 11.21 GiB) | same |
| Files actually read in a full run | 133 (.depot 92 + cache 30 + doc 10 + .nomedia 1) | read-chain measurement |
| Splash line: guest text | `"Player ID: CCDI123456789 / CCRR123456789"`, 40 chars | q133 log |
| 閳?its size request | 140 (the largest entry of the fixed table 14/28/42/56/70/84/98/140) | q133 log |
| 閳?the port's measurement | 2421 px | q133 log |
| 閳?the font's ground truth | 2433.6 px (17,383 units at upem 1000) | `tools/conduit_width_truth.py` |
| 閳?on screen | ink x 257..1279, right edge touched 閳?~1398 px off-screen | `tools/splash_measure.py` |
| 閳?what the engine thought | ~766 px (it centred that width) | from the ink's left edge |
| The engine's own matrix | 0..1021 px of vertices 閳?1557 px on screen (閳?38..1419) | `text-quad` probe |
| Asset-list rewrite, before | 386 of 1235 lists, 2,610,656 B written, 6,628 ms | q132 log |
| Asset-list rewrite, after | **0 written, 386 unchanged, 2,843 ms** (read 564 / rewrite 5 / write 0) | q134 log |
| `renderToTexture` calls by the guest | **0** (in a 23.5 MB log) | q133 log |
| One lap | **1,806,336** spline units (`lapd=`, identical in 3 rounds) | q8 / q10 / q11 |
| The car's best distance ever | 208,864 units = **11.6 % of a lap** | q11 |
| Rounds that ever completed a lap | **0 of 153** | `tools/lap_census.py` |
| The guest's own lap reading | `laps=-1` with `ok=1 lapsWhy=none` | q11 race-metrics |
| The pursuit's target BEHIND the car | up to **210 of 210** samples | `tools/pursuit_convergence.py` |
| The fitted line's variant changing mid-run | 6 different values in one round | q121 |
| The guest's load finishes at | **frame 83** (閳?the black screen is 83 frames) | `tools/load_split.py` |
| The menu phase's frame rate | **3閳?.5 fps** 閳?and that is the MENU phase, not the game (鎼?.12) | q135 / q138 / q140 / q141 |
| The race phase's frame rate | **11.44 fps** (4,680 frames / 409 s) | q142 |
| CPU cores, every healthy round | **1.39閳?.56** 閳?flat, so the frame-rate spread is WAITING | q132..q142 |
| The touch script's race-start tap | **withdrawn** 閳?the port's own red-glove follower presses the race button at (1105, 695) | q142 `ui-press` |
| A race, end to end | **4,200 frames** of race, 141 pursuit samples | q142 |
| 閳?how far the car got | 91,810 units = **5.08 %** of a lap | q142 `tools/race_progress.py` |
| 閳?the pursuit error over that race | **閳?.05 閳?+3.03 rad**, 63 of 141 samples worse than 1 rad | q142 `tools/race_progress.py` |
| 閳?the lateral residual | 閳?**2.00 m** (the car WAS on the line) | q142 |
| 閳?progress lost to the loop | **6,581 units** between frames 2010 and 2040 閳?the car drove backwards | q142 |
| The guest-view log, old build | 45.2 MB / **205,983 lines** / 409 s = 504 lines a second | q142 |
| 閳?of which repetitive | `glyph-face` 33,643 + `map-app` 31,315 = **31 %** | q142 |
| 閳?`glyph-face` dedup table | **8** slots for 7 faces 鑴?dozens of sizes 閳?thrashing | q142 |
| The guest-view log, after the dedup fix | 34.1 MB / **165,107 lines** at the same wall clock (**閳?0 %**) | q143 |
| The census A/B (the switch that had never been run) | frames **+1.3 %** (noise), CPU **+9.0 %**, log **+5.2 %** 閳?**not** the frame-rate lever | q143 vs q144 |
| The menu phase's frame rate | **4.8 fps** (the race phase does 15閳?7 fps) | q143 |
| The PNG capture in the menu phase | **none** (`pngfrom=1300`, the race starts at frame 630) 閳?the PNG capture is excluded again, cleanly | q143 |
| The pursuit fix, measured | target behind the car **45 % 閳?13 %**, distance **5.08 % 閳?8.65 %** of a lap | q142 閳?q143 |
| The pinned-car fix, measured | race frames **4,770 閳?5,760**, distance **8.65 % 閳?10.35 %**, recoveries **4 閳?10** | q143 閳?q145 |
| The car's best distance ever | **186,921 units = 10.35 %** of a lap | q145 |
| The race button's rectangle | `(994,667,187,53)` 閳?the guest scissors it every frame | q138 |
| The first round where the guest's RaceMetrics was found | q138 frame 510: `gm_ok=1 metrics=1 vptr_ok=1 thr=1` | q138 |
| Rounds that stopped early because a tap landed in the race | q139 (600 frames) vs q138 2760 / q140 2640 | q138閳ユ悗140 |
| The port's own glyph-texture lookup | was a linear scan of up to 4096 entries **per draw** (~90,000 draws a frame) | `gfx_text_probe.cpp` |

---

## 6. Reproducing this

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force

# Build (NEVER pipe or redirect: the stderr "find: romfs" note aborts the script)
& 'E:\AI\RealRacing3-switch\tools\Build-NativeSwitch.ps1'

# Gate (39 tests / symbol resolution)
& 'E:\AI\RealRacing3-switch\.build\gate.ps1'

# Deploy NRO + romfs to the emulator card
& 'E:\AI\RealRacing3-switch\.build\deploy-card-romfs.ps1'

# Run
& 'E:\AI\RealRacing3-switch\tools\Test-OnEden.ps1' `
   -EmulatorRoot 'E:\Eden-rr3' -EmulatorExe eden-rr3.exe -EmulatorName eden-rr3 `
   -Seconds 300 -Tag q125-xxx

# Font contract test
python 'E:\AI\RealRacing3-switch\native-switch\tests\test_font_faces.py'

# The three measuring sticks (all read-only)
python 'E:\AI\RealRacing3-switch\.build\font_truth.py'      # metrics of both faces
python 'E:\AI\RealRacing3-switch\.build\face_pairing.py'    # pair faces by request boundary
python 'E:\AI\RealRacing3-switch\.build\nro_sym.py' 0x5ea1c0 # host PC offset -> symbol
```

**Switches** (`sdmc:/switch/rr3-gfx.conf`)

| Key | Default | Effect |
|---|---|---|
| `iconfont` | 1 | 0 = draw the icon font's characters with a text face (old behaviour, for A/B) |
| `glctxearly` | 0 | 1 = restore "build an EGL context before the guest's early init" |
| `nofb` | 1 | the port's own Chinese loading screen (off, because it fights the guest's surface for the NWindow) |

---

## 7. Handoff notes for whoever picks this up

* **Never** pipe or redirect `tools\Build-NativeSwitch.ps1` or `.build\gate.ps1`.
  The stderr note `find: 'romfs': No such file or directory` is expected and is
  treated as an error when redirected.
* `git commit` must use `-F <file>`; `-m` and `-F` are mutually exclusive.
* EA-owned material (the guest binaries, decompiled Java, UI assets, game text,
  FMOD, the three data packs, the romfs volumes, the decrypted plist, generated
  index JSON) **must never enter the repository**. `dist/` and `.build/` are
  gitignored; `native-switch/romfs/` and `analysis/rr3-ui-source/` are
  gitignored too.
* Line endings: new files are LF-only. `native-switch/source/symbol_resolver.cpp`
  and `guest_view_probe.cpp` are CRLF (patch them with a Python script using
  `newline=''`, not with a line-oriented editor); `race_state_probe.cpp`,
  `race_metrics_probe.cpp` and `glyph_vector.cpp` are LF.
* One Eden run at a time 閳?check
  `Get-Process -Name eden,eden-cli,eden-rr3,eden-rr3-cli` first.
* Deletions on Windows: `Remove-Item` (recursive or single file) and `rm` with a
  variable are blocked by policy. Use `rm -- "<absolute literal path>"` (it goes
  through mavis-trash and is recoverable).
* When a conclusion is about the guest, the log field it rests on must be a value
  **read out of the guest**, not inferred.
* A hang and a regression look identical from the inside 閳?**re-run the same
  binary** to tell them apart before changing code.
---

## 8. The 2026-11-09 console freeze: the port's log stopped mid-frame

### What happened

The console froze / black-screened with the v0.22.5 build and had to be
power-cycled.  The port stopped writing its log entirely.

### CONFIRMED from the device logs

* **The guest started.**  All four DSOs loaded, 181 constructors ran, and the
  guest logged `VIEW CHANGED 1280x720`.  So not a loader, JNI or DSO problem.
* **The framebuffers are FINE.**  Seven were created and every one reported
  `status=0x8cd5` -- that is `GL_FRAMEBUFFER_COMPLETE`, not an error.
  `guest_view_trace.cpp:1125` calls `glCheckFramebufferStatus(GL_FRAMEBUFFER)`.
  I first read `0x8cd5` as `EGL_BAD_MATCH` and the code corrected me: the FBO
  path was never the suspect.
* **The texture sizes are normal.**  The `ordinal` field packs
  `(width << 16) | height`: 1280x720 and 640x360.
* **NOT ONE FRAME WAS RENDERED.**  The log never contains `view-render-enter`,
  `view-gl-finish-enter`, `view-swap-enter`, `view-render-ret` or
  `guest-frame-census`.  The host called the guest's `onViewChangedJNI`
  (`guest_view_probe.cpp:2902`) and never got back.
* **The freeze happened 33.5 minutes after the console booted, and the log
  covers the last 2.8 minutes of it.**  `boot_ms` is
  `armGetSystemTick()*1000/freq`, a wall-clock stamp in MILLISECONDS since
  boot; the values in the log run 1842279 -> 2009900, i.e. 1842.3 s ->
  2009.9 s, a window of 167.6 s.  So the console was powered on, the game
  was launched 30.7 minutes later, and the port froze 33.5 minutes after the
  boot, 2.8 minutes into its own life.
  **The two numbers are easy to confuse, and the confusion points at a
  completely different bug**: reading the millisecond value as seconds says
  "the port idled for half an hour and then froze", which would point at a
  timeout or a stalled asset; reading it as minutes says "the port worked
  for 168 s and then froze", which is what the evidence supports.
  The reaper's own `waited_ns` reaches 93 s, longer than the 168 s window,
  because that counter accumulates across waits and is reported per slice --
  it measures the reaper's cumulative patience, not the process age.
* **The port died parked in a condition-variable wait.**  The progress file's
  last line is `phase=view-sync-blocked-cond-wait ordinal=53`, which is
  `guestViewTraceSyncBlocked("cond-wait", 53)` from `guestPthreadCondWait`.
* **THE INSTRUMENT THAT COULD HAVE NAMED THE OBJECT WAS OFF.**  The card
  carried `sdmc:/switch/rr3-census.conf` containing `census=off`, left over
  from an emulator round.  `censusArm()` returns immediately in that case, so
  the log holds no `census-arm` line and no `census-wait` line -- and
  `census-wait` is exactly the line that prints
  `obj/waits/signals/deficit/wait_caller`.

### The analysis

The guest's `onViewChangedJNI` parks a worker thread on a condition variable
that nothing ever signals, and the host waits for it forever.  The port could
not say WHICH condition variable, because the census that names it was
switched off on the card, and the census is periodic anyway, so a freeze
before the first sweep leaves nothing even when it is on.

This is the project's own lesson arriving from the other direction: **a path
without an instrument is a path that cannot be explained.**

### The fix (all three in `native-switch/source/pthread_bridge.cpp`)

1. **The waiter writes its own ledger.**  `condWaitLedgerOf()` reads the
   condvar's own counters (waits, signals, deficit, last waiter) under the
   registry lock, and `guestPthreadCondWait` writes them out the first time it
   times out, every 30 s after that, and once at the budget.  It needs no
   census and cannot be switched off, so a dead wait is self-describing.
2. **The wait is bounded.**  After 120 s it gives up -- and it gives up by
   returning **0**, the same answer a spurious wake-up gives, NOT
   `ETIMEDOUT`.  POSIX says `pthread_cond_wait` returns 0 and nothing else;
   `ETIMEDOUT` belongs to `pthread_cond_timedwait`, libc++'s
   `std::condition_variable::wait` throws `std::system_error` on a non-zero
   return, and a guest that checks the return code can assert -- so returning
   an error from a wait that merely ran out of patience would turn a slow
   guest into a CRASHING one.  The guest's own `while (!ready) cond_wait()`
   loop re-evaluates its predicate and comes back for another round, which is
   what it does after any spurious wake-up.  An unbounded wait turned a guest
   bug into a silent wedge with no end and no answer.
3. **The signal is not lost.**  A host `pthread_cond_t` has no memory, so a
   signal that arrives while nobody is blocked is gone.  The bridge counts
   the signals itself (`ObjectSlot::signalEpoch`) and the waiter checks the
   epoch before every wait: if the epoch moved, the signal was for THIS
   waiter and the wait returns immediately instead of blocking again.  See
   the q150 section below for the measurement that made this necessary.
4. **A census that is off says so.**  `censusArm()` now writes one line:
   `census-arm ... SKIPPED reason=census-disabled`.  "No census line" and
   "the census broke" look identical in a log; now they do not.  The line is
   written ONCE, because `censusArm()` is called from `resolveHostSymbol` for
   every symbol the guest linker resolves.

### The card was dirty (measured)

`E:\Eden-rr3\user\sdmc\switch` carried, from the emulator rounds:

```
rr3-census.conf                        census=off
rr3-probe.conf                         pngfrom=1300 | pngto=5200 | pngevery=20 | pngmax=250
rr3-native-rehost.crash-*.txt          143 files
rr3-native-rehost.guest-view.log       40,159,486 bytes
rr3-native-rehost.teardown-repair.log  5,488,499 bytes
```

45.6 MB of debris plus the census kill switch.  The release package ships none
of it, so it was never going to be overwritten -- it SURVIVED, and the console
inherited every file the emulator rounds had left behind.

`.build/clean-card-residue.ps1` reports and removes exactly this set and puts
`census=on` back.  **Run it before a console round.**

### q150: the instrument proved itself, and it named the shape of the bug

Round q150 (Eden, `census=off` on the card, exactly the console's state) ran
the new build and produced the first line that ever named the object the
guest was waiting on:

```
phase=cond-wait-ledger ordinal=120000 obj=0x210fc01900 known=1 waited_ms=120000
    waits=1 signals=1 deficit_at_entry=0 wait_caller=0x2109028a30
    budget_ms=120000 outcome=GIVING-UP
phase=cond-wait-abandoned ordinal=120000 reason=no-signal-within-budget
```

**`waits=1 signals=1` IS THE WHOLE STORY.**  The condition variable WAS
signalled -- once -- and the waiter still ran out the clock.  So the freeze
is not "nobody signalled it": it is **"the signal did not reach the waiter"**.

That is a well-known shape: a host `pthread_cond_t` has NO memory.  A signal
that arrives while nobody is blocked is gone.  The guest's producer
signalled, the waiter was not yet inside the wait (or had just come out of
it), and the notification was dropped on the floor.  The guest then sat in
the wait forever with nothing else to wake it.

閳?The bridge now counts the signals itself (`ObjectSlot::signalEpoch`), and
the waiter checks the epoch before every wait: if the epoch moved since the
last look, the signal was for THIS waiter and the wait returns immediately
instead of blocking again.  The bridge's condvar now behaves like a
condition variable with a predicate, which is what the guest's
`while (!ready) cond_wait(&c, &m);` loop assumes it is talking to.

**AND THE GIVE-UP RETURNS 0, NOT ETIMEDOUT.**  POSIX says `pthread_cond_wait`
returns 0 and nothing else; `ETIMEDOUT` belongs to `pthread_cond_timedwait`.
libc++'s `std::condition_variable::wait` throws `std::system_error` on a
non-zero return, and a guest that checks the return code can assert.  So
returning an error from a wait that merely ran out of patience would turn a
slow guest into a CRASHING one.  The wait gives up by returning 0 -- the
same answer a spurious wake-up gives -- and the guest's own predicate loop
re-evaluates and comes back for another round.

(That correction came from the Antigravity CLI review of this change, which
caught the `ETIMEDOUT` return as a real defect in the first draft.  The
review also confirmed that the ledger read must happen BEFORE the first
wait, because `pthread_cond_timedwait` re-acquires the guest's host mutex on
return, and taking `gRegistryLock` while holding it walks into the AB-BA
shape that already exists between those two locks in this file.)

### q151: the epoch works, and it was also wrong the first time

Round q151 (Eden, `census=off`) ran the epoch build and produced 1,048,302
`cond-wait-ledger` lines -- every one of them `outcome=SIGNAL-SEEN` -- and
the guest rendered 1481 frames instead of the 532 q150 reached before it
stopped.

**The epoch is what made the difference**, and the numbers say why: on ONE
condition variable (`obj=0x210fa33d20`), `waits` climbed to 1,048,302 while
`signals` stayed at **1**.  So the guest was waiting on a condition variable
that had been signalled exactly once, ever -- and every one of those waits
was answered immediately instead of blocking.

**AND THAT WAS A BUG IN MY OWN FIRST VERSION.**  The epoch comparison was

```c
if (ledger.signalEpoch != 0 && ledger.signalEpoch != lastSeenEpoch) { ... }
```

with `lastSeenEpoch` initialised to 0 and never set to the epoch observed on
entry.  So on the very first pass `signalEpoch` was 1 (one historical signal
from before this guest ever waited) and `lastSeenEpoch` was 0, and the wait
concluded "a signal arrived" -- WITHOUT EVER WAITING.  The guest was not
unblocked because the lost signal was fixed; it was unblocked because the
wait stopped waiting at all.

The fix is the BASELINE: the epoch observed BEFORE the first wait is what the
waiter compares against, so a signal that was already delivered before the
waiter arrived is not mistaken for a fresh one.  A signal that arrives while
the waiter is blocked wakes it directly (the host condvar does that), and a
signal that arrives in the gap between one wait and the next is caught by the
epoch on the next pass.

**THE OTHER MEASUREMENT FROM q151 IS ABOUT THE LOG, NOT THE DEADLOCK.**  One
line per wait grew the guest log to 186 MB in four minutes -- 864,728 waits,
864,728 lines -- and the log became a second way for the card to fill up.
The ledger therefore has a TOTAL budget for the process (64 lines), not a
budget per wait: the first N are written, the rest are counted silently, and
the moment the budget is spent one line says so.  A real wedge needs one
line; a busy-but-healthy waiter needs none.

### q152: the fix holds, measured

Round q152 (Eden, `census=off` on the card) ran the corrected build -- the
epoch baseline taken on entry, and the ledger's total line budget.  The
three rounds together are the measurement:

| | q150 | q151 | q152 |
|---|---|---|---|
| frames rendered | 532 (stopped) | 1481 | **3762** |
| screenshots captured | 5 | - | **84** |
| ledger lines written | 5 | 1,048,302 | **12** |
| `outcome=SIGNAL-SEEN` | 0 | 1,048,302 | **0** |
| `outcome=GIVING-UP` | 1 | 0 | **2** |
| guest log size | 15.9 MB | 186 MB | **24 MB** |

**THE LEDGER NOW READS CORRECTLY.**  Every line says the same thing:

```
cond-wait-ledger ... obj=0x211002f780 known=1 waited_ms=1000  waits=1 signals=1
    deficit_at_entry=0 epoch=1 wait_caller=0x210940aa30 outcome=still-waiting
cond-wait-ledger ... waited_ms=30000 waits=1 signals=1 ... outcome=still-waiting
cond-wait-ledger ... waited_ms=60000 waits=1 signals=1 ... outcome=still-waiting
cond-wait-ledger ... waited_ms=90000 waits=1 signals=1 ... outcome=still-waiting
cond-wait-ledger ... waited_ms=120000 waits=1 signals=1 ... outcome=GIVING-UP
cond-wait-abandoned ... reason=no-signal-within-budget returned=0_like_a_spurious_wakeup
```

`waits` climbs, `signals` stays at 1, `epoch` stays at 1.  So the condition
variable was signalled exactly ONCE, ever, and that signal was already old
when the waiter arrived -- which is why the epoch baseline does not mistake
it for a fresh one.  The wait REALLY blocked (waited_ms 1 -> 30 -> 60 -> 90
-> 120), the budget expired, the port gave up and returned 0, and the guest
kept going: **3762 frames**.

**THE SIGNAL LOSS IS FIXED, AND THE FALSE-SIGNAL IS GONE.**  q151 reported
1,048,302 `SIGNAL-SEEN` because the baseline was 0 and the epoch was 1, so
every wait concluded "a signal arrived" without ever waiting.  q152 reports
ZERO, and the wait demonstrably blocked for 120 s.  The difference between
"the wait returned immediately" and "the wait really waited" is exactly the
`waited_ms` field, which is why that field is in the line.

**AND THE LEDGER BUDGET HOLDS.**  12 lines for a run that did 3 waits of up
to 120 s each, against q151's 1,048,302.  The guest log is 24 MB instead of
186 MB.

### TWO CORRECTIONS TO WHAT WAS WRITTEN BEFORE

**1. The freeze was 33.5 MINUTES after the console booted, not 33 seconds.**
`boot_ms` is `armGetSystemTick()*1000/freq` -- MILLISECONDS since boot.  The
values in the log run 1842279 -> 2009900, i.e. 1842.3 s -> 2009.9 s.  So:

* the console was powered on,
* the game was launched 30.7 minutes later,
* the port froze 33.5 minutes after the boot, 2.8 minutes into its own life.

The millisecond value read as seconds says "the port idled for half an hour
and then froze", which would point at a timeout or a stalled asset.  Read as
minutes it says "the port worked for 168 s and then froze", which is what the
evidence supports.  The two readings point at completely different bugs, so
the unit was checked by arithmetic rather than by reading.

**2. The uncommitted "clean loader" work IS in the published NRO.**  The
shipped build came from the working tree, and the ELF carries both
`resolvePortAssetPath` and `selectGameLibrary` (verified by scanning the
symbol table of `native-switch/rr3-native-rehost.elf`).

It is INERT in the default build, and that is worth being precise about:
`resolvePortAssetPath` is a FALLBACK chain -- RomFS first, then the card --
and the default build's RomFS still holds the files, so the chain resolves
inside the RomFS exactly as before.  Only the `-CleanLoader` build (which
leaves the EA files out of the RomFS) takes the second branch.  So the
published binary behaves identically to the committed source; the difference
is that the binary contains more than the commit says it does, which is a
bookkeeping problem, not a behaviour one.

閳?The clean-loader work is either finished and verified, or reverted.  It is
not left half in a release.

### The Antigravity CLI review of the no-context observer

The observer was reviewed adversarially by the Antigravity CLI
(`gemini-3.8-flash-high`), and it found three REAL defects in the first
version -- the kind that only a second pair of eyes catches:

1. **THE LOG PATH WAS NOT BOUNDED.**  The record array was capped at 32
   entries, but the code FELL THROUGH to the log write when the slot index
   went past the cap, so a busy thread could write a line per call anyway.
   That is the same failure as the 186 MB log, one layer down: the budget was
   on the records, not on the lines.  Fixed: the out-of-budget branch now
   returns, and the surplus is counted.
2. **THE TALLY LOST UPDATES.**  `store(recorded + 1)` after a relaxed LOAD is
   a read-modify-write, so two threads could both see the same value and one
   increment would vanish -- which would let the budget be overrun.  Fixed
   with `fetch_add`.
3. **RE-ENTRANCY.**  The observer writes to the card, and the card write runs
   under a non-recursive mutex; a GL call reached from inside that write
   would re-enter the observer and deadlock the thread.  Fixed with a
   thread-local guard.

It also extended the coverage from the 9 tracers the first version hooked
to **23**, adding the ones a worker thread is most likely to use --
`glCompressedTexImage2D` (texture decompression upload), `glDrawArrays`,
`glDrawElements`, `glGetString`, `glClear`, `glViewport`, `glScissor`,
`glUseProgram`, `glCheckFramebufferStatus` and the bind/gen family.

**WHAT IS STILL INVISIBLE, STATED PLAINLY.**  The observer hooks the
`guestViewTracedGl*` tracers.  The guest's OTHER GL imports -- about sixty
of them, bound with `RR3_BIND` in symbol_resolver.cpp, including
`glFinish`, `glBufferData`, `glUniform*` and `glEnable` -- reach the driver
directly and are NOT observed.  The dangerous ones (the draw calls, the
shader calls, the texture uploads) ARE observed, but the coverage is not
complete and the next device run could still show a context-less call on a
symbol this observer does not see.

The port still does not make the EGL context current on the guest's worker
threads.  If the device freeze turns out to be that, the fix is to give the
worker threads their own context or to serialise their GL work onto the
main thread -- a bigger change than an instrument.

### The clean loader hung, and the cause was a rule that lived in one file

The clean build is the one this project actually wants to publish: an NRO
that carries NO EA material at all, with the guest's own files found on the
card next to it.  It had never been RUN, and it hung.

MEASURED 2026-11-09, on Eden:

  * the clean build's RomFS holds three files -- the OFL bootstrap face,
    libc++ and the font licence -- and the NRO is 11,565,161 bytes instead
    of 53,694,961;
  * the guest's files WERE on the card, and they WERE found: the guest
    booted (`guest-boot: recovery=1 initActive=1 initDone=1 extData=1`), the
    view callbacks resolved, and the guest got as far as VIEW CHANGED;
  * and then the port stopped, with the log's last line
    `view-egl-config-ok` -- which is written at guest_view_probe.cpp:2594,
    immediately before `eglCreateWindowSurface` -- and 0 frames rendered.

THE CONTROL THAT PROVED IT WAS THE ROMFS AND NOT THE CODE: the same source,
rebuilt with the full RomFS, produced the NRO byte-for-byte identical to the
published one (d8d8e76a...) and ran normally through
view-egl-config-ok -> view-egl-surface-ok -> view-egl-context-ok ->
view-egl-current-ok and rendered 480 frames.  So the only variable was the
RomFS content.  A bisect then narrowed it: clean + the game's faces in the
RomFS rendered fine (480 frames, 21286 draws); clean without them hung.

THE CAUSE, IN TWO STEPS.

1. `nativeUiInit()` (native_ui.cpp) opened the faces STRAIGHT out of
   "romfs:/ui/ConduitITCPro-Regular.otf" and friends, with no card
   fallback.  In a clean RomFS those files are not there, so the open
   failed and `nativeUiInit()` returned false.  `glyph_vector.cpp` had the
   fallback chain; `native_ui.cpp` did not, because the two were written at
   different times.  **A rule that lives in one file is not a rule.**

2. A false `nativeUiInit()` sends main.cpp down its diagnostic path, which
   calls `consoleInit(nullptr)`.  libnx binds deko3d to
   `nwindowGetDefault()`, and `nativeUiExit()` closed the port's own
   framebuffer but NEVER called `consoleExit()`.  Mesa then tried to create
   an EGL surface on a window the console still owned, and blocked in the
   kernel's buffer queue -- which is why the hang looked like a GPU problem
   and was not one.

THE FIX, IN THREE PARTS.

  * Every RomFS path in native_ui.cpp now goes through
    `resolvePortAssetPath()`, so the port finds its files wherever they are.
  * A face that is not there is replaced by the OFL bootstrap face, which
    the clean build always carries (it is Noto CJK under the SIL OFL and
    this project owns it).  A missing game face can no longer take the
    whole port down the console path.
  * `main.cpp` now calls `consoleExit(nullptr)` before handing
    `nwindowGetDefault()` to Mesa, so the window is released whether or not
    the console was ever opened.

AND A BUG THE FIX ITSELF WOULD HAVE INTRODUCED: with the fallback, three of
the four face pointers can be the SAME FT_Face, and `nativeUiExit()` closed
each of them -- a double free, in a destructor path, which is exactly the
kind of crash that looks like "the console froze for no reason".  The exit
path now closes each distinct pointer once.

### STILL OPEN

* **Why did the console FREEZE HARD rather than just the app hang?**  The
  analysis explains a wedge, not a machine-level freeze.  The candidates
  being checked against the code: `glFinish()` at `guest_view_probe.cpp:3167`
  waiting on a stuck GPU queue; a guest thread spinning at a non-timesliced
  priority (0x2C is not time-sliced on Horizon); or a thread left PAUSED by
  the census sampler -- `svcSetThreadActivity` pauses guest threads, and a
  paused-but-never-resumed thread is a different failure from a parked one.
* **Which condition variable was it?**  The next build's `cond-wait-ledger`
  line answers this, and the answer is not in this archive.
* **What was the guest waiting for?**  The guest's own `onViewChangedJNI` is
  doing something that expects a worker thread to make progress.  That is
  guest behaviour, and it needs the ledger to identify it.

---

## 9. The pursuit's A/B measured nothing, and the look-ahead it was about to measure was wrong

Three separate faults, found on 2026-11-09, none of them in the pursuit's
own maths at first sight, and all three of them between the reader and the
number.

### 9.1 q163 did not measure the pursuit at all

The round the pursuit's first A/B was going to be read from produced this:

    phase=race-state ... metrics=0 ... rej=the-members-are-not-live
                               rejm=0x3f rejlapd=4294967295
    phase=race-state ... metrics=0 ... rej=not-found

`4294967295` as a uint32 is `-1.0f`, which is the guest's own "no lap yet"
value.  The port found the guest's `RuleSet_RaceMetrics` object and refused
it, because the object's lap distance had never become positive -- the car
had never driven.  The port's closed loop refuses to drive a not-live
metrics object, so the two conditions are circular:

    the car must move for the metrics to be live
    the port only drives when the metrics are live

閳?The round measured NOTHING about the pursuit.  The old report printed
`progress: max=0.000` and stopped there, which reads like a result ("the
adaptive look-ahead is worthless") and is in fact a report of a round that
failed to start.  `pursuit-report.py` now answers three questions in this
order -- did the pursuit run at all, under which configuration, and then how
far did it get -- and exits non-zero with an explicit "THIS ROUND SAYS
NOTHING ABOUT THE PURSUIT" when the first answer is no.

The good rounds are the reference: q145 and q147 (2026-11-04) found the
object live at frame 540 and 570 respectively.

### 9.2 The harness could not run a different binary

An A/B needs the two halves to differ in ONE thing.  This one needed the two
halves to differ in the CONFIGURATION and to run the SAME binary, and the
harness could do neither:

  * `deploy-card-romfs.ps1` copies the CURRENT BUILD's NRO onto the card;
  * `Test-OnEden.ps1` copies the current build's NRO onto the card again,
    unless `-NoDeploy` is passed.

Both copies happen AFTER the experiment's own deploy.  So a round that put
an older NRO on the card ran the new NRO anyway, and the comparison was
silently worthless.  This was caught by reading the archive, not by the
harness: the archived `run-summary.txt` said the NRO was 53,694,961 bytes
when the round had been told to run a 53,690,865-byte one.

閳?`run-pinned-round.ps1` grew a `-Nro` parameter that puts the chosen NRO on
the card AFTER both copies, passes `-NoDeploy` to `Test-OnEden.ps1`, and
then VERIFIES the card's sha256 against the chosen file and refuses to start
if they differ.  The A/B script resolves one NRO and hashes it once, and
every cell runs that file.

閳?The general rule: **an experiment that cannot say which binary it ran is
not an experiment.**  The archive now carries the hash, the harness asserts
it, and the report says which configuration was in force.

### 9.3 The adaptive look-ahead returned the ANGLE, not the ARC

`curvatureLookAheadMetres()` in `native-switch/source/race_line.cpp` is
supposed to return the look-ahead distance.  The comment above it says what
that distance is:

    "the ARC LENGTH at which the accumulated heading change first exceeds the
     threshold is the corner's scale.  A straight never reaches the
     threshold, so the walk reaches the maximum look-ahead; a hairpin
     reaches it in a couple of metres."

The implementation walked the polyline and accumulated the heading change,
but it never accumulated the DISTANCE it walked.  It returned
`accumulated * 8.0` -- the ANGLE, scaled by a magic number.

The consequence is not a small error.  The angle at the point where the
threshold is crossed is always between 0.35 rad and roughly 0.5 rad, so
`accumulated * 8.0` is always between 2.8 and 4.0, and the clamp is
`[4.0, 20.0]`.  閳?**The old "adaptive" look-ahead was a constant 4 metres
everywhere.**  Measured on a synthetic track:

    straight, before a corner      4.00 m      (correct: 20.00 m)
    corner of radius 25 m          4.00 m      (correct: 10.00 m)
    corner of radius 50 m          4.00 m      (correct: 18.00 m)
    corner of radius 12 m          4.00 m      (correct:  5.99 m)

It was completely insensitive to the radius of the corner.  And it was
backwards where it mattered: the SHORTEST look-ahead was on the straights,
where the steering noise lives, and it did not shorten at all as a corner
came up -- which is the failure q147 measured (a long look-ahead into a
corner is a steering command tens of degrees wrong).

閳?The law is now the arc length: the distance at which the road ahead has
turned by the threshold, clamped to `[4, 20]` metres.  On a constant-radius
corner of radius R that is `0.35 * R`, which is the closed form the comment
promised, and it is the distance that actually bounds the pursuit error.

閳?`native-switch/tests/host/race_line_selftest.cpp` now pins the law with a
synthetic track of KNOWN shape: a straight, a corner of known radius, two
corners of different radius, and a straight that ends in a corner.  The
assertions are that a straight gets the maximum, that a corner gets
`0.35 * R` to within one sample of arc, that a tighter corner gets a
shorter look-ahead, and that the look-ahead shortens as a corner comes up.

  THE TEST WAS PROVED TO HAVE TEETH: the same self-test was compiled
  against the old law and FAILED five of the new assertions, with the
  numbers above.  A test that has never been seen to fail is not evidence.

### 9.4 The census is a variable too, and it was never controlled

The good rounds (2026-11-04) ran with the census ARMED; every 2026-11-09
round ran with `census=off` in `sdmc:/switch/rr3-census.conf`.  The census
is not only logging: it SAMPLES the guest by pausing its threads, which is
the part of the port that touches the guest every frame.  So "the code
changed" and "the census was off" were confounded, and the regression matrix
in `.build/run-regression-matrix.ps1` separates them.  All four cells, one
variable each, the same card and the same assets:

                   census ON                       census OFF
    Nov-4 NRO     m1   WORKS                      m3   FAILS
                   metrics live at frame 540       the guest never reaches the race
                   6960 frames in 406 s (17.1 fps) 5160 frames

    Nov-9 NRO     m2   FAILS                      q163 FAILS
                   the guest never reaches the race  metrics live NEVER
                   4920 frames                   2040 frames

**閳?AND THEN THE 2x2 WAS FOUND TO BE CONFOUNDED, AND THE CONCLUSION CHANGED
AGAIN.**

Read the four cells as a table and one thing stands out: `m2`, `m3` and a
later round `v1` drew **EXACTLY 10,394 things in 400 s**.  Three different
builds and two different census settings, the same number, to the draw.
That is not a coincidence and it is not a race condition; it is the same
deterministic stop.

**閳?THE GUEST PERSISTS ITS OWN STATE, AND THE ROUNDS RAN IN ORDER.**

`m1` was the FIRST round of the day and it was the only one that reached
the race.  It also ended a race, and the guest paid out a reward, and the
"you received 50 gold" popup went into the guest's SAVE DATA.  The popup
survives between rounds, so every round after `m1` started with the popup
already on screen and stopped there.

The archived frame is the proof, and it is one image:
`.build/eden-runs/20261109-155529-eden-rr3-m3-nov4-census-off/frames/frame-005200.png`
shows a modal panel with a gold coin, an empty text area and the guest's red
glove parked at its top right corner.  The guest's own log says what the
panel is, in the same round, in the same archive: `phase=jni-utf163 ...
text=<the bytes of "you received 50 gold">`.  (The mojibake in that line is
the TRACER's own decoding, not the game's: the frames render Chinese
correctly, so the port's text pipeline is fine and only the tracer's
UTF-16-to-text step is wrong.)

**閳?WHY A HELD BUTTON CANNOT DISMISS IT.**  The autopilot pad script is a
state timeline, and its third line is:

    [at 600] lx=0 ly=0 rx=0 ry=0 lt=0 rt=0 b=0x001

which holds the guest's BTN_A down from frame 600 to the end of the round.
There is never a release, so the guest's UI never sees a BUTTON-DOWN
TRANSITION once the popup is up, and a modal dialog that waits for a press
waits forever.  (`m1` was unaffected because its popup appeared at the END
of its race, when nothing more was needed from the script.)

**閳?SO THE 2x2'S CELLS WERE NOT COMPARABLE, and the FIRST TWO READINGS OF
IT WERE BOTH WRONG.**  The first reading blamed the November 9th code; the
third cell (m3) corrected that to "the census"; and the draw counts
corrected it again to "the guest's persisted state, and the order the
rounds ran in".  **A 2x2 in which the system's own persisted state is not
reset between the cells is not a 2x2.**  The harness now snapshots the
guest's save data and puts it back before every round
(`.build/guest-state.ps1 -Snapshot | -Restore`).

### 9.5 What the failing rounds say about the guest's condition variable

m2's own log names the object and says what happened to it:

    phase=cond-wait-ledger obj=0x2110251d00 known=1 waited_ms=120000
      waits=1 signals=0 deficit_at_entry=1 epoch=0
      wait_caller=0x2109648a30 budget_ms=120000 outcome=GIVING-UP
    phase=cond-wait-abandoned reason=no-signal-within-budget
      returned=0_like_a_spurious_wakeup
    ... and then waits=2, waits=3, waits=4, with signals STILL 0.

`signals=0` means the guest never signalled this object at all, and the
waiter was released only by the port's 120 s give-up, which returns 0 --
the same answer a spurious wake-up gives.  The guest's own `while (!ready)`
loop then re-entered the wait, forever.

Two faults in one function, and the November 9th build has both:

  1. **THE REGISTRY LOCK, ONCE PER SECOND.**  The November 9th version read
     the cond-var ledger at the top of every pass of the wait loop.  That
     read takes `gRegistryLock`, and it takes it WHILE THE GUEST'S OWN HOST
     MUTEX IS HELD.  The census sampler takes the same lock and holds it
     while it pauses and resumes EVERY guest thread (7,071 threads per
     sweep, seconds of wall clock).  So the guest's cond-wait thread
     stalled for whole seconds at a time while holding a mutex that other
     guest threads needed -- and the producer that was going to signal
     never ran, which is what `signals=0` says.  The November 4th version
     took the lock once per WAIT, on entry, and never again.  **The rule is
     now: one acquisition at entry, one on an actual wake-up, two at the
     report points.  Never one per second.**
  2. **A DROPPED SIGNAL.**  A host `pthread_cond_t` has no memory: a
     signal that arrives while nobody is blocked is gone, and the guest's
     `while (!ready) cond_wait()` cannot recover it, because the predicate
     was already checked.  The November 9th epoch was meant to catch that
     and could not: its baseline was taken at entry, so a signal that
     arrived between two one-second slices was counted by the bridge and
     never seen by the waiter.  **The bridge now keeps a PENDING count per
     condition variable: a signal that arrives with nobody waiting is
     remembered, and the next waiter consumes exactly one of them and
     returns without waiting at all.**

**閳?AND THE CENSUS WAS COVERING FOR THE BUG.**  The census pauses and
resumes every guest thread every 500 ms, and that perturbation is enough to
close the lost-wakeup window most of the time -- so the guest ran "by
luck", at the price of 7,071 thread pauses per sweep.  Turning the census
off removed the accident and exposed the fault.  **A port must not depend
on a diagnostic instrument to accidentally fix its threading.**

### 9.6 The console freeze's cond-var, named

q163's new `cond-wait-ledger` line named the object the guest was waiting on,
which is the question the console freeze left open:

    phase=cond-wait-ledger obj=0x2110000660 known=1 waited_ms=120000
      waits=4 signals=1 deficit_at_entry=3 epoch=1
      wait_caller=0x2109423a30 budget_ms=120000 outcome=GIVING-UP
    phase=cond-wait-abandoned reason=no-signal-within-budget
      returned=0_like_a_spurious_wakeup

Four guest threads wait on ONE guest condition variable, it is signalled
exactly once, and the waiters are never released; the port gives up after
120 s and returns 0, the same answer a spurious wake-up gives, so the
guest's own predicate loop decides what to do next.  This is the shape of a
starved worker pool, and it is consistent with the race never starting.

**閳?THIS IS THE SAME FAULT AS 9.5, IN THE OTHER DIRECTION.**  Here the
condvar was signalled ONCE for FOUR waiters; in m2 it was signalled ZERO
times.  Both are the same underlying thing: the host condvar has no
memory, so the bridge has to keep the signal itself, and until it does,
the guest's wake-ups are a matter of luck.

### 9.7 The pulse, and the first round that measured the pursuit

THE EXPERIMENT.  One variable: the pad script's confirm button is released
for a few frames every cycle instead of being held down for the whole
round.  Same build, same card, same census setting as the round that
failed.

    v3   the fixed build, census OFF, PULSE   metrics live at frame 1830
                                              6120 frames in 406 s
                                              start lights 7, race screen 10

**閳?CONFIRMED: the held confirm button was what wedged the guest, and the
popup was what the confirm button could not dismiss.**

And v3 is the FIRST round that measured the pursuit with the new
instruments:

    lookahead (lam)   : {'adaptive': 205}     the configuration was in force
    la                : min 0.00  median 8.71  max 20.00
    progress          : last 7367
    raceline          : {'centre_spline': 145}

**閳?THE ADAPTIVE LOOK-AHEAD IS MEASURING FOR THE FIRST TIME, AND IT IS
VARYING.**  The corrected law gives 20 m on a straight and shortens towards
the corner; the median of 8.71 m over the round is what that looks like.
The old law would have printed 4.00 m for every single sample.

### 9.8 The pursuit drove the car backwards, and the log now says why

v3's `dir=` and `mot=` fields (added in this same round, because a decision
that is made once and never revisited is invisible in a per-frame line
unless the line carries it) read:

    f=2010 .. 2580   dir=0   la=0.00   mot=0.000,0.000
    f=2610           dir=1   la=20.00  mot=0.807,-0.590
    f=2670           dir=1   la=20.00  mot=-1.000,0.015   total 58712 -> 51160
    f=2730           dir=1   la=4.00   steer=-1.000
    f=2760           dir=1   la=9.31   steer=1.000

Three things, and the third is the bug:

  1. **FOR 570 FRAMES THE PORT HAD NO TARGET AT ALL.**  `la=0.00` means
     `raceLineTargetAdaptive()` returned false: the car was more than 25 m
     from the fitted centre line, so the port was steering a car it could
     not see the line for.  `dir=0` for the same period: the direction
     lock is decided inside that same call, so it had not been decided
     either.  The lock was therefore decided at frame 2610 -- 780 frames
     after the race started.
  2. **THE CAR TURNED ROUND AT FRAME 2670**, and `total` (the car's signed
     position along the track) fell from 58712 to 51160 while `snode` went
     261 -> 259.
  3. **THE FLIP RECOVERY DID NOT CORRECT THE LOCK.**  The recovery at
     `race_state_probe.cpp:2428` flips `g_drive.sign` -- the steering sign
     -- when the rate stays negative.  It did not touch
     `gRaceLine.direction`, which is what places the look-ahead point.  So
     the target stayed on the side the car had LEFT, that is behind it, and
     the controller chased a point behind the car at full lock in both
     directions.

**閳?THE FIX: the flip recovery now inverts the direction lock as well.**

This is NOT "re-deciding the direction every frame", which is what q142
measured and rejected: the flip carries a 600 frame hysteresis, fires only
on a sustained negative rate, and is excluded while the recovery is
deliberately reversing the car.  A car that is going the wrong way round
the track means the track's direction is the other way, so the lock has to
go with the sign.

### 9.9 There are TWO wedge screens, and the second one is not a button problem

Round v4 (2026-11-09) repeated v3 with ONE change -- the guest's save data
was restored before the round -- and it did NOT reach the race.  Its last
frame says why, and it is a different screen from the one that wedged m3:

    .build/eden-runs/20261109-162254-eden-rr3-v4-flipfix/frames/frame-005600.png
    -> the NASCAR event screen, with the guest's red glove on the event and
       a progress bar reading the progress at 0 %.

**=> THE GUEST WAS TRYING TO LOAD AN EVENT WHOSE ASSETS ARE NOT ON THE
CARD.**  The load never progresses, the screen never changes, and the race
never starts -- and no button press can fix that, because what is missing
is DATA and not a dismissal.

**=> SO THE TWO WEDGES ARE DIFFERENT, AND THE PULSE ONLY FIXES ONE.**

    m3   the confirm button held down      wedged on the REWARD POPUP
    v3   the confirm button pulsed         got past it, reached the race
    v4   the pulse AND the save restored   wedged on the EVENT LOAD, 0 %

**=> THE PULSE IS CONFIRMED BY m3 AGAINST v3: the script was the only thing
that changed, and the popup stopped wedging the guest.**  What v4 shows is
that the state restore is HARMFUL as implemented: it puts the guest back on
an event whose assets are not on the card.

**=> AND THE BIGGER POINT, WHICH IS NOT A PORT BUG AT ALL: the port cannot
reach a race unless the EVENT's data is on the card.**  That is a shipping
requirement -- the package has to carry the event data, or the user has to
have downloaded it -- and it is also why the "2x2" cells differed: the
guest's persisted state decides WHICH EVENT it lands on, and an event
whose assets are absent is a wedge that no input can clear.

=> The harness therefore has to do two separate things, and only one of
them is about input:

  * PULSE the confirm button, so a modal dialog cannot wedge the guest.
  * PUT THE GUEST ON AN EVENT WHOSE ASSETS ARE ON THE CARD, or the round
    measures the download screen instead of the pursuit.  The guest's
    current event is visible in the archived frames, so this is checkable
    rather than guessed.

**=> AND THE RULE THAT FALLS OUT OF IT, WHICH COSTS THE MOST TO LEARN: a
round whose start state is not controlled is not a measurement.**  Three
readings of the same 2x2 (the code, then the census, then the persisted
state) were all wrong, and each was wrong because the cells were not
comparable.  **The first thing to fix is the experiment, and only then the
thing being measured.**

### 9.10 The control ids the front-end driver needs, grounded in the guest's own files

The port can already read the guest's screen tree by control id
(`ui_control_probe.cpp`: `uiControlFind`, `uiScreenOpen`, and the current
screen's NAME in the sample).  What was missing was the TABLE, and the table
has to come from the guest's own .gui files, not from a screenshot.

`tools/gui_index.py` decrypts all 939 .gui files and indexes the 4,729
distinct `id_string`s.  Asked the right question, it answers exactly what
the driver needs:

    python tools\gui_index.py --out .build\gui_index.json
    python .build\gui-ids.py <id> [...]
    python .build\gui-ids.py --screens <name>

**THE EVENT MAP'S CARD IS `EventMapScreen_STREAM_GROUP_<GROUP>_card`**, one
per championship group, and every one of them carries the SAME pressable:

    MAP_EVENT_CARD_BTN              the pressable card, on EVERY group
    MAP_EVENT_CARD_STREAM           present only on the STREAMABLE groups
    MAP_EVENT_CARD_LOCKED           the event is locked
    MAP_EVENT_CARD_MANUFACTURER_FRAME
    MAP_EVENT_CARD_RACETEAM_FRAME

**AND THE STREAM FLAG IS THE DISCRIMINATOR.**  Measured from the index:

    stream=True   AMATEUR, ELITE, EXPERT, LEGEND, MASTER, PRO, PRO_AM,
                  career_group_card
    stream=False  NASCAR, ENDURANCE, ENDURANCE_PROTOTYPES,
                  ENDURANCE_GRAND_TOURING, EURO_TRACK_MASTERS, FORMULA_E,
                  SUPERCARS, SUPERTROFEO

**閳?THE MANUFACTURER CUPS ARE THE ONES THAT WEDGE.**  They have no
streamable card, and they are exactly the groups whose assets are not on the
card: the guest's own log says the assets are fine ("Asset download skipped -
all files up to date!"), and the stuck screen's progress bar reads 0 %.

**閳?SO THE TABLE IS SHORT AND IT IS EVIDENCE, NOT A GUESS:**

    on EventMapScreen, if MAP_EVENT_CARD_STREAM is present:
        press MAP_EVENT_CARD_BTN          -> a raceable event
    on EventMapScreen, if it is NOT present:
        the guest is on a manufacturer cup; go back and pick AMATEUR
    on Event_item, if EVENT_LOCKED is present:
        the event is locked; EVENT_LOCKED_BTN and
        EVENT_LOCKED_BTN_COST_CURRENCY are its cost, so do not press it

**閳?AND THE ARCHIVES CONFIRM THE IDS.**  The screen name is in the probe's
own line, so an archive says which group the guest was on:

    v3 (raced)   ui-ctl-br screen=EventMapScreen ... MAP_EVENT_CARD_STREAM
                 ... MAP_EVENT_CARD_LOCKED ... ACTION_BTN
                 then screen=CarSelectScreen ... BTN_RIGHT_CAR
    v4 (wedged)  ui-ctl-br screen=EventMapScreen ... MAP_EVENT_CARD_MANUFACTURER_FRAME
                 ... MAP_EVENT_CARD_RACETEAM_FRAME ... ICON_GOLD
                 and NO MAP_EVENT_CARD_STREAM

**閳?THE LESSON, WHICH IS THE SAME ONE THE WHOLE PROJECT KEEPS PAYING FOR: a
frame-based input script cannot express "press the button that means go",
and it cannot express "do not press anything on this screen".  It can only
press A a number of times, and the number of times that works is a
function of the frame rate and of how long the script runs.  The port
already has the guest's own vocabulary; the driver has to use it.**

### 9.11 The zero-code fix: hold the accelerator, and let the port navigate BY NAME

Two facts, measured on 2026-11-09, and together they are the whole fix.

**FACT ONE: A HELD BUTTON NEVER WALKS THE MAP; A PULSE DOES.**  The event
map is a scrolling world map ("EventMapScreen" is called "Stream Selection"
in the guest's own screen registry), so a button-down TRANSITION moves the
selection from one championship group to the next.

    m3, m1   the confirm button HELD      no transition, no walking
                                            the guest stays on the group it
                                            started on -- the streamable
                                            AMATEUR one -- and RACES
    v4       the confirm button PULSED    a transition, so the selection
                                            WALKED to the NASCAR card, whose
                                            assets are not on the card, and the
                                            guest sat on a 0 % progress bar

**FACT TWO: THE PORT CAN ALREADY PRESS A CONTROL BY NAME, AND NOTHING WAS
ASKING IT TO.**  `rr3-ui.txt` is a list of the guest's own control ids and
the port taps each one it finds on the current screen
(`ui_control_find` / `ui_control_next_request` in ui_control_probe.cpp,
called from guest_view_probe.cpp).  A request whose control is not on the
screen is SKIPPED, so one wrong id cannot block the others.  And the file
on the card asked for exactly one id:

    BTN_RACE

which the guest's own .gui files put on `MainMenu` and `RaceStartScreen`
and NOWHERE on the event map.  So the request was pressing nothing, and
the event map was navigated by the script's blind button count instead.

**閳?THE FIX IS ONE CARD FILE, NOT A NEW BUILD:**

    rr3-ui.txt:
        MAP_EVENT_CARD_BTN      the pressable event card, on EVERY group
        BTN_RACE                the race start button
        BTN_OK, BTN_CONTINUE    the popup screens

`.build/deploy-ui-requests.ps1` writes it and installs the HELD pad script
beside it.

**閳?AND ROUND v5, WITH NOTHING ELSE CHANGED, IS THE PROOF:**

    v5   the held script + the semantic requests, census off, the same build

        metrics live       149 samples, first at frame 1950
        start lights 7, race screen 10      (the normal counts)
        flips 1, stalls 0                   (v3 was flips 7, stalls 5)
        rres median 6.27 m                  (v3 was 9.60 m)

**閳?TWO FIXES ARE IN THAT ONE NUMBER.**  The semantic requests are what put
the guest in a race that the pursuit can be measured in, and the flip fix --
which inverts the direction lock together with the steering sign, because a
car going the wrong way round the track means the track's direction is the
other way -- is what took the stalls from 5 to 0 and the flips from 7 to 1.

**閳?AND WHAT IS STILL WRONG IS NOW MEASURABLE RATHER THAN MYSTERIOUS.**  The
lap progress still ends negative (the car still turns round at the end), and
the `dir=` and `mot=` fields are in the log, so the next question is a
measurement and not a theory.

### 9.12 What the dir= and mot= fields say about the pursuit's REAL first fault

Round v5 (2026-11-09) was the first round with the direction lock and the
windowed motion vector IN THE LOG, and they say something the earlier rounds
could not.

    f=2370 .. 2730   dir=0   la=0.00   mot=0.967,-0.255   steer=-0.05
    f=2760           dir=-1  la=4.47   mot=0.967,-0.255   perr=-0.46 steer=0.92
    f=2940           dir=-1  la=4.47   sdist=-20658        total 74964 -> 50141
    f=3030           dir=1   la=4.48   perr=+0.43         steer=-0.85  flips=1

**閳?READ IT BACKWARDS, BECAUSE THE FAULT IS EARLIER THAN THE DIRECTION.**

  1. **FOR 360 FRAMES THE PORT HAD NO TARGET AT ALL** (`la=0.00` means
     `raceLineTargetAdaptive()` returned false).  It refuses to aim at a car
     more than 25 m from the fitted line, and the car was further out than
     that -- it had already left the road.  `total` grew by only 433 units in
     those 360 frames, so the car was barely moving: it was off the line,
     probably against a barrier, and the port was steering it with a
     0.05-sized correction because it had nothing to aim at.
     **閳?THE RACE WAS LOST BEFORE THE PURSUIT EVER STEERED IT.**
  2. **THE DIRECTION LOCK WAS DECIDED AT f=2760, IN THE MIDDLE OF THAT
     MESS**, and it was decided as **-1**, while the car's own travel
     direction was `mot=0.967,-0.255`.  So the look-ahead point went on the
     OPPOSITE side of the car, the pursuit error became -0.46 rad, and the
     controller held full lock (0.92) into it.
  3. **THE CAR REVERSED** at f=2940: `sdist` went negative and `total` fell
     from 74964 to 50141.
  4. **THE FLIP RECOVERY CORRECTED IT** at f=3030: `flips=1` and the lock
     went back to `dir=1`, with the steering following.  **閳?The fix in
     9.8 WORKS: the lock and the steering sign are now corrected together.**
     But it took the 600 frame hysteresis to do it, and by then the car was
     already going the wrong way.

**閳?SO THERE ARE TWO FAULTS, AND THE SECOND ONE IS THE INTERESTING ONE.**

  * the pursuit does not engage early enough (the 25 m guard means the car
    is unguided through the opening of the race), and
  * the direction is decided ONCE, from a geometric comparison of the car's
    travel direction with the spline's node order, at a moment when the car
    is in a state where that comparison is not trustworthy.

**閳?AND THE ROBUST ANSWER IS THE GUEST'S OWN TRUTH, NOT OUR GEOMETRY.**
The guest already knows which way round the track it is: it publishes the
car's SPLINE NODE (`snode`) and its signed position along the track
(`total`).  **So the direction round the track is measurable directly from
the guest's own numbers -- does `snode` increase or decrease as the car
moves -- instead of being inferred from a comparison between the car's
heading and the polyline's neighbours, which is a MIRROR-SENSITIVE
inference made at a moment when the car may be facing any direction at all.**

**閳?AND THIS IS THE SAME RULE THE PROJECT KEEPS LEARNING, IN A NEW PLACE:**
the direction round a closed track cannot be told from a residual, and it
cannot be told from a single sample of a car that is out of control.  It has
to come from the thing that knows, and that thing is the guest.

### 9.13 The four-cell A/B, and the number that was wrong

**閳?FIRST, THE INSTRUMENT WAS LYING AGAIN.**  The report printed the
guest's `prog` member under the name "progress".  The project's own record
says "The car's best distance ever | 186,921 units = 10.35 % of a lap |
q145", and q145's last race-state line reads `total=186921 ... prog=9799`.
**閳?The lap progress is `total`, the guest's total spline distance, and the
number that matters is its MAXIMUM over the round.**  The report now prints
both, named, and `.build/lap-progress.py` prints the comparable table.

**閳?THE FOUR CELLS (2026-11-09, the same build, the same card, the same
binary, the guest's save restored before each one):**

    cell                          best total   % of a lap   rres   flips  stalls
    fixed    + centre line          69,367        3.84 %     11.80     2       3
    adaptive + centre line          58,110        3.22 %      1.37     2       0
    fixed    + racing line          57,091        3.16 %      2.08     1       0
    adaptive + racing line          74,016        4.10 %      5.63     7       7
    ------------------------------------------------------------------
    q145 (2026-11-04, the reference) 186,921     10.35 %      0.32     7      10

**閳?THREE THINGS COME OUT OF IT, AND ONLY THE FIRST IS COMFORTABLE.**

  1. **THE PURSUIT IS REPEATABLY MEASURABLE NOW.**  All four cells reached
     the race, with the normal 7 start lights and 10 race screens, the
     metrics object alive, and the port's closed loop driving.  That is the
     thing that was missing for a month, and it is worth more than any one
     of these four numbers.
  2. **ALL FOUR ARE BELOW THE REFERENCE, AND THE FIRST CELL HAS THE SAME
     CONFIGURATION AS q145.**  Centre line, constant 20 m, and it is 2.7
     times WORSE.  The only differences are the changes of 2026-11-09.  And
     the shape of the failure is in the log: at the end of that cell the
     car's progress rate is **2.76 units a frame against q145's 23.88**,
     with the steering **pinned at full lock (steer=1.000)**.  A pursuit
     that is saturated at full lock is not tracking the line.
  3. **THE ADAPTIVE LAW AND THE FIXED LAW BARELY DIFFER ON THIS TRACK.**
     `la` has median 20.00 m in ALL FOUR cells -- identical -- because most
     of the road ahead is straight and the law only shortens the look-ahead
     in the corners.  **閳?This A/B could not have separated the two laws
     even if the pursuit were perfect, and it did not.**  The spread
     between the four cells (3.16 % to 4.10 %) is of the same order as
     the difference between them, with one round per cell.

**閳?AND THE PRIME SUSPECT FOR (2) IS THE FLIP'S OWN CRITERION.**  The flip
recovery inverts the steering sign when the rate stays negative.  The rate
is a 120 frame window, and **the recovery reverses the car ON PURPOSE**, so
the recovery's own reverse drives the rate negative.  **閳?The flip can
fire on the recovery's signal, and inverting the direction LOCK on that
signal puts the look-ahead point on the wrong side of the car -- the one
thing the lock exists to prevent.**  The lock inversion is therefore
DISABLED, with the reason recorded in the code, and the next round measures
whether the distance comes back.

**閳?AND THE NEXT QUESTION AFTER THAT IS NOT THE LOOK-AHEAD LAW AT ALL.**  It
is the pursuit's ENGAGEMENT: the port refuses to aim at a car more than 25 m
from the fitted line, so the car spends the opening of the race unguided
(9.12), and the direction lock is decided from a geometric comparison at a
moment when the car is in no state to be compared.  The robust answer is the
guest's own signed `total`, which is already in the log.

### 9.14 The hypothesis was killed by its own experiment

The suspicion in 9.13 was that the direction-lock inversion -- added on
2026-11-09 -- was the regression, because the first A/B cell has the SAME
configuration as q145 and is 2.7 times worse.  So the inversion was turned
off and ONE cell was rerun, with everything else identical (same binary
except the one line, same card, the guest's save restored, the same
navigation).

    m6   the lock inversion OFF, centre line, constant 20 m
         best total 75,141 units = 4.16 % of a lap
    the same cell with the inversion ON
         best total 69,367 units = 3.84 % of a lap
    the four A/B cells, for scale
         3.16 % ... 4.10 %

**閳?4.16 % AGAINST 3.84 % IS INSIDE THE NOISE BAND OF THE FOUR CELLS, so
THE INVERSION IS NOT THE REGRESSION.**  The hypothesis was killed by the
experiment that was run to confirm it, and the inversion stays off until
its criterion can be rebuilt on something the recovery cannot poison.

**閳?AND THE ONE REMAINING SHAPE IN THE LOG IS MORE INTERESTING THAN THE
ONE THAT WAS SUSPECTED.**

    m6   the best total is reached at FRAME 1890 -- 450 frames after the
         race started -- and the round then runs for another 5,000 frames
         with flips 6 and stalls 9 and no further progress.
    q145 the car makes steady progress for 5,760 frames at 32.5 units a
         frame and is still going at the end of the round.

And the race itself starts much later today: the metrics object goes live
at frame 1440, against frame 540 in q145, so the guest spends 900 frames
more in the front end before there is a race to drive.

**閳?SO THE REMAINING DIFFERENCES BETWEEN q145 AND A TODAY'S CELL ARE THESE
FOUR, AND NONE OF THEM HAS BEEN ISOLATED YET:**

  1. the census: ON in q145, OFF in every 2026-11-09 round;
  2. the NAVIGATION: q145 had the blind A press and an rr3-ui.txt that
     asked for BTN_RACE -- a control that does not exist on the event map,
     so nothing was tapped; today the port TAPS MAP_EVENT_CARD_BTN, so it
     selects whatever card is under the glove, which may not be the card
     the blind press used, and the race starts 900 frames later;
  3. the cond-wait change (9.5);
  4. the clean loader (the asset fallback chain and the console release).

**閳?THE CHEAPEST NEXT DISCRIMINATOR IS (2), and it costs no build: take
MAP_EVENT_CARD_BTN out of rr3-ui.txt, so the guest is navigated by the blind
A press exactly as it was in q145, and rerun the same cell.**  If the
distance comes back, the port's own navigation was changing which event
raced; if it does not, (1) is next.

**閳?AND THE LESSON IS THE SAME ONE THE FLIP WAS, ONE LEVEL UP: the thing
that changed between two measurements is not necessarily the thing that
broke them, and the way to find out is to put the old thing back and
measure, not to reason about it.**

### 9.15 The port's own navigation is the variable, and the instrument lied AGAIN

**閳?THE INSTRUMENT, THIRD TIME.**  `total` is SIGNED: the guest publishes the
car's position along the track and it goes negative when the car drives
backwards, so the raw uint32 WRAPS.  The comparison table was taking the max
of the UNSIGNED value, so a wrapped negative -- the car going backwards --
looked like the best result of the round.  It is now signed.

**閳?AND THE ROUND THAT SETTLES THE NAVIGATION.**  The cheapest possible
discriminator: take MAP_EVENT_CARD_BTN out of rr3-ui.txt, so the port taps
NOTHING on the event map and the guest is navigated by the pad script's blind
confirm press, exactly as in q145.  Same build, same card, the guest's save
restored, same configuration (centre line, constant 20 m).

    q145  the reference                        race starts at frame  540
                                                  best total 186,921 = 10.35 %
    m7    blind navigation, lock inversion off   race starts at frame  540
                                                  best total     -2,728  (backwards)
    m6    the port taps MAP_EVENT_CARD_BTN       race starts at frame 1440
                                                  best total    75,141 = 4.16 %

**閳?SO THE PORT'S OWN NAVIGATION IS A VARIABLE, AND IT CHANGED WHEN THE
RACE STARTED.**  With the blind navigation the race starts on the SAME
frame as q145 -- 540 -- and with the port tapping the card it starts 900
frames later.  The port's tap selects whatever card is under the guest's
red glove, which is not necessarily the card the blind press used.

**閳?AND THE PURSUIT'S OWN FAULT IS NOW ISOLATED FROM THE NAVIGATION.**
In m7 the race starts exactly where q145's did, and the car still drove
backwards.  So the remaining distance from 10.35 % is NOT the navigation and
NOT the lock inversion (9.14).  What is left is the pursuit's own behaviour,
the census, the cond-wait change and the clean loader.

**閳?閳?AND THE NEXT ROUND IS THE CENSUS, WITH THE RACE NOW STARTING ON THE
SAME FRAME AS q145:** the same blind navigation with the census ON.  If the
distance comes back, the census is the variable -- and that would be the
third time the census has been blamed and the second time it has been
wrong, so it will be worth a repeat round before it is believed.

### 9.16 A CORRECTION: the magenta car is NOT a path-resolution bug

**THIS CORRECTS SECTION 9.4's LAST PARAGRAPH, WHICH WAS WRONG.**

The earlier reading claimed that 45 asset-list entries could not be resolved
locally, so the manifest kept the server's digest for them, and that the
port therefore served the guest a digest for a file it did not have.  **That
count was a misreading of the log**: the counter grepped only the PATH field
of the "assetlist-entry" lines and ignored the rest of the line.  Those 45
lines are REWRITES THAT SUCCEEDED.

WHAT THE SAME LOG ACTUALLY SAYS:

    phase=assetlist-entry path=/assets_2048x1536/common/sprites.android.atlas
      md5=2ab3d810...->72bcfd205a917770eebb8a1a9e3dcbd0 size=39460
      source=rr3gui0:/files/.depot/gui_assets/2048x1536/common/sprites.android.atlas
    phase=asset-invariant path=... published=72bcfd20... served=72bcfd20...
      agree=1 found=1 src=rr3gui0:/files/.depot/gui_assets/2048x1536/common/...
    phase=cc-asset-req path=... want_md5=72bcfd20... digest_field=wire candidates=13
      tried=.depot/assets_2048x1536/common/sprites.android.atlas|files/.depot/...

and for the magenta car itself:

    phase=repair-candidate path=assets_2048x1536/events/map/featured/
      weekly_events/lexus_is_f350_catalunya/sprites.android.atlas
      resolved=1 digest=debbef8a79a15e0b2aeb475039e2beab
      card=.../.depot/gui_assets/2048x1536/.../sprites.android.atlas present=0
      source=.../.depot/assets_2048x1536/.../sprites.android.atlas

**閳?THE FILE IS FOUND, THE DIGEST IS PUBLISHED, THE SERVED DIGEST MATCHES
THE PUBLISHED ONE (agree=1, found=1), AND THE GUEST ASKS FOR EXACTLY THAT
DIGEST.**  And no texture failed to LOAD: every "unable to load file" line
in the round was counted by extension and there is not one texture among
them.

**閳?SO THE TEXTURE IS CORRECTLY SERVED AND THE FAULT IS DOWNSTREAM OF
THAT.**  What is left is the part the port cannot currently see:

  (a) THE TEXTURE UPLOAD IS REJECTED BY THE DRIVER.  The guest's atlases
      are "sprites_0.rgb.pvr.z" -- a COMPRESSED PVR texture.  The port
      serves the bytes; if the host driver cannot decode that format the
      upload fails and the material samples an incomplete texture.  The
      port traces the upload calls and COUNTS them; it never reads
      glGetError() afterwards.
  (b) THE SHADER NEVER BECOMES USABLE.  The port traces glCompileShader
      and glLinkProgram and counts the calls; it never reads
      GL_COMPILE_STATUS or GL_LINK_STATUS, and never reads the driver's
      info log.

**閳?(a) AND (b) ARE THE TWO THINGS THE PORT CANNOT CURRENTLY TELL APART,
and that is the whole problem: the instrument does not exist.**  So the
work is an instrument first -- read the shader status and the upload error
after every guest call that can fail, and report only failures, with a
budget -- and a fix second, if the fault is findable from the source.

**閳?AND THE LESSON, WHICH IS THE THIRD TIME THIS PROJECT HAS PAID IT IN
ONE WEEK: a count taken from a log is only as good as the fields that were
actually read.**  Three readings of the same rounds were wrong in a row --
the 2x2 (the cells were not comparable), the flip hypothesis (killed by its
own experiment), and this one (the counter read a field and ignored the rest
of the line).  **閳?PRINT THE WHOLE LINE, NOT A FIELD OF IT, AND GREP FOR
WHAT THE LINE SAYS, NOT FOR A SUBSTRING OF IT.**

### 9.17 The magenta rival cars: block layout corruption vs format advertising and delivery

**THE MEASUREMENT PIXEL BY PIXEL (NOT A MISSING TEXTURE):**
In frame 2000 of the m9 run (`.build/eden-runs/20261109-202239-eden-rr3-m9-nov4-binary-todays-card/frames/frame-002000.png`)
and its 4x crop (`frame-002000.magenta-crop.png`), rival DTM cars (BMW M4 DTM,
Mercedes C63 DTM) render magenta with dark purple windows.
Measuring pixel values proves this is NOT a missing-texture colour:
zero pixels in the frame are exactly (255, 0, 255).
What actually appears on the car bodies:
  (255,4,255) x40, (192,4,192) x17, (221,4,229) x7, (187,7,204) x5, (255,7,255) x4, (190,29,220) x3
This represents a normal grey/white car livery where the green channel is zeroed
(white 255,255,255 -> 255,4,255; grey 192,192,192 -> 192,4,192), and window glass
becomes dark purple (60,60,60 -> 60,0,60). The texture is decoded, but decoded
with the wrong block layout.

**THE ASSET DATA AND DELIVERY ARE VERIFIED GOOD:**
- Source pack member `files/.depot/vehicles/2017_bmw_m4_dtm/livery/2017_bmw_m4_dtm_ext.dxt.dds.z`
  (266,228 bytes on disk) has 4-byte LE size 699,192 + zlib payload.
  It inflates to a valid 1024x1024 DDS with 11 mip levels and FourCC 'DXT1'
  (8 bytes per 4x4 block).
  CPU decode via Pillow and via `rr3/dxt_decode.hpp` produces a normal grey car
  (mean RGB 125, 122, 126) with ZERO green-zeroed pixels.
- The delivery log in m9 (`guest-view.log`) proves the guest received exactly these
  266,228 bytes (`phase=map-app`, `phase=stat-layout size=266228`, `phase=open-ok`).

**LOG CAP EXPLANATION FOR THE DXT5 TRACE ARTIFACT:**
Earlier logs in m9/m10 showed:
  `phase=ctexImage2D ordinal=16777472 target=00000000000083f3 data`
  `... (8 mip levels from 256x256 down to 2x2) ...`
Internal format 0x83F3 is `GL_COMPRESSED_RGBA_S3TC_DXT5_EXT` (16 bytes per block).
The reason only 0x83F3 was logged is that `guestViewTracedGlCompressedTexImage2D`
had a hard cutoff `if (g_glStats.compressedTexImage2D <= 8)`. Those 8 calls belonged
to `vehicles/common/car_rotor_glow.dxt.dds.z`, which is genuinely 256x256 DXT5 on disk.
All subsequent texture uploads (including car liveries) were suppressed by the budget.

**THE THREE DISCRIMINATED HYPOTHESES:**
- H1: The candidate chain served a format-specific request with bytes of another format.
- H2: The port's asset list rewrite and the guest's format decision disagreed.
- H3: Mesa 20.1.0-rc3 on this target cannot decode S3TC or decodes DXT1 with green masked.

**THE DIAGNOSTIC INSTRUMENTS INTRODUCED:**
1. `graphics_probe.cpp` pixel readback:
   Stage 9 now performs `glReadPixels(640, 360, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE)`
   and compares the GPU pixel against reference CPU decode of the exact same DDS block
   via `decodeDxt1Block` / `decodeDxt5Block`.
   Probes both GUI atlas (`sprites_0.dxt.dds.z`) and vehicle livery
   (`2017_bmw_m4_dtm_ext.dxt.dds.z`), logging:
   `phase=probe-dxt1 asset=... fourcc=... w=... h=... internal=... err=... got=(r,g,b) want=(r,g,b) match=0/1`
2. Linked compressed texture upload tracking:
   A ring buffer in `guest_filesystem.cpp` records served DDS assets with parsed FourCC,
   dimensions, and mip counts. `guestViewTracedGlCompressedTexImage2D` reports the
   recent served file alongside `internalformat` and `glGetError()` with a 32-line budget.
3. Software DXT fallback:
   `__wrap_glCompressedTexImage2D` in `gfx_gles.cpp` now supports translating S3TC uploads
   to RGBA8 on CPU via `decodeDxtImage` and `__real_glTexImage2D` when `RR3_SW_DXT=1` is set.
4. Defect A Npad heartbeat:
   Added `npad-heartbeat` diagnostic (every 5s and on slot/button/analog change) reporting
   `state=npad-none|npad-idle|npad-active`, connection type, buttons (hex), sticks, and
   autopilot injection. Raw HID fallback is silenced during Npad activity and polled at
   15-frame cadence.

**WHAT REMAINS UNVERIFIED:**
- The first Eden run with the new diagnostics will report whether Mesa's `probe-dxt1`
  returns `match=1` or `match=0` (confirming or ruling out H3).
- The `ctex-upload` log lines will report whether the guest passed 0x83F1 (DXT1) or
  0x83F3 (DXT5) when uploading vehicle liveries.

### 9.18 The magenta rivals, continued: the guest's format ORDER, and what the GPU does with the bytes

**THE FORMAT ORDER THE GUEST ASKS FOR (measured from the `path-req` lines):**
The guest asks for a texture by SPELLING, and it walks the list:
`..._sprites_0.rgb.pvr.z` -> `..._sprites_0.etc.dds.z` -> `..._sprites_0.dxt.dds.z`
-> `..._sprites_0.atc.dds.z`.  PVR first, then ETC1, then DXT, then ATC.  It
takes the first one that EXISTS.

**WHERE EACH SPELLING EXISTS ON THIS CARD:**
- The card's loose `.depot` (the original Android app's own files) carries the
  PVR and ETC1 spellings -- for example
  `.depot/assets_2048x1536/common/sprites_0.rgb.pvr.z` (1,021,253 B) and
  `.depot/vehicles/<model>/livery/<model>_ext_<colour>.etc.dds.z`.
- The SEVEN EXTERNAL VOLUMES were built from the DXT data pack (the pack whose
  name and sha256 are recorded as `source_archive` / `source_sha256` in
  `data/rr3-data-manifest.json`; the archive itself is a ~6.6 GB zip whose file
  name carries CJK characters and is therefore not quoted here), and they
  carry ONLY the DXT spelling: of the
  11,155 `*.dds.z` entries in `tracks` + `vehicles-mid`, every single one is
  `.dxt.dds.z`.

閳?**So a car whose assets are in the loose `.depot` gets its PVR/ETC spelling
and renders correctly; a car that exists ONLY in the volumes falls through to
the DXT spelling.**  That is exactly the split the symptom shows: the 82 cars
the card has are fine, and the DTM rivals -- which the card does not have --
are magenta.

**THE GUEST'S OWN FORMAT DECISION IS CORRECT (measured, `ctex-upload` lines):**
```
phase=ctex-upload ordinal=1 ... internal=0x83f3(DXT5_RGBA) err=0x0 recent_file=".../vehicles/common/car_rotor_glow.dxt.dds.z" recent_fourcc=DXT5 recent_dim=256x256
phase=ctex-upload ordinal=10 ... internal=0x83f1(DXT1_RGBA) err=0x0 recent_file=".../vehicles/common/arms_norm.dxt.dds.z" recent_fourcc=DXT1 recent_dim=512x512
```
The guest uploads each texture with the internal format that matches the
FourCC inside the file it was given (DXT5 file -> 0x83F3, DXT1 file -> 0x83F1),
and every upload reports `err=0x0`.  閳?**H1 (the alias chain answered a
format-specific request with another format's bytes) and H2 (the asset-list
rewrite and the guest's format decision disagreed) are DEAD.**

閳?**WHAT IS LEFT IS THE GPU'S OWN DECODE.**  The bytes are good (the CPU
decodes them into a normal grey car, mean RGB 125,122,126, zero green-zeroed
pixels) and the guest hands them over in the right format with no GL error --
and the result on screen is the same texture with its GREEN CHANNEL ZEROED.

**THE FIX, AND ITS STATE: `swdxt=1` IN `sdmc:/switch/rr3-gfx.conf`**
`swdxt=1` makes the port decode DXT1/DXT5 itself
(`include/rr3/dxt_decode.hpp`) and upload the pixels as plain RGBA, which
takes Mesa out of the S3TC decode entirely.  The decoder is proved by
`native-switch/tests/test_dxt_decode_contract.py` (27 checks, and the gate
runs it).  It is a conf key and not an environment variable because the port
runs as an NRO on a console, where there is no environment to set.
**IT IS OFF BY DEFAULT (`swdxt=0`), because the first version of it broke the
event card -- see 9.19.**  The mechanism is right (the read-back says the GPU
returns the CPU's own pixels unchanged) but the port cannot yet attribute an
upload to the file it served, and the safe form of this fix re-encodes at
SERVE time instead.

**THE INSTRUMENT, AND TWO WAYS IT WAS WRONG FIRST:**
`phase=dxt-readback` prints what the GPU returned for a texel next to what the
CPU decoded for the same texel.
1. It first reported `match=0` (the GPU disagrees) when the truth was "nothing
   was measured": this Mesa build answers `GL_FRAMEBUFFER_UNSUPPORTED`
   (0x8CD6) when a COMPRESSED texture is attached to a framebuffer, so the
   pixel came back (0,0,0).  The verdict is now THREE-VALUED: `1` agrees,
   `0` disagrees, `-1` NOT MEASURED, with the status and the GL error on the
   line.  **"NOT MEASURED" IS NOT "MEASURED AND WRONG".**
2. It then read the texture back the moment level 0 arrived, and a texture
   whose mip chain is incomplete SAMPLES BLACK.  The measurement is now
   DEFERRED until the next texture starts, at which point the previous one has
   its whole chain.

**THE CONTROLLER, MEASURED THE SAME WAY (Defect A):**`phase=npad-heartbeat ... state=npad-idle type=FullKey seen_press=0
buttons=0x0 autopilot_injected=0` -- the emulator DOES hand the guest a
Nintendo Pro Controller (a FullKey one), and it never changes because no host
pad is bound to it.  Eden's own configuration says the same thing:
`player_0_button_a="engine:keyboard,code:67"` and the same for every other
button of every player, and `enable_all_controllers=false`.  The pad itself is
fine: XInput slot 0 is CONNECTED.  So on the PC the work is in EDEN's
controller configuration, and the port's job is only to make the difference
visible in one log line -- see `docs/CONTROLLER-ON-PC.md`.

**THE A/B, RUN AGAINST THE SAME SAVED STATE (rounds `dxtab0` and `dxtab1`):**
Both rounds start from the SAME restored guest state (`.build/guest-state.ps1
-Restore -Tag dxtab0`), the same build, and differ in ONE thing: the `swdxt`
key.

- `dxtab0` (swdxt off, the GPU decodes the S3TC blocks): the texture arrives
  on screen with its green channel zeroed -- the m9 frame above, measured pixel
  by pixel.
- `dxtab1` (swdxt on, the port decodes the blocks and uploads RGBA): the
  read-back returns the CPU's own pixels, unchanged:
  ```
  phase=dxt-readback ordinal=2 ... internal=0x83f1(DXT1) w=512 h=512 status=0x8cd5 err=0x0 got=(129,255,129) want=(129,255,129) match=1 sw=1
  phase=dxt-readback ordinal=3 ... internal=0x83f1(DXT1) w=1024 h=1024 status=0x8cd5 err=0x0 got=(127,127,255) want=(127,127,255) match=1 sw=1
  ```
  `status=0x8CD5` is GL_FRAMEBUFFER_COMPLETE -- the texture is plain RGBA8
  here, which a framebuffer DOES accept, so this is a real verdict and not a
  "not measured" one.

閳?**Same bytes, same game, same shader, one switch: the GPU's S3TC decode is
what turned a grey car into a magenta one.**

### 9.19 The software DXT path broke the event card, and why "the internal format says DXT" is not enough

**WHAT HAPPENED (measured, round `dxtab1`):** with `swdxt=1` the event card in
the main menu rendered as rainbow noise (989 pink pixels per frame against the
10-pixel noise floor of the billboard), while the SAME frame of round `dxtab0`
(`swdxt` off) shows the red car perfectly.  The difference between the two
rounds was one conf key, so the key was the cause.

**WHY, AND IT IS NOT A DECODER BUG:** the event-card atlas is not a DXT
texture at all.  In the pack it is
`files/.depot/gui_assets/2048x1536/events/event_cards/sprites_0.rgb.pvr.z` --
a PVR texture -- and the guest uploads it under an S3TC internal format.  The
software path took "the internal format is 0x83F1, so these bytes are DXT1"
and decoded PVR bytes as DXT blocks, which is what turns an image into noise.

閳?**THE INTERNAL FORMAT PROVES NOTHING.  THE FILE DOES.**  The port already
knows what it handed over: the served-texture ring records the FourCC of every
texture it serves, and the software path now decodes ONLY when that record
says DXT1 (for 0x83F0/0x83F1) or DXT5 (for 0x83F3).  Anything else -- a PVR
atlas, an ETC1 texture, no record at all -- goes to the GPU exactly as before.

**WHY IT WAS MISSED TWICE, AND THE RULE:**
1. The trace that showed the uploads (`ctex-upload`) had a 32-line budget and
   it was spent entirely on the car's own textures, so the GUI atlas upload
   that broke was never recorded.  **A BUDGET ON THE OUTPUT HIDES THE CASES
   THAT MATTER; THE BUDGET HAS TO COVER THE DIFFERENT KINDS OF ASSET.**
2. The first A/B was run against a race, and the race looked FINE, so the
   corruption was not noticed until the menu was compared frame by frame.
   **A FIX THAT IS VERIFIED IN ONE SCENE IS NOT VERIFIED.**

閳?**THE RULE THIS ADDS:** a port-side change to how a texture is delivered has
to be compared in EVERY kind of screen that uses a texture -- menu, race, HUD
-- and the delivery decision has to be made from the FILE the port served, not
from a parameter the guest passed.

**AND THE LINKAGE WAS NOT ENOUGH EITHER (round `dxtab2`):** the second
attempt decoded only when the served-texture ring said "DXT1/DXT5" for the
most recently served texture, and the event card was STILL rainbow noise.
The reason is the age of the record: the guest mmaps the GUI atlases at
startup and uploads them hundreds of frames later, so by the time the menu
draws, the ring holds some other texture entirely.  **"THE TEXTURE I SERVED
MOST RECENTLY" IS NOT "THE TEXTURE BEING UPLOADED".**

閳?**SO THE SWITCH IS OFF BY DEFAULT (`swdxt=0`) AND THE FIX IS NOT YET
SHIPPED AS A DEFAULT.**  The mechanism is proved -- with the switch on, the
read-back says the GPU returns the CPU's own pixels unchanged
(`match=1 sw=1`, eight textures) -- but the port cannot yet tell WHICH upload
belongs to WHICH file it served.

閳?**WHAT THE SAFE FIX LOOKS LIKE, AND WHY IT IS THE NEXT PIECE OF WORK:** do
not decide at upload time at all.  Re-encode AT SERVE TIME: when the port
serves a `.dds.z` whose DDS says DXT1/DXT5, decode it, write an UNCOMPRESSED
DDS header and the RGBA pixels, and publish the new size and md5 in the asset
list (the port already rewrites those).  The guest then reads the DDS header
out of the file it mapped, sees an uncompressed format, and uploads RGBA --
so the format cannot disagree with the bytes, because the bytes SAY so.  The
read-back stays as the instrument that proves it.

### 9.20 The grey-white HUD blocks: a file the game GENERATES, and nothing we have has it

**THE SYMPTOM:** parts of the HUD render as grey-white blocks.

**WHAT THE GUEST ACTUALLY ASKS FOR (measured, m9 guest-view.log):**
```
phase=stat-path ... rc=-1 errno=2 guest='sdmc:/switch/rr3-native-rehost/.depot/gui/processed/LocalStyles.gui'
                       primary='rr3core:/files/.depot/gui/processed/LocalStyles.gui' fallback='rr3core:/files/apk/res/gui/processed/LocalStyles.gui'
phase=guest-log-any ... LoadReadOnlyMappedFile failed getting full path: gui/processed/LocalStyles.gui
phase=guest-log-any ... Asset::LoadFile unable to load file: 'gui/processed/LocalStyles.gui'
```
and the same for `gui/processed/LocalStyles_480x320.gui`.

**WHERE IT IS NOT:**
- not in the card's loose `.depot/gui/` (338 raw `.gui` files, no LocalStyles),
- not in `core.romfs` (`gui/processed/` has 3,870 entries there, and the ones
  for the series DO exist: `gui/processed/limited_time_series/common/LocalStyles.gui`
  is served with size 1014),
- not in the DXT, ETC or ATC data packs (zero `LocalStyles` members).

**AND THE GUEST NEVER WRITES IT:** every `map-write` line in the archive is for
something else (`ttss.2.dat.bak`, `webimage_cache`, `asset_list_base.txtCache.txt`,
the `assets_2048x1536/...` directories).  So it is not a write that the port
blocks -- the file simply is not there.

閳?**閳?IT IS A FILE THE APP GENERATES IN ITS OWN FILES DIRECTORY ON FIRST RUN**
(the name says it: LOCAL styles, next to a pre-baked set for every series), and
every copy we have came from the APK or from a data pack, neither of which
carries it.  **THE ONLY PLACE IT EXISTS IS THE ANDROID DEVICE THAT HAS RUN
THE GAME.**

閳?**WHAT CLOSES IT:** copy it off the phone, into the card, where the port's
third candidate (the same path on the SD card) will find it:
```
Android/data/com.ea.gp.fifteen15.fnhd/files/.depot/gui/processed/LocalStyles.gui
Android/data/com.ea.gp.fifteen15.fnhd/files/.depot/gui/processed/LocalStyles_480x320.gui
  ->  sdmc:/switch/rr3-native-rehost/.depot/gui/processed/
```
閳?**THE LESSON:** a content set assembled from an APK and from data packs is
not the same as the content set a device has after the game has run on it.
**THE MISSING FILES ARE THE ONES THE APP GENERATES, AND ONLY THE DEVICE HAS
THEM.**

### 9.21 THE MAGENTA FIX: THE VOLUMES ARE BUILT FROM TWO PACKS, NOT ONE

**THE ROOT CAUSE, IN ONE LINE:** the guest asks for a texture by SPELLING and
walks the list `pvr -> etc -> dxt -> atc`, taking the first one that EXISTS.
The card's loose `.depot` carries the pvr/etc spellings for the 82 cars it
has; the seven external volumes were built from the DXT pack, which carries
ONLY the dxt spelling.  A car the card does not have therefore fell through
to dxt -- and Mesa's S3TC decode zeroes the green channel of that texture.
**閳?THE MAGENTA IS NOT A BUG IN THE PORT.  IT IS THE WRONG PACK ON THE CARD.**

**WHY THE DXT PATH IS WRONG AND THE ETC PATH IS NOT (measured):**
- dxt: the guest uploads it with `internal=0x83f1/0x83f3` and it arrives on
  screen with its green channel zeroed (9.18).
- etc: the SAME guest uploads it with `internal=0x8d64` (GL_ETC1_RGB8_OES) and
  it renders correctly -- that is what the 82 cars on the card have been doing
  all along.

**THE FIRST ATTEMPT WAS WRONG, AND IT BROKE THE GAME.**  Rebuilding ALL SEVEN
volumes from the ETC pack does not work: round `etcv1` reported
```
front-end layout opened 0    main menu layouts open 0    EventMapScreen 0
start lights 0              race screen 0
```
against the DXT baseline's 4 / 20 / 193 / 7 / 10.  The packs are NOT
interchangeable -- the ETC pack carries 12,305 `gui_assets` entries against
the DXT pack's 12,653, and the front end cannot be built without them:
```
DXT: 50,608 members  gui=2,825  gui_assets=12,653  tracks=12,229  vehicles=17,732
ETC: 50,168 members  gui=2,825  gui_assets=12,305  tracks=12,233  vehicles=17,679
```

**THE FIX THAT WORKS IS A HYBRID:** the four volumes the FRONT END reads
(`core`, `gui-hd`, `gui-sd`, `tracks`) come from the DXT pack, and the three
volumes the CARS read (`vehicles-classic`, `vehicles-mid`, `vehicles-modern`)
come from the ETC pack.  The vehicle volumes carry the car's MESHES as well
as its textures, and the meshes are the same bytes in both packs -- only the
texture compression differs -- so swapping the whole volume keeps the
geometry and changes the format.

`.build/merge-hybrid-volumes.ps1` assembles it (every volume is taken from a
build that produced it, so the manifest's sha256 is the one that build
recorded, and the merge re-verifies it) and `.build/deploy-volumes.ps1` puts
it on the card one file at a time -- the card has no room for two copies --
with every sha256 checked against the manifest.

**MEASURED ON THE CARD WITH THE HYBRID (round `hybrid1`):**
```
front-end layout opened 4   main menu layouts open 20   EventMapScreen 194
start lights 7             race screen 10
```
against the DXT baseline's 4 / 20 / 193 / 7 / 10 -- the front end is
INDISTINGUISHABLE from the set that boots.
```
ctex-upload: 30 x ETC1 (0x8d64, recent_fourcc=ETC)   2 x S3TC
  the two S3TC uploads are the WATER NORMAL MAP from the card's own loose
  copy (.depot/Tracks/common/gnd/water/water_world_normal.dxt.dds.z), not a car
```
and the frame scan of the round finds no green-zeroed pixel at all: its
worst frame holds 590 pink pixels and they are (255,77,181) -- the
advertising billboard, whose green channel is 77 -- where the magenta rivals
were (255,4,255) and (192,4,192), a green channel of FOUR.

閳?**EVERY car texture is uploaded as ETC1 now, so Mesa's broken S3TC decode
is out of the picture for the cars, and the front end is still the DXT one
that boots.**  The volumes are also smaller than the ones they replace
(gui-hd 1,443,906,568 against 1,663,784,980 bytes), so the card gained space.

**AND THE PORT-SIDE EXPERIMENT IS KEPT, OFF BY DEFAULT:** `swdxt=1` still
decodes DXT on the CPU (9.19 proved the mechanism and proved that the port
cannot attribute an upload to the file it served).  It is the tool to use if a
future pack ships a texture format the GPU cannot decode and there is no
alternative spelling of it in the pack.

**THE LESSON THIS COST, TWICE OVER:**
1. A fix verified in ONE scene is not verified.  The pure-ETC set looked
   perfect in the upload trace -- 32 ETC1 uploads and no S3TC at all -- and
   still did not reach the race.  **THE MEASUREMENT THAT MATTERS IS THE ONE
   THAT ANSWERS THE USER'S QUESTION: DID THE GAME COME UP?**
2. A card that carries a wrong file is worse than a card that carries none.
   The same thing happened with the HUD stand-in (9.20): the per-series
   `LocalStyles.gui` was put on the card as the top-level one, and the guest
   stopped reaching the race.  It was taken back off.  **AN EXPERIMENT ON THE
   CARD HAS TO BE REVERTED UNLESS IT IS VERIFIED IN THE GAME IT CHANGES.

### 9.22 The pursuit gave up on the racing line exactly when the car needed it

**THE MEASUREMENT (round `hybrid1`, 223 race-state samples, read out by the
port's own `.build/pursuit-trace.py`):**
```
    frame   total    perr  pur  steer   mag  dir flips stalls thr brk   la  ctdist
      630       0   0.000   0  0.000  0.00   0     0      0   1   0   0.0 13076.48
     1530   67927  -1.295   1  1.000  0.29   1     1      2   0   1  20.0    7.04
     3330   58576   0.000   0 -0.410  0.41   1     4      4   1   0   0.0 12031.40
     5430   87803   0.000   0  0.530  0.53   1     7      6   1   0   0.0 47014.71
    pursuit on 153/223 samples; flips=9 stalls=7; final total=89623 (3.0 %)
```
against the reference round's 186,921 (10.35 %).

**THE MECHANISM, IN THREE STEPS:**
1. `raceLineTargetAdaptive()` refused the racing line whenever the car was
   more than **25 m** from it.  That was the guard's job: a car far from the
   line is not on this track's line, and aiming at it would be aiming at
   noise.
2. But when the line was refused, THE SAMPLE KEPT THE GUEST'S OWN AIM
   TARGET, and that target is garbage when the car is off the racing line --
   the measured distances are 13,076 m, 12,031 m, 19,059 m and 47,014 m.  The
   port's own plausibility test then refused it too (`targetPlausible`), so
   the pursuit switched itself OFF (`pur=0`) and the recovery took the wheel
   with a full lock.
3. The recovery is a full-lock manoeuvre that ends in a spin or a stall
   (flips=9, stalls=7), and the car never came back: the pursuit could not
   come back either, because the line was still refused.

閳?**THE 25 m GUARD WAS THE ONLY THING THAT COULD HAVE STEERED THE CAR BACK
ONTO THE TRACK, AND IT WAS THE THING THAT PREVENTED IT.**

**THE FIX:** the line keeps the car.  Between "on the line" (25 m) and "not on
this track's line at all" (250 m) the TARGET IS THE NEAREST POINT ON THE LINE
-- a look-ahead of zero -- so the car is pointed back onto the track instead
of at a point further along it that it cannot see from there.  The hard limit
is still there, so a car that is nowhere near this track's line is still
refused.

The host test has teeth: the old law answered "no target" for the car below,
and the new law answers with the nearest point on the line.
```
  a car 100 m off the line still gets a target               ok
  100 m off the line : target 99.91 m away, 62.59 m from the centre
  the look-ahead is zero for a car that is off the line      ok
  the target is about 100 m away -- the nearest point on the line ok
  the target lies ON the line                                ok
  a car 500 m off the line gets no target at all             ok
```

**THE RULE:** a guard that exists to keep the controller from steering on
noise must not be the same guard that stops it steering at all.  When the
"right" input goes bad, the fallback has to be the port's OWN model of the
track, not the guest's.

**WHAT THE FIRST ROUND OF THE FIX DID AND DID NOT SHOW (round `pursuit1`):**
It did not settle the question, and the log says why:
- the round ENDED at frame 2,162 (the reference rounds race to about 6,600),
  so the absolute progress (76,368) is not comparable with the 89,623 of the
  round before it;
- the last sample has `la=0.00`, which is the NEW branch (a car off the line
  gets a look-ahead of zero), and `ctdist=13215.19` -- so the FITTED LINE was
  itself 13 km from the car in that sample.  The port refused to aim at it
  (the hard limit is 250 m) and kept the guest's own target, which is why the
  pursuit was still off (`pur=0`).

閳?**So the change cannot make things worse** -- a line that is 13 km away is
refused, not aimed at -- **but the layer UNDER it is the real one: the fitted
chunk does not follow the car.**  The line is fitted once, on the chunk that
was current then; when the car is on another part of the track the nearest
point of that line is kilometres away, and the port is left with nothing.

閳?**THE NEXT PIECE OF WORK IS THE CHUNK, NOT THE GUARD:** the fitted chunk
has to follow the car -- the guest's own `snode` says which node the car is
on, and the chunk boundaries are in the spline -- so that "the nearest point
of the line" is always metres away and not kilometres.  Until that is done,
the fallback only covers the case where the car is a hundred metres off the
line it was fitted on, which is the spin-into-the-runoff case and not the
wrong-chunk case.

### 9.23 The chunk follows the car: the line is picked with the transform the fit already has

**THE FIX, AND WHY IT NEEDS NO RE-FIT:** the transform -- the scale, the
offset and the axis variant -- is a property of the TRACK, not of the chunk.
Every chunk of one spline file lives in the same stored coordinate system, so
the transform the fit established puts them all in the port's frame.  So the
chunk the car is ON can be found with that transform: `raceLineNearestChunk()`
walks the chunks, measures the car's distance to the nearest SEGMENT of each
one, and the smallest distance wins.

The host test has teeth -- the second chunk is 187.5 m from the first, so a
picker that kept the fitted chunk would be 187 m out:
```
  the chunk the car is on is found                           ok
  it is the chunk the car is on, not the fitted one          ok
  car on the second chunk : second_spline at 0.09 m
  the distance to that chunk is small                        ok
  the car on the first chunk picks the first chunk           ok
```

**MEASURED (round `chunk1`, same state, same volumes, same build otherwise):**
```
    frame   total    perr  pur  steer   mag  flips stalls thr brk   la  ctdist
     3390   93520  -1.376   1  1.000  0.11     3      1   1   0  20.0   10.45
     3870  106015   2.415   1 -1.000  0.11     4      2   0   1  20.0   16.49
     5790   94034  -2.464   1  1.000  0.59     6      7   0   0   0.0   38.66
    pursuit on 150/193 samples; flips=6 stalls=7; final total=94034
```
against the round before it (hybrid1), whose last sample had `ctdist=13215.19`
-- the fitted chunk 13 km from the car, the pursuit off (pur=0), flips=9,
stalls=7 and a final total of 89,623.

閳?**THE TARGET IS NOW METRES AWAY INSTEAD OF KILOMETRES** (`ctdist` 10.45 m,
16.49 m, 38.66 m against 13,215 m), the pursuit is on for 150 of 193 samples,
the flips are down from 9 to 6 and the lap progress is up from 89,623 to
94,034.  The new `cchunk` field on the race-state line reports the car's
distance to the chunk the target came from, so the "the line was fitted on the
wrong chunk" case is visible from now on instead of having to be inferred.

閳?**WHAT IS STILL MISSING:** seven stalls and a lap progress of 94,034 against
the reference round's 186,921.  The line is now the right one and the target
is sane, so the remaining loss is in the CONTROL, not in the geometry: the
error still swings to +/-2.4 rad (the car is spun or facing back down the
track) and the recovery's full lock is still what ends the races.  The next
measurement is the error's cause: whether the car is facing the wrong way
(the direction lock) or simply too far off the line to recover at this
throttle.**

閳?**AND THE PORT-SIDE EXPERIMENT IS KEPT, OFF BY DEFAULT:** `swdxt=1` still
decodes DXT on the CPU (9.19 proved the mechanism and proved that the port
cannot attribute an upload to the file it served).  It is the tool to use if a
future pack ships a texture format the GPU cannot decode and there is no
alternative spelling of it in the pack.

### 9.24 The instrument was broken for one round, and what it was hiding

**MEASURED 2026-11-10, the commit that added the `cchunk` field.**

The commit that added the race-state line's `cchunk` field put the new
argument BEFORE `dir`/`mot`, while the format string puts `cchunk=%.2f` AFTER
`mot=%.3f,%.3f`.  The compiler said so, in the build log nobody read:

    race_state_probe.cpp:2810:73: warning: format '%d' expects argument of
      type 'int', but argument 79 has type 'double' [-Wformat=]
    race_state_probe.cpp:2810:82: warning: format '%f' expects argument of
      type 'double', but argument 80 has type 'int' [-Wformat=]

**THE MISPLACEMENT WAS LOCAL, NOT GLOBAL.**  The number of specifiers and the
number of arguments stayed equal, so only the four fields BETWEEN the two
insertion points were printed from the wrong arguments: `dir`, `mot.x`,
`mot.y` and `cchunk`.  Everything from `perr` onwards was aligned.  The log
proves it: `dir` printed `-328052707` and `2102253012` (the low words of a
double read as an int), `mot` printed `5292966687608640881647220322813173589
4073144488517008954246440160691924632290202386921155628859625199857425267511
39174547456.000` (an int read as a double), and `cchunk` printed `-0.42`
(the motion vector's Y).  `perr`, `pur`, `flips`, `stalls`, `total` and
`ctdist` were right.

=> SO THE `chunk1` ROUND'S READING OF `cchunk` WAS MEANINGLESS, and the
reading of `dir` was meaningless, but its reading of `pur` (the pursuit was
on in 150 of 193 samples), `flips` (9 -> 6), `stalls` (7) and `total` (94,034)
was sound.  The chunk picker's own new field was the one field the round
could not see.

**閳?閳?AND THE FIX IS NOW MEASURED (round `chunk2`, the instrument fixed):**

    f=3390  dir=1  mot=-1.000,-0.007  cchunk= 4.80  perr= 1.775  pur=1  total=66106  ctdist=19.80  flips=2  stalls=3  steer=-1.000  thr=0  brk=1
    f=3870  dir=1  mot=-1.000,-0.007  cchunk= 4.80  perr= 1.518  pur=1  total=71949  ctdist=17.92  flips=2  stalls=5  steer=-1.000  thr=0  brk=1
    f=4590  dir=1  mot=-0.997, 0.076  cchunk= 6.32  perr= 2.911  pur=1  total=58507  ctdist=20.73  flips=3  stalls=5  steer=-1.000  thr=0  brk=0

* `cchunk` is 2.5 to 9.3 m: **the chunk picker works.**  The aim point comes
  from a chunk the car is on, where before it came from one 13,215 m away.
* `dir` is 1 and `mot` is (-1.000, ~0.000): the direction lock is decided and
  the car's own 20 m displacement vector agrees with itself.
* `perr` sits at 1.5 to 2.9 rad (86 to 166 degrees) and STAYS there.  The aim
  point is 17 to 25 m away, which is the 20 m look-ahead, so an error of 180
  degrees is not geometry: **the aim point is behind the car.**
* The guest's own progress along the track FALLS (71,949 -> 58,507 -> 30,865):
  **the car is driving BACKWARDS down the track.**
* `brk=1` at the same time and `steer=-1.000`: **the recovery is braking at
  full lock.**  A brake plus a full lock is a spin.

**閳?閳?THE CAUSAL CHAIN, EVERY LINK MEASURED:**

1. The aim point is behind the car, so the pursuit holds full lock.
2. The car ends up driving backwards down the track.
3. The stall test fires; the recovery brakes for 240 frames.
4. The pursuit OVERRIDES the recovery's steering -- the source says "BUT THE
   PURSUIT WINS" -- so the recovery's reversing angle never applies, and a
   brake plus a full lock is a spin.
5. The steering-sign flip cannot help either: while the pursuit is on, `steer`
   is `steersign * perr / steergain`, so `g_drive.sign` has NO effect on the
   wheel at all.  The `flips` counter counts events that never reach the car.
6. The one thing that could fix an aim point that is behind the car -- the
   direction-lock inversion -- is disabled in the source (`if (false && ...)`),
   and the criterion that used to drive it (a 120 frame smoothed rate) is
   exactly the signal the recovery poisons, because the recovery reverses the
   car on purpose.

=> **THE PORT CANNOT ESCAPE AN INVERTED LOCK.**  That is the difference
between "the pursuit drives badly" and "the pursuit cannot recover", and it is
why the round ends with the car creeping in circles instead of a lap.

**閳?閳?AND THE STALL TEST'S EXEMPTION IS NOT A LIVE MEASUREMENT:**
`lineResidual` is assigned the FIT's residual (a constant, 1.22 to 3.88 m in
this round), so "the car is on the line" is a constant boolean for the whole
race instead of the current distance to the line.  The discrimination the
comment claims is not the one the code makes.

**閳?閳?AND THE PICTURE SAYS IT TOO.**  The archived frame `frame-005600.png`
of round `chunk2` shows the guest's own message, "hold the brake to reverse",
over the player's car, which is nose-first into the barrier.

### 9.25 The magenta fix, confirmed by eye

**MEASURED 2026-11-10, round `chunk2`, 122 archived frames, 112,435,200
pixels scanned.**

    EXACT (255,0,255)   : 0
    green<=12, r,b>=128 : 0  (0.00000% of all pixels)

**閳?閳?AND THE FRAME LOOKS RIGHT.**  `frame-001600.png` is the front end:
the Chinese UI renders ("Season 5 Championship", "reach player level 4 to
unlock the championship"), the Porsche 911 RSR promo car is red and white with
its sponsor decals, the track thumbnail car is painted, the currency bar and
the bottom navigation are all there.  **No magenta car, anywhere.**

**閳?閳?AND THE SAME FRAME SET SAYS WHERE THE HUD GAP IS.**  The FRONT END is
fully styled -- it has its own styles -- while the IN-RACE HUD
(`frame-005600.png`) is EMPTY: a pause button, a camera button and one icon,
and no speedometer, no gear, no lap counter, no position, no minimap.  That is
the `LocalStyles.gui` / `LocalStyles_480x320.gui` gap, and it is now visible in
a picture rather than only in a file listing.

### 9.26 What "playable" means here, and where the port stands

The question needs a definition, otherwise it is a feeling.  This is the
definition this project measures against, with the state of each line on
2026-11-10.

| # | Acceptance criterion | How it is measured | State |
|---|---|---|---|
| 1 | The guest boots to the front end, and the front end's screens are the baseline set | the `front-end` census in the round's `run-summary.txt` | **DONE** (4 / 20 / 194 / 7 / 10, item by item equal to the baseline) |
| 2 | No magenta or noise textures | the pixel scan of the archived frames, plus the `ctex-upload` lines' FourCC | **DONE AND CONFIRMED BY EYE** (section 9.25) |
| 3 | The in-race HUD is readable | the guest finds `gui/processed/LocalStyles.gui` and `LocalStyles_480x320.gui` | **BLOCKED ON THE USER**: the two files are generated by the guest's first run on Android and exist in no package; a substitute breaks the game (measured: the front end does not come up) |
| 4 | A controller reaches the car | the `gamepad-state` / `scripted-state` lines: `lx_script` against `lx_guest`, `loop_steered` | **DONE on the port side** (q149: the axis the human asked for is the axis the guest got, `loop_steered=0`). **NOT DONE in Eden**: the host controller is bound to no player, so the port sees an idle Pro Controller (`state=npad-idle`). **NOT DONE on hardware** |
| 5 | A race starts and the car moves | the `race-state` line: `total` rising | **DONE** (the guest enters a race and the car drives) |
| 6 | The car drives a whole lap and the lap counter moves | `laps` and `total` against the lap length `lapd` | **NOT DONE**: the best measured round reached 15.96 % of a lap, `laps` stayed -1.  The cause is section 9.24 |
| 7 | The AI opponents look right | a screenshot of the race | **PARTLY DONE**: the cars that are visible in the archived frames are correctly textured; no round has yet reached the event with a full grid of rivals in frame |
| 8 | The port does not freeze on hardware | the `rr3-native-rehost.guest-boot.progress` file on the card | **AWAITING THE USER**: v0.22.8 (the condvar fix) has not been re-tested on the console |

**閳?閳?SO THE PORT'S OWN WORK IS ALMOST DONE AND THE REMAINING GAPS ARE
THREE:** the lap (section 9.24, the pursuit's control law), the two HUD files
(only an Android device has them), and the controller binding plus the
hardware re-test (only the user can do those).

### 9.27 The human path, measured end to end on the current build

**MEASURED 2026-11-10, round `manual1` (card at `autopilot = 0`, the weave
script holding the accelerator and alternating the steering axis, the port's
closed loop switched off).**

**閳?閳?THE INPUT REACHES THE GUEST, EVERY SAMPLE (24 of 24):**

    f= 900  mode=0 path=script lx_script=0.500 lx_guest=0.500 buttons=0x0001 loop_steered=0 physical_active=0
    f=1200  mode=0 path=script lx_script=0.500 lx_guest=0.500 buttons=0x0001 loop_steered=0 physical_active=0
    ...
    f=5700  mode=0 path=script lx_script=0.000 lx_guest=0.000 buttons=0x0001 loop_steered=0 physical_active=0

`lx_script` is what the script asked for, `lx_guest` is what the guest
received, and they are equal in every sample.  `loop_steered=0`: the port's
own closed loop did NOT overwrite the human's axis.  `buttons=0x0001`: the
guest's BTN_A, the accelerator, is held.

**閳?閳?THE PORT DID NOT TOUCH THE CAR AT ALL:** all 25 `npad-heartbeat` lines
carry `autopilot_injected=0`.

**閳?閳?AND THE CAR RESPONDS TO IT:**

    f= 630  total=     0  rate=  0.00
    f= 720  total=  5663  rate= 32.58
    f= 780  total= 47763  rate= 76.73
    f= 810  total=55062  rate=181.23

The car's own progress along the track goes from 0 to 55,062 units, and the
progress rate reaches 181.23 units per frame.  The lap is 1,171,456 units, so
the rate is about 84 km/h.  **The throttle reaches the car and the car
really drives.**

**閳?閳?THE FRAME SHOWS IT:** `frames/frame-000600.png` is the start at
Hockenheim: the player's black Mercedes SLS AMG with its wheels, brake discs,
rear wing and AMG decals, the pit building with its HOCKENHEIMRING signs and
the sponsor boards, the start lights lit, the grid painted on the asphalt,
and an ORANGE rival car in the background.  **Every one of them is textured
correctly.**

**閳?閳?SO WHAT IS ACTUALLY BROKEN IS THE AUTOPILOT, NOT THE GAME.**  The
autopilot's best measured round reached 15.96 % of a lap; the human path
reaches a racing speed in the first ten seconds of the same race.  The
pursuit's failure (section 9.24) is a defect in the port's own measurement
harness and its attract mode, NOT in the game's playability.

**閳?閳?AND THE TWO REMAINING GAPS FOR THE HUMAN ARE EXACTLY THE TWO THE USER
HAS TO CLOSE:** the in-race HUD's two style files (only an Android device has
them), and the controller binding -- in Eden the port sees an idle emulated
Pro Controller (`state=npad-idle`, `seen_press=0`, `buttons=0x0` in all 25
heartbeats) because the host controller is bound to no player.

### 9.28 The control law, measured: better, and not yet a lap

**MEASURED 2026-11-10, round `chunk3`, the build with the projection aim
point, the along-track flip criterion, the along-track stuck test and the
recovery's ownership of the wheel.**

**閳?閳?THE ERROR CAME DOWN BY A FACTOR OF FOUR:**

    round chunk2:  perr = 1.5 to 2.9 rad (86 to 166 degrees), steadily
    round chunk3:  perr = -0.49 to -2.52 rad, and -0.53 (30 degrees) for the
                   last 150 frames of the pursuit phase

and the stall counter went 7 (chunk1) -> 6 (chunk2) -> 3 (chunk3).

**閳?閳?AND THE NEW INSTRUMENT SHOWS WHY IT IS STILL NOT A LAP.**  The last
pursuit phase of the round, every 30 frames:

    f     perr     along    pdist   fdelta   total   steer  thr brk owner     flips stalls
    4830  -2.3116   114.32    6.99  -48.33   33004   1.000   0  0  pursuit     2     3
    4890  -2.5128   112.82   13.14   80.56   34473   1.000   0  0  pursuit     2     3
    4980  -2.5211   112.68   13.45  205.21   34523   1.000   0  0  pursuit     2     3
    5130  -2.0302   123.87    9.47    0.00   34496   1.000   0  0  pursuit     3     3
    5190  -0.4892   123.85    9.47    0.00   34501   0.978   1  0  pursuit     3     3
    5340  -0.5307   123.87    9.50    0.00   34507   1.000   1  0  pursuit     3     3

**閳?閳?THREE THINGS ARE NOW MEASURED THAT WERE NOT BEFORE.**

1. **THE CAR CAN SIT STILL WITH THE PURSUIT AT FULL LOCK AND THE THROTTLE ON,
   AND NOTHING CATCHES IT IN TIME.**  From f=5190 the along-track coordinate is
   FROZEN (123.85 -> 123.87 over 150 frames) and the guest's own progress is
   frozen too (34,501 -> 34,507), while `steer` is at full lock, `thr` is 1 and
   `brk` is 0.  The recovery's brake is not on, so the recovery's decisive angle
   -- the thing that unjams a car -- is not being applied.  The limit-cycle
   detector needs an error above 1.40 rad and this state has 0.53 rad, so it
   does not fire; the stuck test needs 600 frames (18.2 s) of no along-track
   progress, and the round ended before that.  **閳?THE CRITERION FOR "THE
   PURSUIT MUST YIELD" HAS TO BE "THE CAR IS NOT ADVANCING", NOT "THE ERROR IS
   LARGE".**  A car pinned against a barrier with a 30 degree error is still
   pinned.

2. **THE ALONG-TRACK COORDINATE IS NOT COMPARABLE ACROSS A CHUNK SWITCH.**
   The chunk picker chooses the chunk the car is on, and the arc coordinate is
   measured on THAT chunk: at f=4530 `along` is 32.26 and at f=4800 it is
   132.11, with the car in the same place.  The flip criterion's window
   therefore saw a +100 m "progress" it never made, and `fdelta` printed
   205.21 m -- a delta no car on that track covers in 360 frames.
   **閳?THE RING HAS TO BE CLEARED WHEN THE CHUNK CHANGES**, or the criterion
   has to be measured on a chunk-independent quantity (the guest's own signed
   distance along ITS spline).

3. **THE PORT CAN NOW MEASURE WHY THE CAR IS STUCK**: `pdist` (the live
   distance to the line, 6.99 to 13.45 m) and `along` (the arc coordinate)
   together say "this car is 13 m off the line and has not moved along the
   track for 150 frames", which is the whole story in two numbers.  Before this
   round the same fact was invisible: `lineResidual` held the FIT's residual,
   a constant.

**閳?閳?SO THE NEXT ITERATION HAS A SPEC, AND IT IS TWO ITEMS:** the pursuit
yields when the car is not advancing (whatever the error is), and the flip
criterion's window is cleared when the chunk changes.

### 9.29 Sixty frames: the frame was measured before it was touched

**MEASURED 2026-11-10 (round chunk3, the census lines the port already
writes).**  The port has carried a frame-time instrument since the beginning:
the `guest-frame-census` line reports the PREVIOUS iteration's four numbers
every 60 frames, so the measurement costs no extra log writes.

    tt  the whole iteration
    tr  the guest's render call (the port calls the guest's render entry)
    ts  eglSwapBuffers -- the present
    tp  the port's own per-frame work outside those two (tt - tr - ts)

Round chunk3, the RACE phase (frames > 2500, 2,841 census samples):

    tt = 43.59 ms   tr = 39.29 ms   ts = 3.94 ms   tp = 0.37 ms

and the WHOLE run (the boot and the loading phase dominate it):

    tt = 125.82 ms  tr = 121.54 ms  ts = 3.80 ms   tp = 0.47 ms

**閳?閳?SO THE GAME RUNS AT 22.9 FPS IN A RACE AND AT ABOUT 8.8 FPS WHILE IT
IS LOADING**, and the round's own average (5,280 frames in 406 s = 13.0 fps)
is the average of those two, not a third thing.

**閳?閳?AND 90 % OF THE FRAME IS INSIDE THE GUEST'S RENDER CALL.**  The port's
own work outside it is 0.37 ms.  The guest's render call is where the port's
per-call work happens, because the guest reaches the port through JNI, through
the GL wrappers and through the filesystem resolver.

**閳?閳?THE PORT WRITES 42 LOG LINES PER FRAME, AND EVERY ONE OF THEM IS ONE
fprintf PLUS ONE fflush ON THE CARD.**  Round chunk3: 223,677 lines for 5,280
frames.

    scissor           7.1 per frame      jni-void          4.0 per frame
    map-app           4.8 per frame      jni-utf163        3.9 per frame
    cc-dispatch       4.0 per frame      jni-obj           1.9 per frame
    cc-dispatch-bool  2.1 per frame      stat-path         1.6 per frame

and `map-app` is the path-resolution log: the guest asks for the SAME assets
over and over.  `logResolvedPathOnce()` already dedupes the LOG -- its own
comment says the point was "every one of them is an fprintf plus an fflush on
the emulated card" -- **but the dedupe is only on the log**: the resolution
itself still happens on every request, in `resolveAssetLocalFile()`
(guest_filesystem.cpp:5112), which maps the path and touches the card every
time.

**閳?閳?AND THE PACE WAS WRONG, WHICH IS THE FIRST FIX.**  The frame loop slept
a FIXED 16.67 ms AFTER the work (guest_view_probe.cpp:9988), so the frame
PERIOD was the work PLUS a whole frame: every millisecond of the guest's own
work was paid for twice, and 43.6 ms of work produced a 60.3 ms frame
(16.6 fps) instead of the 22.9 fps the work alone allows.

**閳?閳?THE SLEEP IS NOW THE REMAINDER OF THE BUDGET**, so the period is
max(work, 16.67 ms): the port runs at 60 Hz whenever the work fits in the
budget, and an idle frame still sleeps the whole budget, so the front end does
not spin either.  The budget is converted from nanoseconds to
`armGetSystemTick()` ticks explicitly, because the two units differ by 19.2
(the tick counter runs at 19.2 MHz and `svcSleepThread` takes nanoseconds), and
mixing them would make the budget 19.2 times too long.

**閳?閳?WHAT 60 FPS NEEDS, WITH THE NUMBERS:**

    now                43.6 ms of work   => 22.9 fps after the pacing fix
    - the per-call log lines (42 per frame)  => the log stops being the cost
    - the resolution cache (4.8 resolutions per frame)  => the card stops
      being touched for the same path over and over
    ---------------------------------------------
    16.67 ms of work   => 60 fps

**閳?閳?AND THE HONEST CEILING ON THE EMULATOR:** the present alone is 3.9 ms
there, and the guest's own simulation is not the port's to optimise.  So
Eden's realistic target is 35-40 fps, and the 60 fps figure is a CONSOLE
target -- the same port overhead, but NVN's present instead of the
emulator's, and a faster CPU.  That has to be measured on the console; the
emulator cannot show it.

### 9.30 A change that got slower, and the arithmetic that cleared it

**MEASURED 2026-11-10: rounds `chunk3` (before the pacing change) and `fps1`
(after it), same card, same guest state, same 400 s.**

The same frame ranges, computed by the same script (.build/frame-stats.py):

    frames        chunk3 tt          fps1 tt
    0 - 600       485.6 ms           597.7 ms
    600 - 1200    122.0 ms           353.3 ms
    1200 - 1855   185.7 ms           485.4 ms

and `fps1` never got past frame 1855, so it never reached the race phase that
`chunk3` measured at 43.6 ms.

**閳?閳?THAT LOOKS LIKE A REGRESSION, AND IT IS NOT ONE.**  The pacing change
(the sleep is now the remainder of the 16.67 ms budget) can only affect a
frame whose WORK is under 16.67 ms; a frame that takes longer than the budget
gets no sleep either way, before or after.  So the change's SCOPE is exactly
the frames faster than 17 ms, and they can be counted:

    chunk3:  29 of 5342 frames faster than 17 ms  (0.54 %)
    fps1:    50 of 1856 frames faster than 17 ms  (2.69 %)

Even if every one of those 50 frames had become 16.67 ms faster, the whole
round would have saved 0.83 s out of 408 s -- **0.2 %**.  A 0.2 % effect
cannot explain a 2-3x difference.

**閳?閳?SO THE DIFFERENCE IS THE GUEST'S LOADING PHASE, AND IT VARIES.**  Both
rounds contain a single enormous frame -- 51,155 ms in chunk3 and 54,511 ms in
fps1 -- which is the guest's cloud/login wait, and the loading phase around it
runs anywhere between 96 ms and 597 ms a frame depending on the round.  A
single round is NOT a comparison of a build change: it is a comparison of a
build change AND the round's luck.

**閳?閳?THE TECHNIQUE, WHICH IS THE GENERAL PART:** when a change appears to
have made things worse, COUNT THE SAMPLES THE CHANGE CAN TOUCH.  If the
change's scope is arithmetic -- a few frames, a few calls, one branch -- then
its maximum possible effect can be computed, and a measurement outside that
bound clears the change without needing another round.  Only if the measured
effect is INSIDE the bound does the change become the suspect, and only then is
a control round worth running.

**閳?閳?AND THE CONSEQUENCE FOR 60 FPS IS THE SAME ARITHMETIC.**  The frame's
work is 43.6 ms, of which the port's own work outside the guest's render call
is 0.37 ms and the rest is inside it -- the guest's own simulation plus the
port's per-call work (42 log lines a frame, 4.8 path resolutions a frame, a
full-screen readback every 30 frames).  To reach 16.67 ms the frame's work
has to come down by 27 ms, and every millisecond of that has to come out of
the per-call work, because the guest's own simulation is not the port's to
optimise.  The order is therefore fixed: **the per-call overhead first, and
the pacing second** -- the pacing change alone cannot buy a frame rate.

### 9.31 The per-call log was not the cost: the JNI SERVICE path is

**MEASURED 2026-11-10, round `fps2`** (the build with the `percall` switch at
its DEFAULT, which is OFF, the bounded asset resolution cache, and the new
instrument on the census line), against round `chunk3` (the same card, the same
guest state, the per-call logging ON and no cache).

    chunk3 (percall ON,  no cache): 41.9 log lines per frame
    fps2   (percall OFF, cache ON) : 30.0 log lines per frame

and the race phase (frames > 2500):

    chunk3:  tt median 35.0 ms   p25 32.0 ms
    fps2:    tt median 37.0 ms   p25 32.0 ms   jni median 21.0 ms
                                        fs median 0.0 ms

**閳?閳?THE SWITCH WORKS: THE PER-CALL LINES ARE GONE.**  The phases that used
to dominate the log are not there any more -- chunk3's top six were scissor
(37,583), map-app (25,403), cc-dispatch (20,978), jni-void (20,976),
jni-utf163 (20,685) and cc-dispatch-bool (11,267); fps2's top six are
guest-scanf-bounded (17,553), served-digest (7,847), open-ok (7,399),
fs-candidate (4,002), guest-log-any (3,999) and guest-free-seq (3,586).

**閳?閳?AND THE FRAME TIME DID NOT MOVE: 35.0 ms -> 37.0 ms median, which is
INSIDE the round-to-round variance of the loading phase.**  So the 42 log
lines a frame were NOT the dominant cost, and the honest conclusion is that
removing them buys nothing measurable on its own.

**閳?閳?WHAT THE INSTRUMENT SAYS IS THE COST: THE PORT'S JNI SERVICE PATH.**
`jni` -- the time inside the port's JNI dispatch entry points -- is 21 ms in
the race phase, against a 37 ms frame.  `fs` -- the time inside the asset
resolution itself -- is 0 ms, because the cache is serving the repeated
requests.  So the port spends 21 ms a frame SERVING THE GUEST's calls, and
almost none of it is the resolution: it is what the guest asks for through
those calls (and the remaining per-frame lines -- served-digest, open-ok,
fs-candidate, guest-scanf-bounded -- are the asset-service logs, still 16
lines a frame, still one fprintf plus one fflush each).

**閳?閳?SO 60 FPS NEEDS THE NEXT TWO THINGS, IN THIS ORDER:**
1. the asset-SERVICE logs go behind the same switch (they are not per-call
   lines, they are per-request lines, and there are 16 of them a frame);
2. the cache must stop touching the card on every hit -- it revalidates with
   `::stat` per hit, which is a card touch per request -- and the JNI
   service path's 21 ms has to be accounted for request by request.

**閳?閳?AND THE CEILING IS NOW HONEST:** with the port's own service work at
21 ms of a 37 ms frame, 16.67 ms is unreachable until that 21 ms comes down.
The guest's own drawing is what is left after it, and that part is not the
port's to optimise.

### 9.32 The pursuit yields when the car is not ADVANCING, and a chunk switch clears the window

**MEASURED 2026-11-10 (round chunk3), and both defects are in the pursuit's own
criteria.**

**閳?閳?DEFECT 1: THE CRITERION WAS "THE ERROR IS LARGE", AND A PINNED CAR HAS
A SMALL ERROR.**  The last pursuit phase of the round:

    f     perr     along    pdist   total   steer  thr brk owner
    5190  -0.4892   123.85    9.47   34501   0.978   1  0  pursuit
    5340  -0.5307   123.87    9.50   34507   1.000   1  0  pursuit

`along` is FROZEN (123.85 -> 123.87 over 150 frames) and so is the guest's own
progress (34,501 -> 34,507), while the pursuit holds steer = -1.000 (FULL LOCK)
with the throttle on and NO recovery (brk = 0).  The limit-cycle detector
needed an error above 1.40 rad, this state has 0.53 rad, so it never fired and
the car stayed pinned for the rest of the round.

**閳?閳?A CAR PINNED AGAINST A BARRIER WITH A 30 DEGREE ERROR IS STILL PINNED.**
So the criterion is now the car's own PROGRESS ALONG THE TRACK: the pursuit
gives the wheel to the recovery when the car advanced less than **1.0 m in the
last 120 frames** (3.6 s), and the old error condition is kept as an
ADDITIONAL trigger rather than as the only one.

**閳?閳?AND THE THRESHOLD IS A DISTANCE, NOT A TIME, BECAUSE THAT IS WHAT
SEPARATES "STUCK" FROM "CRAWLING".**  The pinned car measured above advanced
0.02 m in 3.6 s; a car crawling along a barrier at 0.3 m/s covers 1.08 m in
the same window.  A time would not separate them -- the same 3.6 s is both.

**閳?閳?DEFECT 2: THE ALONG-TRACK COORDINATE IS A PROPERTY OF ITS CHUNK, AND
THE WINDOW WAS NOT CLEARED WHEN THE CHUNK CHANGED.**  MEASURED (round chunk3):
the coordinate jumped from 32.26 to 132.11 with the car in the same place --
the chunk picker had moved to another chunk -- and the flip criterion's window
read that jump as **205.21 m of progress the car never made**.  A window that
spans two chunks is not a measurement of anything.

So the sample now carries the chunk the coordinate was measured on
(`targetChunk`), the race-state line reports it (`tchunk=`), and the window is
CLEARED whenever the chunk changes: the ring, the anchor and the stuck timer
all restart, and the criteria begin again from the new chunk.

**閳?閳?AND THE NEW SIGNAL IS ON THE RECORD**, because a criterion that is not
logged is a criterion nobody can check:

    tchunk=  the chunk the along-track coordinate belongs to
    adv=     how far the car advanced along the track in the last 120 frames

`adv` is what the yield criterion reads, and it is the number that says
"pinned" (0.02 m) against "crawling" (1.08 m).

### 9.33 The front end did not break: the CENSUS went blind, and so did the port

**THIS SECTION CORRECTS ITSELF.  The first version of it said the resolution
cache broke the front end.  That was wrong, and the frames say so.**

**MEASURED 2026-11-10: four rounds, the same card, the same guest state.**

    round   build                                      layout menu event race  frames
    chunk2  before                                      4    20   193   10   5640
    chunk3  before                                      4    20   179   10   5280
    fps1    the pacing fix alone                       13    67   324   28   1800
    fps2    + percall switch + instrument                0     0   143    0   2640
    yield1  + the pursuit's yield criterion             0     0   137    0   2640

The first reading of that table is "the front end broke in fps2".  **閳?閳?AND
THE FRAMES SAY OTHERWISE:** `frames/frame-000340.png` of round yield1 shows
the front end fully drawn -- the "choose event" screen, the three daily-race
cards with the Audi R8, the orange McLaren and the Nissan GT-R, every one of
them textured correctly and not one of them magenta, and the UI automation's
own red glove marker on the first card.  **THE GAME WAS FINE.**

**閳?閳?SO WHAT READS ZERO IS THE CENSUS, AND THE REASON IS THAT IT COUNTS THE
PORT'S OWN TRACE.**  `tools/Test-OnEden.ps1` counts the main-menu layout in
the guest-view log's text:

    $summary.msTwosquare = [regex]::Matches(
        $guestText, 'gui/processed/main_menu/main_menu_twosquare\.gui').Count

and that trace is the path-resolution log, which the `percall` switch turns
off.  **閳?閳?AND THE PORT'S OWN FRONT END NAVIGATION READS THE SAME TRACE**,
so with the switch off the port cannot tell which screen the guest is on, it
stops navigating, the guest sits in the event map, and it starts asking for
the same assets over and over:

    phase                  chunk3    yield1    per frame (chunk3 -> yield1)
    guest-scanf-bounded      1,005    14,297     0.19  ->  5.42

**閳?閳?WHICH IS ALSO WHY fps2's FRAME TIME DID NOT MOVE.**  The per-call lines
went away and the asset-service lines went UP by twenty-eight times, because
the guest was stuck asking for the same thing.  The frame was slow for a
completely different reason than the one the switch was meant to fix.

**閳?閳?SO TWO RULES, AND THE SECOND ONE IS THE GENERAL ONE:**
1. **THE PORT'S OWN INSTRUMENTS MUST NOT BE SWITCHED OFF.**  The census reads
   the path trace; the front end navigation reads the path trace.  A switch
   that silences the port's eyes silences the port's ability to drive the
   guest, and the round then measures a guest that is stuck rather than the
   thing the round was for.  The path-resolution trace therefore STAYS ON
   whatever the switch says; only the high-volume per-call sites go.
2. **A MEASUREMENT THAT READS A STRING OUT OF THE LOG IS ONLY AS GOOD AS THE
   LOG IT READS.**  Every census counter in `Test-OnEden.ps1` is a regex over
   the guest-view log, so turning a phase off does not turn a counter down --
   it turns it into a LIE.  A census counter must read a counter the port
   keeps, not a string the port may stop writing.

**閳?閳?AND THE CACHE IS CLEARED OF THE CHARGE.**  The build logs say the
incremental build did not recompile `guest_filesystem.cpp` for fps2 or yield1
(`build-fps2.log` and `build-pursuit-yield.log` mention it zero times), so
**neither of those rounds contained the cache at all**.  The cache is still
untested in a round, and it has to be tested in one -- with the front end's
eye open.

### 9.35 The per-call log is not only a cost: its CADENCE is part of the sync

**MEASURED 2026-11-10: two rounds, the SAME binary, the same card, the same
guest state, the same 400 s, differing only in the `percall` key on the card.**

    round      percall   layout menu event race  lights  frames  frames/s
    fps5          0         3    27   481    0      0      2520     6.3
    percall1      1         7    40   183   10      7      1055    15.2

**閳?閳?WITH THE LOGGING OFF THE GUEST NEVER GETS PAST THE EVENT MAP.**  With
it on, the same build reaches the race (race screen 10, start lights 7) in
1,055 frames -- the fastest loading of any round.

**閳?閳?AND THE GAME IS NOT BROKEN WITH THE LOGGING OFF.**  The frames of the
percall = 0 rounds show the front end fully drawn and correctly textured
(yield1/frames/frame-000340.png: the "choose event" screen with the Audi R8,
the McLaren and the GT-R cards, every texture right).  **閳?閳?SO IT IS NOT THE
GAME THAT BREAKS; IT IS THE PORT THAT STOPS DRIVING.**  The front end
navigation presses controls by name and position, and it is not reading the
log to do it -- so the coupling is in the TIMING: the guest's progress and the
port's cadence are entangled, and the port writes 42 lines a frame.

**閳?閳?AND NONE OF THE SWITCH'S SITES CHANGES WHAT THE GUEST RECEIVES.**  All
eight of them are in LOG functions (`logWatchedOpen`, `logStatLayout`,
`logStatPath`, `guestViewNoteAndroidLog`, `logRefusal`, `perCallLogAllow` and
two `if (gfxPerCallLog() && ...)` probes that only decide whether to PROBE).
So the switch does not change a single byte the guest reads; it changes WHEN
the port writes, and that is enough to change whether the guest gets anywhere.

**閳?閳?SO THE PLAN FOR 60 FPS CHANGES, AND THIS IS THE POINT OF THE ROUND:**
"turn the per-call logging off" was the plan, and it is WRONG.  It does not
buy a frame rate -- the rounds that "won" with it off never reached a race, so
they never measured a race's frame time -- and it costs the port its ability
to drive the guest.  **閳?閳?THE DEFAULT IS THEREFORE BACK ON (`percall = 1`),
and the work becomes: make the lines CHEAP without making them LESS
FREQUENT.**

    the lines stay (the cadence is load-bearing)
    the writes do not (RAM buffering, flushed in bulk)

**閳?閳?AND THE SAME RULE GOVERNS THE RESOLUTION CACHE.**  Its hit path was
writing a line per hit, which is the repetition the dedup existed to stop: the
asset-service phases went from 0.19-0.48 lines a frame (chunk3) to 1.17-5.42
(yield1), and the guest's own requests went with them (guest-scanf-bounded:
1,005 -> 14,297).  **閳?閳?SO A CACHE MUST NOT ADD A WRITE PER HIT EITHER** --
the same rule, the same reason.

### 9.36 The log's card write was the guest's CPU lifeline, and it has a replacement

**MEASURED 2026-11-10: rounds percall1 and yield2, the same binary, the same
card, the same guest state, the same 400 s.**

    round      configuration                                 race screen  lights  frames  log lines/frame
    chunk3     per-line flush, no instrument                        10        7     5280        41.9
    percall1   per-line flush + the new instrument                 10        7     1055       206.7
    yield2     BUFFERED log + an explicit 2 ms yield, percall = 0  36       27     2280        52.9

**閳?閳?THREE NUMBERS, AND THEY SAY EXACTLY WHAT HAPPENS.**

1. **THE CARD WRITE WAS THE GUEST'S CPU LIFELINE.**  The port's per-call log
   wrote 42 lines a frame and flushed each one onto the card.  A card write
   WAITS, and the CPU is free during the wait -- and the guest is
   multi-threaded (a loader thread, a render thread, the Cloudcell workers),
   so that wait was how the guest's other threads got any time at all.
   **閳?閳?REMOVING THE WRITES SPEEDS THE PORT UP AND STARVES THE GUEST**, and
   that is exactly what the four rounds with `percall = 0` showed: the guest
   never got past the event map (race screen 0), with the front end itself
   drawn perfectly (yield1/frames/frame-000340.png).

2. **THE REPLACEMENT IS AN EXPLICIT YIELD, NOT A CHEAPER WRITE.**  The log is
   now buffered (recovery_guard.cpp: the lines go to stdio's buffer and the
   file is flushed every 64 lines, so the card sees about one write per frame
   and a half instead of forty-two), and the frame loop yields 2 ms EVERY
   frame, however long the frame was -- because the frames that need the
   yield are the long ones (during the loading phase the guest's own work is
   300-600 ms a frame).

3. **AND THE GUEST IS NOW BETTER FED THAN EVER.**  With `percall = 0`, the
   buffered log and the yield, the round reached **race screen 36 and start
   lights 27** -- the best of any round, against 10 and 7 for chunk2 and
   chunk3.  So the logging can be off, the port does not need the card write
   to feed the guest, and the default is `percall = 0` again.

**閳?閳?AND THE PER-CALL LOGGING WAS NOT THE WHOLE COST EITHER.**  The round
that added the new instrument (percall1) wrote **206.7 lines a frame** --
five times chunk3 -- and its race frame was 144.5 ms against chunk3's 35.0 ms.
**閳?閳?SO THE NEXT TARGET IS NAMED BY THE SAME MEASUREMENT: 52.9 lines a frame
remain, and they are the ASSET-SERVICE lines** (served-digest, open-ok,
fs-candidate, guest-scanf-bounded, guest-log-any, guest-free-seq) -- not
per-call lines, and not gated yet.  They are the instrument that says which
candidate answered, and they are the next thing to make cheap.

**閳?閳?AND THE RULE, IN ONE LINE: a diagnostic that is load-bearing must be
made CHEAP, not REMOVED.**  The per-call log was load-bearing (it was the
guest's CPU lifeline), so it was made cheap -- buffered -- and its cadence
was replaced by an explicit yield.  The cache was load-bearing in the same
way (its hit path wrote a line per hit), so it must be made cheap the same
way.

### 9.37 The thinning was measured, reverted, and the real fix is named

**MEASURED 2026-11-10, round slim1: the path trace thinned to the
`gui/processed/` subtree.**

    round     front-end layout  main menu layouts  EventMapScreen  race  lights
    yield2            15                75               300          36     27
    slim1              1                 5               152           1      1

**閳?閳?THE THINNING CUT THE LOG AND BLINDED THE CENSUS**, because the census
COUNTS THE LOG'S TEXT (`tools/Test-OnEden.ps1` counts
'gui/processed/main_menu/main_menu_twosquare.gui' in the guest-view log), and
the thinned trace no longer contains the repeated main-menu opens the count
depends on.  **閳?閳?SO THE THINNING IS REVERTED.**

**閳?閳?AND THE FIX IT NAMED IS THE ONE THIS PROJECT KEEPS RE-ARRIVING AT: a
measurement that reads a STRING out of the log is only as good as the log it
reads.**  Every census counter in `Test-OnEden.ps1` is a regex over the
guest-view log, so any change to what the port writes turns the counter into a
lie.  **閳?閳?THE CENSUS MUST READ A COUNTER THE PORT KEEPS.**  The port
already counts path resolutions (`paths=` on the race-state line, added with
this round); the counters the census wants are the next step, and then the
trace can be thinned for real.

**閳?閳?AND THE WARNING TAIL IS A PRE-EXISTING CLASS.**  MEASURED 2026-11-10:
`guest_filesystem.cpp` had not been fully recompiled since the incremental
build was introduced, so its `-Wformat-truncation=` warnings were invisible --
they are all the same thing (a guest-supplied path or error string formatted
into a fixed buffer that is a little too small) and they surface one by one as
the file is touched.  Twenty-four are fixed, with explicit precisions and one
`ino_t` truncation (a value written into a 16-bit field, which the compiler
had been reporting since before this session).  **閳?閳?A TAIL REMAINS, AND IT IS
DIAGNOSTIC-ONLY**: a truncated log line, not a byte the guest receives.  It is
listed here rather than hidden, because a build that is clean for the files you
touched and dirty for the file you did not is exactly how the "the build is
warning free" claim got wrong in the first place.

**閳?閳?AND THE RULE THAT PRODUCED ALL OF IT:** a diagnostic that is
load-bearing must be made CHEAP, not REMOVED; and a measurement that reads a
string out of a log must be moved onto a counter before the log is allowed to
change.

### 9.38 Where the frame actually is: the port is small, the GL path is big

**MEASURED 2026-11-10, the per-bucket instrument agy added (the census line
carries `jni=`, `jnitex=`, `jnistr=`, `jnifile=`, `jnioth=`), frames > 600 of
two rounds of the SAME binary.**

    percall1 (percall = 1, per-line flush)      yield2 (percall = 0, buffered, yielding)
    tt    median 146.5 ms                        tt    median  68.0 ms
    jni   median   2.0 ms   mean 354.4           jni   median   8.0 ms   mean 153.8
      jnitex  median 0.0                          jnitex  median 0.0
      jnistr  median 0.0                          jnistr  median 0.0
      jnifile median 0.0                          jnifile median 0.0
      jnioth  median 2.0   mean 315.8             jnioth  median 8.0   mean 153.6
    fs    median   1.0 ms                        fs    median  0.0 ms

**閳?閳?THE PORT'S OWN BOOKKEEPING IS NO LONGER THE FRAME.**  With the log
buffered and the frame loop yielding, the port's JNI dispatch is 8 ms of a
68 ms frame and the asset resolution is 0 ms (the cache serves it).  The
texture, string and file paths are all 0 ms -- **the 21 ms that section 9.31
named was never in those paths.**

**閳?閳?AND THE REST IS THE GUEST'S RENDER CALL AND THE GL SUBMISSION PATH.**
The guest issues about 330 draw calls a frame (the census's `draws=`), and the
frame's remaining 60 ms over 330 calls is about 180 microseconds per call --
which is NOT the cost of the guest's own simulation, it is the cost of a GL
submission through the port's wrappers and the emulator's Mesa.

**閳?閳?SO THE 60 FPS TARGET SPLITS IN TWO, AND ONLY ONE OF THEM IS OURS:**
* **ON THE CONSOLE**, the same GL path goes to NVN instead of Mesa, and the
  console's CPU is much faster.  So 60 fps is plausible there, and it is the
  CONSOLE that has to measure it.
* **IN EDEN**, the emulator's GL path is the ceiling.  The port's logic is
  already a small part of the frame, so chasing the port further in Eden buys
  little: **35-40 fps is the realistic Eden target, and the emulator cannot
  show the number the user asked for.**

**閳?閳?AND THE MEASUREMENT THE CONSOLE HAS TO MAKE:** the same census line, on
the console, with the same race phase -- `tt` against the 16.67 ms budget,
and `jni` against the port's share of it.  The instrument is already on the
card; what it needs is the console's numbers.

### 9.39 The census reads counters now, the trace is thin, and the AA hypothesis is REFUSED

**MEASURED 2026-11-10, rounds census2 (AA_LEVEL = 4) and aa0 (AA_LEVEL = 0),
the same binary, the same card, the same guest state.**

**閳?閳?THE CENSUS READS THE PORT'S COUNTERS NOW.**  The port counts the
resolution EVENTS for the main menu's layout and for the two-square panel, and
the census line carries them (`gui=`, `twosq=`):

    census2's census line: ... gui=75 twosq=15

which is **exactly what the log-text grep reported in yield2 (15 and 75)** --
so the counter measures the same thing, and the measurement no longer depends
on what the port writes.  The census script reads the counters and falls back
to the text only for an older log.

**閳?閳?AND THE TRACE CAN BE THINNED FOR REAL.**  With the census off the log's
text, the path trace is written only for the `gui/processed/` subtree and the
rest is counted:

    yield2   124,464 log lines   52.9 per frame
    census2   15,755 log lines    7.3 per frame

**閳?閳?AND THE ANTI-ALIASING HYPOTHESIS IS REFUSED BY THE MEASUREMENT.**  The
card was running `AA_LEVEL = 4` (four samples per pixel), which looked like
the obvious lever on the guest's rasterisation.  Turning it off did NOT make
the frame faster:

    round        AA_LEVEL   tt median   jni median   jnioth mean   fs mean
    census2          4        72.0 ms      8.0 ms      164.2 ms    43.8 ms
    aa0              0        83.0 ms      0.0 ms      221.3 ms    10.3 ms

**閳?閳?SO THE FRAME'S REMAINING COST IS THE GUEST'S OWN WORK** -- the Java and
C++ method bodies that run inside the JNI dispatch (`jnioth`), which the port
cannot change -- and the emulator's GL path on top of it.  The port's own
share is now about a millisecond a frame (`tp` 0.4 ms, `fs` 0 ms).

**閳?閳?閳?THE COMPLETE ANSWER TO "SIXTY FRAMES":**
1. **THE PORT IS OUT OF THE WAY.**  Its own work went from tens of
   milliseconds a frame (42 blocking card writes) to about one.
2. **WHAT IS LEFT IS THE GUEST'S**, and two candidate levers were MEASURED and
   both refused: the per-call logging (already removed, and the guest
   starved without it) and the anti-aliasing level (no effect).
3. **閳?閳?SO 60 FPS IS A CONSOLE MEASUREMENT AND NOT AN EDEN ONE.**  Eden's
   GL path is the emulator's, and the guest's own per-frame work runs on the
   emulator's CPU.  The instrument that can answer it is already on the card:
   the census line's `tt` against the 16.67 ms budget, and `jni` for the
   port's share of it.  **閳?閳?AND THE CONSOLE'S ANSWER IS THE NUMBER THAT
   DECIDES WHETHER THE GAME SHIPS AT 60.**

### 9.40 Three levers measured, three refused, and what that leaves

**MEASURED 2026-11-10, four rounds of the SAME binary on the same card, the
same guest state, 400 s each.**  The race phase's frame time (`tt` median):

    round      what changed                                   tt median   p25
    chunk3     before all of this                                  35.0 ms   32.0
    percall1   + the new instrument, the per-call logging ON        144.5 ms  49.0
    yield2     the log BUFFERED, the frame loop YIELDING           67.0 ms   31.0
    aa0        AA_LEVEL 4 -> 0                                    83.0 ms   71.0
    fx0        twelve guest quality knobs OFF                     70.0 ms   31.0
    view960    the guest's view 1280x720 -> 960x640 (and fx off)   77.0 ms   33.0

**閳?閳?THE THREE LEVERS, AND WHAT EACH ONE MEASURED:**
1. **THE PER-CALL LOGGING.**  Turning it off does not buy a frame rate; it
   starves the guest (four rounds that never got past the event map), because
   the card write's wait was the guest's CPU.  It was made CHEAP instead
   (buffered) and the yield was made EXPLICIT.  The race frame went 144.5 ->
   67.0 ms and the guest reached the race on every round (race screen 36,
   start lights 27 -- the best of any round).
2. **THE GUEST'S ANTI-ALIASING.**  `AA_LEVEL` 4 -> 0 did not make the frame
   faster (67 -> 83 ms).  Refused.
3. **THE GUEST'S QUALITY KNOBS.**  The full-screen pass, the particles, the
   dynamic reflections, every shadow map, the interior LOD, the damage, the
   anisotropic filtering and the high-res menu -- all off at once -- moved the
   frame by 3 % (72 -> 70 ms).  Refused.
4. **THE GUEST'S RESOLUTION.**  1280x720 -> 960x640 (half the pixels) did not
   make the frame faster either (72 -> 77 ms).  Refused.

**閳?閳?閳?SO WHAT IS LEFT IS THE GUEST'S OWN ENGINE AND THE EMULATOR'S GL
PATH, AND NEITHER IS THE PORT'S.**  The port's own share of a frame is now
about a millisecond (`tp` 0.4 ms, `fs` 0 ms, the log buffered).  **閳?閳?AND
THAT IS THE POINT OF THE FOUR ROUNDS: THERE IS NO HIDDEN OVERHEAD LEFT IN
THE PORT.**  The 60-170 ms that a frame still costs in Eden is the guest's
engine running on the emulator's CPU through the emulator's Mesa.

**閳?閳?閳?閳?SO 60 FPS IS A CONSOLE MEASUREMENT AND NOT AN EDEN ONE.**  The
instrument that can answer it is already on the card -- the census line's `tt`
against the 16.67 ms budget -- and the emulator's numbers are a reference,
not a verdict.

**閳?閳?AND THE CARD'S SETTINGS ARE BACK WHERE THEY BELONG.**  The three
experiments wrote to the card's `rr3-settings.txt` and `rr3-screen.txt`, and
one of them damaged a file, so both were restored from the repository's
shipping copies (sha256 verified) rather than by editing the damaged ones.
**閳?閳?閳?AND THE LESSON IS THE SAME ONE THE PROJECT KEEPS MEETING: A
MEASUREMENT THAT READS A STRING OUT OF A LOG MUST BE MOVED ONTO A COUNTER
BEFORE THE LOG MAY CHANGE -- AND A FILE THAT IS EDITED BY SCRIPT MUST BE
RESTORED FROM ITS SOURCE, NOT REPAIRED BY ANOTHER SCRIPT.**

### 9.41 The console crash, and the two readings of it that were wrong

**MEASURED 2026-11-10 (the console run the user attached): crash-early.txt,
guest-view.log and teardown-repair.log.**

**=> THIS SECTION CORRECTS ITSELF, TWICE.  The first version of it said the
fault was a pointer-authentication failure in the PORT'S OWN CODE and put it
in the seven-DSO loader.  That was wrong.  The SECOND version said the fault
was a pointer-authentication failure somewhere else.  That was wrong too, and
both wrong readings came from the same mistake: reading the ESR's exception
class out of the wrong field.  Section 9.46 is the measurement that ended
the search.**

**=> 閳?閳?閳?閳?AND THE FAULT IS NOT A SPAL, AND NOT A POINTER AUTHENTICATION
FAILURE.**  `esr=0x92000005`; the exception class is
`(esr >> 26) & 0x3f` = **0x24 = "Data Abort from a lower Exception level"**
(the AArch64 form).  For that class the ISS holds a 64-bit data-abort status
in ISS[5:0]: ISS = 0x05 gives DFSC = 0b000101 = **"Translation fault, level
1"**, and WnR = ISS[6] = 0, so the faulting access was a **READ**.  **=> IT
IS AN ORDINARY UNMAPPED DATA READ.**  SPAL is EC **0x0C**, whose ESR is
0x3000_00xx; and "data abort, translation fault" is not 0x4E000005 either
(0x4E000005 is EC 0x13, an instruction abort).  **=> THE REPOSITORY'S OWN
EARLIER NOTE WAS RIGHT AND THE LATER "SPAL" READING WAS WRONG** -- and the
wrong one is the one that got written into the code comment, into the commit
message and into this section.  The crash dump itself now decodes its own
ESR (see the `fault_class` line in section 9.46), so the next console run
cannot be misread this way again.

**=> 閳?閳?AND THE pc IS IN THE PORT'S OWN IMAGE AFTER ALL -- the first version of
this section put it in a guest image, and that was wrong, but it was wrong
for a reason that is now gone.**  The argument it used ("a SPAL
needs a pointer-authentication check, and the port's code has almost none")
no longer applies, because the fault is not a SPAL.  **THE pc IS THE PORT'S
OWN CODE, AND THE PROOF IS AN ADDR2LINE AGAINST THE EXACT BINARY THE
CONSOLE RAN:**  the build of commit `a5ba9487` (the tree the 2026-11-10 run
came from) was reproduced, and

    nm(__libnx_exception_handler) = 0x8fb60
    runtime base = 0x1abfbc5b60 - 0x8fb60 = 0x1abfb36000
    pc  static 0x836f4 -> rr3::reapDetachedThreadWorker(void*)
                        native-switch/source/pthread_bridge.cpp:5881
    lr  static 0x836f0 -> native-switch/source/pthread_bridge.cpp:5872

**AND `lr = pc - 4` IS EXACTLY WHAT A CALL'S RETURN ADDRESS LOOKS LIKE:**
line 5872 is the guard that calls `guestImageContains()`, and the
instruction right after it is the load that faulted.  **SO THE FAULT IS THE
PORT'S OWN DIAGNOSTIC READING A GUEST ADDRESS THAT WAS NOT MAPPED YET.**
Section 9.46 has the whole chain.

**=> 閳?閳?閳?AND THE GUEST'S CODE IS POINTER-AUTHENTICATED -- TRUE, AND NOT
THE CAUSE.**  The APK's `libc++_shared.so` carries **1328 `paciasp` and 1372
`autiasp`** (`libRealRacing3.so`: 2; `libfmodex.so`: 0), so the guest signs
and authenticates pointers on every function entry and exit.  That is a real
fact about the guest and it is worth keeping on the record for the day the
guest's own authentication does matter -- but **it is not what the
2026-11-10 crash was.**  The crash was an unmapped read, before any
authentication was involved.

**=> 閳?閳?AND "IT CRASHED IN THE LOADER" WAS ALSO UNSOUND.**  `appendGuestBootLine`
opens the log in APPEND mode, so the log's last line can be the PREVIOUS
session's tail: the loader's first line only appears once it starts
mapping.  So "the last line is `gl-ctx-early ... disabled by conf`, and the
next statement is `loadLinkElfSet()`" does not place the crash.

**=> AND TWO EARLIER READINGS WERE WRONG TOO:**
* `create=00000000 exec=00000000 close=00000000` on the JIT probe reads
  like three failures and is not: a libnx `Result` of 0 is SUCCESS, and the
  image-sized JIT probe passed all three steps.
* The teardown log is NOT the crash scene: every line is `HOP-TRACE` and the
  last is `pass=1 expected=1 checks_passed=38 checks_failed=0` -- the port's
  own stack-unwinding self-test, which PASSED.  The crash is after it.

**=> 閳?閳?SO BOTH SIDES GET AN INSTRUMENT, AND THE NEXT CONSOLE RUN ANSWERS
THE QUESTION IN THE FILE THE USER ALREADY ATTACHES.**

1. **THE LOADER SAYS IT ITSELF, AND ITS LINES REACH THE CARD.**
   `multi_dso_linker.cpp` writes, before each segment mapping, the DSO, the
   segment, the offset, the size and the permission; on failure, the stage,
   the Result and the actual and expected permissions; and **a PAC census
   per DSO** (`pac=` and `aut=` counts over the image's own bytes), because
   whether the guest's pointer authentication comes along for the ride is
   the difference between "the loader broke" and "the guest is
   authenticated and the port is not".  The budget is 320 lines and the
   budget says so when it runs out.
   **閳?AND EVERY ONE OF THOSE LINES IS FLUSHED IMMEDIATELY.**  The log's
   normal policy is 64 lines and a bulk flush, which is right for the frame
   loop and WRONG here: these lines are written once, at boot, and the thing
   they exist to explain is a crash -- so a crash inside the loader would
   have taken the loader's own evidence with it, which is exactly what
   happened on 2026-11-10.

2. **THE CRASH DUMP SAYS WHOSE CODE FAULTED.**  It now carries the decoded
   exception class (`ec=0x..`) and, for `pc` and `lr`, the attribution:
   the DSO and the offset, or `port-nro+0x...`, or `unmapped`.  One line
   each, written before the process goes down.

**=> 閳?閳?閳?THE NEXT CONSOLE RUN NAMES THE FAILING DSO AND SEGMENT, SAYS
WHETHER THE GUEST'S CODE IS PAC-COMPILED, AND SAYS WHOSE CODE THE FAULTING
pc IS IN -- all in the guest-view log and the crash file the user already
attaches.**

**=> AND ONE MORE MEASUREMENT OUT OF THAT RUN: THERE WERE NO CENSUS LINES**,
because the crash happens before the frame loop starts -- so the console's
`tt=` (the 60 FPS number) is still unmeasured, and it can only be measured
after the loader survives.

### 9.42 The 60 FPS number, and three things that did not look like what they were

**MEASURED 2026-11-10: the archived Eden rounds, the frame budget from the
census line, and a fresh 400-second round on the current build.**

#### 9.42.1 THE 60 FPS NUMBER: THE PORT'S OWN OVERHEAD IS ZERO

The census line carries the frame's three costs: `tt` (the whole frame),
`tr` (the guest's own render), `ts` (the swap) and `tp` (the port's own
overhead, `tt - tr - ts`).  The rounds split by phase -- a frame that is
waiting for an asset (`fs > 0`) is a LOADING frame, and averaging the two
phases describes neither.

    round            phase   n      tt p25  tt med  tt p75   tr med   tp med   jni med   tt <= 17 ms
    yield2          render  1668     29       66      118        37        0         7        222/1668  13%
    yield2          loading  678     54      168      452       157        0         8         24/678    4%
    pcall1buf        render  1503     32       51       92        40        0        11        156/1503  10%
    pcall1buf        loading  514     79      183      649       168        0        10         11/514    2%
    slim1            render  1877     30       40       95        37        0         8        197/1877  10%
    slim1            loading  501    104      181      808       168        0         8         17/501    3%

**=> 閳?閳?`tp` -- THE PORT'S OWN COST -- IS ZERO IN EVERY ROUND AND EVERY
PHASE.**  The port adds nothing measurable to the frame.  The frame is the
guest's own render (`tr` = 37-40 ms) plus the emulator's own overhead.

**=> 閳?閳?SO THE PORT SIDE OF THE 60 FPS QUESTION IS CLOSED, AND THE REST OF
THE QUESTION IS NOT.**  On Eden the guest renders in 37-40 ms; on a real
Maxwell GPU it will be much cheaper, and only a console measurement says by
how much.  **THE ONLY HONEST 60 FPS CRITERION IS THE `tt=` OF A CONSOLE
RUN**, and it is the same instrument the census already prints.  What the
port still owns is the guest's QUALITY SETTINGS (README 10.10), not the
frame's cost.

#### 9.42.2 THE RESOLUTION CACHE IS DEAD CODE, AND THE FILESYSTEM IS A QUARTER OF THE ROUND

The round's filesystem service cost **99,120 / 110,605 / 120,044 ms** in
slim1 / yield2 / pcall1buf -- a quarter of a 400-second round -- and in the
SAME rounds the resolution cache's counters never moved ONCE (max hit 0,
max miss 0, over every census line with `fs > 0`).

**=> 閳?閳?THE CACHE IS ON THE WRONG FUNCTION.**  The 1024-entry cache is on
`resolveAssetLocalFile()`, the BOOT-time list builder.  The hot path is
`resolvePath()`, which the guest's own asset requests go through.  So the
cache has never once answered a request.

**=> 閳?閳?AND UNTIL THE TIME IS SPLIT, "THE CACHE DOES NOT HELP" AND "THE
CACHE IS IN THE WRONG FUNCTION" ARE THE SAME SENTENCE WITH OPPOSITE FIXES.**
So the census now prints `fsr=` -- the resolution inside the service -- next
to `fs=`, and `fs - fsr` is the I/O.  One round says which.

#### 9.42.3 THE CENSUS PRINTED A FIELD THAT DOES NOT EXIST

The census line read `fs= fshit= fhit= fsmiss=`, and the arguments were
`fs, fshit, fshit, fsmiss`: **`fhit` printed `fshit`'s value**, because
there are only two filesystem counters, not three.  A reader could not
tell the two apart, and the cache's hit rate could not be computed from the
log at all.  The line is now `fs= fsr= fshit= fsmiss=` with the two real
counters.

#### 9.42.4 THE ROUNDS WERE NEVER CONTROLLED FOR THE GUEST'S OWN STATE

**THIS IS THE ONE THAT MATTERS FOR THE RACE COUNTS.**  The rounds' start
lights went 7 (chunk1..chunk3) -> 19 (fps1) -> 27 (yield2) -> **1** (slim1,
census2, aa0, fx0, view960) -> 2 (pcall1buf, and the fresh loaderdiag1
round).  The obvious reading is a regression in the port.

**=> 閳?閳?BUT `run-pinned-round.ps1` SNAPSHOTS THE GUEST'S STATE AND NEVER
RESTORES IT.**  It takes a snapshot under the round's own name before the
round starts, so every round begins from whatever the PREVIOUS round left
behind.  And the guest persists: it advances to the NEXT EVENT after each
race, and it writes its popups into the save.  So each round inherited its
predecessor's progress -- which is the same trap the project has already
paid for once ("a 2x2 with one uncontrolled cell is not a 2x2").

**=> 閳?閳?SO THE RACE-COUNT COLLAPSE CANNOT BE ATTRIBUTED TO CODE YET.**
The controlled experiment is now defined and cheap:
`.build/guest-state.ps1 -Restore -Tag yield2` (that snapshot exists, and it
is the state that produced 27 start lights and 36 race screens), then the
same 400 seconds on the same build.  If the numbers come back, the code did
not regress and the rounds were measuring the save.  If they do not, the
thinning at `logResolvedPathOnce()` is the suspect: the path trace went
from **108,419 lines (105,150 of them asset paths) in yield2 to 80 lines**
(census2, pcall1buf, loaderdiag1) because it is now thinned to
`gui/processed/` only.

#### 9.42.5 AND THE GUEST IS ASKING FOR A TRACK DETAIL MAP IN A SPELLING THAT IS NOT SHIPPED

The fresh round's guest shows an error: its own Java string is the
localised Chinese message for "error loading track data, please reinstall",
written here as the escapes the guest carries
(`\u52A0\u8F7D\u8D5B\u9053\u6570\u636E\u65F6\u51FA\u9519` = "error loading
track data", then `\uFF0C\u8BF7\u91CD\u65B0\u5B89\u88C5\uFF01` = ", please
reinstall!"), which reaches the port's log as GBK mojibake -- a port-side
log-encoding detail, not the game's own text.

**MEASURED: the guest asks for `detailmap_road_surface_norm_a` in four
spellings -- `.dxt.dds.z`, `.dxt.dds`, `.etc.dds.z`, `.etc.dds` -- across
three guest roots and two passes: 24 probes, every one of them ENOENT.**
Meanwhile the published asset list (`asset_list_track_common.txt`, both the
original and the port's rewritten copy, which agree) carries exactly ONE
entry for that leaf:

    /Tracks/common/detail/detailmap_road_surface_norm_a.rgb.pvr.z  84b9989df0a3e5cc7964844e56a9a263  522565  522565

and the card's loose tree carries exactly that file, 522,565 bytes.  Every
OTHER detailmap on the card is `.etc.dds.z`; this one, and only this one,
is `.rgb.pvr.z`.

**=> 閳?閳?SO THE SHIPPED SPELLING AND THE PROBED SPELLINGS DISAGREE FOR THIS
ONE LEAF, AND THE PORT ANSWERS ENOENT FOR ALL FOUR.**  The whole round
logged **46,789 `stat-path` failures with errno=2**.

**=> 閳?閳?THIS IS NOT YET ATTRIBUTED, AND IT IS NOT YET FIXED.**  What is
NOT the cause: the list is correct, the file is on the card, and the port
routes the path to the right volumes.  What is open: whether the guest
walks a format list that the port's published list is supposed to extend,
or whether this asset needs a format conversion the pipeline does not do.
The next instrument is the one that answers it: a count, per leaf, of the
spellings the guest asked for against the spellings the card holds.

### 9.43 What the game actually DOES, measured by the frames

**MEASURED 2026-11-10, round loaderdiag1 (archive
`20261110-211723-eden-rr3-loaderdiag1`), read off the archived frames.**

The counters of that round say: race screens 2, start lights 2, HUD planes
88, EventMapScreen 168, main-menu layouts 12.  The frames say much more,
because the counters count SCREENS and the frames show the game.

**=> THE FRONT END IS COMPLETE AND CORRECT.**  `frames/frame-002000.png`
shows the event-selection screen: the header with the currency counters,
the three daily-race cards, and every card's artwork correctly textured --
a Porsche 911 GT3, an Audi R8 and a Nissan GT-R, no magenta anywhere --
with the game's own Chinese labels laid out over them ("daily race",
"overtime race", "cup race", "Silverstone", "car rally track").

**=> THE 3-D CAR SHOWROOM IS CORRECT.**  `frames/frame-001400.png` shows the
car-selection screen with a fully rendered Formula 1 car -- the Real Racing
liveries, the "Birel ART" and "3REAL" branding on the wings, the pink
Brawn-livery car beside it, the red car behind it -- plus the car's class
column (R / MR / PR), the driver's level (110.3), the four performance
bars, the car-parts row and the Chinese tooltip.

**=> AND THE RACE ITSELF REACHES THE PRE-GRID.**  `frames/frame-001800.png`
shows the race's start screen: the player's Nissan GT-R in its white and red
NISMO livery, correct headlights and correct bodywork, and beside it the
whole grid of TWENTY AI cars -- Verstappen 1, Perez 11, Sainz 55, Leclerc
16, Colapinto 43, Zhou 24, Ocon 31, Magnussen 20, Stroll 18, Piastri 21,
Norris 4, Hulkenberg 27, Tsunoda 22, Russell 63, Albon 23, Gasly 10,
Hamilton 44, Alonso 14 -- with correct liveries, correct numbers and
correct names, the race's leaderboard on the right, and the race's Chinese
title at the bottom left.

**=> 閳?閳?AND THE HUD IS NOT GREY BLOCKS ON THESE SCREENS.**  The HUD text
renders, the leaderboard renders, the Chinese renders.  Whatever the grey
and white blocks complaint was about, it is not about these screens -- which
means the `LocalStyles*.gui` files are still worth copying (README 10.6),
but they are NOT what stands between the port and a playable front end.

**=> AND ONE DETAIL WORTH RECORDING: THE PORT'S LOG ENCODING IS WRONG FOR
CHINESE, THE GAME'S IS NOT.**  The guest's own Java string is the localised
message for "error loading track data, please reinstall"
(`\u52A0\u8F7D\u8D5B\u9053\u6570\u636E\u65F6\u51FA\u9519` ...), and the
game draws its Chinese correctly on screen -- but the port's log line for it
arrives as GBK mojibake.  So the mojibake is the PORT'S log encoding, not the
game's text, and the frames are the proof.

**=> 閳?閳?閳?SO THE HONEST ANSWER TO "HOW FAR FROM PLAYABLE" IS:**  the front
end, the car showroom, the race grid, the textures and the Chinese text all
work.  What is left is the part that has not been measured on the target:
the console crash (section 9.41), the player's own driving, the controller
binding, and the console's frame time.

### 9.44 The NSP package, the TPIDR_EL0 reading, and what the controlled round settled

#### 9.44.1 THE NSP PACKAGE, AND WHY THE FIRST ONE WAS NOT AN NSP

**THE FIRST PACKAGE WAS WRONG, AND THE USER FOUND IT BY INSTALLING IT.**

**MEASURED 2026-11-11: the installer refused the first NSP with "no content
meta found" (the Chinese installers phrase it as "content metadata not
found").**

**=> 閳?閳?AND THE FIRST PACKAGE WAS NOT AN NSP.**  It was a PFS0 with two
entries, `exefs/main` (the NSO) and `exefs/main.npdm` (the meta).  That is
an EXEFS IMAGE.  **An NSP that an installer accepts carries THREE NCAs:**

    a04cc32b....nca          Program  (the executable and its meta)
    9d5377d3....nca          Control  (control.nacp: the name; icon: the icon)
    ba129cfa....cnmt.nca     Meta     (THE CONTENT META)

and the third one is exactly what the installer says it cannot find.

**=> 閳?閳?閳?AND WHY THE FIRST PACKAGE HAD NO Meta NCA IS A FACTORY RULE, NOT
A BUG:** `npdmtool` can only produce the NPDM, `elf2nso` only the NSO, and
neither of them can produce an NCA.  The tool that does is the packer, and it
needs a keyset.

**=> 閳?閳?閳?閳?SO THE PACKAGE NOW GOES THROUGH TWO STAGES, BOTH OF THEM
ALREADY ON THIS MACHINE.**

*Stage 1 -- the official Nintendo SDK 18.3.1 (E:\AI\Nintendo SDK
18.3(1).1\installed-sdk-18.3.1\NintendoSDK):*

    elf2nso                      -> exefs/main
    MakeMeta.exe                  -> exefs/main.npdm
    AuthoringTool.exe creatensp   -> the signed development NSP
    AuthoringTool.exe extract     -> control.nacp + icon_AmericanEnglish.dat

The control is taken back OUT of the development NSP, because the SDK
generates it from the .nmeta and it carries the title's name and icon.
The development NSP passes `checkintegrity`, and the SDK reports the content
meta's digest: `08f4edbaa1ee42b3c310469e6f5ad633b6fb8fb02dbdd3e84f07dcb3855c319c`.

*Stage 2 -- the user's own CFW packer, the CNMT-digest fork:*

    hacbrewpack --keyset <the user's own keyset> --keygeneration 1 ...

**=> 閳?閳?閳?閳?閳?AND THE FORK'S ONE-LINE FIX IS EXACTLY THIS BUG.**  The
fork's `cnmt.c` computes the content meta's digest over the CNMT BODY -- the
header, the extended header and the content records -- so the last 32 bytes
are SHA256 of the first 160.  Upstream hashes only part of it, the digest
does not match what the installer recomputes, and the installer reports the
content metadata as missing.  **閳?閳?閳?閳?閳?閳?THE ERROR THE USER HIT WAS THE
DIGEST, NOT THE MISSING FILE.**

**=> 閳?閳?閳?閳?閳?閳?AND THE PACKAGE IS CHECKED, NOT ASSUMED.**  The packing
script reads the container back and refuses to report success unless it holds
exactly three entries and one of them is a `.cnmt.nca`.

**=> 閳?閳?閳?閳?閳?閳?WHAT IS AND IS NOT IN IT: the executable, its meta and the
control.  NOT the game's data -- the seven volumes and the .depot tree,
about 11.8 GiB -- which has never been in the executable and is still copied
onto the card separately.**

#### 9.44.2 THE CONSOLE DUMP, READ CORRECTLY (this subsection was wrong once)

**MEASURED 2026-11-11, the dump the user attached after the run of
2026-11-10:**

    esr=0000000092000005
    pc=0000001abfbb96f4
    lr=0000001abfbb96f0
    far=00000059a492e5d0
    fault_tpidr_el0=000000018eff3e60
    sp=000000018eff39b0
    fp=000000018eff39e0

**=> THE EXCEPTION CLASS IS 0x24, WHICH IS "Data Abort from a lower Exception
level", AND THE FAULT STATUS IN ISS[5:0] IS 0b000101 = "Translation fault,
level 1".  WITH WnR = 0, THE FAULTING ACCESS WAS A READ.**  This subsection
used to say the class was SPAL.  It is not: SPAL is EC 0x0C.  Section 9.41
has the full correction and section 9.46 has the fault.

**=> 閳?閳?閳?閳?AND `pc = lr + 4` IS NOT A POINTER-AUTHENTICATION SIGNATURE,
IT IS A CALL'S RETURN ADDRESS.**  With the correct build attributed (section
9.46), `lr` is the return address of the call to `guestImageContains()` and
`pc` is the load that follows it.

**=> 閳?閳?閳?閳?閳?AND `fault_tpidr_el0` IS A RED HERRING FOR THIS CRASH.**
It is 1,200 bytes above the stack pointer, inside the stack frame, and the
port's `GuestTlsScope` does point TPIDR_EL0 at a stack block -- but that is
beside the point: **the fault was an unmapped read, and no pointer
authentication was involved at all.**  The port's fake TCB is a real thing
and it is still a thing to keep an eye on (the guest's `libc++_shared.so`
really does run 1328 `paciasp` + 1372 `autiasp`), but **it did not cause
this crash, and "do not clobber TPIDR_EL0" is NOT the fix.**  Removing the
fake TCB would break the guest's own TLS layout (`GuestTlsScope` exists
because Bionic puts the stack canary at +0x28), so that "small fix" would
have traded one crash for a different one.

**=> 閳?閳?閳?閳?閳?閳?閳?AND THE FAULT'S OWN ADDRESS SAYS WHAT WAS WRONG.**
`far - bias = 0x1F6D5D0`, which is the port's own constant
`kAssetSingletonElfVa` -- a guest virtual address -- and `bias` was
`0x59a29c1000`, a RESERVED CodeMemory address, not a mapped one.  **=> THE
PORT READ A GUEST ADDRESS THROUGH A LOAD BIAS THAT HAD BEEN PUBLISHED
BEFORE THE IMAGE WAS MAPPED.**  Section 9.46 is that finding.

#### 9.44.3 THE CONTROLLED ROUND SETTLED THE RACE-COUNT QUESTION

**THE QUESTION.**  The start lights went 7 (chunk1..chunk3) -> 19 (fps1) ->
27 (yield2) -> **1** (slim1, census2, aa0, fx0, view960) -> 2 (pcall1buf,
loaderdiag1).  The obvious reading is "the port regressed".

**THE EXPERIMENT.**  `run-pinned-round.ps1` SNAPSHOTS the guest's state and
never RESTORES it, so every round began from whatever the previous round left
behind -- and the guest advances to the next event after each race and writes
its popups into the save.  So the round `ctl1` restored
`.build/guest-state/yield2` (the state that produced the 27) and ran the SAME
binary as `loaderdiag1` for the same 400 seconds.

    round          state            binary      event  lights  race  hud  scanf
    yield2         inherited        A           300    27      36    0     0
    loaderdiag1    inherited        B (9543C130) 168    2       2   88   13385
    ctl1           RESTORED yield2  B (9543C130) 167    2       2   88   13385

**=> 閳?閳?AND THE STATE IS NOT THE VARIABLE.**  ctl1 put the SAME binary
back on the state that produced 27, and it came back at 2/2 -- the same
numbers as the round that inherited a drifted save.  **=> THE COLLAPSE IS
NOT THE SAVE.**

**=> 閳?閳?閳?SO IT IS THE OTHER HALF OF THE A/B: the binary, or the logging
switch that moved with it** (`loaderdiag1` and `ctl1` ran with `percall=1`,
13,385 guest-scanf lines; `yield2` ran with `percall=0`, zero).  **=> 閳?閳?閳?閳?AND THE PATH TRACE COLLAPSED IN THE SAME WINDOW** -- from 108,419 lines
(105,150 of them asset paths) to 80 -- when `logResolvedPathOnce()` was
thinned to `gui/processed/` only, and section 9.33 already recorded that the
port's own front-end navigation reads that trace.  **閳?THE NEXT EXPERIMENT WAS
ONE VARIABLE: the same binary with the trace restored.**  **=> AND THAT
EXPERIMENT WAS THE WRONG QUESTION, AND SECTION 9.47 SHOWS WHY: THE NUMBER
WAS COUNTING THE PORT'S OWN LOG LINES, SO RESTORING THE TRACE WOULD HAVE
RESTORED THE COUNT WITHOUT CHANGING WHAT WAS COUNTED.**

### 9.45 The NSP was 5.4 MB because the whole RomFS was left out of it

**THE USER FOUND IT BY COMPARING SIZES, AND THE COMPARISON WAS RIGHT.**

    NRO      53,756,401 bytes   (the artifact that runs on hardware)
    NSP       5,411,032 bytes   (the artifact that installs)
    gap     -48,345,369 bytes   (-47.6 MB of the NRO)

**=> 閳?閳?閳?閳?閳?閳?AND THE GAP WAS NOT PACKAGING OVERHEAD.  IT WAS A
MISSING SECTION.**  The packing script called the packer with `--noromfs`, so
the Program NCA carried only the ExeFS.  **MEASURED: the tree that was left
out is 44,948,780 bytes over 35 files**, and it is not decoration:

    romfs/libRealRacing3.so              33,110,472   the guest's own binary
    romfs/original/.depot/text_en.txt      2,939,719
    romfs/original/.depot/text_cn-Hans.txt 2,831,352
    romfs/ui/NotoSansCJKsc-RR3Bootstrap.otf 1,802,168
    romfs/libfmodex.so                    1,274,928
    romfs/libc++_shared.so                1,014,704
    ... 29 more files

**=> 閳?閳?閳?閳?閳?閳?閳?AND THE PORT CANNOT START WITHOUT IT.**
`main.cpp` opens `"romfs:/libc++_shared.so"` with NO card fallback
(main.cpp:887), and `multi_dso_linker.cpp`'s `loadImage()` opens the path it
is given with a plain `fopen`.  **=> 閳?閳?閳?閳?閳?閳?閳?閳?SO THE PACKAGE
COULD NOT EVEN LOAD THE GUEST.**  The card also carries copies of the
guest's libraries and the faces (measured on the Eden card:
`libRealRacing3.so`, `libfmodex.so`, `libNimble.so`, `ui/`, `original/`),
but `libc++_shared.so` is NOT among them -- it lives in the RomFS only.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?THE FIX IS ONE FLAG.**  The packer already knew
how: `--romfsdir` puts the tree in the Program NCA's SECOND section, wrapped
in IVFC and encrypted, next to the ExeFS in section 0.  `npdm.c` does not
touch it -- the section is described by the NCA's own fs header, not by the
NPDM -- and the NPDM the SDK generates has no romfs descriptor at all
(measured: the staged `main.npdm` is 1,604 bytes and contains exactly one
`META` magic, at offset 0).

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE RESULT, MEASURED ON THE PACKAGE THAT
WAS ABOUT TO BE PUBLISHED** (tools/verify-nsp-romfs.py decrypts the artifact
itself: AES-256-XTS over the header with Nintendo's own tweak, AES-128-ECB
over the key area, AES-128-CTR over the sections, then IVFC level 5):

    NSP                 50,532,568 bytes
      4597f9d1....nca   50,377,728   Program
        section 0        5,253,120   ExeFS   (hash_type=2 PFS0,  crypt=3 CTR)
        section 1       45,121,536   RomFS   (hash_type=3 ROMFS, crypt=3 CTR)
      9d5377d3....nca      150,528   Control
      a978960c....cnmt.nca   4,096   Meta
    romfs image        44,951,852   IVFC levels=7
    in the NSP             35 files  44,948,780 bytes  IDENTICAL to the reference

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE COMPARISON IS AGAINST THE TREE
AND AGAINST THE NRO's OWN IMAGE**, not against a number typed by hand:
`native-switch/romfs/` (35 files) and `native-switch/rr3.romfs` (the image
the NRO embeds) are both parsed with the same reader and must match the
package file for file and byte for byte.  **=> A PACKAGE THAT IS THE RIGHT
SIZE BUT THE WRONG TREE STILL FAILS.**

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE PORT NOW COVERS THE LOADER'S
BEHAVIOUR TOO.**  libnx's `romfsMountSelf()` documents the two launch paths:
an NRO mounts the image embedded in the NRO, and **an NSO behaves like
`romfsMountFromCurrentProcess`**, which is the process's DATA storage.
Whether the loader surfaces the Program NCA's RomFS partition as that data
storage is not something the port can count on, and the NPDM carries no
descriptor that could say so.  **=> SO `mountPortRomfs()` (source/main.cpp)
RUNS `romfsInit()` FIRST AND, ONLY IF THAT FAILS, MOUNTS THE CARD'S COPY OF
THE SAME IMAGE** (`romfsMountFromFsdev("sdmc:/switch/rr3-native-rehost/
rr3.romfs", 0, "romfs")`).  The NRO path is bit-for-bit unchanged.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE PORT SAYS WHICH ROMFS IT
GOT**, in the guest-view log (`romfs-src`, ordinal 315: `source=embedded` /
`source=card` / `source=none`) and in the boot line (`RomFS=........ (card)`).
**=> 閳?THAT LINE IS THE FIRST THING TO READ WHEN AN INSTALLED NSP DOES NOT
START.**  A debug flag, `debug-force-card-romfs.flag` on the card, skips the
embedded mount so the card path can be exercised on the emulator without an
NSP install -- the same shape as the other `debug-*.flag` files.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?NOT PROVEN YET: the NSP's OWN
launch on hardware.**  What is proven here is that the package carries the
whole tree, that the port can reach the same tree from the card when the
loader does not surface the NCA's section, and that the NRO path is
untouched.  **THE CONSOLE RUN WITH THE NEW NSP IS STILL THE ACCEPTANCE
TEST**, and the `romfs-src` line is what it will report.

#### 9.45.1 THE CARD-ONLY ROMFS PATH, MEASURED

**THE EXPERIMENT.  ONE VARIABLE: where the tree comes from.**  The round
`romfscard1` (archive `20261113-235732-eden-rr3-romfscard1`) ran the SAME
build as `ctl1`, from the SAME restored state (`.build/guest-state/yield2`),
with the SAME settings (`-Seconds 400 -CensusOff`), and the only difference
was `debug-force-card-romfs.flag` on the card: the port skipped
`romfsInit()` and mounted the card's `rr3.romfs` instead.

**=> 閳?閳?閳?閳?AND THE PORT SAID WHICH ONE IT GOT, IN THE LOG:**

    phase=romfs-src ordinal=315 target=0000000000000002 source=card forced=1

**=> 閳?閳?閳?閳?閳?AND THE ROUND CAME OUT THE SAME AS THE EMBEDDED ONE:**

    round        romfs          lights  race  frames  pixels lit
    ctl1         embedded           2     2      --          --
    romfscard1   card (forced)      2     2    2040   921549/921600

**=> 閳?閳?閳?閳?閳?閳?閳?THE CARD-MOUNTED IMAGE IS THE TREE, NOT A SUBSTITUTE FOR
IT.**  The guest's own libraries loaded from it, and the captured frame shows
the guest's own Simplified-Chinese daily-reward dialog, drawn with the face
that lives in the RomFS:

```
閹劎娈戝В蹇旀）婵傛牕濮?閺€鍫曟肠
```

`md5 mismatch` was 0, `TrackDesc::load failures` was 0, and the
start-lights and race counts are IDENTICAL to the embedded round (2 and 2).
**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?SO THE TREE THAT COMES OFF THE CARD IS THE
TREE THAT WAS EMBEDDED -- which is what the NSP now carries.**

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THIS IS THE MEASUREMENT THAT SETTLES
THE NSP'S SELF-SUFFICIENCY WITHOUT GUESSING.**  If the loader surfaces the
Program NCA's RomFS partition as the process's data storage, the port uses
the NSP's own copy (`romfs-src target=1 source=embedded`).  If it does not,
the port uses the card's copy (`target=2 source=card`).  **BOTH PATHS
WORK, AND THE PACKAGE CARRIES THE TREE EITHER WAY.**

### 9.46 The 2026-11-10 console crash, closed: the load bias was published before the image was mapped

**MEASURED 2026-11-10 (the console), and re-measured 2026-11-16 by
reproducing the exact build the console ran.**

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE FIRST THING THAT WAS WRONG WAS THE
EXCEPTION CLASS ITSELF.**  `esr=0x92000005`.  ARMv8-A puts the exception
class in ESR[31:26]:

    EC = (esr >> 26) & 0x3F = 0x24 = "Data Abort from a lower Exception level"

For EC 0x24 the ISS carries a 64-bit data-abort status in ISS[5:0].  Our ISS
is 0x05: DFSC = 0b000101 = **"Translation fault, level 1"**, and
WnR = ISS[6] = 0, so the faulting access was a **READ**.  **=> IT IS AN
UNMAPPED DATA READ.**  A pointer-authentication failure (SPAL) is EC **0x0C**
and its ESR is 0x3000_00xx.  **=> THE "SPAL" READING WAS WRONG, AND IT WAS
THE READING THAT WAS WRITTEN INTO THE CODE, INTO A COMMIT MESSAGE AND INTO
THE DOCS.**  It was also the reading that sent a whole investigation after
TPIDR_EL0 and PAC keys.  Sections 9.41 and 9.44.2 now say so.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE pc IS THE PORT'S OWN CODE, AND THE
PROOF IS AN ADDR2LINE AGAINST THE EXACT BINARY.**  The crash dump format
proves the console ran the tree of commit `a5ba9487` (the dump has no
`pc_attribution=` field, and that field arrived in `e06c2a35` on 2026-11-11).
That commit was rebuilt:

    nm(__libnx_exception_handler) = 0x8fb60
    runtime base = 0x1abfbc5b60 - 0x8fb60 = 0x1abfb36000
    pc  static 0x836f4 -> rr3::reapDetachedThreadWorker(void*)
                        native-switch/source/pthread_bridge.cpp:5881
    lr  static 0x836f0 -> native-switch/source/pthread_bridge.cpp:5872

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND `lr = pc - 4` IS THE SMOKING GUN, IN
THE GOOD SENSE.**  Line 5872 is the guard that CALLS `guestImageContains()`,
and the instruction right after the call is the load that faulted.  The crash
is the port's own diagnostic, in the port's own code, reading a guest address.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE FAULTING ADDRESS IS A GUEST
VIRTUAL ADDRESS.**  `far = 0x59a492e5d0`, `x25 = 0x59a29c1000`, and

    far - x25 = 0x1F6D5D0

which is the port's own constant `kAssetSingletonElfVa`
(`pthread_bridge.cpp`), the guest's asset-singleton slot.  `x27 == far`
exactly, so x27 was the base register of the faulting load.  The code:

    const uintptr_t biasNow = resolveMainImageLoadBias();
    const uintptr_t slot = static_cast<uintptr_t>(biasNow + kAssetSingletonElfVa);
    if (biasNow == 0 || !guestImageContains(slot, sizeof(uintptr_t))) {
        ... SKIPPED ...
        continue;
    }
    const uintptr_t obj =
        *reinterpret_cast<const volatile uintptr_t*>(slot);   // 5881: faulted

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE ROOT CAUSE IS A HALF-OPEN
GATE.**  `guestImageContains()` (`multi_dso_linker.cpp`) answers "is this guest
virtual address inside the guest image?" by folding the runtime address back
to a guest vaddr and testing it against the ELF's PT_LOAD table.  **=> IT
NEVER ASKS WHETHER THE IMAGE IS MAPPED.**  And `resolveMainImageLoadBias()`
returns a non-zero bias as soon as `gLoaderImages[mainIndex].loaded` is true
-- which happens during the LOAD phase (`multi_dso_linker.cpp:645`), before
the mapping exists.

The mapping is made later, in `mapProcessCodeImages()`, and THAT is what sets
`gSegmentedImages[index].processMapped = true` (`multi_dso_linker.cpp:1435`
and `:1454`).  Between the two, `reserveSegmentedTargets()` has already set
`image.executableLinkBase = targetBase` -- a RESERVED CodeMemory address with
no backing -- so `loadBias()` is non-zero and points at memory that does not
exist.  **=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?THERE IS A WINDOW IN
WHICH THE PORT PUBLISHES A USABLE-LOOKING GUEST BIAS AND HAS NOT MAPPED THE
IMAGE YET, AND EVERY READER OF A GUEST ADDRESS IN THAT WINDOW FAULTS.**

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THAT WINDOW IS WIDE
ENOUGH TO CATCH THE REAPER.**  The detached-thread reaper starts during boot
and ticks every second; the console's dry load of the 32 MiB image is slow,
so the reaper's first tick lands right in the middle of the loader's work.
**=> THE 2026-11-03 CRASH WAS THE OTHER HALF OF THE SAME BUG**: there
`biasNow == 0`, so the slot was the raw ELF VA `0x1f6d5d0`, unmapped on
hardware, and Eden happened to map it.  That half was fixed with the
`biasNow == 0` check.  **=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?THIS
HALF -- THE BIAS IS SET BUT THE IMAGE IS NOT MAPPED -- WAS NOT.**

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND `guestImageContains()` IS
THE ONE GATE EVERY GUEST READ GOES THROUGH, WHICH IS WHY ONE FIX IS ENOUGH:**

    native-switch/source/pthread_bridge.cpp:5872   (the crash site)
    native-switch/source/guest_view_probe.cpp:7183  (flReadable -> flRead)
    native-switch/source/guest_rtti.cpp:124,386,406 (readGuestWord)
    native-switch/source/race_state_probe.cpp:305,318,347
    native-switch/source/guest_action.cpp:230

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE SAME WINDOW ALSO
POISONED OTHER THINGS.**  `guest_teardown_repair.cpp` LATCHES the bias on its
first read; a pre-mapping bias latched there would have been wrong for the
rest of the run.  `ui_control_probe.cpp` computes `bias + kGuestTextEndVa` and
compares against it.  All of them get the same fail-closed answer once the
bias is gated on the mapping.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE FIX IS ONE PREDICATE,
MADE HONEST.**

    guestImageContains()          -> false unless the image is MAPPED
    resolveMainImageLoadBias()    -> 0 unless the image is MAPPED

Both now say "the bytes are there", not "the address is in the ELF".  The
loader itself is unaffected: it uses `image.loadBias()` directly, never
`resolveMainImageLoadBias()`.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE NEXT CONSOLE DUMP
SAYS SO ITSELF.**  The crash file now carries:

| field | what it answers |
|---|---|
| `fault_class` | the exception, decoded from the ESR: `data-abort-translation-fault-l1`, `data-abort`, `spal`, `instruction-abort`, `unknown` |
| `far_attribution` | whose memory the faulting address is: a guest DSO, `port-nro+0x...`, or unmapped |
| `main_image_mapped` | 1 or 0 -- was the guest image mapped when it faulted?  **A 0 here is the whole bug in one field.** |
| `pc_attribution` / `lr_attribution` | the pc and lr, already there since 2026-11-11 |

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND THE JIT PROBE WAS NOT
THE CRASH, DESPITE LOOKING LIKE IT.**  The image-sized JIT probe
(`captureImageSizedJitProbe`, 34,377,728 bytes) SUCCEEDED on that console:
the log carries `step=image-jit-probe-done bytes=34377728 create=00000000
exec=00000000 close=00000000`, and a libnx `Result` of 0 is success.  **=> THE
BOOT LOG'S LAST LINE DOES NOT PLACE THE CRASH, AND NEITHER DOES THE PROBE
BEFORE IT.**  The log's own policy is a 64-line bulk flush, so the tail of the
file is up to 63 lines stale; and the loader's own diagnostic lines are
flushed one by one, so the absence of a loader line means the crash came
BEFORE the loader's first one.  That is what put the crash between the probe
and the loader, and it is where it turned out to be.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?AND WHAT IS STILL OPEN.**
The guest's `libc++_shared.so` really does run 1328 `paciasp` + 1372
`autiasp`, and the port's `GuestTlsScope` really does point TPIDR_EL0 at a
stack block; if a real SPAL ever shows up in a dump (EC 0x0C), THAT is where
it will have to be looked for.  But it is not this crash, and it is not this
fix.  The 27-to-2 start-lights collapse was NOT a game regression -- section
9.47 shows the census was counting the port's own log lines -- and the 211
compiler warnings are still open and untouched by this.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?**AND THE ANTIGRAVITY CLI REVIEW OF THE FIX FOUND THREE REAL DEFECTS IN IT.**
The change was reviewed adversarially by the Antigravity CLI
(`gemini-3.8-flash-high`) against a written brief, and three of its findings
were right:

1. **THE CRASH HANDLER WOULD HAVE ALLOCATED.**  The new
   `loaderMainImageMapped()` looked the main image up by name, and that
   lookup takes a `const std::string&`.  An 18-character literal does not
   fit in libstdc++'s small-string buffer, so the handler would have
   HEAP-ALLOCATED on the kernel exception stack -- the one place where
   nothing may allocate, because a locked or corrupted heap there takes
   the crash dump down with it.  The index is now found with `strcmp` over
   the soname the loader already built.
2. **THE POINTER CHAIN AFTER THE GUARDED RUNG WAS STILL RAW.**  The reaper
   follows the guest's own objects, and the guest's objects live on the
   guest's HEAP, which is not part of the guest image -- so the image
   predicate cannot vouch for them and the kernel has to.  Each rung now
   asks the kernel before it dereferences.  **=> THIS IS THE SAME CRASH ONE
   RUNG LATER**, and it would have been found on the next console run.
3. **THE SEGMENTED MAPPING PATH WAS REPORTED AS MAPPED AFTER ITS FIRST
   RANGE.**  It now requires every range.

**=> 閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?閳?**AND ONE OF THE REVIEW'S OWN FINDINGS WAS WRONG, WHICH IS ALSO WORTH
RECORDING.**  It said the instruction-abort exception classes were 0x20 and
0x21 and that 0x13 / 0x16 / 0x17 / 0x18 were something else.  It is the
other way round: **0x13 is "Instruction Abort from a lower Exception level"**
and 0x16 / 0x17 / 0x18 are its 64-bit EL forms, while **0x20 and 0x21 are
DATA aborts**.  The decode now names both families explicitly.  **=> A REVIEW
IS EVIDENCE, NOT VERDICT: the same wrong field that produced the SPAL
misreading was still sitting in the decode, and the review walked into it
too.**  Two independent readers making the same class of mistake is the
reason the decode now names every family it claims, with the field each
one comes from.

### 9.47 The 27-to-2 start-lights collapse was the MEASUREMENT, not the game

**AND THE NUMBER WAS NEVER A COUNT OF RACES.**  The round census counted
the STRINGS "StartLightsScreen" and "InGameScreen" ANYWHERE in the
guest-view log.  The only occurrences of those strings in that log are the
port's OWN trace lines, and how many of them there are is decided by the
port's logging policy -- the trace's thinning, its dedup and the guest-log
quota -- not by the game.

**=> => => => => AND THE ARCHIVE PROVES IT LINE BY LINE.**  Round
`mapgate1` (2026-11-16, 409 s) archived a 53,590,263 B / 422,319-line
guest log.  In it:

    "StartLightsScreen"   2 occurrences
    "InGameScreen"        2 occurrences

and BOTH occurrences of each string are the port's own trace lines:

    phase=map-app     ordinal=0 target=0000000000000000 rr3core:/files/.depot/gui/processed/StartLightsScreen.gui
    phase=stat-layout ordinal=3244 ... rr3core:/files/.depot/gui/processed/StartLightsScreen.gui

**=> => => => => => AND NOT ONE GUEST-LOG LINE CONTAINS EITHER NAME.**  The
guest-log stream is quota-limited: that archive holds 4,003 guest-log lines
and the ordinal reaches EXACTLY 4000, which is `kAndroidLogAnyBudget` in
`guest_view_trace.cpp:37`.  **=> THE GUEST'S OWN LOG IS TRUNCATED AT 4,000
LINES**, and the screen names are not in the part that survived.

**=> => => => => => => => => => AND THE PORT'S TRACE CANNOT COUNT MORE THAN
TWO PER SCREEN, BY CONSTRUCTION.**  `logResolvedPathOnce()` writes a path
only the FIRST time it is seen (a 2048-slot dedup table, no eviction) and
only for `gui/processed/` (the thinning), so `StartLightsScreen.gui`
produces at most one `phase=map-app` line for the whole run;
`logStatLayout()` writes at most one `phase=stat-layout` line per distinct
layout path.  **=> TWO LINES PER SCREEN NAME, NO MATTER HOW MANY TIMES THE
GUEST ASKS FOR THAT SCREEN.**

**=> => => => => => => => => => => => AND THAT IS WHY 27 BECAME 2.**  Before
the trace was thinned (round `yield2`) it wrote one line per resolution --
46 lines a frame, 108,419 of the round's 124,464 lines -- so the string
appeared once per resolution and the census read 27.  When the trace was
thinned and de-duplicated, the SAME GAME produced 2.  **=> THE NUMBER WAS
THE TRACE'S POLICY ALL ALONG.**  Section 9.44.3's next experiment ("the
same binary with the trace restored") would have restored the count without
changing what was being counted, which is why this section replaces it.

**AND THE FIX MAKES THE MEASUREMENT INDEPENDENT OF WHAT THE PORT WRITES.**
The port keeps the markers as COUNTS, and the census reads the counts:

- `guest_filesystem.cpp`: `g_startLightsOpens` and `g_raceScreenOpens`,
  counted in `resolvePath()` -- THE ONE PLACE EVERY PATH TAKES -- as
  RESOLUTION EVENTS, which is what the census always meant to measure.  The
  two layout counters and the resolution counter moved with them, for the
  same reason.
- `guest_view_probe.cpp`: the census line carries `lights=%llu race=%llu`
  AT ITS HEAD, next to `frame=%llu`.
- `tools/Test-OnEden.ps1`: the round census reads the PORT's counters out
  of the COMPLETE census lines, says whether each number came from the
  port or from the old text fallback, and prints the frame the sample was
  taken at.
- `native-switch/tests/test_guest_race_marker_contract.py`: a contract test
  that keeps all of that true, and it is MUTATION-TESTED: seven ways of
  breaking the property, and the test has to fail on every one of them
  (`.build/mutation-test-race-markers.py`).

**=> => => => => => => => => => => => => => MEASURED.**  Round `20261116-105607-eden-rr3-racecount3`
(408 s, the port's own counters):

    start lights          6      (the guest asked for that layout)
    race screen           9
    the old text count    2 start lights / 2 race screen
    frames                12240
    census sample frame   12298
    pixels lit            9 of 2
    md5 mismatch          0         TrackDesc::load failures  0
    race HUD string       22

**=> => => => => => => => => => => => => => AND THE ADVERSARIAL REVIEW OF
THE FIRST VERSION OF THAT FIX FOUND THREE REAL DEFECTS IN IT, AND THEY ARE
FIXED TOO.**

1. **THE COUNTER WAS IN THE WRONG PLACE, AND THE LOG COULD NOT SAY SO.**
   The first version counted the markers in `logResolvedPathOnce()`, which
   ONE resolver branch calls.  The guest reaches the same files through six
   other branches -- `afterPackageFiles`, `afterPackageRootDepot`, the
   `.depot/` prefix rule, the asset-relative rule and the device-path
   fall-through -- and those resolved the files WITHOUT counting them.  So
   the counter measured "requests that arrived in the app-root spelling"
   while the census and this document both said "requests".  **=> THE
   ARCHIVE CANNOT FALSIFY THE OLD PLACEMENT**: every branch produces the
   same `rr3core:/files/.depot/...` spelling, so the trace cannot say which
   branch ran.  The counters are in `resolvePath()` now, and the code
   says `resolvePathImpl()` is called from nowhere else.

   **=> AND THE PLACEMENT FIX IS MEASURED, NOT ASSERTED.**  The resolution
   counter is on the race-state line as `paths=`.  Same starting save,
   same host, one variable changed -- where the counter is incremented:

       racecount2  (the app-root branch only)   paths=40821
       racecount3  (every path)                  paths=55598

   **=> THE OLD COUNTER WAS MISSING 26% OF THE GUEST'S PATH RESOLUTIONS.**
   The race markers came out the same in the two rounds (6 and 9), because
   the app-root branch happens to be the one those two screens travel -- but
   "happened to" is not a property a counter may rely on.
2. **THE CONTRACT TEST PROTECTED ONE OF THE FIVE WAYS TO BREAK THE
   PROPERTY.**  It was mutation-tested: five mutations, one caught.  It is
   mutation-tested again, and it now catches all seven.
3. **THE DOCUMENT HAD THE BOUND BACKWARDS.**  It said "30 is a lower bound
   on the races".  Every race needs at least one start-lights request, so
   requests >= races: the number is an UPPER bound, and it is EQUAL to the
   number of races only if the guest asks for that layout exactly once per
   race -- which was asserted, not measured.

**=> => => => => => => => => => => => => => AND THE REVIEW ALSO FOUND THAT
THE LOG IS NOT A FILE OF LINES.**  Two writers, two locks, two buffers, one
file: the census line and the watchdog line can be SPLIT, and MEASURED: one
spliced census line per round, in every archive.  The two race numbers sat
at the END of the census line -- the one place a split can separate a number
from its line.  They are at the HEAD now, and the round census reads only
the COMPLETE census lines (the ones that begin with its own phase), says
whether a number came from the port or from the old text fallback, and
prints the frame the sample was taken at, because the last census line is a
SAMPLE and not the end of the run.

**=> => => => => => => => => => => => => => AND THE NUMBER IS NOT A
CONSTANT, AND IT IS NOT A RACE COUNT.**  The counters count RESOLUTION
EVENTS.  The guest's event progression is not deterministic, so the same
build on the same host produced 6 start-lights requests in one
round and 30 in another.  **=> READ IT AS "THE GUEST ASKED FOR THAT LAYOUT
N TIMES", NOT AS "N RACES RAN".**

**=> => => => => => => => => => => => => => AND ONE PRE-EXISTING RACE IS
LEFT ALONE, ON THE RECORD.**  The trace function's 2048-slot dedup table is
a plain static mutated from guest threads: a real data race that can
duplicate or drop trace lines.  It does not touch the counters, which are
counted before it, and it is not this change's business.

**=> => => => => => => => => => => => => => AND THE RULE THIS SETTLES.**  A
port must not measure the game by what it wrote to its own log.  The
instrument's policy -- a line budget, a thinning rule, a dedup table --
may never move the measurement; the measurement has to be a number the port
keeps, counted where every path goes through.  **=> THIS IS THE SAME RULE
AS SECTION 9.46'S, IN THE OTHER DIRECTION: A CRITERION MUST ANSWER THE
REALITY, NOT THE LEDGER, AND A PORT MUST NOT DEPEND ON ITS OWN LOG TO
ANSWER IT.**
### 9.48 The port has no sound, and the FMOD layer under it was dead too

**AND THE FIRST THING TO SAY IS WHAT THE PORT ACTUALLY IS.**  The port
intercepts the guest's FMOD symbols at the SYMBOL level --
`_ZN4FMOD6System4initEijPv` and about sixty more -- and serves them
from `source/fmod_shim.cpp`.  The guest's own `libfmodex.so` is
loaded (1,609,728 B) but its API never runs.  **=> THE PORT DOES NOT DECODE,
MIX OR OUTPUT AUDIO.  IT MODELS THE API.**  A Sound is a handle with a
state and a length; a Channel is a handle with a volume and a 3-D position;
a DSP is a node in a list.  There is no PCM anywhere in the port, and
`audible` is 0 by design.

**=> => => => => AND THE SECOND THING: THAT LAYER WAS DEAD AS WELL.**  The
Sound and DSP pools searched for a slot with `released == true`, and
every slot starts `released == false` -- so in a fresh session
`createSound()` and `createDSPByType()` could not allocate
ANYTHING.  **=> THE GUEST COULD NEVER MAKE A SOUND AND NEVER MAKE A DSP.**
The ChannelGroup pool already had it right (`owner == nullptr` means
free), which is why its self-test bit passed.

**=> => => => => => => AND THE PORT KNEW, AND NOBODY READ IT.**  The shim
runs a self-test of twelve checks and writes the result into the log:

    phase=fmod-shim-selftest bits=0xf1f expected=0xfff

**=> THE THREE MISSING BITS ARE EXACTLY createSound (5), the callback that
needs a channel (6), and playSound (7).**  A failing instrument that is a
log line nobody reads is worse than no instrument, because it looks like a
passing one.

**=> => => => => => => => => AND THE FIX.**  The never-used slots are marked
free once, before the first allocation (`markPoolsFree()`), and the
self-test's result is now in the CENSUS -- `fmst=0x%llx snd=%llu str=%llu
ch=%llu`, at the HEAD of the census line -- so the round's summary prints
it and nobody has to go looking.  Measured in round `rr3-fmodpool1`:

    FMOD shim self-test     0xfff   (want 0xfff)
    FMOD sounds/streams/ch  200/1/575
    frames                  12360      pixels lit 9 of 2      md5 mismatch 0

**=> => => => => => => => => => AND THE API IS ALIVE NOW, WHICH IS NOT THE
SAME AS HAVING SOUND.**  The guest can make sounds, streams and channels
again, and the game's audio code paths run instead of failing.  What it
still cannot do is make a NOISE, because nothing in the port holds PCM.
**=> READ THE TWO CLAIMS SEPARATELY: THE API LAYER IS FIXED, THE AUDIO
PATH IS NOT BUILT.**

**=> => => => => => => => => => => AND THE OTHER AUDIO DEFECTS, MEASURED IN
THE SAME ARCHIVE.**

- **THE GAME POPS AN ERROR DIALOG.**  `gate-show-message ... title='Error'
  body='EngineRamp::Load() failed to load audio/Vehicles'` -- 32 times a
  round. **Correction for the hybrid volume:** the 325-entry list previously
  cited here belongs to different data. In the hybrid core.romfs all 909
  audio-list entries exist; all 692 engine recipes reference an existing WAV
  in the same directory. In particular, the guest stat results for
  v8_10/id_303_accel.decomp and id_303_decel.decomp (3418 and 4880 bytes)
  match the exact volume members. In the fmodpool1 archive, lines 164778
  through 164797 then report a full-path failure before EngineRamp fails.
  Do not manufacture car-name aliases. The guest does not import realpath:
  its internal candidate check calls stat at 0x12a4c08 and reads mode at
  sp+0x10 (0x12a4c3c). The former encoder put inode there and mode at +0x18.
  The guest could therefore reject a regular file despite the correct size at
  +0x30. The shared stat/lstat encoder now places mode at +0x10. The native
  regression fails on the previous encoder; race playback is a separate check.
- **THE AUDIO SUBSYSTEM'S STATE IS NOW VISIBLE IN EVERY ROUND.**  Before
  this, the only trace of the FMOD layer was one log line per session; the
  round summary could not say whether the API worked.  It can now.

**=> => => => => => => => => => => => => AND THE TWO WAYS FORWARD, WITH
THE MEASUREMENT EACH ONE NEEDS.**  A port must not measure the game by what
it wrote to its own log, and the same rule applies here: the claim "the
guest produces sound" needs its own instrument, not a log line.

    P1  the guest produces PCM          (the Enqueue path, with bytes and a
                                          format: rate, channels, bits)
    P2  the port consumes it            (the ring drained, frames counted)
    P3  the hardware plays it           (the audren wave buffer's played
                                          sample count advancing)

**P1 and P2 are provable on the emulator; P3 needs the console.**  And the
host's audren is the RAW service API (`switch/services/audren.h`): this
toolchain has no `nn::audio` wrapper and no wave-buffer helper, so the
node graph has to be built by hand -- which is why P1 and P2 come first and
the device work comes last.

**=> => => => => => => => => => => => => AND THE TWO ROUTES TO ACTUAL
SOUND, NAMED.**  **R1: let the guest's real `libfmodex.so` run** (it
has its own mixer and its own DSP graph; the port would have to stop
intercepting the FMOD symbols, and the interception is what makes the
guest's audio code paths work at all today).  **R2: the port decodes and
mixes itself** (the shipped data has the assets -- mp3 music, `.sounddef`
effect definitions, the engine `.decomp` files -- but the port would
have to implement a decoder, a mixer and an output).  **=> R1 IS THE SMALLER
CHANGE AND THE BIGGER REGRESSION SURFACE, AND WHICH ONE TO TAKE IS A
DECISION, NOT A MEASUREMENT.**

**=> => => => => => => => => => => => => AND THE RULE THIS SETTLES.**  A
port's own instrument, when it fails, must be LOUD.  The FMOD self-test had
been failing in every round for the whole life of the shim, and it was
invisible because it was a line in a 75 MB log instead of a number in the
summary.  **=> A SELF-TEST THAT NOBODY READS IS NOT A SELF-TEST.**
### 9.49 The R1 feasibility verdict: the guest's real FMOD can run, and here is what has to be true first

**MEASURED, FROM THE SYMBOL TABLES (readelf --dyn-syms on the two guest
libraries, cross-referenced with the port's own interception table).**

    the guest game imports FMOD symbols      52
    the port intercepts                       52   (100%)
    the real libfmodex.so exports them        52   (so the interception is
                                                   complete, not partial)
    the real libfmodex.so's own imports      94
    of those, audio-backend imports           0   (no sl*, no AAudio*)
    "libOpenSLES.so" inside libfmodex.so    present
    "libaaudio.so" inside libfmodex.so      absent

**=> => => => => AND THE FIRST CONSEQUENCE IS THE GOOD ONE: THE REAL FMOD
REACHES ITS AUDIO BACKEND THROUGH dlopen("libOpenSLES.so"), AND THE PORT
ALREADY SERVES THAT EXACT LIBRARY.**  The port's OpenSL device is not a
speculative stub: `isVirtualAudioLibrary()` /
`virtualAudioLibraryHandle()` / `resolveVirtualAudioSymbol()` exist
precisely because the guest's own audio library asks for it by name.  **=> IF
THE REAL FMOD RUNS, IT WILL FIND A BACKEND, MIX THE GAME'S SOUNDS AND ENQUEUE
PCM INTO THE PORT'S OPENSL DEVICE** -- and that device is the LAST HOP, so
it is where an audren output would attach.

**=> => => => => => AND THE SECOND CONSEQUENCE IS THE HISTORIC BLOCKER, AND
IT IS A LAYOUT PROBLEM, NOT A MYSTERY.**  The shim's own header records why
it exists:

    the real libfmodex.so's DSP-graph code walks a circular node list whose
    head (this + 0xa4d0) is never sentinel-initialised, so the call returns
    nothing and the main thread spins on the resulting unmapped
    Read64 @ 0x8 / Read32 @ 0x1C0 pair forever.

**=> THE SPIN WAS A MIXED-LAYOUT FAILURE: THE SHIM'S OBJECTS WERE HANDED TO
THE REAL LIBRARY'S CODE.**  The real library read its own expected offsets
out of the shim's objects and walked garbage.  With the interception at
100% the two never meet, and with it at 0% the real library builds its own
graph and its own objects -- **=> BUT THE PORT MUST NEVER MIX THEM.**  That
is the one rule R1 has to keep.

**=> => => => => => => AND THE THREE THINGS THAT HAVE TO BE TRUE BEFORE THE
INTERCEPTION IS TOUCHED.**

1. **THE OPENSL DEVICE NEEDS A VOLUME INTERFACE.**  The guest's own log
   already says `FMOD_ZERO_VOLUME_VIRTUALISATION` -- the real FMOD read
   the output's volume as ZERO and virtualised the voices away, which is
   exactly what a device without a volume interface looks like.  The port's
   `playerGetInterface()` returns the buffer queue for ANY unrecognised
   IID, so a `GetInterface(SL_IID_VOLUME)` would get the WRONG VTABLE
   and read a garbage level.  **=> THE VOLUME INTERFACE MUST BE IMPLEMENTED
   PROPERLY, AND THE UNKNOWN-IID FALLBACK MUST STOP.**
2. **THE INTERCEPTION MUST COME OUT WHOLESALE (52 SYMBOLS) OR NOT AT ALL.**
   A partial removal recreates the mixed-layout spin, which is the one
   failure this shim was built to end.
3. **THE PORT LOSES THE SHIM'S SAFETY NET WITH IT.**  The shim's reason for
   existing is that every handle is a real, non-null object whose node
   lists are self-linked sentinels, so a walk always terminates.  Those
   guarantees live in the shim; R1 hands that job back to the guest's
   library and to the port's exception handler.

**=> => => => => => => => => AND THE MEASUREMENT THAT DECIDES IT, WHICH IS
THE SAME THREE LAYERS AS SECTION 9.48.**

    P1  the guest enqueues PCM     the OpenSL device's bufferEnqueues and
                                   pcmBytes go from 0 to >0, with the
                                   format (rate, channels, bits) read out
                                   of the guest's SLDataFormat
    P2  the port consumes it       a ring that the port drains
    P3  the hardware plays it       audren's played-sample count advancing

**P1 IS THE ONE THAT ANSWERS "CAN THE GUEST'S FMOD RUN AT ALL", AND IT IS
PROVABLE ON THE EMULATOR.**  Today P1 is 0 and cannot be anything else: the
port's FMOD API holds no PCM and the guest never reaches the OpenSL device.

**=> => => => => => => => => => AND THE VERDICT.**  **R1 IS VIABLE IN
PRINCIPLE, AND THE PORT IS ALREADY HALFWAY THERE** -- the backend handshake
is already served, the interception table is already complete, and the
library is already loaded and its constructors already run on device.  **THE
PRICE IS THE THREE CONDITIONS ABOVE**, of which the first (the OpenSL volume
interface) is small, well-understood and independently testable, and the
second (all-or-nothing) is a rule rather than a project.  **=> THE DECISION
LEFT IS NOT "IS IT POSSIBLE" BUT "HOW MUCH REGRESSION SURFACE IS THE
FALLBACK WORTH".**
### 9.50 The OpenSL device, completed: what the guest's real FMOD asks for, measured

**THE ORACLE IS THE GUEST'S OWN LIBRARY.**  The strings inside
`libfmodex.so` name exactly what the library looks up when it needs an
audio backend, and nothing else:

    slCreateEngine
    SL_IID_ENGINE   SL_IID_PLAY   SL_IID_ANDROIDSIMPLEBUFFERQUEUE
    SL_IID_ANDROIDCONFIGURATION   SL_IID_RECORD

**=> NO AAUDIO SYMBOL AT ALL**, so the AAudio refusal path is irrelevant to
this route.  And the port's virtual `libOpenSLES.so` exported FOUR of
the five IIDs: **`SL_IID_ANDROIDCONFIGURATION` and `SL_IID_RECORD`
were missing.**  The first one is the important one -- it is the interface
that carries the device's SAMPLE RATE and CHANNEL COUNT, so a backend that
cannot hand it over cannot be told what to produce.

**=> => => AND THE SHAPE OF THE ANSWERS WAS WORSE THAN THE MISSING
NAMES.**  Three defects, in increasing order of how long they would have
stayed hidden:

1. **THERE WAS NO VOLUME INTERFACE AT ALL.**  A mixer reads the device's
   volume to decide whether the device is live.
2. **AN UNKNOWN IID GOT THE BUFFER QUEUE'S VTABLE.**  The old
   `playerGetInterface()` answered every IID it did not recognise with the
   queue -- so a `GetInterface(SL_IID_VOLUME)` returned an object whose
   vtable was the queue's, and the caller read a garbage level out of it.
   **=> A MIXER THAT READS ZERO VIRTUALISES ITS VOICES AWAY, AND THE PORT
   LOOKS LIKE "NO SOUND" INSTEAD OF LIKE A BUG.**  The guest's own log says
   `FMOD_ZERO_VOLUME_VIRTUALISATION`.
3. **THE ENGINE ANSWERED EVERY UNKNOWN IID WITH ITSELF**, which is the same
   hazard one level down.

**=> => => => => AND THE RULE ALL THREE BREAKS.**  **AN INTERFACE QUERY
MUST ANSWER WITH THE RIGHT INTERFACE OR WITH AN EXPLICIT FAILURE, NEVER WITH
SOMETHING ELSE.**  A stub that returns "something" instead of "nothing" is
worse than a stub that fails, because the caller cannot tell.

**=> => => => => => AND WHAT WAS DONE.**  The device now has the volume
interface (level in millibels, volume as a float, and it reports a LIVE
level by default -- a backend that reports zero is a backend a mixer
virtualises), the Android configuration interface (48000 Hz, 2 channels,
1024-byte buffers -- what the guest's FMOD asks the port for), the two
missing IID exports, and two `GetInterface` paths that are IID-driven
and fail explicitly on anything they do not have.

**=> => => => => => => AND THE DEVICE'S SELF-TEST GREW FROM SIX CHECKS TO
TEN, AND ITS EXPECTATION IS NOW DERIVED.**  The boot log used to print a
hardcoded "expected=3f"; a new check would have left that number behind, so
the expectation is a function now
(`fmodAudioStubSelfTestExpected()`), and the census carries the bits as
`ast=0x%llx` next to the device's format.

**=> => => => => => => => MEASURED** (round `rr3-opensldev1`):

    audio device self-test   0x3ff   (want 0x3ff: every check the device makes
                                    about itself)
    audio device format      48000 Hz / 2 ch   (what it would produce)
    start lights / race screen   6 / 9

**=> => => => => => => => AND WHAT IS LEFT BEFORE THE INTERCEPTION CAN BE
TOUCHED.**  The device is ready; the interception is not.  The remaining
work for R1 is: take the 52 FMOD interceptions out (all at once -- a partial
removal recreates the mixed-layout spin), and then measure P1 -- does the
guest's real FMOD enqueue PCM into this device?  **=> AND ONLY AFTER THAT
DOES THE QUESTION OF AN AUDREN OUTPUT ARISE, because the PCM has to exist
before it can be played.**
### 9.51 The P1 A/B: the lever works, and the answer is NO

**THE LEVER IS A FILE ON THE CARD.**  The FMOD interceptions are applied by
NAME LOOKUP during the guest's relocation, so a runtime switch can withhold
them: **`fmod=real` in `sdmc:/switch/rr3-census.conf`** makes the
port stop answering the guest's FMOD symbols, and the guest's own
`libfmodex.so` provides them.  **THE DEFAULT IS THE PORT'S SHIM** --
what every released build does -- so the two rounds differ in exactly one
thing and the experiment needs no rebuild.  The lever withholds ALL of the
guest's FMOD symbols at once, because a partial withholding recreates the
mixed-layout failure the shim exists to end.

**AND THE INSTRUMENT.**  The device counts what the guest enqueues
(`pcm_enq`, `pcm_bytes`) and reads the format the guest asked for out
of its `SLDataFormat` (`fmt`), and the summary prints them next to
`fmrt`, which says WHICH FMOD was in use.  The device's own self-test
bytes are excluded, so the number is the guest's.

**=> => => => => MEASURED, SAME BUILD (nro sha256 identical), SAME SAVE, ONE
VARIABLE.**

    cell A: the port own shim      fmrt=0
        PCM enqueued            0 enqueues / 0 bytes
        PCM format asked          0
        frames                  13080      guest log 60605298 B / 242201 lines
        start lights / race      6 / 9      md5 mismatch 0
        the guest ran the whole round.

    cell B: the guest own libfmodex.so   fmrt=1 (never reached)
        NO CENSUS LINE AT ALL    the guest never reached the frame loop
        frames                  13080      guest log 511410 B / 3132 lines
        Eden's own log spans    8 s of emulator time (cell A: 8 s)
        the guest stopped making progress at about 18 seconds.

**=> => => => => => => AND WHERE IT STOPPED, TO THE WORD.**  The port's
reaper says it every second, 385 times:

    phase=reaper-asset-singleton ... asset=2109232e98/0/NULL-FIRST-WORD
        eng=210921e688 f8=0 vt=0 table=0 t0=00000000 t1=00000000 ...

**=> THE GUEST'S FMOD ENGINE OBJECT IS ALL ZEROS.**  The first word is
NULL, the vtable pointer is 0, the DSP list head is 0.  **=> THE GUEST GOT
AN UNINITIALISED SYSTEM OBJECT FROM THE REAL LIBRARY AND SPUN ON IT.**
The guest's own last words were ordinary boot messages ("Loading shader
features file: AndroidHigh.feats", "Real Racing 3 14.0.1 [a527]"), and it
had already asked for and RECEIVED both audio asset lists
(`asset_list_audio.txt` and `asset_list_audio_base.txt`, rc=0).

**=> => => => => => => => => => AND THE ANSWER TO P1, STATED PRECISELY.**
**P1 IS ZERO IN BOTH CELLS, FOR COMPLETELY DIFFERENT REASONS.**  In cell A
the guest's audio path IS the port's API model, so there is no PCM to
count.  In cell B the guest never got far enough to ask.  **=> THE ANSWER IS
NOT "THE GUEST CANNOT PRODUCE PCM"; IT IS "THE GUEST'S OWN FMOD DOES NOT
COME UP IN THE PORT'S ENVIRONMENT".**

**=> => => => => => => => => => => AND THIS CONFIRMS THE SHIM'S REASON FOR
EXISTING, BY MEASUREMENT.**  The shim's header says the real library's
DSP-graph code walks a list head that is never sentinel-initialised and
the main thread spins on it forever.  **=> THAT IS EXACTLY WHAT MEASURED:
A SPIN ON AN ALL-ZERO FMOD OBJECT, 18 SECONDS IN.**  The shim was not
paranoia; it was the fix for this.

**=> => => => => => => => => => => => AND THE NEXT QUESTION IS NOW
SPECIFIC.**  Not "can R1 work" -- **"WHY DOES THE REAL
`FMOD_System_Create` RETURN AN OBJECT WITH NO VTABLE AND NO LIST
HEAD"**.  The candidates are now enumerable: the library's constructors
(does the port run libfmodex.so's init_array?  the loader census says
`libfmodex.so pac=231`, which is a count of something), its allocator
(the port traces `malloc`/`free`), its own thread, or a JNI call it
makes during create.  **=> THAT IS A READ-ONLY REVERSE-ENGINEERING
QUESTION, AND IT IS THE NEXT THING TO LOOK AT.**

**=> => => => => => => => => => => => AND ONE MORE THING THE A/B CAUGHT:
THE INSTRUMENT ITSELF HAD THE SAME DEFECT AS THE THING IT MEASURES.**  In
cell B there was NO census line at all -- and the summary printed "PCM
enqueued 0 enqueues / 0 bytes" and "FMOD in use 0", because those fields
default to zero.  **=> A MISSING MEASUREMENT READ AS A MEASURED ZERO.**
The summary now prints the census line count and says **NOT MEASURED** when
the census never ran.  **=> THE SAME SHAPE AS "audible IS ALWAYS 0".**
### 9.52 Where the guest waits when the guest's own FMOD is in use

**=> => => => => THE ATTRIBUTION IS NOW SPECIFIC, AND IT IS NOT AN ASSET
PROBLEM.**  In the round of section 9.51 (the guest's own
`libfmodex.so`), the port's own instruments say:

**1. THE GUEST'S MAIN THREAD WAITS ON A CONDITION VARIABLE THAT IS NEVER
SIGNALLED.**  The port's cond-wait ledger, once a second:

    phase=cond-wait-ledger ... obj=0x211002fe60 known=1 waited_ms=120000
        waits=1 signals=1 deficit_at_entry=0 wait_caller=0x2109436a30
        budget_ms=120000 outcome=GIVING-UP
    phase=cond-wait-abandoned ... reason=no-signal-within-budget
        note=the_guest_was_waiting_on_this_object

**=> THE WAIT COUNT GROWS (1, 2, 3, ...) AND THE SIGNAL COUNT NEVER DOES
(1).**  Each wait exhausts the 120 s budget, the port turns it into a
spurious wakeup so the guest is not stuck forever, and the guest goes
straight back to waiting.  **=> THE GUEST'S BOOT IS WAITING FOR AN EVENT
THAT NEVER COMES.**  The ledger also records the WAITER'S OWN ADDRESS
(`wait_caller=0x2109436a30`), which is the address to attribute next.

**2. THE ASSET SYSTEM WAS HEALTHY IN THE SAME ROUND.**  The port's own
invariant, at the end of the round:

    phase=asset-invariant-summary checked=8649 agreed=8649 disagreed=0
        unresolved=0 published=8649 controls=2 agree_control=1
        detect_control=1 control_ok=1

**=> ALL 8,649 PUBLISHED ASSETS AGREED WITH WHAT WAS SERVED, AND BOTH
CONTROLS BEHAVED.**  **=> IT IS NOT THE ASSETS.**  The guest also asked for
and RECEIVED both audio asset lists (`asset_list_audio.txt` and
`asset_list_audio_base.txt`, rc=0).

**3. THE GAME'S OWN AUDIO PATH RAN IN THAT ROUND TOO.**  The guest printed
`FMOD_ZERO_VOLUME_VIRTUALISATION` there as well, and its last words
were ordinary boot lines ("Loading shader features file: AndroidHigh.feats",
"Real Racing 3 14.0.1 [a527]").

**=> => => => => => AND THE REAL LIBRARY'S CREATE PATH, READ FROM ITS OWN
BINARY (objdump).**  `FMOD_System_Create` lives at 0x21a70 (532 bytes)
and its first move is through a GLOBAL:

    21a8c: adrp x21, 139000
    21a90: ldr  x21, [x21, #2688]   ; a global slot -> a global object
    21aa0: ldr  x8,  [x21]           ; its VTABLE
    21aac: ldr  x0,  [x8, #8]        ; vtable[1]
    21ab0: bl   afb18                ; call through it
    21ab8: bl   4c068                ; and 4c068 is the CONSTRUCTOR

and the constructor writes the vtable itself:

    4c09c: stp  x9, x8, [x19]        ; vtable at [obj+0] and [obj+8]
    4c0a4: bl   42c1c                ; the base constructor
    4c0ac: bl   32e0c                ; two validators
    4c0c4: str  xzr, [x19, #1960]    ; ... and fields out to 1968
    4c0cc: str  x8,  [x19, #1944]

**=> THE SYSTEM OBJECT IS AT LEAST 1972 BYTES, AND THE CREATE PATH'S FIRST
STEP IS AN INDIRECT CALL THROUGH A GLOBAL VTABLE POINTER.**  If that global
is not initialised in the port's environment, the path reads \[0x8] of a
null vtable -- which is EXACTLY the "unmapped Read64 @ 0x8 / Read32 @ 0x1C0
pair" the shim's header records.  **=> THE HISTORIC CRASH AND THIS HANG ARE
THE SAME SHAPE.**

**=> => => => => => => AND THE LIBRARY'S OWN DEPENDENCIES ARE FEW, AND THE
PORT DOES NOT BREAK ANY OF THEM.**  The library imports only `malloc`,
`free`, `pthread_once`, `dlopen`, `dlsym` and
`__cxa_atexit`.  The port's `malloc` is a real wrapper over
`std::malloc` (it adds tracing, it allocates for real), and the port does
NOT intercept `operator new`/`delete`.  **=> THE ALLOCATOR IS NOT
THE PROBLEM.**

**=> => => => => => => => => => AND ONE MEASUREMENT CAVEAT THAT HAS TO BE
STATED, BECAUSE IT IS THE SAME KIND OF MISTAKE.**  The port's reaper prints
the engine object's fields BY NAME (`f8`, `vt`, `table`,
`t0..t3`) -- and it reads them at THE PORT'S SHIM'S OFFSETS.  With the
guest's own library the object has a DIFFERENT layout, so **the
"all-zero engine" reading is layout-dependent and must not be taken as a
measurement of the real object.**  **=> THE INSTRUMENT MUST NOT ASSUME THE
LAYOUT IT WAS WRITTEN FOR: IT SHOULD PRINT THE OBJECT'S RAW WORDS.**  The
spin itself is real (the guest made no progress for 380 s); only the field
names are untrustworthy.

**=> => => => => => => => => => => => AND THE NEXT THREE STEPS ARE NOW
SPECIFIC.**

1. **ATTRIBUTE THE WAITER.**  The ledger records the waiter's own address
   (0x2109436a30).  With the round's image base, that is a guest function
   in the guest's own symbol table -- and it NAMES the code that is waiting.
2. **MAKE THE REAPER'S DUMP LAYOUT-INDEPENDENT** (raw words), so the next
   round can read the engine object truthfully.
3. **FIND OUT WHETHER THE GLOBAL VTABLE THE CREATE PATH USES IS
   INITIALISED** -- it is a GOT slot inside libfmodex.so, so it is either a
   RELATIVE relocation the port applies or something a constructor writes.
   The port's constructor accounting for the dependency is the place to look
   (the FMOD constructor analysis says the two FMOD constructors run on
   device).

**=> => => => => => => => => => => => => AND UNTIL THAT IS DONE, THE
PORT'S SHIM STAYS.**  It is not a workaround for a missing feature: it is
what keeps the guest's audio code paths from waiting for an event that
never arrives.
### 9.53 The attribution round: whose code is the waiter, and what the engine object holds

**THE INSTRUMENT FIXES THIS ROUND NEEDED.**  Two of them, both of the same
kind -- do not assume a layout:

1. **THE COND-WAIT LEDGER NOW SAYS WHOSE CODE THE WAITER IS IN.**  It
   recorded the address the wait returned to and printed it as a bare
   number; the port already knows how to say which guest image an address
   belongs to (`loaderLocateAddress`, the same helper the crash dump uses
   for the pc).
2. **THE REAPER PRINTS THE ENGINE OBJECT'S RAW WORDS.**  The named chain
   it used (`engine[1]` -> `*f8` -> `vtable[0x38]` ->
   `table[0..3]`) **IS THE PORT'S SHIM'S LAYOUT**.  With the guest's own
   library the object is laid out differently, so those names were a claim
   about the layout and not a measurement of the object.  **=> THE
   "ALL-ZERO ENGINE" READING WAS EXACTLY THAT KIND OF CLAIM**, and the raw
   words are the measurement.

**=> => => => => MEASURED (round `rr3-p1attr1`, the guest's own FMOD again).**

    the waiter:      libc++_shared.so+0x77a30
    the engine object, raw words:
                     00000000,00000000,00000000,00000000,00000000,00000000,00000000,00000000
    the last ledger line:
      phase=cond-wait-ledger ordinal=1000 target=0000000000000003 obj=0x210fc30940 known=1 waited_ms=1000 waits=4 signals=1 deficit_at_entry=3 epoch=1 wait_caller=0x2109036a30 wait_caller_at=libc++_shared.so+0x77a30 budget_ms=120000 outcome=still-waiting
    the last reaper line:
      phase=reaper-asset-singleton ordinal=383000000000 target=000000003b9aca00 waited_ns=383000000000 slice_ns=1000000000 boot_ms=185486457 asset=2108e32e98/0/NULL-FIRST-WORD eng=2108e1e688 f8=0 vt=0 table=0 t0=00000000 t1=00000000 t2=00000000 t3=00000000 engraw=00000000,00000000,00000000,00000000,00000000,00000000,00000000,00000000 rawwords=8
    frames ?      guest log 547365 B / 3134 lines

**=> => => => => => AND THE BASELINE FOR THE ATTRIBUTION IS THE PORT'S OWN
BIAS, WHICH THE LOG ITSELF CONFIRMS.**  The reaper refuses to print any
value unless `bias + addend == read` holds (it says so: "coordinate
system unverified, no other value reported"), and this round printed
values -- **=> the bias used to place the addresses is the port's own**.
### 9.54 The relocation theory is dead, and the guest dies EARLIER than the audio path

**THE HYPOTHESIS THIS SECTION KILLS.**  The R1 hypothesis was: "the port
never applies libfmodex.so's OWN .rela.dyn, so the library's global vtable
pointer stays 0 and the guest's FMOD_System_Create dereferences a null
vtable".  **=> THAT IS FALSE, AND IT WAS FALSE BECAUSE IT WAS BASED ON A
DEAD CALL PATH.**

- `applyTable()` -- the function the hypothesis named -- is called at
  multi_dso_linker.cpp:2528/2530/2533/2535, and those calls live in
  `crossLinkElfPair()`, WHICH HAS NO CALLER ANYWHERE IN THE REPO.  It is
  dead code, and `gPrimaryImage`/`gDependencyImage` are never filled in
  the live path.
- THE LIVE PATH IS THE FOUR-IMAGE ONE.  `main.cpp:1027-1032` builds
  `loaderPaths[]` = {libRealRacing3.so, libNimble.so, libfmodex.so,
  libc++_shared.so} and `loadLinkElfSet()` (multi_dso_linker.cpp:2559)
  loads them.  The per-image loop at multi_dso_linker.cpp:2639-2651 calls
  `applyLoaderTable(&image, image.relaAddress, image.relaSize, ...)` and
  the jumpRel twin **FOR EVERY IMAGE, libfmodex.so INCLUDED**.
- AND THE CONSTRUCTORS ARE CALLED, NOT COUNTED.
  `initializeGuestDependencies()` (multi_dso_linker.cpp:2801) EXECUTES each
  dependency image's init_array entry at multi_dso_linker.cpp:2886 and
  counts it at 2887.  libfmodex.so is not the main image, so its two
  entries (0x215FC, 0x216B8) are executed.
- `elf_preflight.cpp`'s `processRelocations()` (852) operates on a
  THROWAWAY HEAP COPY (allocated at 353, freed at 864); it never touches the
  runtime image.  It is a validator, not the relocation pass.
- **AND "images=4 dependency_ctors=3 main_ctors=181" IS A PLAN COUNT, NOT
  PROOF OF EXECUTION** (it comes from `captureGuestStartupPlan()`,
  multi_dso_linker.cpp:2770-2795).  The execution counters are
  `constructorsCalled` against `constructorsPlanned` (2887 / 2830).

**MEASURED, IN THE ROUND THAT HAD THE REAL LIBRARY IN IT** (round
`rr3-p1attr1`, guest-view.log):

    phase=loader-diag: missRel=0 needMiss=0 wxSeg=0 tlsSeg=0 permEnf=1 ready=1
    phase=loader-diag ordinal=0 ... pac-census image=2 name=romfs:/libfmodex.so soname=libfmodex.so bytes=1609728
    phase=auto-boot: extData=1 fsTest=1fff loader=1 plan=1

=> No missing relocations, no missing needed symbols, the loader's
activation gate PASSED, and libfmodex.so was mapped as image 2.  **THE
RELOCATION PATH WAS NEVER THE PROBLEM.**

**AND THE LEVER'S MECHANISM IS SOUND.**  `fmod=real` is read inside
`resolveHostSymbol()` (symbol_resolver.cpp:2074): the port answers NOTHING
for a guest FMOD symbol, so the primary image's FMOD relocation falls
through to `findExportInLoaderScope()` (multi_dso_linker.cpp:1674) and binds
to libfmodex.so's OWN export.  That is what "all or nothing" means here.

**=> => => AND THE GUEST ACTUALLY DIES EARLIER THAN THE AUDIO PATH.**  The
engine chain the reaper walks starts at a GOT SLOT IN THE GUEST IMAGE
(`kEngineSingletonElfVa`), so it is the GAME's engine object -- not the
port's, and not FMOD's System object.  The two cells, same instrument,
same round shape:

    the shim cell (rr3-p1base):
      asset=210923ee98/211415b2c0/PRESENT eng=210922a688 f8=1c00000000 ...
    the real cell (rr3-p1attr1):
      asset=2108e32e98/0/NULL-FIRST-WORD eng=2108e1e688 f8=0 vt=0 table=0
      engraw=00000000,00000000,00000000,00000000,00000000,00000000,00000000,00000000 rawwords=8

=> In the shim cell the guest's engine object was written (engine+8 changes
every second: 0x1a00000000, 0x1c00000000) and the guest's asset singleton
has its first word PRESENT.  In the real cell the engine object is EIGHT
ZERO WORDS and the asset singleton's first word is still NULL.  **=> WITH
THE GUEST'S OWN FMOD THE GAME NEVER FINISHED ITS OWN ENGINE AND ASSET
INITIALISATION.**  It stopped BEFORE the audio path, not inside it.

**AND THE README WAS WRONG ABOUT THE AUDIO.**  It claimed "music and sound:
yes".  The measurement in the very same round says `pcm_enq=0
pcm_bytes=0`: the port hands the hardware no PCM at all.  The README rows
(in both languages) are corrected, and they carry the census line the
numbers come from.

### 9.55 The guest SPINS, it does not hang, and the port's own source already said so

**THE MEASUREMENT THAT CHANGES THE SHAPE OF R1.**  In the round with the
guest's own FMOD, the Eden log holds:

    Unmapped Read64 @ 0x0000000000000008     516,305
    Unmapped Read32 @ 0x00000000000001C0     516,305
    ExceptionRaised                                0

and the SAME log in the shim round (rr3-p1base) holds ZERO of them.  And
the log says why there is no exception at all:

    -- Cpu.cpuopt_ignore_memory_aborts: true

=> **THE GUEST IS NOT HANGING AND NOT CRASHING.  IT IS SPINNING** on a
null pointer: it reads offset 0x8 of something that is 0, and offset 0x1C0
of something that is 0, half a million times, inside the game's own view
callback.  "The guest waited on a condition variable" was the port's
cond-wait ledger noticing that the guest's main thread had nothing to do
while another thread spun.  **THE WAIT WAS A SYMPTOM OF THE SPIN.**

**AND THE PORT'S OWN SOURCE ALREADY DOCUMENTED THIS SHAPE**, in the
comment at multi_dso_linker.cpp:1587-1592: the real libfmodex walks a DSP
node list whose head this environment never initialises, the guest spins
on the null head alternating Read64@+0x8 / Read32@+0x1C0 about 516,000
times per run, and the same comment records that when the FMOD relocations
resolved to the real libfmodex (Provider::Cross) "missRel was 0 -- the
symbols resolved, just not to us".

=> **R1 IS NOT A RELOCATION PROBLEM, AND NOT A LOADER PROBLEM.**  It is a
problem inside the guest's own FMOD: **the DSP node list is never seeded.**
The port's loader did its job; the guest's library still wants an
initialisation this environment does not provide.

**THREE FACTS THE STATIC PASS CORRECTED.**
1. The constructor at 0x4c068 writes up to offset 38592 -- the object is at
   least 38608 bytes, and the allocation is 0xa700 = 42752.  The "1972
   bytes" figure earlier in this file was read off the FIRST field the
   constructor touched, not the last.
2. The GOT slot 0x139a80 holds the ADDRESS of the .data global 0x13ac08,
   whose value is the .bss address 0x146d18.  The vtable itself is at
   0x135850 in .data.rel.ro, and that is what the constructor writes to
   [obj+0].  "The global vtable pointer" was a label for a chain of THREE
   indirections, not one.
3. .init_array's bytes on disk are ZERO.  The two entries 0x215FC and
   0x216B8 come from RELATIVE relocations, not from the file.

**AND A NEW HAZARD, WHICH MAY BE THE ONE THAT DECIDES R1.**  300 ABS64 and
26 GLOB_DAT relocations in libfmodex.so bind to a **STATICALLY LINKED
libc++abi** (__cxa_pure_virtual, __gxx_personality_v0, the typeinfo and
the vtables), while the port also loads the APK's own libc++_shared.so for
the guest.  **TWO C++ ABIs IN ONE PROCESS.**  That is a shape that can
produce exactly this kind of silent failure: an exception thrown by one
runtime and caught by the other, or a vtable built by the wrong runtime.
It is the first candidate that explains "the DSP list head is never
seeded" from the INSIDE of the library.

**AND THE INSTRUMENT HAD A HOLE, WHICH IS NOW CLOSED.**  The census never
printed the lever's state (the round's summary said `msFmodReal = none`)
and it never printed the relocation census, so a round could not PROVE
that the switch was on, nor that the relocations were applied -- only that
the behaviour differed.  The loader prints both now, at boot, next to the
line that already reported the activation gate:

    loader-diag: missRel=... ready=... rel=... int=... host=... cross=... weak=... patched=... verified=...
    fmod-bind: lever=real|shim|no-config-file state=... cross=... host=... missing=... names=...

The contract test grew two mutants with them (the lever state not printed,
the relocation census not printed), so a future edit cannot quietly remove
either line.

**AND THE TEST WAS PINNING A PLACE INSTEAD OF A FACT.**  It asserted that
the file reading lived in one particular function body, so moving that
reading into a helper broke the test without changing any behaviour.
**=> A TEST THAT PINS A PLACE INSTEAD OF A FACT IS THE SAME CLASS OF
DEFECT AS AN INSTRUMENT THAT READS A LAYOUT INSTEAD OF A MEMORY.**  The
test now checks the property (the config file is read, the key is looked
for, the predicate asks the state that was just read) and not the
address.
### 9.56 The instrument wrote to the WRONG FILE, and the round read another one

**WHAT THE NEW INSTRUMENT DID ON ITS FIRST TWO ROUNDS: NOTHING VISIBLE.**
The rounds `rr3-census1` and `rr3-census2` were run to verify the two new
lines -- the loader's relocation census and the FMOD lever's state -- and
NEITHER WAS IN THE ROUND'S LOG.  The round was not short of evidence about
why, and the evidence pointed the wrong way twice:

- the source had the lines, and there is exactly ONE "missRel=" in the
  file;
- the deployed NRO carried the new strings ("fmod-bind", "rel=%llu
  int=%llu", "no-config-file" are all IN the binary that ran);
- the lines before them were in the log (rebase, cache-flush-done,
  perm-enforce-done, initDeps-completing) and the lines after them were in
  the log;
- only the two lines that came LAST were missing, which is what a lost
  buffer looks like.

**SO A FLUSH WAS ADDED** (the port's own convention says the loader flushes
after each of its lines, because a crash takes the buffer with it), and the
lines were STILL missing.  The flush was right and it stays; it was not the
cause.

**THE CAUSE: THE LINES WENT TO A SECOND LOG FILE.**  The port has ONE log:
`sdmc:/switch/rr3-native-rehost.guest-view.log` (the dotted name), and
that is the file the round archives.  The patch introduced FOUR uses of
`sdmc:/switch/rr3-native-rehost/guest-view.log` -- with a SLASH -- which
is a DIFFERENT FILE on the card.  The committed loader had 60 uses of the
dotted path and ZERO of the slashed one; after the patch it had 4, and all
four were the new ones.

**AND THE LINE WAS THERE ALL ALONG, IN THE OTHER FILE, WITH THE RIGHT
NUMBERS:**

    phase=loader-diag: missRel=0 needMiss=0 wxSeg=0 tlsSeg=0 permEnf=1 ready=1
      rel=145752 int=3026 host=731 cross=8899 weak=37 patched=158445
      verified=158445

=> 145,752 RELATIVE relocations applied, 3,026 internal, 731 host-provided,
8,899 cross-image, 37 weak-zero, **158,445 patched and 158,445 verified**,
and **missRel=0**.  Every write was read back and checked, and no symbol
was left unresolved.  **THE RELOCATION PATH WAS NEVER THE PROBLEM, AND NOW
THE LOG SAYS SO IN EVERY ROUND.**

**=> THREE SINKS, NOT ONE.**

    "the instrument wrote"   -> the function was called
    "the line was on the card" -> it is in SOME file on the card
    "the round read it"      -> it is in the file the round archives

The first two were true and the third was false, for two whole rounds.
**=> A NEW DIAGNOSTIC IS NOT DONE UNTIL A ROUND HAS READ IT OUT OF THE
ARCHIVE**, and the cheapest way to keep that true is to assert the PATH in
the contract test: the port has one log file, and a second path is a file
nobody reads.  The test now says so, and a mutant that puts the loader
back on the second path has to fail.

**AND THE OTHER HALF OF THE ANSWER WAS ALREADY IN THE LOG.**  The census
that the missing lines were meant to print is not needed to say that these
rounds behaved like the earlier ones: the same guest spin (516,305 reads of
a null pointer, zero exceptions) and the same all-zero engine object
(engraw=00000000,...,rawwords=8).

**AND THE VERIFIED ROUND SAYS IT IN THE ARCHIVE.**  With the path corrected,
the round `rr3-census3` produced, in the file the round archives:

    phase=loader-diag: missRel=0 needMiss=0 wxSeg=0 tlsSeg=0 permEnf=1
      ready=1 rel=145752 int=3026 host=731 cross=8899 weak=37
      patched=158445 verified=158445
    phase=fmod-bind: lever=real state=2 cross=52 host=0 missing=0
      uniqueCross=247 uniqueHost=519 names=_ZN4FMOD5Sound11getUserDataEPPv,...

=> THE LEVER WAS ON AND WAS READ (`lever=real state=2`), ALL 52 OF THE
GUEST'S FMOD SYMBOLS BOUND TO libfmodex.so'S OWN EXPORTS (`cross=52`,
`host=0`, `missing=0`), AND EVERY RELOCATION WRITE WAS READ BACK AND
VERIFIED (158,445 of 158,445).  **THE R1 MECHANISM IS NOW MEASURED, NOT
INFERRED.**
### 9.57 The published package carries the guest runtime, and the docs now say so

**THE CLAIM WAS FALSE, AND IT WAS FALSE ABOUT THE ARTIFACT THAT WAS
PUBLISHED.**  NOTICE.md said "The published package is built with
`-CleanLoader`, so its RomFS holds only what this project owns", and both
READMEs said the package carries no game content and that the release is
the 6.5 MiB clean build.  The measured release says otherwise:

    the NSP that was DOWNLOADED BACK AND RE-VERIFIED (v0.22.14):
      NSP            50,535,128 bytes
      its RomFS      35 files, 44,948,780 bytes
      romfs/libRealRacing3.so   33,110,472   byte-identical to the APK's
      romfs/libfmodex.so         1,274,928   byte-identical to the APK's
      romfs/libc++_shared.so     1,014,704
      romfs/libNimble.so              5,824
      romfs/original/*             5,785,627   the .depot text
      romfs/ui/*                  3,150,232   the interface faces

**AND IT IS NOT AN ACCIDENT: THE PACKAGING SCRIPT REQUIRES IT.**
`tools/Pack-NativeSwitchNsp.ps1` refuses to pack without
`romfs/libRealRacing3.so` (it throws "the RomFS tree carries no guest main
binary"), because the port has exactly one source for the guest's C++
runtime and an NSP without it does not start.  **AN NSP THAT IS BOTH CLEAN
AND BOOTABLE DOES NOT EXIST**, so "the release is the clean build" could
never have been true of the NSP.

**WHAT NO RELEASE CARRIES IS THE GAME'S DATA.**  The seven volumes are not
in any release; the port mounts the user's own volumes (or the loose
`.depot/` tree).  That part of the claim was true, and it is now stated as
what it is.

**THE DOCS NOW SAY WHAT THE ARTIFACTS ARE**: NOTICE.md's Game data section,
both READMEs' install / build / licence sections, and the hardware guide's
0.4 and 1.0.  The NSP and the app zip carry the guest runtime, the faces
and the `.depot` text; the clean `-CleanLoader` build still exists and
produces the 6.5 MiB NRO variant; **neither carries the game data**.

**=> A DOC CLAIM ABOUT AN ARTIFACT IS A CLAIM ABOUT A MEASUREMENT.**  The
numbers above came from the release that was downloaded back and checked
file by file; the sentence they contradicted came from an intention.
**THE INTENTION WAS NEVER THE MEASUREMENT.**
### 9.58 The port is silent because FOUR links are broken, and the guest's own audio callback is one of them

**THIS IS THE AUDIO CHAIN, END TO END, AS MEASURED.**  The guest's audio
reaches the hardware through five hops, and the port breaks four of them:

    game -> FMOD API (intercepted)      OK      the 52 symbols are answered
         -> the file is decoded          BROKEN  the shim keeps the NAME and
                                               never opens the file
         -> the voices are mixed         BROKEN  update() has no mixer
         -> the guest's DSP read cb      BROKEN  the description was thrown
                                               away, so the callback is
                                               never found, let alone called
         -> AudioTrack.write             BROKEN  the stub drops the bytes and
                                               returns 0
         -> the OpenSL device            OK      but it never receives anything

**THE MEASURED FACTS BEHIND EACH HOP.**

1. **THE AUDIO IS MP3.**  The game's own files are on the card as
   `.depot/audio/music/*.mp3` (the engine sounds are the decompressed
   `.depot` files).  The guest hands FMOD a PATH: the shim's createSound
   stores `name` and opens nothing.
2. **THE GUEST'S DSP IS THE MIX OUTPUT, AND IT IS NOT "decklink".**  The
   only createDSP call site in the game is 0xc05cd4, and the description it
   builds is named "decklink" -- which is FMOD's Blackmagic capture plugin
   name, reused here as the game's output unit.  Its `read` callback
   (description offset 0x40, the game's function at 0xc059dc) is the real
   audio callback: it copies the MIXED float samples out of `inbuffer`,
   converts them to int16 (x32767) into its own ring buffer at
   userdata+0x10, and every 1921 samples calls the game's own callback
   (userdata+0x1E10) to push them at the OS.
3. **SO THE PORT'S MIXER HAS AN ADDRESSEE: THE GUEST.**  The guest's read
   callback expects the mixer to hand it float samples; it does not decode
   anything itself.  **=> THE PORT MUST DECODE THE MP3 AND MIX IT, AND THEN
   CALL THE GUEST'S OWN CALLBACK WITH THE RESULT.**  That is why the
   port's shim can produce sound WITHOUT re-implementing the game's audio
   layer: the game's own layer is right there, behind one callback.
4. **THE AUDIOTRACK STUB DROPS THE BYTES.**  `audio_write` returns 0 and
   discards the array.  Even with a perfect mixer, the guest's samples would
   end there.  The device already has the counters that would show it
   (`pcm_enq` / `pcm_bytes` in the census), so the fix is to forward.

**AND THE ABI WAS WRONG, WHICH IS WHY LINK 3 COULD NOT BE FIXED YET.**  The
port's `FMOD_DSP_DESCRIPTION` was `pluginsdk_version` plus a `const char*
name` -- a different FMOD generation's layout.  The guest's libfmodex.so is
FMOD Ex 4.x, and the guest fills the struct itself:

    offset  field           the guest's evidence
    0x00    name[32]        strncpy(desc, "decklink", 32)  @0xc05c6c
    0x20    version         8-byte store                   @0xc05ccc
    0x24    channels        8-byte store                   @0xc05ccc
    0x28    create          stp x9, x10                    @0xc05c8c
    0x30    release         stp x9, x10                    @0xc05c8c
    0x38    reset           str x8                         @0xc05cb0
    0x40    read            stp x9, xzr                    @0xc05ca8
    0x48    setposition     stp x9, xzr                    @0xc05ca8
    0x50    numparameters   str wzr                        @0xc05cac
    0x58    paramdesc       str q0                         @0xc05c84
    0x60    setparameter    str q0                         @0xc05c84
    0x68    getparameter    str q0                         @0xc05c88
    0x70    config          str q0                         @0xc05c88
    0x78    configwidth     stp xzr, x8                    @0xc05cd0
    0x7C    configheight    stp xzr, x8                    @0xc05cd0
    0x80    userdata        stp xzr, x8                    @0xc05cd0

136 bytes, the name INLINE.  The real libfmodex.so agrees: it copies the
description out of exactly these offsets into a 136-byte internal struct
(0x4f3e0-0x4f44c) and strcpy's the name out of offset 0 (0xb1128).

**=> WITH THE OLD DEFINITION THE PORT COULD NOT EVEN READ THE GUEST'S
DESCRIPTION, LET ALONE CALL THE CALLBACK IN IT.**  The struct is now
correct, the description is kept, and getUserData answers with the
description's userdata (which is how the guest's read callback finds its
own state).

**THE NEXT TWO STEPS ARE THEREFORE SPECIFIED, NOT GUESSED:**

1. **THE DECODER.**  The port needs an MP3 decoder for the game's files
   (a single-header decoder is the obvious shape).  The shim's createSound
   already has the path; it has to open it and decode it.
2. **THE MIXER.**  update() has to mix the playing voices into a float
   buffer of the software format (48000 Hz, PCM16, 2 channels, 1024
   samples) and call the guest's read callback with it.  The device's new
   host-side door (`fmodAudioStubEnqueuePcmInterleaved`) takes the same
   bytes the guest's own push would deliver, so the census's `pcm_enq` /
   `pcm_bytes` become the acceptance signal: **they go above zero when
   sound is actually flowing.**

### 9.59 THE PORT'S FMOD CONSTANTS WERE A GENERATION OFF, AND THE OPENSTATE GATE WAS CLOSED

**MEASURED 2026-11-17 (Eden, the `abi-fix1` round).**

#### 9.59.1 The R1 lever is the regression, and the previous root cause was wrong

The previous round concluded that "FMOD_System_Create returns NULL".  That was
**refuted by measurement**: the pass-through observer installed on
`FMOD_System_Create` was never entered, so **the guest never calls it**.  The
guest's only 51 other FMOD imports bound to the guest's own libfmodex.so
(`fmod-bind: lever=real state=2 cross=51 host=1 missing=0`), and the guest
then hung.

The A/B that separates "the lever" from "the guest state" is now closed:

| round | NRO | lever | main menu | census frames | sounds/stream/channels |
|---|---|---|---|---|---|
| `p1base` | D9FBC5236846 | shim | 15 | (reached the frame loop) | 200/1/625 |
| `p1real` | **D9FBC5236846 (same)** | **real** | 0 | 0 | 0/0/0 |
| `levershim-current` | 0D9ED17433C2 | shim | 15 | 1720 | 117/1/30 |
| `fmodreal-obs` | 0D9ED17433C2 | **real** | 0 | 0 | 0/0/0 |

`p1base` and `p1real` ran **the same binary**; only the lever and the guest
state differed, and the same binary with the shim lever reaches the menu.  So
**`fmod=real` is what breaks the guest**, not the state.

#### 9.59.2 What actually entered libfmodex

libfmodex.so has **two** init_array entries and the port calls them from the
rebase path (`phase=rebase: img=2 ... init0=<base>+0x215fc ctors=2
ctor0ok=1`).  `0x215fc` constructs a global, System-shaped object whose
first word is the vtable at file vaddr `0x135850` (`.data.rel.ro`, no RTTI
in this build) and whose sub-object at `+0x38` carries `1.0f / 44100.0f /
128` and `{1.0f, 10000.0f, 360.0f, 360.0f}` - a mixer/output description.
**The crash is that object being CONSTRUCTED AT VIRTUAL ADDRESS 0**, with its
memory-pool pointer (`+0x50`) left NULL, followed by the endless
`Read64@0x8` / `Read32@0x1C0` alternation (516,305 each).

**The rebase path is NOT the differentiator**: the shim round has the same
`init0`, the same `ctors=2` and the same `ctor0ok=1`.  So the difference
is the **symbol binding**, not the constructor.

#### 9.59.3 The guest's FMOD is NOT modern FMOD 5, and the port was written against modern FMOD 5

The oracle is the guest's own binary.  Every constant below is proven by a
guest instruction:

| what | the guest | the port had | consequence |
|---|---|---|---|
| `FMOD_OPENSTATE_READY` | **0** (`0xc0568c cbz w8, 0xc056d4` takes the branch that calls playSound) | **3** | **the guest never took the play branch => NOT ONE SOUND WAS EVER PLAYED** |
| `FMOD_SPEAKERMODE_STEREO` | **2** (`0xc05d6c mov w1,#2` with 2 output channels) | 3 | stereo recorded as mono |
| `FMOD_DSP_TYPE` | 5,6,7,8,10,11,18 = HIGHPASS,ECHO,FLANGE,DISTORTION,LIMITER,PARAMEQ,SFXREVERB (`0xc06a20`..`0xc06bb8`) | 5 of the 7 wrong (the port's list had an extra FADER at 7) | the wrong DSP unit |
| `FMOD_CREATESOUNDEXINFO` | **216 bytes**, numchannels +0x0c, defaultfrequency +0x10, format +0x14, decodebufferlength +0x18, PCM callback +0x38 (`0xc075dc`) | 16 bytes, decodebufferlength at +0x0c | the port read the WRONG FIELDS, silently |
| `getLength` type | **1 and 2** (`0xc07d48`, `0xc08730`, `0xc08aa0`) | 0 only | the guest always got length 0 |
| `getPosition` type | **1** (`0xc07d38`, `0xc08ac8`) | 0 only | the guest always got position 0 |
| software format | the guest **asserts rate == 48000 AND format == 2** (`0xc090f4 mov w10,#0xbb80`, `0xc09100 ccmp w8,#2`) and returns 25 otherwise | the port copied the guest's REQUEST into the state | a request the port cannot honour published a format the guest then rejects |

**The port's own self-test compared the shim against the PORT'S OWN constants**,
so it reported `fmst=0xfff` - every check passed - while the guest heard
nothing.  That is the "the instrument answers the ledger, not the reality"
shape, in a new place.

#### 9.59.4 The fix, and what the round measured

The enums are re-based to the guest's generation, the exinfo struct is the
guest's 216-byte layout (with a `static_assert` on the size), the length and
position types are the guest's, and the software format is the DEVICE's
(48000 / PCM16 / 2ch) instead of whatever the guest asked for.

The measurement is now in the census, where a round reads it:

```
osq=2 osr=2 rrate=24000
```

* `osq=2` - the guest asked the shim about a sound's state twice.
* `osr=2` - **both were answered READY (0)**, so both took the play branch.
  **The old build had no such counter, so "0 back then" is DERIVED, not
  read**: the guest's branch is taken only for 0 (`0xc0568c`) and the old
  shim answered 3, so the gate could not have been passed.  The measured
  fact is the 2.
* `rrate=24000` - **the guest asks the mixer for 24000 Hz**, and the guest's
  own check demands 48000.  The old code took the request; the new code keeps
  the device's format.  This was a second, independent silent killer, and it
  is now measured instead of assumed.

Contract: `native-switch/tests/test_fmod_guest_abi_contract.py` (reads the
code with comments and strings masked, computes the struct offsets itself,
and pins the numbers the guest proves).  Mutation matrix:
`.build/mutation-test-fmod-guest-abi.py`, **8 of 8 mutants caught**.

#### 9.59.5 What is still missing, stated exactly

The gate is open and the guest starts sounds (`ch` went 30 -> 32, `str`
1 -> 2).  **But the port still delivers `pcm_enq=0 pcm_bytes=0`**, because:

1. the shim has **no mixer** and produces no PCM, and
2. the port has **no audio output backend at all** - there is no `audout`,
   no `audren`, no `nn::audio` anywhere in `native-switch/`.

The libnx 4.12.0 ground truth for the missing backend is now taken:
`audoutInitialize()` / `audoutOpenAudioOut(nameIn, nameOut, rateIn, chIn,
&rateOut, &chOut, &format, &state)` / `audoutStartAudioOut()` /
`audoutAppendAudioOutBuffer()` / `audoutGetReleasedAudioOutBuffer()` /
`audoutGetAudioOutPlayedSampleCount()`, with `audoutGetSampleRate()` =
48000, `audoutGetChannelCount()` = 2, `audoutGetPcmFormat()` = Int16.
The sample buffer must be **0x1000-aligned**; there are **no buffer tags**, so
released buffers must be matched by pointer identity; `audren` in this
libnx is the old raw node-graph API, so **audout is the right primitive**;
and Eden's binary does implement the audout service (`IAudioOut`,
`OpenAudioOut`, `AcquireAudioOutBufferAvailableEvent`), although whether it
produces AUDIBLE output is unverified.

**The two remaining links are therefore specified, not guessed:**
the **mixer** (which the guest's `pcmreadcallback` at exinfo+0x38 and the
`OPENUSER` mode 0x490 path feed) and the **audout sink**.  Until both exist,
the honest release statement stays: **the port plays no sound yet.**

#### 9.59.6 The library's own oracle (libfmodex.so, read directly)

The port's constants can be checked against the library the guest ships, and
that check has now been done:

* **The library is FMOD Ex 4.x**, and it says so: the version format string
  at rodata `0x11cdac` is `FMODEx/%x.%02x.%02x` (no `FMODEx2`, no
  `FMOD_Studio_*` at all), and the rendered version is **FMODEx/4.44.65**.
  The integer API (`FMOD::System::getVersion`, `0xaaf84`) returns
  `0x00044665`, whose minor (70) differs from the string's (68) - a real
  inconsistency inside the library, reported as found and not reconciled.
* **Its Android output backend is OpenSL ES**: rodata carries
  `FMOD OpenSL ES Output` and `../android/src/fmod_output_opensl.cpp`.
  That is the same door the port's own `fmod_audio_stub.cpp` implements, so
  the port's device is the right shape for the real library too.
* **The 136-byte DSP description is CONFIRMED from the library side**, not
  only from the guest: `0x3b960` does `add x23, x22, #0x88` +
  `stp x23, x23, [x22, #0x88]`, the classic self-pointer idiom where
  `release`/`reset` point at the DSP_STATE that follows the descriptor,
  and the DSP table walk uses an item size of `0x88`.
* **The public openstate has SEVEN values, 0..6.**  The public value is the
  RAW internal field (offset `0x5c`) with **no mapping table**, and a call
  site compares an openstate against `6`.  Together with the guest's proof
  that READY is 0, the only consistent shape is seven members with READY at
  the front, which is what the port now defines (the middle names keep
  FMOD's own relative order; only READY == 0 and the existence of 6 are
  measured, and the port only ever REPORTS READY).

The contract test now pins that shape as well: seven distinct values 0..6
with READY at 0, and the mutation matrix grew to **9 mutants, 9 caught**.
