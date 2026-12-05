# RR3 Native Rehost — 实机（Nintendo Switch）测试包

《真实赛车 3》安卓客机 → Nintendo Switch 原生移植（libnx + Mesa / nouveau / NVN）。

**这个包是自包含的**：应用、控制脚本、7 个数据卷、端口的实机配置
`sdmc:/switch/rr3-gfx.conf`，全都在里面，不需要再去别的卡上找。

> **这一版的关键变化：卡上从 10 546 个文件 / 11.21 GiB 变成 186 个文件 / 9.58 GiB。**
>
> 上一版把整棵散落素材树 `.depot`（9 873 个文件）原样拷上卡。实测证明那是**死重量**：
> 七个数据卷先被查（46 574 个文件），卡上那份松散副本只是兜底。
>
> 这一版只装客机**真的要过**的那些文件（`.depot` 157 + `cache` 41 + `doc` 18），
> 并且给一个 `-Profile mini` 档：再省 2.92 GiB。详见 §1.3。

---

## 0. 这一版修的实机崩溃（**如果你之前是「黑屏 + 10 秒后报错关闭」，看这里**）

### 0.1 现象与根因

实机黑屏约 10 秒，然后系统弹「由于发生错误，软件已关闭」。
实机自己的日志说清楚了死在哪：

* 实机日志 **292,710 字节 / 1,175 行**；模拟器日志 39 MB，而它在 **t=10s 时是 295,222 字节**。
  ⇒ **实机死在和模拟器第 10 秒完全相同的位置**（差 0.8%）。
* 逐行对比：两边到 `phase=guest-frame-selftest verdict=SELFTEST_PASS` 完全一致——
  **那正是实机日志的最后一行**。模拟器的下一行是 `phase=gl-ctx-early`。
  ⇒ **实机一次 EGL 调用都没发生就死了。**

死因是端口那个**「无 surface 的早期 EGL 上下文」**（`eglMakeCurrent(display,
EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)`）。它在模拟器的软件 Mesa 上合法，
**在真机的 NVN 驱动上不合法** ⇒ 内核里 fault ⇒ 系统回收进程。

### 0.2 修法

那个上下文本来只是为了让客机提前采一次 `glGetString(GL_VERSION)`。
**端口本来就拦截了客机的 `glGetString`**，只是以前把它转发给驱动。
现在：**没有当前上下文时由宿主直接作答**，字符串和 Mesa 报的完全一样
（`OpenGL ES 3.2 Mesa 20.1.0-rc3`），于是

* 客机解析出的版本号和以前一模一样（major=3，GL 断言守卫 `major < 3` 不会静默失败），
* **端口在客机自己的「带窗口」上下文之前，一个 EGL 调用都不做**。

⇒ `glctxearly` 的默认值改成 **0**（`glctxearly=1` 可以把旧行为调回来做 A/B）。
模拟器实测（归档 `20261102-172615-eden-rr3-q121-no-early-gl`）：

```
phase=gl-ctx-early ... disabled by conf
phase=view-egl-init-begin -> view-egl-init-ok -> view-egl-surface-ok
   -> view-egl-context-ok -> view-egl-current-ok
```

### 0.3 这一版还修好了「货币图标变成字母」

帧里（`20261102-154600-eden-rr3-q120`，`frames/frame-000300.png`）顶栏写的是

```
MS 500,000      RS 22,141,500      C 20,354
```

—— 那三个本该是**游戏的货币图标**。

**实测出来的真实机制**（2026-11-02，从客机自己的日志统计）：客机每轮会向端口
请求 `r3_symbols.ttf` **18 次**，而且**每一次都是单个字符**的绘制。那 18 个字符
不是字母，是**游戏的图标美术**：`U+0029` 是奖杯、`U+002C` 是一摞钞票、
`U+0111` 是游戏自己的 logo、`U+0056` 是减震器。

⇒ 端口以前把 `r3_symbols.ttf` 换成正文字体 `ConduitITCPro-Regular`，
于是**每一个图标都被查成了字母**：`U+00CB` 画成「带重音的 K」、`U+0111` 画成
「带横的 d」、`U+0056` 画成字母 `V`。
**而且同时小了 2.3～5.8 倍**——图标美术宽 1.00～6.22 em，被替换成的字母只有
0.21～0.52 em。⇒ 「缺少字符」和「图标大小不对」是**同一个 bug 的两面**。

⇒ 现在 `r3_symbols.ttf` **用它自己**（放进 NRO 的 romfs）。

**注意有两个同名文件，而且不是同一个字体**：

| 来源 | 大小 | 说明 |
|---|---|---|
| `rr3core:/files/.depot/r3_symbols.ttf` | **125,764 B** | 客机真正映射的那份 ✔ |
| `sdmc:/…/.depot/r3_symbols.ttf` | 72,468 B | 卡上的散落副本，**是另一个字体** ✘ |

两者在若干码位上的字形不一样。所以构建脚本**按大小校验**：只有 125,764 B 那份
才会进 romfs，72,468 B 那份会被拒绝并打印出来——不然错图标看起来就像 UI 坏了，
极难往文件上追。

顺带更正一个上一版写错、这次被实测推翻的结论：

* ❌ 旧结论：「客机用 `r3_symbols.ttf` 排整段英文，所以端口把文字画大了 2.048 倍
  （upem 2048 vs 1000）」。
* ✅ 实测：那 2.048 是 **upem 之比**，跟段落字号无关。客机的段落（tips 段
  `If you want to race in the real world…`）用的是
  `ConduitITCPro-Medium.otf`，**原样打开、一比一排版**；一轮 2,812 次正文绘制
  **没有任何一次被替换**。**正文字号本来就是对的。**
* 旧结论错在哪：那次的判读窗口只有 6 行日志，**越界读到了下一个请求**，
  把下一段的字体安到了上一段头上。

同时修掉的两个「仪器坏了」：

1. `glyph-face` 日志里的 `substituted=` 字段以前**恒为 1**（它比较的是客机的
   卡路径和 romfs 路径，而这两个永远不同）。现在按**文件名**比较，
   客机点名的字体就是 `substituted=0`。
2. 字体缓存 `kFaceSlots` 以前只有 **6** 个槽位，而客机要 14 个字体 + 中文兜底 +
   图标字体 = 16 个。**少一个槽位不会报错**：`openFace()` 返回 `nullptr`，
   文字被悄悄改用 Conduit 画——UI 安静地丢掉客机点名的那个字体。已改成 16。

### 0.4 打开图标字体以后客机卡死了：客机的 `sscanf` 没有界

这不是「图标字体不好」，是**它把一条老坑踩出来了**。

**实测过程**（同一套二进制、同一张卡，只改 `rr3-gfx.conf` 里一个键）：

| 轮次 | 配置 | 结果 |
|---|---|---|
| q123 | `iconfont=1`（开图标字体） | **卡死**：日志停在 1.62 MB，4 帧，120 秒没有新帧 |
| q123b | `iconfont=0`（旧行为） | 正常：3000 帧，20 万行日志，跑满 305 秒 |

⇒ 定位卡在哪：端口的采样器报 `pc_img=host-nro pc_off=0x5ea1c0`，把偏移拿
`nm` 解析到宿主 NRO 的符号表 ⇒ **`__svfscanf_r`**（newlib 的 `sscanf`），
两次采样都在里面。也就是说**客机线程卡在宿主 libc 的 `sscanf` 里**。

⇒ 端口的 `sscanf` 以前是 `RR3_BIND(sscanf)`，**直绑宿主 newlib**，读客机指针
**一点界都没有**。这和 q89 卡在 `_strtoul_l` 是同一个形状（那次已经给
`strtol/strtoul/strtod` 都加了有界副本，唯独漏了 `sscanf`）。

⇒ 加界之后，端口把**输入串和格式串**都按可读性检查拷出来（上限 512 字节），
宿主解析器只看得见副本。日志里 1005 条记录把现场留下来了：

```
phase=guest-scanf-bounded ... input=truncated in_len=512 fmt=ok fmt_len=16
   in_head=4646545F464F4E545F4249474E554D424552533C3139350D0A4646545F ...
   fmt_text=[%[A-Z0-9_],%d]
```

⇒ 那段输入是客机的**字体/着色器定义文件**（`#SEC:MAX_IMAGES:24`、
`FFT_FONT_BIGNUMBERS,195`…），格式是**扫描集** `%[A-Z0-9_]`。
`in_len=512` 说明**那 512 字节里没有 NUL** ⇒ 宿主 newlib 的扫描集在
**没有任何终止符**的内存上一路匹配，直到扫到堆尾——这就是那 120 秒。

⇒ 有界副本让扫描最多走 512 字节，而且**答案不变**：token 本身远短于窗口，
副本解析出的值和原来一致（和 `guest_strto` 的同一条原则：**加界不能改答案**）。

⇒ 另外加了一个 `iconfont=0/1` 开关（`rr3-gfx.conf`），默认 **1**，
需要对照旧行为时随时可以切回去。

### 0.4 你要做的

**装 NSP（推荐）**：从 [Release](https://github.com/ArakiW/rr3-switch/releases/latest) 下
`rr3-native-rehost.nsp`（v0.27.1 是 50,902,232 字节），用 NSP 安装器装上
（DBI / Tinfoil / Awoo / NSz，或 hbloader + sigpatches）。装完它就是一个「游戏」，从主菜单直接点开。

**不想装 NSP**：同一个 Release 里的 `rr3-switch-app-20261205-v0.27.1.zip`（NSP + NRO + `rr3.romfs` + 卡片脚本与示例配置），
解包，把 `switch\` 里的东西覆盖到卡根即可，再用 Homebrew Launcher 启动。
**不要删 `switch/rr3-gfx.conf`。**

- **`v0.27.1` 真机频率紧急修复**：彻底移除所有 `ApmCpuBoostMode_FastLoad` 调用并全程锁定 `ApmCpuBoostMode_Normal` 标准频率，根治重置存档后直入新手教学赛导致 CPU/内存强拉极限超频、GPU 锁死 `76.8 MHz` 的真机缺陷（超频由玩家通过 `sys-clk` 自主控制）。
- **`v0.27.0` Switch 封顶画质升级**：
  - **可选全 547 车 AI 超分高清车辆贴图包（`hd-vehicles-1.romfs` + `hd-vehicles-2.romfs`）**：将独立包内的两卷（分别 `1.83 GiB` / `1.67 GiB`，单卷均 `< 2 GiB`，原生兼容 FAT32/exFAT）复制到 `/switch/rr3-native-rehost/data/` 即可自动热挂载为 `rr3hd0:` / `rr3hd1:`，覆盖全部 547 辆车的 2K 车身涂装与赞助商文字、1K/2K DXT5 独立 Alpha 厂商车标、1K 轮毂与 2K 内饰（不改基础包、0 MD5 冲突；主菜单 `L + R + -` → `2:SWITCH` 底栏显示绿色 `HD CAR TEXTURE PACK: ACTIVE (rr3hd)` 即生效）。
  - **彻底修复客机 `CAR_LOD_MAPPING` 反转阈值缺陷 + 16x AF 下放默认档**：反汇编 `CarLodMapping::evaluate` 证实低阈值对应高画质（`0` = 全距离锁定 `A / Mip 0`）。默认 `Switch Ultra` 新增车库 A 档、对手高精 Mip 档并同步开放宿主层 `16x` 各向异性 + 三线性过滤；`ULTRA+ (EXP)` 封顶档将全部 10 张 `CAR_LOD_MAPPING_*` 表锁死 `A, 0`，自定义涂装 `4096` / 贴纸 `2048`、`MIPMAP_BIAS=-2.5`。
  - **实时 AMD FidelityFX CAS 对比度自适应锐化**：在 `2:SWITCH` 第 7 行新增 `SHARPEN (CAS)`（`OFF` / `LOW (CAS)` / `HIGH (CAS)`，默认 `LOW`，无需重启即刻生效，自动写入 `rr3-switch.conf` `cas_sharpen=`）。
  - **延续 `v0.26.0` 核心功能**：`2:SWITCH` 一键 `RESET SAVE`（自动备份至 `save/reset-backup/`）、`256 KiB` 线程栈防闪退、`PLAYER NAME` 软键盘改名与底座原生 `1080p`。

**包里已经有的**：客机运行时、界面字体、开机封面、`.depot` 文本（NSP 的 RomFS 实测 36 个文件 / 45,115,260 字节）。
**包里没有的**：**游戏数据**——那 7 个数据卷（单个均 `< 2 GiB`，兼容 FAT32/exFAT）要你自己准备（见 §1.0 与 §10.8）。
所以下面这些**只有用 NRO 变体（干净构建）时才需要**你自己放：
```
sdmc:/switch/rr3-native-rehost/
  libRealRacing3.so          ← 你的应用副本里的客机运行时
  libNimble.so                ← 同上
  libfmodex.so                ← 同上
  ui/                         ← 界面字体（Conduit / Eurostile / Helvetica / minion / myriad / r3_symbols）
  original/.depot/            ← 文本（text_en.txt / text_cn-Hans.txt / langs.utf8 / MenuTransitions.xml …）
```

程序会自己去这些地方找（找不到就诚实地报告"客机没起来"，不会挂死）。
具体哪些文件、从哪里取，见下面 §1 的说明。

**⚠️ 但请先删掉一个文件：`sdmc:/switch/rr3-census.conf`。**

这是 2026-11-09 那次真机冻死的直接诱因。它是模拟器调试时留下的残留，内容是
`census=off`，作用是关掉端口里最重的那套诊断仪表。它**不在发布包里**，所以装新包
不会覆盖它 ⇒ 它会一直留在卡上 ⇒ 真机上如果再冻死，日志里就什么都不会留下，
因为唯一能告诉你"卡在哪个条件变量"的那行输出被关掉了。

```
# 在电脑上（把 F: 换成你的卡）
del F:\switch\rr3-census.conf
```

顺带也建议清掉这些调试残留（一次真机测试留下的，不影响运行，但会一直涨）：

```
del F:\switch\rr3-native-rehost.crash-*.txt
del F:\switch\rr3-native-rehost.guest-view.log
del F:\switch\rr3-native-rehost.teardown-repair.log
```

**如果是新卡**：用下面的分卷整包。

### 0.5 19:45 那次真机崩溃，和它牵出来的两个老坑

**崩溃现场**（`rr3-native-rehost.crash-000001a77b06589b.txt`）：

```
far=0x28   esr=0x92000005   (data abort, translation fault, level 1)
pc=0x1837ed7370   ← 在客机镜像里
lr=0x87d40de54    ← 宿主：deliverServerTime
```

⇒ **客机解引用了 NULL+0x28**；宿主这边用 `addr2line` 解析 `lr` 落在
`cc_http_request.cpp` 的 `deliverServerTime` —— 也就是**把 `/time` 应答交给客机**的那一步。
客机自己的日志最后一行是 `phase=cc-probe … worker unreadable`：
**端口明知 worker 读不出来，还是把指针交给了客机。**

**坑一：端口的可读性判定把真机的客机堆判成了不可读。**

| | 真机 | Eden |
|---|---|---|
| 客机镜像 bias | 0x18361F3000 | 0x2106880000 |
| 客机 worker 对象 | 0x562EA7C4C0 | 0x2113D42280 |
| 距镜像上方 | **259 GiB** | 122 MB |

`guestReadable()` 原来只接受 `[bias − 4 GiB, bias + 4 GiB)` ⇒ 真机上**完全合法的客机对象**
被判成「不可读」。而宿主自己的地址在镜像**下方**（0x87e1147b0 / 0x6d20958940）、
客机堆在**上方** ⇒ 对称窗口分不开两者，**必须改成非对称**：
`[bias − 4 GiB, bias + 512 GiB)`。

**坑二：客机的 `sscanf` 没有长度界。** 端口把客机的 `sscanf` 直绑到宿主 newlib
（`RR3_BIND(sscanf)`），而客机把**字体/着色器定义文件**交给一个**扫描集**格式
`%[A-Z0-9_]`，那段内存**前 512 字节没有 NUL** ⇒ 扫描集一路匹配到堆尾。
这和 q89 卡在 `_strtoul_l` 是**同一个形状**，只是换了个函数。
现在输入串和格式串都先拷出来（可读性检查 + 上限），宿主解析器只看得见副本：
**答案不变，只是扫描有界**；而且日志行写在**解析之前**（挂在里面的那次调用必须先落日志）。

**另外**：7 处「把 `req->callback` 交给客机」的地方现在都先过 `guestWorkerAlive()`，
客机已经释放的 worker 不会再被交回去 —— 这种情况会记成 `cc-worker-dead`（不再崩）。

**这次还加了三样仪器**，前四次真机崩溃都是它们找出来的：
`boot-step`（开机步骤面包屑）、`elf-dry-step`（ELF 干加载面包屑）、
`sdmc:/switch/rr3-native-rehost.crash-early.txt`（早期崩溃的寄存器转储）。
详见 `docs/HANDOFF-2026-11-03.md`。

**这次的构建 `249c9f02…`**，模拟器实测 q132：306 秒 / 1560 帧 / 28 万行日志 / 0 崩溃，
`Server time returned` ×1、`cc-worker-dead` ×0、`glyph-tex-fail` ×0。

**你需要做的**：装新 NRO（[Release](https://github.com/ArakiW/rr3-switch/releases/tag/v0.22.7) 上的
`rr3-switch-app-20261109.zip`，45.4 MiB）→ 开机 →
回传 `guest-view.log`、`crash-early.txt`（如果有）、以及屏幕上看到什么。
**务必留下和 NRO 同一批的 `.elf`** —— 崩溃的 PC 只能在**完全相同的那次构建**上解析。

---

## 1. 装到卡上

### 1.0 先把游戏的内容放上去（发布包里没有这些）

**包里没有的是游戏数据**：那 7 个数据卷（贴图、赛道、车、音频）任何发布包里都没有，
要你自己用数据包做（§10.8）。客机运行时、界面字体和 `.depot` 文本则**随 NSP 一起发布**
（v0.26.0 NSP 的 RomFS 实测 36 个文件 / 45,115,260 字节，含开机封面）。

**如果你用的是 NRO 变体**（干净构建的 NRO，或者卡上没装 NSP），
下面这些要**你自己**从你自己的应用副本里取出来，放到卡的 `sdmc:/switch/rr3-native-rehost/` 旁边：
```
libRealRacing3.so        客机运行时（应用副本 lib/arm64-v8a/ 里）
libNimble.so              同上
libfmodex.so              同上
ui/                       界面字体（Conduit / Eurostile / Helvetica Neue / minion / myriad / r3_symbols）
original/.depot/          文本（text_en.txt / text_cn-Hans.txt / langs.utf8 / MenuTransitions.xml / Tracks/…）
```

程序会自己去这些位置找（内置资源优先，卡上回退），找不到就**诚实地报告客机没起来**，
不会挂死。

> 这些文件来自你自己的应用副本，端口不分发它们（见 [NOTICE.md](https://github.com/ArakiW/rr3-switch/blob/master/NOTICE.md)）。
> 如果你手上有**旧的完整包**（10.7 GiB 那个），它已经带着这些文件，解包即可。

### 1.1 方式 A：分卷 zip（推荐，脚本全自动）

下载**全部 4 个分卷** `rr3-switch-20261102.zip.001` … `.004`，加上
`Join-And-Extract.ps1`，放进**同一个文件夹**，然后：

```powershell
powershell -ExecutionPolicy Bypass -File Join-And-Extract.ps1 -Card F:
```

它会：把分卷拼成一个 zip → 解包到 `.\rr3-package` → 调用包里的 `Copy-To-SwitchCard.ps1`
→ 把整棵树装到 SD 卡。`F:` 换成你的卡。

> 分卷必须**一个不缺**。脚本会把找到的分卷按文件名排序拼接，少一个就会得到一个坏 zip。

### 1.2 方式 B：只更新应用（**45 MB，一个文件**）

如果卡上已经有数据卷，只想换应用和脚本（比如升到带手柄映射的这一版），
用 [Release](https://github.com/ArakiW/rr3-switch/releases/tag/v0.22.7) 上的
`rr3-switch-app-20261109.zip`：解包，把 `switch\` 里的东西覆盖到卡根即可。
**不要删 `switch/rr3-gfx.conf`**（见 §4）。

### 1.3 方式 C：小卡（空间不够）

```powershell
powershell -ExecutionPolicy Bypass -File Copy-To-SwitchCard.ps1 -Card F: -Profile mini
```

`mini` 档少装两个数据卷，**省 2.92 GiB**（9.56 → 6.64 GiB）：

| 不装的卷 | 大小 | 实测依据 | 代价 |
|---|---|---|---|
| `gui-hd.romfs` | 1.55 GiB | 被查 272 次（gui-sd 是 2 321 次），且**全部**是 2048×1536 那套 | 载入画面回退到 960×640 |
| `vehicles-modern.romfs` | 1.37 GiB | 被查 **0 次**（跑的是 2015 前的车） | 2021 年后的新车不可用 |

> **4 GB 的卡装不下全部游戏数据。** 最小的一组（core + gui-sd + tracks +
> vehicles-classic）已经是 4.87 GiB。要真正塞进 4 GB，得按「一条赛道 + 一辆车」
> 裁数据卷 —— 那是下一个工程，不是打包能解决的。

### 1.4 卡上会长什么样

```
<SD卡>/switch/
├── rr3-gfx.conf                 端口的实机配置（见 §4，**不要删**）
└── rr3-native-rehost/
    ├── rr3-native-rehost.nro     53.5 MB   应用
    ├── rr3.romfs                 44.8 MB   内嵌 RomFS
    ├── rr3-touch.txt                       48 跳触屏脚本
    ├── rr3-drive.txt                       转向控制器配置
    ├── rr3-pad.txt / rr3-action.txt
    ├── rr3-screen.txt                      屏幕尺寸（默认 1280×720）
    ├── rr3-settings.txt                    含 AA_LEVEL = 4（抗锯齿开）
    ├── rr3-ui.txt / rr3-open.txt
    ├── rr3-gamepad.txt                     **手柄映射 + 谁在开车（见 §10）**
    ├── data/                               7 个 *.romfs 数据卷 + manifest
    ├── .depot/  cache/  doc/              只放实测被读到的那些文件
    └── proc/ save/
```

启动器标题栏显示的就是 `switch\rr3-native-rehost` 这个路径。

> **包里还附了一个 `optional/card-depot-full.zip`**：完整的散落素材树（10 413 个文件）。
> 默认**不装**——那正是低容量卡不想要的东西。如果游戏报缺素材，再解到卡上：
> `Copy-To-SwitchCard.ps1 -Card F: -OptionalTree`。

---

## 2. 启动

用 homebrew 加载器（Tinfoil / nxlink / hbmenu）打开上面的路径。
建议 **插底座 + 电视 1080p 输出**（1280×720 的画面放大到 1080p 是正常的）。

端口自己的中文载入界面**默认不显示**：实机配置里的 `nofb=1` 让端口不去创建/销毁默认
NWindow 上的 framebuffer——2026-10-11 实测过「创建再关闭」会把 NWindow 弄坏，之后
Mesa 的 `eglInitialize` 永远不返回。代价只是少一个进度条。

---

## 3. 这一版相对上一版的实质变化

| 项 | 状态 | 数字 |
|---|---|---|
| **抗锯齿** | 已开（`rr3-settings.txt` 里 `AA_LEVEL = 4`） | 摩天轮辐条单像素尖峰 6.78% → **1.55%（−77%）**；Switch 上是硬件 MSAA |
| **开机随机冻结** | 已修（根因：客机 `strtoul` 绑宿主实现 ⇒ 宿主在客机线程上无界扫描） | 同一配置 3 帧 → **3360 帧跑满 300 秒** |
| **`.spline` 赛车线** | 已解码并进端口 | `centre_spline` 389 节点、环路 98941 单位，三个 chunk 互证（长度差 <1.5%） |
| **race-state 身份判据** | 改用客机自己的 RTTI 类名 + vptr 复核 + `mres==0x3f` | 之前日志里的 `cls=` 是格式串写死的常量，现在是实测值 |
| **实机配置** | **新增并随包安装 `switch/rr3-gfx.conf`** | 见 §4：上一版把它**删掉**了，那会把客机的四个行为开关一起关掉 |
| **拷贝脚本** | 修好 `.depot` 递归 | 上一版 robocopy **漏了 `/E`**，只拷顶层 ⇒ 卡上会缺 `Tracks\` `vehicles\` `gui_assets\` 等 9872 个素材文件 |

---

## 4. `switch/rr3-gfx.conf`：这次**必须留着**

上一版的说明写的是「这个文件的存在会强制空后端 ⇒ 黑屏，务必删掉」。**那句话是反的。**

代码里的规则（`native-switch/source/gfx/gfx_backend.cpp:809-812`）是：

> 文件不存在、`backend=` 键不存在、或值**不是** `null`/`0`/`on` ⇒ 选 **Mesa**（真机路径）。
> 只有字面写 `backend=null` 才会选那个「所有 GL 调用查表应答、永远不画东西」的空后端。

**所以真正会黑屏的是卡上残留着 `backend=null`**，而不是「文件存在」。

更重要的是，这个文件除了选后端，还决定**客机自己能不能跑起来**：

| 键 | 作用 | 关掉会怎样 |
|---|---|---|
| `ccdisp=2` | 把 JNI 托管方法派发回客机 | 回到 2026-10-19 之前的行为，Cloudcell 回调根本不触发 |
| `ccloginok=1` | Cloudcell 登录答成功 | 客机卡在 `Sub Sync Queued: 10765`，**第 4 帧就死** |
| `ccsocialok=1` | 社交会话报有效 | 客机报 `Unable to send Sync, Social Media not initialised.` 同样空转 |
| `objid=1` | 每个 NewObjectV 给一个真句柄 | 所有实例共用一个假对象，实例方法写错字段 |

删掉这个文件 = Mesa + 上面四个开关全关 = 客机进了云同步空转、**永远进不了比赛**。
三个脚本原来都让你删它（`tools/Use-Real-Hardware.ps1`、`tools/Deploy-To-Switch.ps1`、上一版包的拷贝脚本），现在都改成**安装**它。

### 本包随附的那份就是实测通过的那份

包里的 `switch/rr3-gfx.conf` 与模拟器上跑进比赛的那份**逐字节相同**（sha256 `65643a55…`，3975 B）。
它没有被加注释：端口把这个文件读进 4096 字节缓冲区、**超出的尾巴静默丢弃**，而这份已经 3975 B 了。

| 键 | 值 | 为什么是这个值 |
|---|---|---|
| `backend` | `mesa` | 与「文件不存在」等价，只是让文件自解释 |
| `nofb` | `1` | 实测：不创建再销毁默认 NWindow 的 framebuffer，否则 Mesa 的 `eglInitialize` 永不返回。代价是**端口自己的中文载入界面不显示** |
| `nogo` | `0` | **实测必须为 0**（见下） |
| `mkdiridem` | `0` | 实测值。只会让日志多 4 行 `Error creating directory: .../.depot/CC_Data`，无害 |
| `ccdisp` / `ccloginok` / `ccsocialok` / `objid` | `2` / `1` / `1` / `1` | 见上表 |
| `ccmode` | `bg` | 从后台线程调用捕获到的 Cloudcell 续体 |

### `nogo=1` 被实测否决了

原本有个理由：真机有 Wi-Fi，客机会**真的去连 EA 的服务器**然后卡在 `send()`，
所以想让端口干脆不起 socket 栈（`nogo=1`），让每个外连立刻失败。

**实测（q106，300 秒）把这个理由变成了反例**：

| | q105（`nogo=0`） | q106（`nogo=1`） |
|---|---|---|
| 帧数 | 960 | 13680（在空转） |
| 背缓冲点亮 | **921600 / 921600** | **0 / 921600** |
| draw 调用 | 38390 | **0** |
| `ASSET COMPLETE` | 8 | **0** |
| `EventMapScreen` | 262 | **0** |
| 起跑灯 / 比赛画面 | 7 / 10 | **0 / 0** |
| 场景 FBO 尺寸 | 1280×720 | **0×0** |
| 客机日志里 `download` | **301 条** | **0 条** |

差别在客机自己的日志里：

```
q105:  CC: AssetManager::StartDownloadService()
       CC: AssetManager::StartListDownload() : Downloading asset_list_updates.txt
q106:  （这两行从来没有出现）客机最后停在 "startMusic disabled during download"
```

⇒ **客机的素材管线需要 socket 层存在**（哪怕只是让它快速失败）。socket 栈根本不起，
整个 Cloudcell / 素材机器就是死的。

### ⇒ 真机请**先关掉 Wi-Fi**

`nogo=0` 意味着 socket 栈会起来。真机连着 Wi-Fi 时，客机会去够 EA 的服务器（服务早就没了），
有可能卡在一个等回复的 socket 上。**开机前先把 Switch 的 Wi-Fi 关掉**：
没有网络时，外连会像模拟器上一样立刻失败，客机走它的离线路径。

这是本包唯一的、需要你在真机上动手的一步。

---

## 5. 预期现象（按顺序）

1. 启动 → 端口初始化 → JNI 生命周期 → `Created/Changed/Render`（载入界面被 §2 的 `nofb=1` 跳过）。
2. 进前端地图（EventMapScreen）。
3. **进入比赛**（起跑灯 → 3D 场景 → HUD 显示圈数）。
4. 端口的转向控制器接管：它从客机自己的 `.spline` 赛车线算出一个前视目标点，用纯追踪打方向。

---

## 6. 已知问题（**这一版请预期**）

- **这一版把车交给你开了（2026-11-04）。** 之前每一轮测试都是**端口自己的自动驾驶**在开车。
  你说「你们从来没让我实际接手操控」——查下来比这更糟，有三个缺陷叠在一起：
  1. `autopilot = 0` **只管「物理手柄」那条路**；而脚本手柄那条路被端口的闭环**无条件覆写**
     （`scripted.leftX = drive.steer`），所以**那个开关根本没切到东西**。
     实测（q148 对照轮：卡上设成 `autopilot = 0`，代码还是旧的）：自动驾驶照样开车，
     201/208 个采样都在驱动，只跑到一圈的 8.96%。
  2. **出货包带着实验用的 `rr3-pad.txt`**，而脚本一旦激活，**物理手柄整条路完全不会被走到**
     ⇒ **在主机上你的摇杆是死的**；而且脚本从 frame 600 起一直按着油门。
  3. 脚本那条路**一个仪表都没有**，所以「输入到底到没到车」这个问题从日志里根本答不出来。
  ⇒ 三条都修了：模式统一管两条路；**脚本在真人动杆时自动让位**；脚本路补上自己的仪表
  （`scripted-state`）。实测（q149，24 个连续采样全部一致）：
  `lx_script == lx_guest`、`loop_steered=0`，车速 1750→6464，步长在 1.5 m / 30 m 之间交替
  ⇒ **你的输入端到端到达了车**。
  ⇒ **出货默认现在是 `autopilot = 0`（你开）**，`rr3-pad.txt` 不再有任何事件行
  （它按住油门，会把油门从你手里抢走）。
- **进比赛**：之前「车一直不动」有三个原因，都已定位并修掉：
  1. 客机自己的**比赛内教程对话框**不吃端口的合成触摸（客机确实收到了，坐标也对，但它不响应）。
     ⇒ 现在 `rr3-pad.txt` 在 frame 600 起**按住客机的确认键 BTN_A**，把它关掉。
     实测：frame 1000 抓到的画面从「选择赛车」变成了**比赛发车格**。
     ⇒ **2026-11-04 起这条改由你自己按 A 完成**：出货的 `rr3-pad.txt` 不再有任何事件行。
  2. 油门在 frame 6000，而客机在 300 秒里只跑到 frame ~1100 ⇒ **油门永远踩不到**。
     ⇒ 现在油门在 frame 950（比赛真实位置）。
  3. 端口等的「进度」成员全程冻结、而客机自己的行驶距离在动 ⇒ 端口以为车卡住了，就一直刹车。
     ⇒ 进度信号改用**客机自己的每车行驶距离**，差值按**有符号 32 位**算（那个计数器会回绕）。
- **实测（q113/q114/q115）：** `mres=0x3f`（六个成员全解析）、`posok=1`、**`line=1`（采用了客机自己的赛车线）**、
  `lres=0.18~0.20` 米（车就压在赛道上）、**`drive=1`（转向控制器接管）**、`sawprog=1`；
  比赛连续跑了几千帧，HUD 在、位置显示第 7。
- **但车还压不住线。** 转向手性已经实测定为 `steersign=-1`（q114 时车开进了沙地，翻转后 q115 到了赛道边缘的
  铺装缓冲区、顶着轮胎墙）。⇒ **车会跑、会转，但会滑出沥青路面**；
  一旦出界，端口的「脱困」逻辑每 240 帧重复一次刹车，车就一直卡在护栏边。
  **别指望自动驾驶能自己跑完圈**（2026-11-04 实测：最好跑到一圈的 10.35%）：
  它跟的是**赛道中心线**，而这条赛道自己的赛车线（`ai_spline`）比中心线短 67 m/圈、
  差 2.92~8.25 m ⇒ **车在弯道外侧跑**，每场撞护栏约 10 次。
  ⇒ **这是自动驾驶（attract mode）的质量问题，不是移植缺陷**：你自己开，圈数就会正常计。
- **圈数在你手里是正常的**（客机自己的圈数成员之前一直是 −1，只因为那时一直是自动驾驶在开）。

---

## 7. 回传什么（要日志）

跑完后把这两个文件拷回来（纯文本）：

```
sdmc:/switch/rr3-native-rehost/rr3-native-rehost.guest-view.log   ← 主日志（最有价值）
sdmc:/switch/rr3-native-rehost/rr3-native-rehost.teardown-repair.log
```

日志里**最关键的是 `phase=race-state` 那些行**（每 30 帧一条）。请重点看：

| 字段 | 含义 | 期望值 |
|---|---|---|
| `cls=` | 客机自己的类名（实测） | `27RuleSetModifier_RaceMetrics` |
| `mres=` | 六个成员解析成功的掩码 | `0x3f` |
| `cpos=` | 车的世界坐标（1/256 米） | 非 `0,0,0` |
| `line=` | 是否采用了赛车线目标 | `1` |
| `lres=` | 赛车线拟合残差（米） | 几米量级 |
| `rres=` | 车离赛道**自己的赛车线**（`ai_spline`）有多远（米） | 开着玩时应该不大 |
| `pur=` | 纯追踪是否接管 | `1`（`0` = 你在开） |
| `perr=` | 转向误差（弧度） | 非 0 |
| `laps=` | 圈数 | **你开 ⇒ 最终 ≥ 1** |

### 7.1 黑屏归因：`guest-frame-census` 行（**这一版新增**）

端口每帧往主日志写一行 `phase=guest-frame-census`，这一行现在带着**这一帧的时间账**：

| 字段 | 含义 |
|---|---|
| `tt=` | 整帧耗时（毫秒） |
| `tr=` | 其中**客机自己渲染**占了多少 |
| `tp=` | 其中**端口自身**占了多少 |
| `ts=` | 其中 `eglSwapBuffers`（呈现）占了多少 |

⇒ **Eden 上的测量结论**（2026-11-04）：端口自身只占 **0.1%**（菜单）/ **1.0%**（比赛），
其余全是客机自己的 ARM64 代码在**被模拟执行**。所以模拟器上的帧率**不代表主机**，
主机的黑屏更可能是**启动阶段**（端口能控的那部分）。

⇒ **在主机上直接读这三行，就能知道你的黑屏是客机自己的活还是端口的**：

```powershell
$p = 'F:\switch\rr3-native-rehost.guest-view.log'
[System.IO.File]::ReadAllLines($p,[System.Text.Encoding]::UTF8) |
    Select-String 'guest-frame-census' | Select-Object -First 20
```

如果某一帧的 `tt` 是几十秒而 `tp` 还是 0~1 毫秒 ⇒ **是客机自己在加载/解析资源**，
端口没拖后腿；如果 `tp` 也是几十秒 ⇒ **端口在拖后腿**，那就有的查了。

另外**请顺带说三件事**：① 车有没有动；② 转向往左偏还是往右偏（或原地打转）；③ 画面卡不卡。

---

## 8. 改配置（不用重新打包）

改卡上 `sdmc:/switch/rr3-native-rehost\` 里的纯文本即可：

| 文件 | 键 | 说明 |
|---|---|---|
| `rr3-drive.txt` | `steersign=1\|-1` | 纯追踪的轴向手性。**实测为 −1**（q114 用 +1 时车开进沙地，翻成 −1 后到了赛道边缘） |
| `rr3-drive.txt` | `enable=1\|0` | 转向控制器总开关（`0` = 完全交给客机自己开） |
| `rr3-drive.txt` | `steergain=<rad>` | 纯追踪的增益（满舵对应的角度，0.50 rad ≈ 28.6°）——车压不住线时先调它 |
| `rr3-screen.txt` | `platform= / ui= / view=` | 屏幕尺寸，见下 |
| `rr3-settings.txt` | `AA_LEVEL = 4` | 抗锯齿档位（`2` = 2x，`0` = 关） |
| `../rr3-gfx.conf` | `nogo=1\|0` | 不起 socket 栈（默认 0）。**实测 `nogo=1` 会让客机的素材下载服务起不来 ⇒ 画面全黑，别改** |

**屏幕尺寸三行是三个不同的旋钮**（实测）：

- `view=` ⇒ 客机版式/视口/触摸坐标空间。**超过 1280×720 会被夹回 1280×720**（端口没有离屏目标）。
- `ui=` ⇒ **客机选哪棵 2D 图集**（图集过滤用的就是它）。`ui=2048x1152` ⇒ 客机改用 **2048×1536** 的 HD 图集；
  `ui=1280x720` ⇒ 用 960×640 那棵（**默认**，也就是「UI 不用高清」）。
- `platform=` ⇒ 平台屏幕尺寸。

⇒ **本包默认 `platform=ui=view=1280×720`**：3D 素材本来就是 HD 树（`assets_2048x1536`，每轮读 352 次），
UI 保持 960×640 ⇒ 正是「高清只给车辆和环境」。

---

## 9. 校验

`checksums.sha256` 是本包**每一个文件**的 SHA-256（相对路径，`sha256sum -c` 格式）：

```powershell
Get-Content checksums.sha256 | ForEach-Object {
  $h, $p = $_ -split '  ', 2
  $f = Join-Path $PWD $p
  if ((Get-FileHash $f -Algorithm SHA256).Hash.ToLower() -ne $h) { Write-Host "BAD $p" }
}
```

NRO 与 RomFS 的哈希可以和构建产物对照（构建是可复现的：门禁重编出来的字节完全一致）：

```
rr3-native-rehost.nro  sha256 = 7ee28cb3ed32ac8b7ca8ecca3c3159d82967a3c2894a8c49e2eced4c68d2f489
rr3.romfs              sha256 = 1cf7b850226d3f21cd157fc725a376377d893fbd061cc6fdfa4d0644d9bea02
```

---

## 10. 手柄：PS4 / PS5 / Xbox 360 / Xbox Elite，以及「谁来开车」

### 10.1 支持哪些手柄，怎么接

| 手柄 | 怎么接 | 说明 |
|---|---|---|
| Switch Pro / Joy-Con | **原生**，直接插 | 机器自己就把它当 Npad，端口直接读 |
| Sony DS4 / DualSense (PS4/PS5) | CFW 的 **hidretro** 或 **dinput_redux** | 它们不是 Npad 设备，靠驱动翻译成 Npad |
| Xbox 360 / One / Series | 同上 | 同一个 0x20 报告 |
| Xbox 精英一代 / 二代 | 同上 | 手柄型号不影响（精英的拨杆在单独的 0x21 报告里，客机没有拨杆概念，映射也不需要） |

**为什么不是「直接读原始 HID 报告」**：这个主机的 HID 服务只暴露 Npad 状态。
本 SDK 的 `services/hid.h` 里全是 Npad 和 Palma 的调用，**没有原始报告读取器**；
`hidbus.h` 只覆盖 Joy-Con 导轨（`HidbusBusType_LeftJoyRail` / `RightJoyRail`）。
所以「读原始报告」这件事得由驱动做，端口这一层只管映射。

> 报告布局以 Linux 内核 `drivers/hid/hid-playstation.c` 为准（它每天对着真机校验），
> DS4 与 DualSense 的按钮位置**不一样**（DS4 是 `x,y,rx,ry,buttons[3],z,rz`，
> DualSense 是 `x,y,rx,ry,z,rz,seq,buttons[4]`），方向键是 HAT 而不是四个键。
> 客机侧 Xbox 的 Y 轴要取反、X 不取反。这些解码器在宿主自测里逐字节验过（189 项）。

**面键位置**（驱动按位置翻译，所以最下面的那颗永远是 A）：

```
DS4 / DualSense    × → A    ○ → B    □ → X    △ → Y
Xbox               A → A    B → B    X → X    Y → Y
```

### 10.2 映射文件在哪，怎么改

`sdmc:/switch/rr3-native-rehost/rr3-gamepad.txt`。**没有这个文件也能玩**——
端口会用内置默认，而内置默认就是实测能跑的行为。文件在的时候，
**文件对它提到的那些输入是权威的**；没提到的输入保留默认。

文件格式（`|` 分隔多个目标，和客机自己 profile 的写法一样）：

```
autopilot = 1
deadzone = 0.12

A = BTN_A
R2 = BTN_A | BTN_R2          ← 右扳机同时是油门键（实测）
LSTICK_X = AXIS_LX
RTRIGGER = AXIS_RT
```

可用的输入名：`A B X Y L1 R1 L2 R2 SELECT START HOME DPAD_UP DPAD_DOWN
DPAD_LEFT DPAD_RIGHT L3 R3` 和 `LSTICK_X LSTICK_Y RSTICK_X RSTICK_Y LTRIGGER RTRIGGER`。

可用的客机控件：`BTN_A BTN_B BTN_X BTN_Y BTN_L1 BTN_R1 BTN_L2 BTN_R2
BTN_DPAD_LEFT BTN_DPAD_RIGHT BTN_DPAD_UP BTN_DPAD_DOWN BTN_SELECT BTN_START
BTN_DPAD_CENTER` 和 `AXIS_LX AXIS_LY AXIS_RX AXIS_RY AXIS_LT AXIS_RT`。

选项：`scale=<f>`、`invert=<0|1>`、`thresh=<f>`（轴当按钮用时，多大算按下）。
`<输入> = none` 把这个输入整个去掉。名字**大小写不敏感**。

### 10.3 「谁来开车」——这是最要紧的一条

```
autopilot = 0        你开。端口完全不碰油门、刹车、转向（**出货默认**）
autopilot = 1        端口自己开（attract mode；它自己跑不完一圈，见 §6）
autopilot = assist   你开，端口只在你没碰的那个控制上补位
```

> **出货默认是 `autopilot = 0`，也就是车是你的。**
> 以前默认是 1，而且**那个开关当时根本没切到东西**：它只管「物理手柄」那条路，
> 而脚本手柄那条路被端口的闭环无条件覆写（2026-11-04 实测，见 §6）。
> 现在两条路都由这个模式管，而且**脚本一旦检测到你在动手柄就自动让位**。

### 10.4 常用配方

```ini
# 右扳机当油门（任何手柄）
R2 = none
RTRIGGER = BTN_A | AXIS_RT thresh=0.2

# 方向盘反了
LSTICK_X = AXIS_LX scale=-1

# 方向盘挪到右摇杆
LSTICK_X = none
RSTICK_X = AXIS_LX
```

### 10.5 怎么确认手柄被认出来了

端口每 300 帧往 `sdmc:/switch/rr3-native-rehost.guest-view.log` 写两行：

* `gamepad-map` —— 它在这个文件里找到了什么（或者根本没找到这个文件）；
* `gamepad-state` —— 这一帧的标准输入状态和推给客机的状态。

在 PC 上读（**不要用 `Get-Content`**，UTF-8 中文会乱码）：

```powershell
$p = 'F:\switch\rr3-native-rehost.guest-view.log'
[System.IO.File]::ReadAllLines($p,[System.Text.Encoding]::UTF8) |
    Select-String 'gamepad-map|gamepad-state'
```

* `gamepad-map ... file=absent` ⇒ 端口**看不到**这个文件，跑的是内置默认。
  多半是路径不对：必须是 `switch\rr3-native-rehost\rr3-gamepad.txt`。
* `gamepad-map ... parsed=0 error_line=N` ⇒ 这个文件第 N 行有问题，端口**拒绝**了它
  并继续用默认。这是故意的：半张映射表比没有映射表更糟。
* `gamepad-map ... TRUNCATED` ⇒ 文件太大，缓冲区装不下（正常不会发生）。
* `gamepad-state ... buttons=0x... guest_buttons=0x...` ⇒ 端口看到的状态和你推的一致。
  `guest_buttons` 的 bit 0 就是客机的 `BTN_A`，也就是油门。

> **2026-11-04 起不用再挪 `rr3-pad.txt` 了。**
> 以前脚本手柄一旦激活，物理手柄那条路**完全不会被走到**（所以 `gamepad-state` 没输出），
> 调试手柄得先把 `rr3-pad.txt` 挪走。**现在脚本会让位给真人**：
> 你一动杆或一按键，脚本立刻停手，物理手柄接管。
> 而出货的 `rr3-pad.txt` **没有任何事件行**，所以它根本不会激活。
> ⇒ **看到 `gamepad-state` 就说明手柄被认出来了；它上面那行 `guest_buttons`/`guest_lx`
> 就是客机真正收到的值。**

## 10.6 两个只有你的手机才有的文件（HUD 灰白块）

HUD 里有一部分是灰白色块，根因是客机要的两个文件在**所有素材里都没有**：

* `gui/processed/LocalStyles.gui`
* `gui/processed/LocalStyles_480x320.gui`

实测（m9 的 `guest-view.log`）：客机在 `.depot/`、`apk/res/`、`doc/` 三个位置各找了一遍，
全是 `rc=-1 errno=2`，然后打印 `Asset::LoadFile unable to load file`。

**为什么我们的素材里没有：** 这两个文件是 App **首次运行时在自己的 files 目录里生成**的
（名字里的 "Local" 就是这个意思）。我们的素材来自 APK 和三个数据包，而：
core.romfs 的 `gui/processed/` 里那 3,870 个文件不含它（`limited_time_series/common/LocalStyles.gui`
倒是有），卡上 `.depot/gui/` 的 338 个原始 `.gui` 里也没有，DXT/ETC/ATC 三个数据包里
`LocalStyles` 一个都搜不到。客机也**不会自己写**它（日志里所有 `map-write` 都不是它）。

**⇒ 所以只能从安卓手机上拷。** 在跑过这个游戏的手机上找：

```
Android/data/com.ea.gp.fifteen15.fnhd/files/.depot/gui/processed/LocalStyles.gui
Android/data/com.ea.gp.fifteen15.fnhd/files/.depot/gui/processed/LocalStyles_480x320.gui
```

拷到卡的：

```
sdmc:/switch/rr3-native-rehost/.depot/gui/processed/
```

端口的读取有「第三个候选 = 卡上同一路径」，所以放进去就会被找到，不用改任何代码。

## 10.7 PC（Eden）上用 Xbox 精英控制器

客机是安卓客机，**只认任天堂 Pro Controller**；Eden 是唯一把宿主手柄交给客人的那一层，
而它默认把每个按键都绑成了键盘。

实测（m9 的 `guest-view.log`）：

```
phase=npad-heartbeat ... state=npad-idle type=FullKey seen_press=0 buttons=0x0
```

`npad-idle` + `FullKey` 的意思是：Eden 确实仿了一个 Pro Controller 给客机，但**它永远不变**，
因为没有宿主手柄绑上去。Eden 自己的配置也是这么写的
（`user/config/qt-config.ini`：`player_0_button_a="engine:keyboard,code:67"`，
每个玩家的每个键都是键盘，外加 `enable_all_controllers=false`）。
手柄本身是好的：XInput slot 0 = CONNECTED。

**做法：** Eden → 设置 → 控制器 → 配置当前游戏 → Player 1 的设备选你的 Xbox 精英控制器，
逐个按键绑定（客机侧的类型保持 Pro Controller）。

**验证：** 再跑一轮，日志里应该有

```
phase=npad-heartbeat ... state=npad-active ... seen_press=1
```

`npad-active` 就说明宿主手柄真的进了客机。详细说明见 `docs/CONTROLLER-ON-PC.md`。

## 10.8 洋红色 AI 对手：数据卷要用**两个**数据包拼（真机必做）

**现象：** 比赛里的 AI 对手车是洋红色。**根因不是端口的 bug，是卡上放了错的数据包。**

客机按**拼写**要贴图，顺序是 `pvr -> etc -> dxt -> atc`，取**第一个存在的**。
- 卡上松散的 `.depot` 里有那 82 辆车的 pvr/etc 版本 ⇒ 它们正常。
- 数据卷如果是用 **DXT 数据包**建的，就**只有 dxt 这一种拼写**。
  ⇒ 卡上没有的车，客机一路退到 dxt ⇒ 而 Mesa 的 S3TC 解码会把贴图的**绿通道清零**
  （实测：帧里 0 个像素是 (255,0,255)，而是 (255,4,255)/(192,4,192)，
  也就是「灰白车被抠掉绿色」）。

**⇒ 修法：数据卷要用两个数据包拼成「混合卷」**
（**注意：七个卷全用 ETC 包重建是不行的**，实测会让前端起不来，见下。）

| 卷 | 来源 | 谁在读 |
|---|---|---|
| `core` / `gui-hd` / `gui-sd` / `tracks` | **DXT 包** | 前端（主菜单、赛事图、赛道） |
| `vehicles-classic` / `vehicles-mid` / `vehicles-modern` | **ETC 包** | 车（客机首选 etc 拼写，命中即不再退到 dxt） |

车用卷里既有车的**网格**也有车的**贴图**，两个包里的网格是同一份字节，差的只是贴图压缩格式
⇒ 整卷换掉即可，网格不变、贴图变成 ETC1。

**在真机上做（四行命令，卷用你自己的数据包在本机生成，不进任何发布包）：**

```
python tools\prepare_rr3_external_data.py "<你的 DXT 数据包>.zip" --output dist\rr3-native-rehost-complete-dxt
python tools\prepare_rr3_external_data.py "<你的 ETC 数据包>.zip" --output dist\rr3-native-rehost-complete-etc
powershell -ExecutionPolicy Bypass -File .build\merge-hybrid-volumes.ps1
powershell -ExecutionPolicy Bypass -File .build\deploy-volumes.ps1 -Package "<仓库>\dist\rr3-native-rehost-complete-hybrid" -Card "F:\switch\rr3-native-rehost"
```

`deploy-volumes.ps1` 逐个卷替换（卡上放不下两份），并对每个卷核对 sha256。

**为什么要先比覆盖面**（少一个包就等于用一个故障换另一个）：
两个包不是等价的 —— ETC 包的 `gui_assets` 少 348 个条目，**七个卷全用 ETC 包时前端直接起不来**
（实测：`EventMapScreen 193 → 0`、`race screen 10 → 0`，游戏停在加载界面）。

```
DXT: 50,608 个成员  gui=2,825  gui_assets=12,653  tracks=12,229  vehicles=17,732
ETC: 50,168 个成员  gui=2,825  gui_assets=12,305  tracks=12,233  vehicles=17,679
```

**装完怎么确认**（两项都要）：
1. 前端起来 + 进得去比赛：日志摘要里 `EventMapScreen` 与 `race screen` 都要 > 0。
2. 车用贴图走 ETC：
```
phase=ctex-upload ... internal=0x8d64(ETC1_RGB8) err=0x0 recent_fourcc=ETC
```
且**车用贴图不该再出现 S3TC（0x83f1/0x83f3）** —— 那条路就是洋红的来路。

> ETC / DXT / ATC 三个数据包都是 EA 的素材，按 `NOTICE.md` 不进任何发布包，
> 只能由你用自己的包在本机生成。

---
## 10.9 帧率：怎么在真机上量，以及现在卡在哪

**先说结论（2026-11-10，Eden 实测，10 轮归档）**：**端口自己几乎不占帧时间**。
帧成本几乎全在客机自己的渲染上。

帧的三个成本，普查行里都有（`tt` = 整帧，`tr` = 客机自己的渲染调用，
`ts` = 交换/呈现，`tp` = 端口自己的开销 = `tt - tr - ts`）：

| 字段 | 含义 | Eden 实测（中位数） |
|---|---|---|
| `tt` | 整帧 | 渲染段 **40~66 ms**；加载段 168~183 ms |
| `tr` | 客机自己的渲染调用 | **37~40 ms**（占大头） |
| `ts` | 交换/呈现 | 0 ms |
| `tp` | **端口自己在帧循环里干的活** | **0 ms（每一轮、每一个阶段都是 0）** |
| `jni` | 端口经 JNI 伺候客机的时间 | 7~11 ms（其中大部分是客机自己的 Java 方法体） |
| `fs` | 端口做资源解析/文件服务的时间 | 渲染段 0 ms；加载段 **229~350 ms** |
| `fsr` | 其中属于**路径解析**的部分（新） | 见日志，用来分辨「路由慢」还是「I/O 慢」 |
| `fshit` / `fsmiss` | 资源解析缓存的命中/未命中 | 见日志（注意：**只有这两个**，没有 `fhit=`） |

**⇒ 端口侧的 60 帧工作已经做完了**：`tp` 的中位数是 0 ms，端口没有可再省的地方。
⇒ 剩下的全是客机自己的栅格化 ⇒ 想更快，动的是**客机的画质**，不是端口（见 10.10）。

**⇒ 加载阶段另有一笔账**：整个文件系统服务在 400 秒的一轮里花了
**99~120 秒**，而资源解析缓存的计数器**一次都没动过**（命中 0 / 未命中 0）。
缓存挂在开机时用的清单构建函数上，而客机真正走的是另一条路径。
⇒ 所以普查行加了 `fsr=`，下一轮就能分辨这 99~120 秒到底是**路由**还是**读盘**。

**在真机上怎么量**（跟第 7 节同一条命令）：

```powershell
$p = 'F:\switch\rr3-native-rehost.guest-view.log'
[System.IO.File]::ReadAllLines($p,[System.Text.Encoding]::UTF8) |
    Select-String 'guest-frame-census' | Select-Object -First 20
```

**只读比赛段**（前 2500 帧是加载/前端，帧时间是几十到几百毫秒，混进来会误导）：

```powershell
[System.IO.File]::ReadAllLines($p,[System.Text.Encoding]::UTF8) |
    Select-String 'guest-frame-census' |
    Where-Object { $_ -match 'frame=(\d+)' -and [int]$Matches[1] -gt 2500 } |
    Select-Object -First 20
```

判读：

- `tt` 中位数 ≈ 17 ms ⇒ 60 fps；≈ 40 ms ⇒ 25 fps。
- **`tp` 大** ⇒ 端口在拖后腿（**这条线才是要修的**）；**`tp` = 0 而 `tr` 大** ⇒ 客机自己慢，
  端口无能为力，只能动画质（10.10）。
- `tt` 里有几十秒的巨帧 ⇒ 客机自己的云端/登录等待，**不是端口的问题**。

**新开关（`rr3-gfx.conf`）**：

| 键 | 默认 | 说明 |
|---|---|---|
| `percall=1\|0` | **0（关）** | 逐调用日志。**这是诊断开关，出货默认就是关的**。开着时每帧往卡上写几十行，测的是日志开销而不是游戏本身 |

**帧率改动已经落地的两条**：

1. **配速**：原来干完活固定睡 16.67 ms（周期 = 活儿 + 整帧，活儿被罚两遍），
   现在只睡预算剩余 ⇒ 周期 = max(活儿, 16.67 ms)。
2. **每帧显式让出 2 ms**：日志写卡在等的时候 CPU 是闲的，客机的其他线程就靠这段
   空窗跑 ⇒ 把让出变成显式行为，日志就可以批量落盘（每 64 行一次）。

## 10.10 60 帧：现在能动帧时间的是**游戏自己的画质档**

**先说结论（2026-11-10 实测）**：端口自己的开销 `tp` 中位数是 **0 ms**，
帧成本全在客机自己的栅格化（`tr` = 37~40 ms）。
**⇒ 想再快，动的是客机的画质，不是端口。**

**⇒ 而且在 Eden 上，客机侧的三根杠杆都量过，全都不成立**（同一个二进制、
同一张卡、一次只改一个变量）：

| 变量 | 结果 |
|---|---|
| `AA_LEVEL` 4 → 0 | 72 → 83 ms（**反了**：关掉抗锯齿反而更慢 ⇒ 这是噪声，不是效果） |
| 12 个客机高开销画质项全关 | 72 → 70 ms（3 %，在轮间方差以内） |
| 分辨率 1280×720 → 960×640 | 72 → 77 ms（同样反了 ⇒ 也是噪声） |

**⇒ ⇒ 这三个结果说明：Eden 上的帧时间被模拟器本身主导，客机画画的代价在噪声底下。
⇒ ⇒ ⇒ 所以画质档这条梯子只能在真机上走，不是在 Eden 上走。**

**卡上现在的设置是 `AA_LEVEL = 4`（4 倍抗锯齿）**：

```
sdmc:/switch/rr3-native-rehost/rr3-settings.txt
AA_LEVEL = 4        ← 改成 0 就是关掉抗锯齿
```

**⇒ 抗锯齿是每像素 4 次采样 ⇒ 它直接乘在客机每帧的栅格化开销上。**
真机上这是唯一一个「改一行就可能把帧时间砍掉一大截」的旋钮。

**画质档（整档）**：`rr3-settings.txt` 里 `calidad = ` 可选：

| 值 | 含义 |
|---|---|
| `bajo` | AndroidLow |
| `medio` | AndroidMid |
| `medioalto` | AndroidMid2 |
| `alto` | AndroidHigh（玩家默认那档） |
| `xtralto` | AndroidXtraHigh（HD 档：2048x1536 图集 + AA + 字体页 2048） |
| `personal` | 保留玩家自己的档案，只应用下面逐项写的覆盖 |

**逐项覆盖**（可以只改一项）：`AA_LEVEL`、图集（`GUI_LAYOUT_EXTENSION` /
`EXPECTED_SCREEN`）、字体页大小（`FONT_PAGE_SIZE`）、`MIPMAP_BIAS`、各类阴影开关。

**怎么改**（不要用记事本另存，编码会坏）：用 PowerShell 脚本，只改那一行：

```powershell
powershell -ExecutionPolicy Bypass -File .build\set-guest-setting.ps1 -Key AA_LEVEL -Value 0
powershell -ExecutionPolicy Bypass -File .build\set-guest-setting.ps1 -Key calidad -Value medio
```

**怎么确认有没有变快**（真机上的量法，仪器已经在卡上了）：比赛段的 `tt` 就是整帧时间。
`tt` 的中位数降到 16~17 ms 就是 60 fps。在 `rr3-native-rehost.guest-view.log` 里：

```powershell
$p = 'F:\switch\rr3-native-rehost.guest-view.log'
[System.IO.File]::ReadAllLines($p,[System.Text.Encoding]::UTF8) |
    Select-String 'guest-frame-census' |
    Select-Object -Last 5
```

那一行里 `tt=` 是整帧、`tp=` 是**端口自己的开销**、`jni=` 是端口经 JNI 的开销、
`fs=`/`fsr=` 是文件服务/其中的路径解析、`gui=`/`twosq=` 是前端普查的**端口自带计数器**
（不要再用正则去数日志里的字符串了 —— 那是上一版的做法，会让「改日志」变成「改测量」）。

**Eden 上的天花板**：模拟器的 GL 路径本身就慢，真机走 NVN 会快不少。
**⇒ 60 帧是「真机 + 关抗锯齿（或降一档画质）」的目标，Eden 上量到的数字只是参考。**

## 10.11 真机崩溃：现在日志里会多出三样东西，请一起传回来

**2026-11-10 的真机崩溃（`esr=0x92000005`）是「数据访问异常 → 一级页表翻译故障」，
不是指针认证失败。** 异常类别在 ESR 的高位，`(esr >> 26) & 0x3f` = **0x24**，
它是「Data Abort from a lower Exception level」；这一类里 ISS[5:0] 装的是数据访问的状态码，
ISS = 0x05 对应 DFSC = 0b000101 = **「Translation fault, level 1」**，WnR = 0 说明出错的是**读**。
（指针认证失败 SPAL 的类别是 **0x0C**，ESR 形如 `0x3000_00xx`，跟这个值不是一回事。）

**⇒ 2026-11-16 复现了当时那个提交（`a5ba9487`）的构建并做了 addr2line，
崩溃点已经定位到源码行**，不是客机代码、也不是指针认证**：
端口自己的 `native-switch/source/pthread_bridge.cpp:5881`（reaper 读客机地址的那一行），
守卫在 `:5872`。根因是**装载器把 load bias 提前发布了**：镜像只是「保留」了地址、
还没真正映射，而守卫 `guestImageContains()` 判的是「这个 vaddr 在不在 ELF 声明的区间里」，
不问「到底映没映射」。⇒ 修法是让这两个谓词都以「映没映射」为准。
详见 `docs/OPEN-ISSUES.md` §9.46。

**⇒ 已经装了三个新仪器，下一次真机跑完请把这两个文件传回来：**

| 文件 | 里面会多出什么 |
|---|---|
| `rr3-native-rehost.guest-view.log` | `phase=loader-diag ...` 行：每个客机 DSO 映射前的名字/段/偏移/权限，外加 **`pac-census` 行**（每个 DSO 的 PAC/AUT 指令条数） |
| `rr3-native-rehost.crash-early.txt` | **`ec=0x..`**（异常类别）、**`fault_class=`**（把 ESR 解成人话：`data-abort-translation-fault-l1` / `data-abort` / `spal` / `instruction-abort` / `unknown`）、**`pc_attribution=` / `lr_attribution=`**（出错的 pc 属于哪个 DSO、偏移多少，或者是 `port-nro+0x...`、或者是 `unmapped`）、**`far_attribution=`**（出错的那个地址属于谁）、**`main_image_mapped=0/1`**（崩的时候客机映像到底映没映射） |

**⇒ 这三行合起来就能一句话说清**：崩溃在端口的代码里，还是在客机的代码里；
客机的 DSO 到底带不带指针认证。

**为什么这次要改口径**：中间那版说「崩溃在客机代码里、是指针认证失败」，
**这个结论也被推翻了**，而且推翻它的理由是同一个：异常类别读错了字段。
**⇒ ⇒ 现在的结论是「崩溃在端口自己的代码里，但读的是一个还没映射的客机地址」**，
所以崩溃 pc 确实在端口镜像里（用当时那个二进制做 addr2line 验证过），
但**不是**因为指针认证失败 —— 出错的是一次普通的**读**一个没映射的地址。

**⇒ ⇒ ⇒ 顺带纠正一句老话**：「日志最后一行是 `gl-ctx-early`，下一句是
`loadLinkElfSet()`」推不出结论，**而且比「追加写的尾巴」更直接的原因是日志平时
64 行才落一次盘**（所以文件末尾最多落后 63 行）；同时**装载器自己的诊断行是每行
立刻落盘的**，所以「日志里一行 loader 诊断都没有」说明**崩在装载器的第一行之前**。
那次看起来最像凶手的 32 MiB JIT 探针其实**成功了**（`create=00000000 exec=00000000
close=00000000`，libnx 的 `Result` 为 0 就是成功）。

**⇒ ⇒ 装载器的诊断现在每一行都**立即落盘**（日志平时是 64 行批量落盘，
崩溃时会把装载器自己的证据一起带走 —— 这正是上一次什么都没留下的原因）。
## 10.12 现在出的是 NSP 了：怎么装

**2026-11-11 起，出包改成 NSP。** NSP 装上去就是一个「游戏」，从主菜单直接点开；
NRO 每次都得先用 hbmenu 之类的启动器把它打开。

### 这个 NSP 里有什么（这一节是上一版写错的地方）

**⇒ 第一版我给的是一个只有两个文件的 PFS0（`exefs/main` + `exefs/main.npdm`），
那不是 NSP，是 exefs 镜像 —— 任何安装器都会拒绝它，报「未找到内容元数据」。**

**⇒ ⇒ 一个能装的 NSP 里有三个 NCA：**

| 容器内条目 | 是什么 | 大小 |
|---|---|---|
| `4597f9d1….nca`（Program） | 端口可执行体 + `main.npdm`，**外加第二个 section：整棵 romfs** | 50,377,728 |
| `9d5377d3….nca`（Control） | 控制数据：`control.nacp`（名字）+ `icon_AmericanEnglish.dat`（图标） | 150,528 |
| **`a978960c….cnmt.nca`（Meta）** | **内容元数据（CNMT）—— 就是它，缺它就报「未找到内容元数据」** | 4,096 |

**⇒ ⇒ ⇒ Program NCA 里现在有两个 section：section 0 是 ExeFS（可执行体），
section 1 是 romfs（44.9 MB，35 个文件）。这一段是 2026-11-13 补上的 ——
上一版的包只有 5,411,032 字节，比 NRO 的 53,756,401 小了 48 MB，
少掉的正是整棵 romfs：客机自己的 `libRealRacing3.so`（33 MB）、
`libc++_shared.so`、`libfmodex.so`、`libNimble.so`、字体、`original/.depot` 文本。**

**⇒ Meta NCA 里的 CNMT 末尾 32 字节必须是它前面 160 字节的 SHA256。**
上游 hacBrewPack 只算了 CNMT 的一部分，所以 digest 对不上，安装器就认为
内容元数据不存在 —— **你用的那个 `cfw_packer_cnmt_digest_fork` 修的正是这一处**
（`cnmt.c`：hash 的是 CNMT body：header + extended header + content records）。

### 出包的两级流程（`tools/Pack-NativeSwitchNsp.ps1`）

| 级别 | 用谁 | 出什么 |
|---|---|---|
| 1 | **官方 Nintendo SDK 18.3.1**（`elf2nso` / `MakeMeta.exe` / `AuthoringTool.exe creatensp`） | `exefs/main`、`exefs/main.npdm`、控制数据，以及一个签了名的开发包（`checkintegrity` 通过） |
| 2 | **你的 hacBrewPack**（`cfw_packer_cnmt_digest_fork`，`--keyset` 指向你自己的 keyset） | 最终的 unsigned homebrew NSP |

**⇒ 两级都要，因为：官方的 MakeMeta 出的 NPDM 带 ACID，控制数据（名字和图标）
也是官方从 `.nmeta` 生成的；而最终那个 CNMT 的 digest 是你的 fork 算对的。**

**⇒ `.nmeta`（`native-switch/rr3.nmeta`）是这份 NSP 的身份**：title id
`0x0100ac50f00d0001`、名字「RR3 Native Rehost」、版本 0.22.9。
图标路径在仓库里是占位符 `@SDK_SAMPLE_ICON@`，打包时**只**在 stage 副本里解析到
本机 SDK 自带的样例图标（不重新分发图标）。

**⇒ hacbrewpack 的 stdout/stderr 全部丢掉，只取退出码** —— 它的报错信息里会带 key 派生值。

### 怎么装

1. **装 NSP**：用 NSP 安装器（Tinfoil / Awoo / NSz），或 hbloader + sigpatches。
   装完主菜单出现 **RR3 Native Rehost**。
2. **拷数据**：七个数据卷和 `.depot` 拷到卡的 `sdmc:/switch/rr3-native-rehost/`。
3. **拷控制脚本**：9 份 `rr3-*.txt` 放同一目录，`rr3-gfx.conf` 放 `sdmc:/switch/`。
4. **客机的 .so 和字体**：**现在 NSP 里带了**（Program NCA 的第二个 section）。
   卡上也放一份同样的（`libRealRacing3.so` / `libfmodex.so` / `libNimble.so` /
   `ui/` / `original/` / `rr3.romfs`），**这是兜底**：
   libnx 在 NSO 启动时用 `romfsMountFromCurrentProcess`（进程的数据存储），
   而 loader 会不会把 Program NCA 的 romfs section 露成数据存储，端口不能打包票。
   **⇒ 端口现在先试 `romfsInit()`，失败就改挂卡上的 `rr3.romfs`**
   （`mountPortRomfs()`，main.cpp）。日志里会写一行 `romfs-src`：
   `source=embedded` / `source=card` / `source=none` —— **装完不启动时先看这一行**。

### 怎么自己验一眼包对不对

`tools/Pack-NativeSwitchNsp.ps1` 每次都会**把容器读回来**断言：条目必须正好是三个，
且其中必须有一个 `.cnmt.nca` —— 少了就报错，**不会出现「构建说成功、包却装不上」**。

**⇒ 2026-11-13 起还多一道更硬的校验：`tools/verify-nsp-romfs.py` 会把包真的解开**
（XTS 解头 → ECB 解 key area → CTR 解 section → IVFC 里取出 romfs 镜像），
**逐个文件核对那 35 个文件和 `native-switch/romfs/` 目录是不是一模一样**：

```
python tools/verify-nsp-romfs.py native-switch\rr3-native-rehost.nsp `
    --romfs native-switch\romfs --romfs-image native-switch\rr3.romfs
```

输出里有 `in the NSP  35 files  44948780 bytes  identical to the reference`
才算过 —— **这比「包变大了」可靠**：体积对但文件不对，它一样会报错。
