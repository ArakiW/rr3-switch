# Real Racing 3 → Nintendo Switch

[![Ko-fi](https://img.shields.io/badge/Ko--fi-请我喝冰可乐%20%7C%20Buy%20me%20a%20Cold%20Cola-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/arakiw)

把 Android 版 Real Racing 3 逆向移植成 Switch 原生程序。

> 仓库里只有移植层的源码。游戏本身的代码和数据来自你自己的那份应用。详见 [NOTICE.md](NOTICE.md)。

[English](README_EN.md) | 简体中文

![Status](https://img.shields.io/badge/status-v0.88.0-brightgreen)
![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-red)
![Language](https://img.shields.io/badge/language-C%2B%2B-blue)
![License](https://img.shields.io/badge/license-MIT-blue)
![Repo](https://img.shields.io/badge/repo-source%20only-brightgreen)

---

## 现在能干什么（`v0.88.0` 年终收官终极版）

**全天候雨雪大风与挡风玻璃双雨刷、双路径湿滑路面 SSR 倒影、真实分段路面抓地力与 4 档漂移手感、追尾/NFS19/座舱全视角可调、自定义杯赛（`P1–P22`）与独立计时赛、242 辆 AC 赛车 + 305 条 AC 赛道转换与零重启热挂载、7 槽 GBA 风格存档管理、四语（简/繁/英/日）`L + R + -` 增强菜单、三套字体内存化 + 547 缩略图秒开、20 MiB 流式解压扩容，以及 Cortex-A57 底层 `order.ld` 22.07 KiB L1I 重排 + FMOD 多车 5.28× 混音 + `edits.bin` 热补丁均已就绪！**

| | |
|---|---|
| 启动封面与游戏主界面 | ✅（开机 1 秒内显示 ArakiW 启动封面，预合并本地资源缓存） |
| 简体中文菜单与字库/图标渲染 | ✅（修复 JNI 对象池与 GlyphVector 状态池复用，补全图标字库与性能栏显示） |
| 「Switch Ultra / ULTRA+ (EXP)」封顶画质、CAS 锐化与高清车包 | ✅（修复客机 `CAR_LOD_MAPPING` 反转阈值；默认 `Switch Ultra` 保持玩家/车库 `A, 0` + 宿主 `8x` AF；`ULTRA+ (EXP)` 全部车贴锁死 `A, 0` + 4K 涂装/2K 贴纸 + `16x` AF；新增 3D-only FP16 `SHARPEN (CAS)` 实时锐化与可选全 547 车 AI 超分 `hd-vehicles-*.romfs` 双卷热挂载） |
| 自定义个人资料用户名补丁 | ✅（`rr3-switch.conf` `player_name=` 或 `L + R + -` -> `2:SWITCH` -> `PLAYER NAME` 系统软键盘实时改名） |
| 选车、进入比赛（多赛事/赛道） | ✅（支持勒芒、F1、FE、WRC 拉力、GT3、NASCAR 等赛事） |
| 手柄、触屏与陀螺仪体感驾驶 | ✅（左摇杆 / SixAxis 体感转向、`ZR` 油门、`ZL` 刹车、掌机触屏、HD 震动） |
| 音乐和音效（FMODEx + audout） | ✅（WAV + 流式 MP3 混音接通 Horizon `audout`，支持休眠自动静音暂停） |
| 游戏内改钱与 Switch 设置悬浮菜单 | ✅（主菜单按 `L + R + -` 呼出：`R$`/金币/`M$` 修改保存 + 画质/硬件/改名调节 + 一键初始化存档） |
| 分辨率与系统生命周期 | ✅（底座 `1080p` / 掌机 `720p` 自动切换，支持 `HOME`/休眠恢复及 `swkbd` 软键盘） |
| 自己开完一整圈，圈数正常计 | ✅ |

各项功能盘点见 [docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md)。

## 怎么装

1. 去 [Releases](https://github.com/ArakiW/rr3-switch/releases/latest) 下载 **`rr3-native-rehost.nsp`**（`v0.88.0` 轻量程序本体为 `74,599,640` 字节，SHA-256 `D0CB2F7005A54F4A3B570B1A6ADA5CA716118DF8FDBEBB22C0BA93BA42C97C1E`）
2. 用 NSP 安装器装上（DBI / Tinfoil / Awoo / NSz，或 hbloader + sigpatches）。装完它就是一个「游戏」，从主菜单直接点开
3. **游戏的数据不在包里**——7 个基础数据卷（单个均 `< 2 GiB`，原生兼容 FAT32 与 exFAT）需要用你自己的数据包制作并放到 TF 卡 `/switch/rr3-native-rehost/data/`，见**[tools/README-hardware-test.md](tools/README-hardware-test.md)** §10.8；如需全 547 车 2K 车身涂装/1K 车标 AI 超分，可按需在同一目录放置 `hd-vehicles-1.romfs` 与 `hd-vehicles-2.romfs`（单卷 `< 2 GiB`，自动挂载为 `rr3hd0:`/`rr3hd1:`，详见 `tools/build_hd_vehicles_romfs.py`）
4. 不想装 NSP 就用同一个 Release 里的 **`rr3-switch-app-20261205-v0.27.2.zip`**（`98,502,896` 字节：NSP + NRO + `rr3.romfs` + 卡片控制脚本与安装说明），解压覆盖到 TF 卡根目录，再用 Homebrew Launcher 启动
5. **基本操作**：
   - **驾驶**：左摇杆（或开启体感后倾斜机身）转向，`ZR` 油门，`ZL` 刹车
   - **视角 / 暂停 / 提示框**：`Y` 或 `-` 切换视角，`+` 暂停比赛；赛前「车手辅助」弹窗按 `A` / `B` / `ZR` 或触屏点「确定」
   - **游戏内 Switch 菜单 / 改钱工具**：在主菜单同时按 **`L + R + -（减号）`** 呼出，`L` / `R` 切换 **`CURRENCY`**（修改 `R$` / 金币 / `M$`、重置 `M$` 每日上限、按 `X` 一键预设、按 `A` 写入存档）与 **`SWITCH`**（实时调节 HD 震动、陀螺仪体感开关与灵敏度、分辨率模式、`GRAPHICS` 画质预设、**`SHARPEN (CAS)` 实时对比度自适应锐化**、`PLAYER NAME` 软键盘改名、**`DISMISS TUTORIAL (UNSTUCK)` 手动清除卡死教学浮层**与 **`RESET SAVE` 一键重置存档**，设置自动保存到 `rr3-switch.conf`，底栏绿字实时指示高清车包挂载状态）
   - **退出**：正常退出请直接按 `HOME` 键关闭软件；紧急强制退出组合键为 `L + R + ZL + ZR + + + -`

**包里有什么、没有什么**（实测，`v0.27.2` 的 NSP）：客机运行时（`libRealRacing3.so`、`libfmodex.so`、`libc++_shared.so`、`libNimble.so`）、界面字体、开机封面（`splash_arakiw.png`）与 `.depot` 文本**都在包里**（RomFS 共 `36` 个文件 / `45,115,260` 字节）；**游戏数据（7 个基础数据卷及可选高清车包）不在包里**，需要你自己制作。详见 [NOTICE.md](NOTICE.md)。

完整步骤（放哪些文件、分卷整包、小卡空间不够的装法、该回传哪些日志）见 **[tools/README-hardware-test.md](tools/README-hardware-test.md)**。

默认是**你自己开车**（`autopilot = 0`）。想看端口自动演示，可以把 `rr3-gamepad.txt` 里的 `autopilot = 0` 改成 `1`。

## 怎么构建

```powershell
powershell -File tools\Build-NativeSwitch.ps1              # 构建（完整：客机运行时也进 RomFS）
powershell -File tools\Build-NativeSwitch.ps1 -CleanLoader  # 构建（干净：RomFS 里不放 EA 客机文件）
powershell -File .build\gate.ps1                           # 构建 + 自检
```

需要 devkitPro 的 devkitA64 和 libnx（打包 NSP 需另备 `Pack-NativeSwitchNsp.ps1` 所需工具链）。

**两种构建、两种发布物，差别说清楚**：

- **干净构建**（`-CleanLoader`）的 RomFS 里只保留本项目可分发的引导资源（`libc++_shared.so`、OFL 许可的中文引导字体、字体许可与开机封面），客机运行时和游戏界面字体需使用者自行放到 TF 卡上。
- **默认构建**把客机运行时、界面字体和 `.depot` 文本一起打进 RomFS。**现在发布的 NSP 用的是这一种**（打包脚本要求客机二进制必须在 RomFS 里，否则 NSP 起不来）。

**两个发布物都不含游戏数据**：7 个数据卷要使用者用自己的数据包做。

## 最近修好了什么（`v0.88.0` 年终终极版）

- **全天候动态天气、挡风玻璃雨滴双雨刷与双路径湿滑路面 SSR**：座舱多层雨滴凝结/拉丝与自动/快速/关闭双雨刷、Reversed-Z 两阶段座舱防穿雨遮罩、实时 3D 三面后视镜、程序化积云/日落丁达尔光晕/大风/夜空星月，以及零过爆双路径湿滑路面 SSR 倒影。
- **分段路面抓地力物理、拉力尘土与 4 档漂移手感**：逐轮读取 FMC 路面材质（沥青/路肩/砂石/泥地/草地）动态切换抓地力与胎烟/水雾/砂石扬尘；4 档漂移模式（原版/街头/专业/拉力）+ 追尾/NFS19/座舱第一人称全视角滑块持久化。
- **242 辆 AC 赛车 + 305 条 AC 赛道生态与全量质检**：内置 AC Mod 转换器（支持 `.kn5` 与授权 CSP 解密）、全 242 车内饰防穿模与四语译名、全 305 赛道世界空间草地微细节与远景 PVS 离线预烘焙、7 槽 GBA 风格存档位（全解锁预设 + 从零开始预设 + 5 用户槽）与 4×3 图形浏览器。
- **实机 60 FPS 系统性加固（字体/HUD/解压/缩略图）**：顶部计时 HUD 512 槽 O(1) 字形缓存（实机 `post_ms` 由 `48–73 ms` 骤降至 **`1–2 ms`**）；三套字体引擎真机共享内存字体优先（小菜单首开提速 5×、热重绘 **`5.1 ms`**）；547 缩略图预烘焙 `mod_thumbs.bin` 单帧直出 12 卡；引擎流式解压上限扩至 **20 MiB**（彻底根治 2024 F1 等 >3 MB 超清涂装解压报错）。
- **Cortex-A57 / Horizon OS 架构级调优（第 30 & 31 册落地）**：
  - `order.ld` 热点段 L1I 重排，将逐 Draw GLES2 桥接与 FMOD 混音热函数由 6.79 MiB 压缩至连续 **22.07 KiB**（完整驻留 48 KiB L1I Cache）；
  - FMOD 桥接引入紧凑活跃声部索引（`changed_voices`）、组增益代际缓存、静音远车 O(1) 快进（`quiet_effects`）、消除内循环 64 位除法与 Q15 定点混音（40 车混音 **5.28×** 提速），音频 DMA 缓冲升级 `armDCacheClean`；
  - `devkitA64 GCC 16.1` 全量启用 `-mearly-ra=none -mno-outline-atomics -fno-math-errno`（`libm sqrt` 调用 `7 → 0`，降级为 36 条单周期硬件 `fsqrt`）；所有后台/音频线程强制屏蔽 Core 3（`allowedMask & 0x6ULL`）防抢占 Horizon NVDRV；
  - 新增 `edits.bin`（`RR3E` v1 + CRC32）读包期无损热修补层（`tools/build_edits_bin.py`）、`nothing` + `EXTRA_WORK` 双对照压测（`tools/bench_dual_control_eden.py`）、`bench_scissor_1x1=1` 1×1 裁剪瓶颈定性诊断与 Ryujinx 裸 `.nro` `RomfsGuard`；**93 / 93** 自动化回归测试全通。

### 历史版本（v0.27.2）

- **完赛结算后台 Cloudcell 回调栈溢出闪退根治（`v0.27.2` 热修）**：定位真机跑完赛事进入结算界面（`ResultsContainer.gui`）闪退的根因——`alertPumpWorker` 后台线程沿用了早期调试遗留的 `16 KiB`（`0x4000`）栈，在执行游戏 Cloudcell 回调触发 `guestMkdir` → `resolvePathImpl`（GCC 将 `applyVolumeFirstAssetOrder` 的 5.5 KiB 局部缓冲区内联进栈帧导致单帧高达 `8,272 B`）时合计超栈 464 B 撞上保护页（`data-abort`）。现已将 `kAlertPumpStackSize` 与 `kJavaSideThreadStackSize` 统一提升至 **`256 KiB`（`0x40000`）**，并为 `applyVolumeFirstAssetOrder` 标记 `[[gnu::noinline]]`，将 `resolvePathImpl` 单帧栈占用从 `8,272 B` 降至 **`2,640 B`**。
- **新手 F1 引导弹窗（`CALLOUT_F1_GROUP`）卡死主界面三层根治（`v0.27.2`）**：逆向 `CareerGroupScreen::populate`/`onExit` 与 `RookieChampionshipManager::ShowSpotlight/HideSpotlight`（`0x1384a94`）定位到真机从头开始卡在「让我们带着你的新 F1® 首秀赛车在 Formula 1® 组试驾」红手套暗屏的根因——退出选组页时所有卡片已被销毁，但全局聚光灯蒙版未隐藏导致全屏触控锁死。现已加入三层防护：① 强制教学蒙版激活期间屏蔽实体 `B` 键误退；② 后台自动检测孤儿教学蒙版/已脱离目标并自动调用 `HideSpotlight` + `SetVisible(0)` 解除；③ 在 `L + R + -` → `2:SWITCH` 新增 **`DISMISS TUTORIAL (UNSTUCK)`** 一键手动脱困按钮。
- **真机帧率深度优化（画质不缩水的前提下显著降低 Tegra X1 GPU/CPU 浪费，`v0.27.2`）**：
  - **GPU 无效开销削减**：在保留玩家车/车库/菜单全距 `LOD-A` + `Mip 0` 清晰车标涂装与全特效的前提下，为默认 **`Switch Ultra`** 砍掉高耗时不可见开销（动态环境球 `1024→256`、关闭每帧环境球动态模糊/环境球内重绘 22 车/车库地面平面二次渲染/全屏景深模糊/粒子投影，远距对手几何分级降档、宿主各向异性设为 `8x` 且跳过 FBO/小贴图）；为 **`ULTRA+ (EXP)`** 同步优化环境球 `1024→512`、关闭环境球模糊与景深、优化环境球与超远距对手几何 LOD，保留 `4K` 涂装/`2K` 贴纸、`2048x1536` UI 图集与 `16x` AF。
  - **CAS 锐化与 GL/CPU 热路径加速**：`applyCasSharpenPass` 改为仅在有真实 3D 绘制帧触发（彻底消除 2D 主界面每帧 `glCopyTexSubImage2D` 全屏拷贝）并切换 FP16 `mediump` 色彩运算；`gfxTextProbeAnyEnabled()` 内联快速路径消除亿级跨模块 GL 包装调用；开机进菜单/比赛后自动退役 `teardown-repair` 栈回溯；缓存 `bionicUsleep` loadBias 消除堆分配并兼容 `rr3-touch.txt` UTF-8 BOM。
- **真机频率与重置存档后 GPU 锁死 76.8 MHz 修复（`v0.27.1` 延续）**：彻底移除所有 `appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad)` 调用，全程保持 Horizon 标准频率（`ApmCpuBoostMode_Normal`）。修复在重置存档后直接进入新手教学赛（跳过主菜单导致 `FastLoad` 永不退出）以及赛道加载时 CPU/内存被强拉极限超频（部分机器不稳定报错）且 **GPU 被降频锁死在 `76.8 MHz`** 的严重真机缺陷；现在所有机器默认跑原厂安全频率与满血 GPU（掌机 384 / 底座 768 MHz），是否超频完全由玩家通过 `sys-clk` 自主控制。

- **Switch 封顶画质管线全面升级（逆向修复 LOD 反转缺陷 + 实时 CAS 锐化 + 可选全车 AI 超分包）**：
  - **彻底修复 `CAR_LOD_MAPPING` 反转阈值缺陷**：反汇编 `libRealRacing3.so` 中 `CarLodMapping::evaluate`（`0x117858c`）证实引擎以 `round(screenCoverage * 10000) >= threshold` 匹配档位——即**阈值越低画质越高（`0` = 全距离锁定 `A / Mip 0`）**。此前 `SimRigTV.plist` 与 `v0.26.0` 仍将对手车标/涂装阈值设高，导致中近距对手车辆被迫降级到半/四分之一分辨率 Mipmap。现默认 **`Switch Ultra`** 新增车库 `A` 档、对手高精 Mip 档并同步下放宿主层 **`16x` 各向异性过滤 + 三线性过滤**；**`ULTRA+ (EXP)`** 封顶档将全部 10 张 `CAR_LOD_MAPPING_*` 表锁死 **`A, 0`**，拉满 `CUSTOMISATION_LIVERY_TEXTURE_SIZE=4096`、`CUSTOMISATION_DECAL_TEXTURE_SIZE=2048`、`MIPMAP_BIAS=-2.5`、`PIXEL_THRESHOLD_NORMAL=1` 与 `PROP_MIN_COVERAGE=0.0001`。
  - **核心 GLES2 实时 AMD FidelityFX CAS（5-tap 对比度自适应锐化）**：新增 `cas_sharpen.cpp` 后处理通道，仅在边缘做自适应反振铃锐化（完整保存/恢复客机 GL 状态，位于 `eglSwapBuffers` 与悬浮菜单之前）；在 `2:SWITCH` 第 7 行新增 **`SHARPEN (CAS)`**（`OFF` / `LOW (CAS)` / `HIGH (CAS)`，默认 `LOW`，实时生效并保存至 `rr3-switch.conf` `cas_sharpen=`）。
  - **零开销可选高清车辆贴图热挂载（`rr3hd:` / `rr3hd0:` / `rr3hd1:` / `rr3hd2:`）与全 547 车 AI 超分构建管线**：在 `guest_filesystem.cpp` 中增加可选 `< 2 GiB` 分卷 RomFS（`data/hd-vehicles-1.romfs` + `data/hd-vehicles-2.romfs`，单卷兼容 FAT32 及 `build_romfs` 2 GiB 偏移边界）及散文件 `data/hd-vehicles/` 优先覆写通道，仅匹配 `files/.depot/vehicles/*.dxt.dds.z` 且无 MD5 校验冲突；配套新增 `tools/build_hd_vehicles_romfs.py`（RealESRGAN_x2plus + DirectXTex BC1/BC3 完整 Mipmap 链），并在 `2:SWITCH` 底栏以绿字实时指示高清车包激活状态。
- **游戏内一键初始化 / 重置存档与深层 I/O 线程栈修复（v0.26.0 延续）**：在 `L + R + -` → **`2:SWITCH`** 最底行保留 **`RESET SAVE (NEW GAME + BACKUP)`**（两次按 `A` 确认，自动备份至 `/switch/rr3-native-rehost/save/reset-backup/` 并加写入锁防止退出回写）；保持 `256 KiB` 最小客机线程栈与 `resolvePath` `96 B` 小栈帧，杜绝真机多场赛事后栈保护页写异常闪退。
- **「Switch Ultra」基底画质预设与自定义车手名（v0.24.0 延续）**：以桌面端 `SimRigTV.plist` + `AAA-SimRigTV-MaxEffects.feats` 全部 `190` 项着色器特性 + iOS Pro HDR/平面反射/AO/实时阴影为基础，原生解锁底座 `1920x1080`；支持 `rr3-switch.conf` `player_name=` 或 `2:SWITCH` 呼出 `swkbd` 软键盘实时改名，并附带自定义 Switch 桌面图标。
- **FMODEx 音频混音 + 流式 MP3 接入 Horizon `audout`**：引入 `minimp3` 流式解码与 WAV 混音管线，通过 48000 Hz 立体声 Int16 `audout` 输出；支持 HOME/休眠事件自动暂停音频与恢复。
- **简体中文菜单、图标字库与性能栏乱码修复**：修复 JNI 假对象引用计数与 `GlyphVector` 状态池复用，补充 `GetStringLength`/`GetStringChars` UTF-16 支持、Horizon 系统共享字体与 125,764 B 原版 `r3_symbols.ttf` 图标字库，解开 `0x12af100` 菜单 `usleep` 帧率限制。
- **快速开机与实机卡顿清理**：启动即用早期 Mesa EGL 上下文绘制 `splash_arakiw.png`（1 秒内呈现），增加本地升级合并缓存与 `stat` 缓存，分配客机工作线程到多核，并新增 `L + R + -` 游戏内改钱与 Switch 设置浮层。

<details>
<summary>当前版本自检与实测明细</summary>

- **NSP 封装与 RomFS 校验**（`tools/verify-nsp-romfs.py`）：`rr3-native-rehost.nsp` 共 `50,907,352` 字节（SHA256 `4A05E0B51BD6415C...`），Program NCA Section 1 RomFS 镜像 `45,118,396` 字节，内含 **`36` 个文件 / `45,115,260` 字节** 与 `native-switch/romfs/` 逐字节一致。
- **主机与契约测试套件**（`native-switch/tests/test_*.py` + 宿主 C++ 自测）：**73 / 73 全部通过（0 失败）**，覆盖 `kAlertPumpStackSize`/`kJavaSideThreadStackSize` `256 KiB` 栈安全与 `applyVolumeFirstAssetOrder` `noinline`、`CALLOUT_F1_GROUP` 引导卡死三层防护、`USE_PAUSE_BLUR=true` 赛道 HDR 防回归、`CAR_LOD_MAPPING` `A, 0` 锁定、双档 `8x/16x` AF/三线性开关、`cas_sharpen=` 往返、双卷 `hd-vehicles-*.romfs` 挂载、`RESET SAVE` 自动备份/写入锁、`Switch Ultra` / `ULTRA+ (EXP)` / `iOS Pro` 配置合成与 190 项 `.feats` 特性写入、`kHostMinimumStackSize`、`player_name`、`switch_platform`、`guest_currency` 与音频/防卡顿门控。
- **Cloudcell JNI 符号核验**（`tools/check-cc-symbols.py`）：**38 个已解析、16 个已知可缺失、0 个意外缺失**；`aarch64-none-elf-objdump` 核验 `resolvePath` 栈帧 `96 B`、`resolvePathImpl` 栈帧 `2,640 B`（`0xa50`）、`tryWriteHdVehicleTexturePath` 栈帧 `96 B`。
- **Eden 1080p `v0.27.2` 全量高清车包 + `ULTRA+ (EXP)` + `CAS HIGH` 实机验证**：成功挂载全 547 车超分双卷 `hd-vehicles-1.romfs`（`1,965,275,108` B，`rr3hd0:` `rc=0x00000000`）与 `hd-vehicles-2.romfs`（`1,788,129,372` B，`rr3hd1:` `rc=0x00000000`），`fsTest=1fff`、`gfx-exp-aniso` `applied=16.0`、0 MD5 报错、0 崩溃；4 台 F1/安全车 60FPS 拍照模式环绕、Laguna Seca 保时捷 911 GT3 60FPS 赛道实机车身/驾驶舱 HDR 渲染与新版 11 行 `2:SWITCH` 菜单（含金色 `DISMISS TUTORIAL (UNSTUCK)` 与绿字 `HD CAR TEXTURE PACK: ACTIVE (rr3hd)`）实测清晰无裁切。
- 此前关于主机条件变量唤醒、自动驾驶与贴图问题的历史实测记录保留在 [docs/OPEN-ISSUES.md](docs/OPEN-ISSUES.md)。

</details>

## 仓库结构

```
native-switch/          Switch 原生移植层（libnx + Mesa）
  source/               C++ 源码
  include/              头文件
  tests/                契约测试（宿主自测 + Python）
  card/                 卡上控制脚本（随包出货的那几份）
tools/                  构建与部署脚本、主机安装说明
docs/                  文档（见下）
reverse/                逆向工程材料（不进发行物）
dist/                   打包产物（不进仓库）
```

## 文档

| 文档 | 内容 |
|---|---|
| [docs/OPEN-ISSUES.md](docs/OPEN-ISSUES.md) | **主交接文档**：定位到的问题、实测数字、还在开着的项 |
| [docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md) | 功能矩阵 |
| [tools/README-hardware-test.md](tools/README-hardware-test.md) | 主机安装与验证指南（中文） |
| [PORT_PROGRESS.md](PORT_PROGRESS.md) | 逐轮时间线 |
| [REVERSE_ENGINEERING.md](REVERSE_ENGINEERING.md) | 逆向工程方法与结论 |
| [NOTICE.md](NOTICE.md) | 第三方代码与许可、合规边界 |

## 许可

本移植层代码以 **MIT** 发布（见 [LICENSE](LICENSE)）。第三方组件与其许可条款见 [NOTICE.md](NOTICE.md)。游戏本身的著作权属于 Electronic Arts；仓库不收录任何游戏内容，**发布的 NSP 里带的是客机运行时（`libRealRacing3.so` 等，取自使用者自己的应用副本），但不带游戏数据**——7 个数据卷要使用者用自己的数据包做。详见 [NOTICE.md](NOTICE.md)。

## 贡献者

- **[ArakiW](https://github.com/ArakiW)** — 项目发起与维护者
- **Claude**（`@claude`）— 前期逆向定位、帧循环与底层适配协作
- **Antigravity / Gemini**（Google DeepMind，`@gemini-code-assist`）— `v0.23.1–v0.27.2` 音频接入、开机封面、Switch Ultra / ULTRA+ 封顶画质管线（LOD 修复 / FP16 AMD CAS 锐化 / 全车 AI 超分热挂载）、真机帧率优化、F1 引导防卡死三层修复、标准频率与栈溢出修复、一键重置存档、自定义车手名、操控与改钱面板及发布维护协作

## 致谢

- [devkitPro](https://devkitpro.org/) — Switch 开发工具链
- [libnx](https://github.com/switchbrew/libnx) — Switch homebrew 库
- [Mesa](https://mesa3gl.org/) — GL 实现
- [minimp3](https://github.com/lieff/minimp3) — 流式 MP3 解码（CC0 1.0）
- 所有提供反馈和日志的用户

## 支持作者

本项目 100% 免费开源（打赏纯属自愿，不售卖任何游戏文件或付费功能）。如果你喜欢这个项目，欢迎请我喝一瓶冰可乐：

[![Ko-fi](https://img.shields.io/badge/Ko--fi-请我喝冰可乐%20%7C%20Buy%20me%20a%20Cola-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/arakiw)
