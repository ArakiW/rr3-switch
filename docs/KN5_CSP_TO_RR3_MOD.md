# 加密 KN5 → 真实赛车 3 车模 / 赛道 转换器

把 **CSP（Custom Shaders Patch）加密的 Assetto Corsa 车辆与赛道**转成
**Real Racing 3（Switch）** 可直接安装的车模包 / 赛道包。

有些 AC 车模作者会把 3D 模型用 CSP 加密后再发出来：`.kn5` 文件本身还是
明文 KN5，但**顶点坐标被扰动**、**法线被镜像**、**贴图被换成占位图**，
真正的数据放在文件尾部追加的 sidecar 表里。游戏里由 CSP 在运行时还原。
本工具把同样的还原过程搬到离线，产出普通 KN5，再交给既有的
AC → RR3 管线生成车模 / 赛道。

## 快速开始

```powershell
# 整台车（推荐：物理参数、皮肤、UI 元数据都从原车目录取）
py -3 tools/kn5_to_rr3_car.py "C:\AC\content\cars\dxx_asurada_d" -o "D:\rr3-sdmc"

# 指定 RR3 母车（决定车模文件落在哪个 vehicles/<donor>/ 槽位）
py -3 tools/kn5_to_rr3_car.py "C:\AC\content\cars\dxx_asurada_d" -o "D:\rr3-sdmc" --donor 2018_porsche_911_gt3_rs

# 只解密，不生成 RR3 车模
py -3 tools/kn5_to_rr3_car.py "C:\AC\content\cars\dxx_asurada_d" -o "D:\out" --decrypt-only

# 查看一个 .kn5 是不是加密件（不解密）
py -3 tools/ac_kn5_csp.py probe "C:\AC\content\cars\dxx_asurada_d\asurada.kn5"

# 只解密一个 .kn5（不带整台车的目录）
py -3 tools/ac_kn5_csp.py decrypt "C:\...\asurada.kn5" -o "D:\out"

# 整条赛道（赛道目录里每个 .kn5 都可能是加密件，转换时自动逐个解密）
py -3 tools/ac_mod_converter.py track "C:/AC/content/tracks/st_cdtf_circuit" -o "D:/rr3-sdmc" --layout main_Layout

# 赛道 + 运行时捕获的贴图覆盖（受保护贴图解不开时用外部图片顶上）
py -3 tools/ac_mod_converter.py track "C:/.../st_cdtf_circuit" -o "D:/rr3-sdmc" --texture-override "C:/.../csp_texture_overrides.tsv"

# 允许部分模型解不开（赛道会缺这几块，但其余部分照常产出）
py -3 tools/ac_mod_converter.py track "C:/.../st_cdtf_circuit" -o "D:/rr3-sdmc" --allow-partial-track

# 手动指定盐（自动推导失败时用；给了就是唯一候选，不再回落）
py -3 tools/ac_mod_converter.py track "C:/.../st_cdtf_circuit" -o "D:/rr3-sdmc" --salt "car model/st_cdtf_circuit"

# 盐推不出来时：用统计重建近似还原几何（不是解密；路面贴图仍是占位图）
py -3 tools/ac_mod_converter.py track "C:/.../st_cdtf_circuit" -o "D:/rr3-sdmc" --approximate-geometry
```

GUI 与单文件 EXE（`tools/ac_mod_converter.py`、`dist/AC2RR3Converter-v0.35.0.exe`）
走同一条路径：选车目录后自动探测 CSP 信封、解密、再转换，不需要额外操作。
EXE 里已经打包了解密器和密钥表（`--hidden-import ac_kn5_csp` +
`--add-data csp_key_table.json`），已在真实加密车与加密赛道上跑通整条链路。

另外发布**两个独立单文件程序**，各自只处理一种资产：

| 程序 | 处理对象 | 说明 |
|---|---|---|
| `dist/AC2RR3TrackDecoder-v0.35.0.exe` | AC 赛道目录（`content/tracks/<track>`） | 界面只显示赛道类型；给车目录会直接报错退出 |
| `dist/AC2RR3CarDecoder-v0.35.0.exe` | AC 车辆目录（`content/cars/<car>`） | 界面只显示车辆类型；给赛道目录会直接报错退出 |

两者内部是同一套代码，构建时用环境变量 `AC2RR3AppMode` 锁死资产类型
（`tools/build_ac_decoder_exes.py`），类型不匹配时退出码 2，不会转出半成品。
命令行参数与合一版一致：`car` / `track` / `inspect` / `list-donors` / `gui`。

产物结构与普通 AC 转换完全一致：

```
<输出根>/mods/cars/<mod_id>/
    mod.json
    files/.depot/vehicles/<donor>/
        <donor>_a.m3g … <donor>_h.m3g       各级 LOD 车体
        <donor>_shared.m3g                   共享件（左前轮等）
        <donor>_int_a.m3g / _int_b.m3g       内饰
        <donor>.points / <donor>_int.points  灯光/后视镜/排气/驾驶员锚点
        <donor>_ext.dxt.dds.z 等             贴图（DXT1/DXT5 + zlib）
        livery/…                              涂装

<输出根>/mods/tracks/<mod_id>/
    mod.json
    files/.depot/Tracks/<donor>/
        processed/high/<donor>.m3g           赛道可视几何
        <donor>_minimap.m3g                  小地图
        <donor>.fmc / .pvs / .spline         碰撞 / 可见性 / 样条
        lightmaps/… shadowMaps/…             光照与阴影贴图
```

解密中间产物缓藏在 `<输出根>/.csp_decrypt/<资产名>/`（点目录，不污染安装目录）；
加密车只解一次，之后重复转换直接复用缓存。**缓存与盐绑定**：换了 `--salt`
不会命中旧缓存，会重新解密。

**装到 SD 卡**：把 zip 里的 `mods/` 解到 `rr3-native-rehost/` 下，得到的路径正好是
端口读取的 `sdmc:/switch/rr3-native-rehost/mods/<类型>/<id>/…`。
（布局与 mod.json 字段已按 `native-switch/source/mod_manager.cpp` 逐条核对，
但**没有在真机或游戏里实际加载过**——这一步需要你插卡验证。）
要不要立即启用这台车由你决定：不写配置也能在游戏内的车模菜单里选；
想让启动就生效，CLI 加 `--activate`（GUI 也有同名开关），它会把
`active_car_mod=<id>` 写进 `<输出根>/rr3-switch.conf`。

## 工作原理

文件被拆成四段：

```
body      明文 sc6969 KN5（顶点被扰动、法线被镜像、贴图被占位）
sidecar   条目表：i32 nameLen + name + i32 dataLen + data
          末尾还有 4 字节的 magic 长度前缀（u32 = 30）
tail      30 字节 "__AC_SHADERS_PATCH_KN5ENC_v1__"
          + u32 sidecar_offset + u32 enc_version
```

**注意**：sidecar 区域最后那 4 字节 `1e 00 00 00` 是尾部 magic 的长度前缀，
不是条目数据。解析时必须先剥掉它，否则最后一个条目会被当成畸形数据丢掉。

每台车的密钥：

```
key_id  = u32(k_payload[0:4]) ^ u32(iv[0:4])    # 查表得到 32 字节 matrix
aes_key = matrix，再把 salt 循环 XOR 进去          # salt = "car model/<车文件夹名>"
plain   = AES-256-CBC-PKCS7(cipher, aes_key, iv)
```

贴图：`zlib(d_payload XOR plain)` 得到 DDS。

**顶点掩码**：每个网格一份掩码，CSP 实际存的是 **2048 字节的周期图案**
（网格顶点数超过 2048 时按循环取用；顶点数更少时掩码长度就等于顶点数）。
掩码的 8 个位含义（来自 CSP 的 `ApplyMaskV1`，逐位核对过）：

| 位 | 作用 |
|---|---|
| 0 / 1 / 2 | X / Y / Z 位置各 ±delta（位=1 取 -delta，位=0 取 +delta） |
| 3 / 4 / 5 | 法线 X / Y / Z 分量取反 |
| 6 / 7 | U / V 取 `1 - u`（镜像） |

delta 在 enc_version 1 时是 0.03，否则取 sidecar 里的 `ver.<mesh>.f`。

**残差校验**（解密器内置的最后一道闸）：恢复后的顶点与受保护顶点之差，
必须**恰好等于该顶点掩码位预测的 ±delta**。真实样本上逐顶点最大偏差
**2.79e-08**（float32 舍入量级）。轴映射错、位序错、delta 错、掩码贴错网格，
都会在第一个顶点上暴露。校验不过默认**拒绝出文件**（`--allow-unverified` 可放宽）。

解密产物是**普通 KN5**，所以下游 `ac_kn5.py` / `ac_to_rr3_car.py` / `ac_to_rr3_track.py`
一行都不用改。

### 赛道：盐是「资产级」的，不是「文件级」的

车和赛道的差别在于 **salt 的来源**。CSP 官方 wiki（KN5 Encryption 页）写明：
加密器要求 KN5 **留在它原本所在的文件夹里**，salt 由文件夹名决定。
实测与这个说法一致：

| 资产 | salt | 说明 |
|---|---|---|
| 车 dxx_asurada_d | `car model/dxx_asurada_d` | 文件夹名 |
| 赛道 0s/1g/2h/3w2/4ma/5b | `car model/st_cdtf_circuit` | 文件夹名，6 个分块共用 |
| 赛道 6t | 贴图用 `car model/st_cdtf_circuit`，**掩码是另一个盐** | 同一文件内贴图与掩码可以不同盐 |
| 赛道主模型 st_cdtf_circuit.kn5 | **未知** | 贴图与掩码都不是上面的盐 |

因此解密器把**贴图盐**与**掩码盐**分开解析：

* 贴图：靠 payload 自验证（XOR 之后再 inflate，必须是合法 DDS/PNG）。
* 掩码：靠**独立判据**——恢复后的法线与三角绕向是否一致。
  正确的盐给出 ~100%，错误的盐给出 ~50%（掩码里的翻转位是随机的）。
  这个判据已用正负对照校验过：3w2 用正确盐 **100.00%**，换成随便一个错误盐 **47.07%**。
  模型小到没有足够三角面时绕向判据用不了；这时**只接受贴图搜索验证过的那个盐**
  （贴图 payload 能自证），不接受任意候选 —— 否则会产出一个几何是垃圾、却看不出问题的模型。
  这种情况下报告里会写明「几何未独立验证」。

**绕向判据是本项目目前唯一独立于实现的证据**。残差校验不独立：
它比较的是「用同一份掩码恢复出来的值」和「掩码预测的值」，掩码本身错时仍自洽通过。

**盐必须自证**：只有贴图能 inflate 出合法 DDS/PNG 的候选才算命中。曾经有过一个
「fallback」——把第一个能 inflate 出来的候选当作命中——但随机字节 inflate 偶尔也会成功，
于是**三角面不够、绕向判据用不上的小模型会被用垃圾几何 + 垃圾贴图当成解密结果发出去**
（实测会随机复现）。现在盐错就是没有盐：宁可失败，也不发垃圾。

## 实测

### 车（Asurada，enc_version=1，66 网格 / 39 贴图）

| 项目 | 结果 |
|---|---|
| 贴图还原 | 39/39，落盘文件全部为合法 DDS（car.dds 5.6MB、col.dds 22MB、INTERNAL_Glass.dds 10MB…） |
| 顶点掩码 | 66/66 应用，118,238 顶点、179,773 三角面 |
| 残差校验 | max deviation **2.79e-08**（float32 舍入量级） |
| 法线与三角绕向一致性 | 加密前 **50.01%** → 解密后 **99.99%**（掩码符号方向正确） |
| 与同车**未加密** collider.kn5 交叉校验 | 车身宽 2.6015m vs collider 2.5958m（差 **5.7mm**） |
| 整体尺寸（RR3 空间） | 宽 3.491m × 高 1.589m × 长 4.791m（**含尾翼/翼子板**；裸 `car` 网格宽 2.6015m、高 1.082m） |
| 轮胎 / 轮辋 | TYRE_LF 直径 0.705m、RIM_LF 直径 0.504m |
| 端到端 | 产出 RR3 车模包，LOD_A 96,028 顶点 / 86,536 三角面，轴距 2.917m |
| 包完整性 | 21/21 个 `.dxt.dds.z` 容器可解压且为合法 DDS；11/11 个 `.m3g` 通过 Adler32 + 段结构 + 32,000 顶点上限校验；共 37 个文件 / 19.4MB |
| 涂装图集 | ext 2048²、均值 RGB(0.39, 0.15, 0.15)、8,870 种颜色；misc/wheel/cab/int 均 std>0.16 |
| 物理参数 | 780kg / 835.9bhp / 962.5Nm / RWD / 291.6km/h（从原车 `data/` 读出，未硬编码） |
| EXE 路径 | `AC2RR3Converter-v0.35.0.exe` 实跑这台车**和**这条赛道，exit=0；车 **37 个文件 / 19,436,895 B**，赛道（近似几何配置）**165 个文件 / 21,711,681 B**，两者与 Python 路径**同名同尺寸 0 差异** |

### 第二个资产族（加密赛道 st_cdtf_circuit / 3w2.kn5）

用来证明解法不是「只对这一台车调参」：完全不同的 key id（0xB851FAE8）、
不同 salt、不同规模。

| 项目 | 结果 |
|---|---|
| 贴图 / 掩码 | 18/18 贴图、133/133 掩码，1,007,877 顶点全部还原 |
| 残差校验 | max deviation 2.93e-05（该文件坐标量级大，float32 量化所致，仍在容差内） |
| 法线与三角绕向一致性 | 加密前 **49.71%** → 解密后 **100.00%**（624,841 三角面） |

### 赛道（st_cdtf_circuit，9 个 KN5，main_Layout 布局）

9 个模型里 **8 个带 CSP 信封**，1 个（`4m.kn5`）是明文 KN5。
8 个加密件的 **key id 全部是 0xB851FAE8**（在 83 项密钥表内），
所以本赛道的卡点**只在 salt**，与密钥表覆盖无关。

| 模型 | enc | 贴图 | 掩码 | 绕向一致率 | 结论 |
|---|---|---|---|---|---|
| 0s.kn5 | v1 | 1/1 | 39/39 | 未验证（网格 <300 索引） | 可解，几何未独立验证 |
| 1g.kn5 | v1 | 2/2 | 3/3 | 100% | 可解 |
| 2h.kn5 | v1 | 6/6 | 16/16 | 100% | 可解 |
| 3w2.kn5 | v1 | 18/18 | 133/133 | 100% | 可解（1,007,877 顶点） |
| 4m.kn5 | — | 明文 KN5（24 张贴图） | — | — | 直接可用 |
| 4ma.kn5 | v1 | 3/3 | 76/76 | 100% | 可解 |
| 5b.kn5 | v1 | 30/30 | 73/73 | 100% | 可解 |
| 6t.kn5 | v1 | 2/2 | 解出但判据 50.56% | 50.56% | 掩码盐未解出（贴图可解） |
| st_cdtf_circuit.kn5（主模型） | v1 | **0/35** | 151/151（统计重建） | — | 贴图与掩码盐均未解出；加 `--approximate-geometry` 后几何可近似还原 |

端到端两种配置（母车槽位 hatch-indy / ID 22，赛道长 3195m）：

| 配置 | 进管线的模型 | 产物 |
|---|---|---|
| `--allow-partial-track`（严格） | 6/8 解密 + 1 明文 | **191 块 / 389,847 顶点 / 497,534 三角面 / 60 贴图**；148 个文件 / 19,015,041 B；`rr3-csp-track-st_cdtf_circuit-strict.zip` = 10,099,814 B / 156 条目 |
| 再加 `--approximate-geometry` | 7/8（主模型走统计重建）+ 1 明文 | **267 块 / 420,060 顶点 / 539,650 三角面 / 77 贴图**；165 个文件 / 21,711,681 B；`rr3-csp-track-st_cdtf_circuit-approxroad.zip` = 11,700,357 B / 173 条目 |

两个交付包都做了容器级校验：车 **21/21** 个 `.dxt.dds.z` 解压出合法 DDS
（2048²×11、512²×6、1024²×2…）、**11/11** 个 `.m3g` 通过 Adler32 + 段结构 +
32,000 顶点上限校验；赛道（近似）**152/152** 个贴图容器合法、**3/3** 个 `.m3g`
通过校验，其中 `hatch.m3g` 含 267 个网格 + 77 个贴图引用，与 `mod.json` 的
`chunks=267` / `textures=77` 对得上。

严格包里**路面主体是缺的**：合并时分类为 road 的顶点只有 7,656 个（路面在主模型里），
racing line（ai/fast_lane.ai、pit_lane.ai）与碰撞网格是有的，所以能进赛道但没有路面。

加 `--approximate-geometry` 后，主模型的 151 个网格（211,844 顶点）以统计重建补进来，
**road 顶点从 7,656 涨到 132,570**，包才有完整路面 —— 但那 35 张路面贴图仍是 1×1 占位图，
路面会是纯色。

#### 一个重要事实：这 9 个加密件就是本机 AC 安装里的同一份文件

`E:\SteamLibrary\steamapps\common\assettocorsa\content\tracks\st_cdtf_circuit`
里的 9 个 KN5，与 AC-SWITCH `generated/authorized_acmod_20261023A/source/` 下的
9 个文件**逐字节相同**（sha256 一致），mtime 也一致：

| 文件 | 大小 | mtime | 状态 |
|---|---|---|---|
| 0s/1g/2h/3w2/4m/4ma/5b/6t.kn5 | 与 mod 源一致 | 2025-07-16 | 一次性批量处理过 |
| st_cdtf_circuit.kn5（主模型） | 51,444,056 | **2026-09-12** | 晚一年多、单独处理 |

也就是说，**这台机器上跑的 AC 里，成都赛道本身就是被 CSP 加密过的**。
按 CSP 的规则（盐 = 文件夹名）在游戏里解：
8 个分块模型的盐就是 `car model/st_cdtf_circuit`，能解开；
主模型的盐对不上 → **游戏里主模型的 35 张路面贴图与几何都没被还原**。

#### 运行时捕获印证了这一点

CSP 运行时捕获（`generated/csp_texture_capture/20261023_034901/manifest.csv`，97 条）
把这条赛道抓了 96 张贴图：

| 状态 | 数量 | 归属 |
|---|---|---|
| `captured_requires_pixel_validation`（全分辨率） | 60 | 6 个分块模型 |
| `constant_1x1_requires_audit`（1×1 常量） | 36 | **主模型的 35 张全在内**，另 1 张是 5b 的 door_cdtk_NM.dds |

即：主模型的 35 张路面贴图在运行时抓到的都是 **1×1 常量**，而 6 个分块模型
抓到的是全分辨率真图。这有两种解释，本项目无法在离线区分：

1. **大概率**：CSP 在运行时同样解不开主模型的盐 → 用户现在在游戏里看到的成都路面
   就是一片纯色，路面几何也带着 ±3cm 噪声和镜像法线。
2. 小概率：捕获钩子在这批贴图上先于 CSP 的替换生效（但钩子对 60 张分块贴图是有效的）。

无论哪种，结论一致：**主模型的路面贴图离线拿不到**，除非拿到它加密时的文件夹名。

#### 主模型为什么解不开：已逐项排除的可能

1. **不是密钥表缺项**：9 个模型的 key id 都是 0xB851FAE8，在表内；
   把 83 个矩阵全试一遍（贴图看 zlib 头、掩码看绕向）没有一个能解主模型。
2. **不是载荷结构不同**：主模型 sidecar 结构与 3w2 完全同构
   （`tex.*` 四件套 + `ver.*` 三件套，`.k`=4 字节、`.i`=16 字节，
   贴图密文恒为 2064 字节），body 里 35 张贴图槽全是 70 字节 PNG 占位图，
   必须靠 sidecar 还原。
3. **不是盐能从文件里推出来**：主模型 body 里**不含任何赛道名**
   （连 `st_cdtf_circuit` 都搜不到），盐不是文件自带信息。
4. **不是编码问题**：utf8 / utf16-low、83 个矩阵、12 种掩码位映射全部试过。
5. **不是判据失灵**：3w2 正对照 100.00%、错误盐 47.07%，6t 49.80%。
6. **不是掩码可跨模型借用**：133 个分块掩码两两 sha256 **零重合**，
   掩码是每个网格独立生成的；把别的模型的掩码套到主模型上，绕向一致率
   最高只有 **55.61%**（随机水平）。
7. **不是噪声有可利用结构**：真值掩码统计显示 8 个位的置位率都是 ~50%，
   256 种字节值等概率出现，相邻顶点的同位一致率 0.488–0.498（完全无关），
   即掩码是真随机字节，没有任何可推导的规律。

**盐的搜索结果**（两轮穷举**都跑完了**，都是 0 命中）：

| 搜索空间 | 规模 | 用时 | 命中 |
|---|---|---|---|
| 文件夹名 / 文件名 × 13 种前缀（`car model/`、`track model/`、`car/`、`tracks/`…） | 3,611,374 | 约 68 分钟 | **0** |
| `car model/<文件夹>:<base64(sha256(data.acd))>`（CSP 的 acdchecksum 变体），本机 669 个 data.acd | 6,061 | 365 秒 | **0** |

搜索空间 = 本机可见的 **277,798 个基名**（目录名 + 文件名）× 13 种前缀。
第一轮跑到 3,100,000 条时撞上后台任务 1 小时上限，补跑剩余 511,374 条后仍然
0 命中（脚本收尾输出 `DONE: []`）。

另一轮更早的、只覆盖 4,249 个 acd 变体的脚本在 900 秒超时被**中止**（不是跑完），
那一版的数据不再引用。

**这个 0 命中的边界要说清楚**：它只覆盖「盐能从本机可见的文件/目录名推出来」
这一类。如果作者当初把模型放在一个我们机器上不存在的目录里（很可能，比如作者的
工程目录），那这个枚举空间里永远不会有它 —— 换句话说，**0 命中证明的是
「盐不在可枚举空间里」，而不是「盐不存在」**。

结论：**主模型的盐必然不等于 `car model/st_cdtf_circuit`**（贴图与掩码的
自验证与绕向判据都已排除）。按 CSP 的规则反推，它当初所在的文件夹名不是
`st_cdtf_circuit` —— 这也解释了它为什么在 2026-09-12 被单独处理。
要解出来，只需要那个文件夹名。

#### 免盐几何重建：能补出路面，但不是解密

既然顶点在明文 body 里、只是被 ±3cm 噪声和镜像法线污染，理论上可以不靠盐
把几何还原出来。做法（`tools/csp_mask_solver.py`）：

* 位置：每轴一个二元问题（取 X+δ 还是 X−δ），用 ICM 最小化边长能量；
* 法线：与「由恢复后顶点算出的几何法线」逐分量比对符号，决定是否取反；
* UV 镜像位：按 UV 三角形朝向与网格主朝向的一致性投票。

在**盐已知**的模型上实测（与真值逐位比对）：

| 模型 | 位置位 | 法线位 | UV 位 | 位置误差（3D 均值） | 受保护原值 |
|---|---|---|---|---|---|
| 3w2.kn5（100.8 万顶点） | 62.9% | 79.2% | 49.6% | 0.0536m | 0.0520m |
| 5b.kn5 | 65.0% | 81.0% | 49.6% | 0.0512m | 0.0520m |
| 2h.kn5 | 57.2% | 83.1% | 49.0% | 0.0598m | 0.0520m |
| 4ma.kn5 | 71.9% | 79.3% | 49.2% | 0.0432m | 0.0520m |
| 1g.kn5 | 75.7% | 97.4% | 49.1% | 0.0369m | 0.0520m |
| 合成平面网格 40×40 | 位全反但几何对 | — | — | **0.0034m**（受保护 0.0300m） | 0.0300m |

读法：**在有曲率、有细节的真实几何上它只是打平**（误差与受保护原值同量级，
还因为目标函数偏「更平」而略微过度平滑）；**在平面上它几乎完全还原**
（误差降 89%）。

**主模型的近似几何质量，在本地无法独立验证。** 这是目前最大的一个
「不可判定点」，两层原因：

1. **没有真值**。位置位的准确率只能在盐已知的模型上测（上表 57%–76%）。
   主模型的盐解不出来，就没有可比对的基准。
2. **唯一那个本来能用的判据，在这里是同义反复**。绕向一致率（法线 vs 三角绕向）
   对**真解密**是独立判据（掩码来自 AES，与几何无关；3w2 实测 49.71% → 100.00%）。
   但在**统计重建**下不成立：`csp_mask_solver.reconstruct_vertex_mask()` 的法线位
   是拿「由重建后顶点算出的几何法线」逐分量比符号得到的
   （`normal_flip = (normals * geo) < 0`，`geo` 来自同一份 positions+indices），
   再拿重建后的法线去和同一份 positions+indices 求出的面法线比，自然 ~100%。
   主模型实测确实是 49.89% → **97.36%**（≥100 三角面的 119 个网格：50.41% → **98.31%**，
   路面类 55 个网格：50.30% → 96.55%），但这个数**只能说明逐分量符号匹配自洽，
   不能当作法线正确的证据**。

能说的只有这么多：重建后的法线与三角绕向**自洽**，其中 19 个 `1KERB_SUBA*`
（路肩，936–2,838 三角面）落在 88.2%–94.5%，另有 1 个 70 三角面的网格 ——
这些带细节的部分连「自洽」都不稳，与「真实曲率几何上只能打平」的结论一致。

**位置则完全没有证据**：按盐已知模型的实测外推，重建后的位置误差约
**0.037–0.060m**，与被保护的原始值 **0.052m** 同一量级 ——
即「去掉一部分噪声，同时引入同等量级的偏差」：路面大概不会抖，
但不保证和原版逐点吻合。要确认只能在真机上看。

**UV 位基本没有信号**（实测 49%–50%，与随机同级）。这一项不影响外观，
因为近似模式只用在「贴图也解不开」的模型上，那些模型的贴图本来就是 1×1 常量。

能量诊断也印证了过度平滑：3w2 上 **E(解) < E(真值)**（88,706 vs 95,382），
求解器收敛到的是一条比真值更光滑的曲面，而不是真值本身。

因此这个功能做成**显式开关**（`--approximate-geometry`，默认关），并且：

* 只在「贴图也解不开」的模型上启用（那种模型本来就显示占位贴图，
  UV 被镜像看不出来）；
* 报告里标 `[GEOMETRY APPROXIMATE]`，并写明「NOT decrypted」；
* 6t.kn5 不适用（它的贴图能解开，UV 被镜像会看得出来），所以树仍然缺失。

#### 一个重要推论：几何其实不依赖盐

CSP 保护的是「法线镜像 + 顶点 ±0.03 扰动 + 贴图占位」，而**顶点与法线本体
在明文 body 里**。所以：

* AC-SWITCH 的 cook 工具能直接读主模型 body 并导出几何
  （`generated/.../cooked/content/tracks/st_cdtf_circuit/main_Layout/switch_scene.acsd`，56.8MB），
  说明**几何不依赖盐**。
* 缺的是掩码带来的两件事：法线镜像、每顶点 ±0.03 的位置噪声。
  法线可以**从三角绕向反推**（与存储法线反向即被镜像过），位置噪声需要
  按「恢复后曲面更平滑」求解 —— 上表说明这条路的精度只够去噪，不够还原。

### 本机加密资产普查

本轮重跑了一遍（扫 `E:\AI\AC-SWITCH\generated` + `release` 下 **2,048 个 `.kn5` 文件，
按内容 sha256 去重后 1,354 个**，3 个文件权限受限、跳过）：

| 分类 | 唯一资产数 | 能否离线解密 |
|---|---|---|
| 明文 KN5 | 1,311 | — |
| 加密 · 车（`content/cars/`） | 1（asurada v1，key 0xDB8FBAC7） | ✅ 可解 |
| 加密 · 赛道（`content/tracks/`） | 8（v1，key 0xB851FAE8） | 7 件可解（其中 6t 的掩码盐仍缺）/ 主模型盐全缺 |
| 加密 · 场景件（`gpu_capture_sources/`、`csp_track_sources/`，含 1 台车 cp9a） | 34（v1×15、v3×19） | 9 件盐未知 / 17 件缺密钥 / 8 件无受保护载荷 |

加密合计 **43 件**，按实际可解性拆开是：

| 状态 | 件数 | 说明 |
|---|---|---|
| ✅ 完整可解 | 7 | 车 1 + 赛道分块 6（0s/1g/2h/3w2/4ma/5b） |
| ⚠️ 只能解贴图 | 1 | 6t.kn5，掩码盐未解出 |
| ❌ 完全解不开 | 1 | 赛道主模型 st_cdtf_circuit.kn5，贴图与掩码盐都缺 |
| ❓ 盐未知 | 9 | 场景件，见下 |
| 🔑 缺密钥 | 17 | 场景件，key 0x266FEDEC×15 / 0xDFE696BA×2，**永远解不开**（缺的是密钥，不是盐） |
| ∅ 无受保护载荷 | 8 | 场景件 `srp_pits_*.kn5`，**不是可解密的 KN5 模型**，见下 |

key id 一共出现 **4 个**：0xB851FAE8（17 件资产，表内）、0xDB8FBAC7（1 件，表内）、
0x266FEDEC（15 件，表外）、0xDFE696BA（2 件，表外）；另有 8 件压根提不出 key id
（就是下面那 8 件无载荷的）。

**那 9 件盐未知的场景件不是「盐算错了」，而是「原始目录名已经丢了」。**
它们住在 `generated/gpu_capture_sources/<哈希目录>/` 下，目录名是捕获时生成的
哈希（3BB9AE795285 之类），不是 CSP 加密时所在的资产文件夹 —— 按 CSP 规则
（盐 = 文件夹名）自动推导盐在这 9 件上**没有信息量**。

**那 8 件「无受保护载荷」的更特殊**：body 其实是 **FBX**（头部明写
`FBX: daishi_pits.FBX`），外面套了个 CSP 信封，sidecar 里只有 `met.user.*` 元数据，
既没有贴图载荷也没有掩码载荷。它们**不需要任何密钥**。
（这 8 件最早被普查脚本误判成「缺密钥」—— 是这轮修掉的分类 bug：
工具现在会明说 `no protected payload` / `no key is required`，
并额外指出 body 也不是 KN5。）

## 与 Switch 端的对接

包内布局就是端口 `native-switch/source/mod_manager.cpp` 期望的样子：
`mods/cars/<id>/mod.json` + `files/.depot/vehicles/<donor>/…`，端口把它当
overlay 盖在原车路径上。mod.json 里写的键正是端口读的键：

| mod.json | 端口用途 |
|---|---|
| `id` / `name` | 车模列表项与显示名 |
| `donor` | overlay 根路径 `files/.depot/vehicles/<donor>/` |
| `power_scale` / `brake_scale` / `top_speed_kmh` | 物理缩放（端口会夹到 0.35–3.0 / 0.45–2.5 / 70–480） |
| `physics.mass_kg` / `bhp` / `torque_nm` / `brake_torque_nm` / `drivetrain` | 车辆参数 |

端口用**扁平文本扫描**读 mod.json，所以 `physics` 块里嵌套的键照样取得到。

### 赛道侧读的键（`mod_manager.cpp:161-178`，已逐条核对）

赛道 mod.json 走的是另一套 overlay 路径，键也不同：

| mod.json | 端口用途 | 本包实际值 |
|---|---|---|
| `donor_folder` | overlay 根路径 `files/.depot/Tracks/<donor_folder>/`（端口用 `startsWithNoCase` 比对前缀） | `Brands_Hatch` |
| `donor` | `files/.depot/gamemodes/<donor>.evt`（赛道模式事件表） | `hatch-indy` |
| `donor_track_id` | **游戏内赛道槽位 ID**：端口把它写进 `s.timeTrialTrackId`，并用它给赛事目录里同 ID 的赛道打上 `[AC MOD]` 覆盖标记；赛道缺省回落到 22 | `22`（Brands Hatch Indy） |
| `length_m` | 赛道长度显示。`extractJsonInt` **按整数解析**，小数部分被 `strtol` 截断 | 写 `3194.6` → 端口读到 **3194** |

本包的实际 overlay 路径（与端口的拼接规则逐条对上）：

```
files/.depot/Tracks/Brands_Hatch/processed/high/hatch.m3g     ← donor_folder=Brands_Hatch
files/.depot/Tracks/Brands_Hatch/processed/hatch.fmc
files/.depot/Tracks/Brands_Hatch/indy/hatch.fmc
files/.depot/Tracks/Brands_Hatch/indy/hatch.spline
files/.depot/Tracks/Brands_Hatch/indy/hatch_minimap.m3g
files/.depot/Tracks/Brands_Hatch/indy/high/hatch.pvs
files/.depot/gamemodes/hatch-indy.evt                           ← donor=hatch-indy
```

`layout` / `chunks` / `verts` / `tris` / `textures` / `fmc_v3_bytes` / `source` /
`created_at` 这些键端口**不读**，只是给人和排查用的元信息。

## 已知限制

1. **密钥表覆盖范围**。`tools/csp_key_table.json` 只收录 83 个 key id，
   本机资产实际只用到 4 个，其中 2 个不在表内（见上表）。
   遇到表外的 key id，工具会明确报
   “no key id of this asset is in the published key table”，**不会**伪装成 salt 解析失败。
2. **enc_version > 1 的几何还原未经验证**。掩码语义只按 enc_version 1 验证过；
   对 enc_version 2/3，代码沿用同一套位规则并使用 sidecar 给出的 delta，
   工具会在报告里标注 “unverified”。贴图解密不受影响。
   本机所有 enc_version=3 的资产恰好都用表外密钥，所以这条路径**目前无法本地验证**。
3. **残差校验不独立于掩码约定**。它验证的是「恢复值与受保护值之差符合掩码预测」，
   掩码位→字段的映射若整体错位，残差仍会自洽通过。真正独立于实现的证据是
   **法线与三角绕向一致性**（加密前 ~50% → 解密后 99.99%/100%）和
   与未加密 collider.kn5 的尺寸对照。换新资产时建议同样跑这两项。
4. **salt 依赖资产文件夹名**。默认候选依次是
   `car model/<文件夹名>:<base64nopad(sha256(data.acd))>`（有 data.acd 时）、
   `car model/<文件夹名>`（utf8 / utf16）、文件名、文件夹名，
   另外赛道还会试 `track model/<ui_track.json 里的 name>`。
   `--salt` 一旦给出就是**唯一**候选，不再回落。
   改了文件名或文件夹名可能导致解不开 —— 这正是本赛道主模型和 6t 的现状。
   **`--salt` 是整包一个盐**：赛道目录下所有 .kn5 共用同一个显式盐，
   不能只给主模型单独指定。本赛道主模型与 6t 的掩码盐互不相同，
   所以 `--salt` 这条路对这两个模型是走不通的 —— 需要给解密器加逐模型盐。
5. **单文件输入**。只给一个 .kn5 而没有车目录时，文件夹名会退化成该文件所在目录名，
   salt 很可能对不上；此时用 `--salt` 手动指定。
6. 若 sidecar 里某张贴图缺少 `.d` 负载，或解密后仍不是合法 DDS，
   该贴图会被跳过并在报告里点名；默认**拒绝出文件**（`--allow-partial` 可放宽）。
7. **赛道里逐个模型解不开时**，默认会在**跑完全部模型后**一次性报出所有失败项
   （不会遇到第一个就停），确认可以接受缺口再加 `--allow-partial-track`。
   这条赛道的 st_cdtf_circuit.kn5（主模型，路面）与 6t.kn5（树）目前解不开：
   严格包缺路面（不能直接开车），加 `--approximate-geometry` 后路面以统计重建补上
   （几何是近似值，贴图仍是纯色），树仍然没有。
8. **贴图可以外部顶替**：`--texture-override` 接 CSP 运行时捕获的 TSV 索引
   （`贴图名<TAB>相对路径>`）或同名目录，被占位图占住的槽位会用外部图片替换。
   当前赛道捕获了 60 张（覆盖 6 个分块模型），**主模型的 35 张路面贴图没有覆盖到**
   （运行时它们本身就是 1×1 常量）。
9. **小模型的几何没有被独立验证**：0s.kn5 的 39 个网格每个只有 24 个顶点，
   三角面数低于绕向判据的下限，报告里会写「几何未独立验证」。
   它靠的是贴图 payload 自验证 + 残差校验通过的。
10. **几何不依赖盐，贴图依赖盐**。即使解开了掩码盐、拿到了正确几何，
    主模型的 35 张路面贴图仍然拿不到（除非拿到文件夹名），
    所以那个包最多是「几何正确、路面纯色」。

## 文件

| 文件 | 作用 |
|---|---|
| `tools/ac_kn5_csp.py` | 解密器（信封、密钥、贴图、掩码、重建）+ `probe`/`decrypt` CLI |
| `tools/csp_key_table.json` | key id → 32 字节 key matrix（CSP 密钥数据） |
| `tools/kn5_to_rr3_car.py` | 加密 KN5 → RR3 车模 的命令行入口 |
| `tools/ac_to_rr3_car.py` | 既有 AC→RR3 管线，新增 `kn5_override` 参数与 `resolve_car_kn5()` |
| `tools/ac_to_rr3_track.py` | 既有 AC→RR3 赛道管线，新增 `decrypt_track_kn5s()`（逐模型解密、逐模型失败汇总）、`load_texture_overrides()`、`salt` / `approximate_geometry` 透传 |
| `tools/csp_mask_solver.py` | 盐未知时的统计几何重建（位置/法线/UV 掩码位），仅在 `--approximate-geometry` 下使用 |
| `tools/ac_mod_converter.py` | 现有 CLI + GUI，已接入自动解密；track 子命令新增 `--texture-override`、`--allow-missing-textures`、`--allow-partial-track`、`--salt` |
| `tools/build_ac_converter_exe.py` | PyInstaller 打包脚本（已包含解密器与密钥表） |
| `tools/build_ac_decoder_exes.py` | 构建两个独立解码器（赛道 / 赛车），各锁一种资产类型 |
| `native-switch/tests/test_ac_kn5_csp.py` | 解密器单元测试（16 条：合成加密件端到端往返、近似模式默认关闭且有标注、统计重建在平面上能去噪、无受保护载荷的信封不误报缺密钥，不依赖真实资产） |
| `native-switch/tests/test_ac_track_csp.py` | 赛道侧单元测试（6 条：逐模型失败汇总、允许缺口继续、明文直通、贴图覆盖索引、显式 salt、缓存不串盐） |

## 出处与许可

算法来自 CSP 的 KN5 加密信封；实现是本项目独立编写的 Python 版本，
未复制 Kn5Decrypt（GPL-3.0）的代码。密钥数据取自该项目的公开表，
出处已记录在 `NOTICE.md`。请只对你自己拥有或已获授权的素材使用。
