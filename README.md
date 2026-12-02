# Real Racing 3 → Nintendo Switch

把 Android 版 Real Racing 3 逆向移植成 Switch 原生程序。

> 仓库里只有移植层的源码。游戏本身的代码和数据来自你自己的那份应用。详见 [NOTICE.md](NOTICE.md)。

[English](README_EN.md) | 简体中文

![Status](https://img.shields.io/badge/status-v0.24.0-brightgreen)
![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-red)
![Language](https://img.shields.io/badge/language-C%2B%2B-blue)
![License](https://img.shields.io/badge/license-MIT-blue)
![Repo](https://img.shields.io/badge/repo-source%20only-brightgreen)

---

## 现在能干什么

**开机 1 秒内出图、进菜单、简体中文与图标正常显示、Switch Ultra 超高画质与自定义车手名、选车进比赛、手柄/触屏/陀螺仪开车、声音输出与内置改钱均已可用。**

| | |
|---|---|
| 启动封面与游戏主界面 | ✅（开机 1 秒内显示 ArakiW 启动封面，预合并本地资源缓存） |
| 简体中文菜单与字库/图标渲染 | ✅（修复 JNI 对象池与 GlyphVector 状态池复用，补全图标字库与性能栏显示） |
| 「Switch Ultra」超高画质与 1080p 视图 | ✅（默认融合 `SimRigTV` 高模、`AAA-SimRigTV-MaxEffects.feats` 190 项着色器与 iOS Pro 光影，底座默认原生 `1080p`，支持 `2:SWITCH` 内热切） |
| 自定义个人资料用户名补丁 | ✅（`rr3-switch.conf` `player_name=` 或 `L + R + -` -> `2:SWITCH` -> `PLAYER NAME` 系统软键盘实时改名） |
| 选车、进入比赛（多赛事/赛道） | ✅（支持勒芒、F1、FE、WRC 拉力、GT3、NASCAR 等赛事） |
| 手柄、触屏与陀螺仪体感驾驶 | ✅（左摇杆 / SixAxis 体感转向、`ZR` 油门、`ZL` 刹车、掌机触屏、HD 震动） |
| 音乐和音效（FMODEx + audout） | ✅（WAV + 流式 MP3 混音接通 Horizon `audout`，支持休眠自动静音暂停） |
| 游戏内改钱与 Switch 设置悬浮菜单 | ✅（主菜单按 `L + R + -` 呼出：`R$`/金币/`M$` 修改保存 + 画质/硬件/改名调节） |
| 分辨率与系统生命周期 | ✅（底座 `1080p` / 掌机 `720p` 自动切换，支持 `HOME`/休眠恢复及 `swkbd` 软键盘） |
| 自己开完一整圈，圈数正常计 | ✅ |

各项功能盘点见 [docs/FEATURE-MATRIX.md](docs/FEATURE-MATRIX.md)。

## 怎么装

1. 去 [Releases](https://github.com/ArakiW/rr3-switch/releases/latest) 下载 **`rr3-native-rehost.nsp`**（`v0.24.0` 为 `50,891,480` 字节）
2. 用 NSP 安装器装上（DBI / Tinfoil / Awoo / NSz，或 hbloader + sigpatches）。装完它就是一个「游戏」，从主菜单直接点开
3. **游戏的数据不在包里**——7 个数据卷（单个均 `< 2 GiB`，原生兼容 FAT32 与 exFAT）需要用你自己的数据包制作并放到 TF 卡 `/switch/rr3-native-rehost/data/`，见**[tools/README-hardware-test.md](tools/README-hardware-test.md)** §10.8
4. 不想装 NSP 就用同一个 Release 里的 **`rr3-switch-app-20261202-v0.24.0.zip`**（`99,075,577` 字节：NSP + NRO + `rr3.romfs` + 卡片控制脚本与安装说明），解压覆盖到 TF 卡根目录，再用 Homebrew Launcher 启动
5. **基本操作**：
   - **驾驶**：左摇杆（或开启体感后倾斜机身）转向，`ZR` 油门，`ZL` 刹车
   - **视角 / 暂停 / 提示框**：`Y` 或 `-` 切换视角，`+` 暂停比赛；赛前「车手辅助」弹窗按 `A` / `B` / `ZR` 或触屏点「确定」
   - **游戏内 Switch 菜单 / 改钱工具**：在主菜单同时按 **`L + R + -（减号）`** 呼出，`L` / `R` 切换 **`CURRENCY`**（修改 `R$` / 金币 / `M$`、重置 `M$` 每日上限、按 `X` 一键预设、按 `A` 写入存档）与 **`SWITCH`**（实时调节 HD 震动、陀螺仪体感开关与灵敏度、分辨率模式、`GRAPHICS` 画质预设与 `PLAYER NAME` 软键盘改名，自动保存到 `rr3-switch.conf`）
   - **退出**：正常退出请直接按 `HOME` 键关闭软件；紧急强制退出组合键为 `L + R + ZL + ZR + + + -`

**包里有什么、没有什么**（实测，`v0.24.0` 的 NSP）：客机运行时（`libRealRacing3.so`、`libfmodex.so`、`libc++_shared.so`、`libNimble.so`）、界面字体、开机封面（`splash_arakiw.png`）与 `.depot` 文本**都在包里**（RomFS 共 `36` 个文件 / `45,115,260` 字节）；**游戏数据（7 个数据卷）不在包里**，需要你自己制作。详见 [NOTICE.md](NOTICE.md)。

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

## 最近修好了什么（v0.24.0）

- **「Switch Ultra」独一份超高画质预设（默认启用）**：以桌面端 `SimRigTV.plist` 为高模基底，叠加 `AAA-SimRigTV-MaxEffects.feats` 全部 `190` 项着色器特性（包含金属漆颗粒 `SPEC_FLAKES`、车身泥污 `DIRT` 等），并启用 iOS Pro 级光影与材质管线（`CAR_PLANAR_REFLECTION` 平面车身反射、`CAR_AMBIENT_OCCLUSION` 车身 AO、车内与实时车身阴影、HDR 后处理与自动曝光、环境贴图动态模糊、景深 DoF、各向异性过滤 AF、`2048` 车漆与 `1024` 贴花/立方体贴图、`AA_LEVEL=4`、`MIPMAP_BIAS=-2.0`、`USE_PBR_WATER`、`USE_PAUSE_BLUR`），同时保留 `AndroidHigh` 安全 2D UI 布局不破版；原生解锁 `1920x1080` 视图并在 `2:SWITCH` 菜单第 5 行提供 **`GRAPHICS`** 切换（`SWITCH ULTRA` / `IOS PRO` / `STOCK / CFG`），程序缓存上限同步翻倍（`2048` 项 / `32 MiB`）。
- **个人资料自定义车手用户名补丁**：新增二进制名称读取拦截与配置持久化支持，支持在 `rr3-switch.conf` 填写 `player_name=`（兼容 UTF-8 中英文，留空则回退默认 `Guest`），也可在 `2:SWITCH` 菜单第 6 行选择 **`PLAYER NAME`** 调起 Switch 原生系统软键盘（`swkbd`）实时改名。
- **Switch 桌面图标与 NSP WSL 自动打包**：更新自定义 `Real Racing 3` Switch 桌面图标（`icon.jpg` / `icon.bmp`），`Pack-NativeSwitchNsp.ps1` 新增 `-WslDistro` 与可用发行版自动探测逻辑，避免因默认 WSL2 环境不可用导致的 Stage 2 打包失败。
- **FMODEx 音频混音 + 流式 MP3 接入 Horizon `audout`**：引入 `minimp3` 流式解码与 WAV 混音管线，通过 48000 Hz 立体声 Int16 `audout` 输出；支持 HOME/休眠事件自动暂停音频与恢复。
- **简体中文菜单、图标字库与性能栏乱码修复**：修复 JNI 假对象引用计数与 `GlyphVector` 状态池复用，补充 `GetStringLength`/`GetStringChars` UTF-16 支持、Horizon 系统共享字体与 125,764 B 原版 `r3_symbols.ttf` 图标字库，解开 `0x12af100` 菜单 `usleep` 帧率限制。
- **快速开机与实机卡顿清理**：启动即用早期 Mesa EGL 上下文绘制 `splash_arakiw.png`（1 秒内呈现），增加本地升级合并缓存与 `stat` 缓存，分配客机工作线程到多核，并新增 `L + R + -` 游戏内改钱与 Switch 设置浮层。

<details>
<summary>当前版本自检与实测明细</summary>

- **NSP 封装与 RomFS 校验**（`tools/verify-nsp-romfs.py`）：`rr3-native-rehost.nsp` 共 `50,891,480` 字节，Program NCA Section 1 RomFS 镜像 `45,118,396` 字节，内含 **`36` 个文件 / `45,115,260` 字节** 与 `native-switch/romfs/` 逐字节一致。
- **主机与契约测试套件**（`native-switch/tests/test_*.py` + 宿主 C++ 自测）：**73 项全部通过（0 失败）**，覆盖 `Switch Ultra` / `iOS Pro` 配置合成与 190 项 `.feats` 特性写入、`player_name` 契约、`switch_platform` 分辨率/体感/HD 震动/软键盘、`guest_currency`、`fmod_audout`、`mp3_decoder`、JNI 生命周期与 `GlyphVector` 状态池、防卡顿门控等。
- **Cloudcell JNI 符号核验**（`tools/check-cc-symbols.py`）：**38 个已解析、16 个已知可缺失、0 个意外缺失**。
- **Eden 实机级联冒烟（`Switch Ultra` 1080p）**：实测以 `1920x1080` 底座视图成功载入 `SwitchUltra` `.plist`（`6808/6808` B，42 项叠加）与 `AAA-SimRigTV-MaxEffects.feats`（`10409/10409` B），安装 `player_name` 补丁，推进 2399 帧、22941 次绘制、0 着色器编译/链接错误及 0 内存异常。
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
- **Antigravity / Gemini**（Google DeepMind，`@gemini-code-assist`）— `v0.23.1–v0.24.0` 音频接入、开机封面、Switch Ultra 超高画质与自定义车手名、操控与改钱面板、图标素材及发布维护协作

## 致谢

- [devkitPro](https://devkitpro.org/) — Switch 开发工具链
- [libnx](https://github.com/switchbrew/libnx) — Switch homebrew 库
- [Mesa](https://mesa3gl.org/) — GL 实现
- [minimp3](https://github.com/lieff/minimp3) — 流式 MP3 解码（CC0 1.0）
- 所有提供反馈和日志的用户
