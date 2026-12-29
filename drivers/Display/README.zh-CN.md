# Display — OPD2405 (OPPO Pad 3 / MT6897) 显示适配规格

> STATUS: SPEC + 只读探针代码。`Opd2405DispProbe.cpp` 可直接编入内核（只读、零写寄存器）；
> XNU 侧显示后端沿用上游 `GopFramebuffer` / `NativeLegacyDisplay.cpp`，**不需要为新面板改代码**
> （见 §7），改的是 UEFI GOP 交接参数与 boot-args。真实上屏仍需实机验收（§10）。

## 0. 结论摘要

- 面板是 **NT36532W 2800×2000 dual-DSI VDO**（华星 CSOT，OPPO 项目号 24921），**由 LK 预初始化并保持点亮**；
  XNU 走固件 framebuffer（GOP / `PE_current_console`）复用 LK 的扫描输出，不重配 DSI、不发 DCS、不依赖 EDID。
- LK 扫描缓冲：物理基址 **`0xf93af000`**，可见 2800×2000，扫描行宽 2816（stride **11264**），32bpp，预留区 `0x6c50000`。
- 首选 120 Hz：PCLK **807045 kHz**，H 2800/2970/2998/3024（hskew=1），V 2000/2026/2028/2224。
- **OPD2405 的 LK DTB 里没有 framebuffer / simple-framebuffer 节点**（mainline 实测），所以 GOP 交接
  不能指望 DT 里有现成的 `atag,videolfb`，必须以上面的硬编码值兜底。
- 144 Hz 档（PCLK 931104 kHz）需要抬高 DVFSRC vcore，主线 Linux 曾因此触发 PMIC 过流断电，最终只保留
  120 Hz（首选）+ 60 Hz 两档；XNU 阶段先按 120 Hz 打，144 Hz 列为 VERIFY。

## 1. 面板身份 `[VENDOR-FDT][MAINLINE]`

| 项 | 值 | 来源 |
| :--- | :--- | :--- |
| compatible | `oplus24921_nt36532w_2800_2000_dual_dsi_vdo_144hz_csot` | 厂商 DTBO `panel7@0` + 厂商 LCM `.ko` 的 OF alias；mainline `panel-opd2405-nt36532.c:394` |
| 面板 IC | Novatek **NT36532W**（TDDI，no-flash 变体） | 厂商 `.ko` 文件名；`drivers/input/touchscreen/nt36xxx.c` |
| 供应商 / 尺寸 | 华星 CSOT（HUAXING），11.61" LTPS LCD，2800×2000，**非** tb375fc 的天马 | `[LIVE]` `/odm/firmware/tp/24921/FW_NT36532_HUAXING.img`；`reports/technical-findings.md §9` |
| 链路 | **dual-DSI，VDO（video mode），每条链路 4 lane，RGB888 (24 bpp)** | mainline `panel-opd2405-nt36532.c:424-435` |
| 压缩 | **DSC 1.2 必须开启**：8 bpp（`.bit_per_pixel=128` = 16×8），每条链路 `pic 1400×2000`，slice 700×20，chunk 700，`dsc_cfg=34 (0x22)`，`ver=18 (0x12)`，`dual_dsc_enable=1` | mainline `panel-opd2405-nt36532.c:171-211`（取自官方 `ext_params_pan_60hz`） |
| command interface | `DUAL_PORT`（DCS 必须经 dual-sync 发到 master+slave 两颗 IC） | 同上 `:156-160` |
| 色彩模式 | Display-P3 枚举值 9；`phy_timcon = {hs_trail 16, clk_trail 15}` | 同上 `:164-170` |

> ⚠️ mainline 驱动文件**头部注释**（阶段 1，CG 早期）写过 "纯 VDO 非压缩"，那是已被推翻的旧结论；
> 以文件后半部分 CG212 之后的实现为准：**DSC 8bpp 是必须的**，不压缩裸跑会把双 DSI PHY 顶到过流（见 §3）。

## 2. 面板时序表 `[MAINLINE]`（panel-opd2405-nt36532.c:238-259，逐字节取自厂商 `.ko` `.rodata`）

| 档位 | PCLK (kHz) | H: disp / sync_start / sync_end / total | V: disp / sync_start / sync_end / total | 复算刷新率 | 状态 |
| :--- | ---: | :--- | :--- | ---: | :--- |
| **120 Hz（首选）** | 807045 | 2800 / 2970 / 2998 / **3024**（hskew=1） | 2000 / 2026 / 2028 / **2224** | 807045000/(3024×2224) = **120.00 Hz** | mainline 默认档，帧周期 8333 µs |
| 60 Hz | 807045 | 2800 / 2970 / 2998 / **3024**（hskew=1） | 2000 / 4250 / 4252 / **4448** | 807045000/(3024×4448) = **60.00 Hz** | mainline 保留为可切回档 |
| 144 Hz | 931104 | 待厂商 `.ko` 复核（按 143.97 Hz 反推 H=3024 时 Vtotal≈2138） | 同左 | ≈144.01 Hz（反推） | **VERIFY**：只复核了 clock；mainline CG345 已弃用该档 |

其它档位（30/48/50/90 Hz，clock 835522 kHz 等）存在于厂商 `.ko` 的 7 档 `.rodata` 里，mainline 未启用，本项目也不需要。

## 3. 数据率与 DSC（重要，易踩坑）

`[MAINLINE]` 计算与实测结论（`panel-opd2405-nt36532.c:106-130`、`tools/build_opdusb_builtin.py` CG212/CG377）：

| 档位 | 未压缩 24bpp 需求（每 lane） | 走 DSC 8bpp 需求（每 lane） | 官方/Mainline 实际配置 |
| :--- | ---: | ---: | :--- |
| 120 Hz @ 807045 kHz | 807.045 × 24/8 / 4 = **2421 Mbps** | **807 Mbps** | `data_rate = 1108` Mbps/lane（官方 `ext_params_pan_60hz`：`.data_rate=1108`, `.data_rate_khz=1108090`）；mainline CG377 起默认覆写为 `opd_drate=900` Mbps/lane（`opd_drate=0` 恢复 1108） |
| 144 Hz @ 931104 kHz | 931.104 × 24/8 / 4 = **2793 Mbps** | 931 Mbps | 厂商 `.ko` 按 2.79 Gbps/lane（未压缩）描述；mainline 从未在该档稳定点亮 |

- **历史教训**：mainline CG196–CG211 在无 DSC 下裸跑 2421/2793 Mbps → 双 DSI PHY 过流（OCP）→ **约 48 s 硬件断电**；
  CG228 一度归因 `dual_dsc_enable`，最终 CG229 证明真凶是 display 的 **dvfsrc-vcore 调压链路未打通**（`dvfsrc@1c00f000`，
  vcore SW_REQ bits[6:4]，575–800 mV，必须 `regulator-always-on`）。XNU 不重配 DSI，所以不直接受影响，
  但如果以后要在 XNU 里接管 DSI/DSC 或切 144 Hz，必须先有 DVFSRC 调压能力。
- 对本项目：**面板参数只用于探测/校验与 IOAV 时序发布**，不要写 DSI/DSC 寄存器。

## 4. 显示寄存器块与中断

基址来自 `[VENDOR-FDT]` `mt6897.dtsi`（OPD2405 boot FDT），中断号 `[TB375FC]` 同 SoC XNU/120 Hz 笔记
（`repos/UniXNU-tb375fc-feat-display-120hz/docs/MT6897-120HZ-DISPLAY-NOTES.md`），OPD2405 的 GIC INTID 规则相同
（INTID = SPI + 32；GICv3 `GICD_TYPER=0x79051e`，max SPI 991）。

| 模块 | 物理基址 | GIC SPI | INTID | 备注 |
| :--- | :--- | :--- | ---: | :--- |
| dispsys-config (MMSYS0/1, OVLSYS0/1) | `0x14000000`, `0x14200000`, `0x14400000`, `0x14600000` | — | — | 每块 `0x1000`，时钟门控/主路由 |
| disp-mutex0..3 | `0x14001000`, `0x14201000`, `0x14401000`, `0x14601000` | `0x162`, `0x182` | 386, 418 | 硬件帧完成 / SOF / EOF 事件源 |
| **dsi0** | **`0x1400d000`** | `0x170` (368) | **400** | INTEN 常见 `0x4010`（INP_UNFINISH\|FRAME_DONE） |
| **dsi1** | **`0x1420d000`** | `0x19c` (412) | **444** | 双链路事件需按同一次面板刷新合并去重 |
| disp-dsc-wrap0 / wrap1 | `0x1400c000`, `0x1420c000` | `0x16e`, `0x16f` | 398, 399 | 双 DSC 封装（DSC0/DSC1 各编 1400 宽） |
| disp-ovl0..3 (Pipe 0) | `0x14402000`, `0x14403000`, `0x14404000`, `0x14405000` | `0x183`..`0x186` | 419..422 | 帧缓冲扫描输出（tb375fc fb=`0xfc16f000`；**OPD2405 fb=`0xf93af000`**） |
| disp1-ovl0..3 (Pipe 1) | `0x14602000`..`0x14605000` | `0x1af`..`0x1b2` | 463..466 | 右半屏双管线 OVL |
| disp_pwm0 | `0x1100e000` | 254 | 286 | 背光 PWM（`mt6897.dtsi` `pwm@1100e000`） |
| mipi_tx_config0/1 | （见厂商 DTB；mainline 双链路清单 `mediatek,mipi_tx_config1`） | — | — | D-PHY，不碰 |
| **GIC** | **GICD `0x0c400000` (0x40000), GICR `0x0c440000` (0x200000)** | — | — | `[VENDOR-FDT]` 4-cell interrupts |

**OVL 寄存器布局** `[MAINLINE]`（`wsl-patch-opdfb.py` `opd_ovl_sweep()`，实机 OPD2405 验证）：

| 偏移 | 名称 | 说明 |
| ---: | :--- | :--- |
| `0x00C` | EN | bit0 = OVL 使能；bit22 (`0x00400000`) = BYPASS_SHADOW（**写**寄存器前要置位，只读探测不要写） |
| `0x020` | ROI_SIZE | 输出区域 |
| `0x02C` | SRC_CON | bits 0..3 = 图层 L0..L3 使能 |
| `0x030 + 0x20·n` | L_n CON | n=0..3 |
| `0x038 + 0x20·n` | L_n SRC_SIZE | |
| `0x040 + 0x20·n` | L_n ADDR | 该层扫描地址（32-bit 物理地址；主层应等于 `0xf93af000`） |
| `0x044 + 0x20·n` | L_n PITCH | 扫描行宽（pitch = 11264/4? 以实机 dump 为准，只读） |

## 5. 帧缓冲几何与 LK handoff `[MAINLINE]`

来源：`tools/wsl-patch-opdfb.py` 头部注释（v18 实机内核内嵌 DTB `v18-embedded.dtb` 的 `/framebuffer@f93af000`）+ 实机回读。

| 项 | 值 |
| :--- | :--- |
| 物理基址 | **`0xf93af000`**（早期探针写 `0xFF402010` 屏幕变暗红棕，坐实该地址就是 LK 正在扫描的显存） |
| 预留区大小 | **`0x6c50000`**（113,573,888 B ≈ 108.3 MiB，约 5 帧） |
| 可见分辨率 | **2800 × 2000**（横屏；Android `wm size` 竖屏 2000×2800） |
| 扫描行宽 | **2816 px**（行尾 16 列补齐不显示） |
| stride (line_length) | **11264 B**（2816 × 4） |
| 单帧占用 | 11264 × 2000 = 22,528,000 B（`0x157c000`） |
| 像素格式 | 32bpp；DTB 字符串 `a8b8g8r8`，实拍通道序为 **0xAARRGGBB**（R 在 bits16–23，即小端字节 B,G,R,A） |
| 内存属性 | **在 DRAM 里**（`ioremap` 会失败，Linux 用 `memremap(MEMREMAP_WB)`）；显示控制器**非一致性**，CPU 写后必须对改动区域做 dcache clean to PoC，否则出现重影/旧内容混合 |
| DTB 节点 | **无**：OPD2405 LK 传入的 DTB 里搜不到 `framebuffer` / `stride`，主线只能自己注册 fb（`opd2405fb`） |

衍生注意事项（来自 mainline 实机）：

1. **OVL 按 alpha 字节混合**：上层 OVL 叠在 Layer 0 上时 alpha=0x00 会让 macOS 的 BGRX 表面完全透明。
   XNU 的 `NativeLegacyDisplay.cpp` 已无条件强制 `alpha=0xFF`（tb375fc 分支 `:803-836`），保留该行为。
2. **LK 可能留了额外 OVL 图层**（如 bootloader unlocked 黄字）指向另一块内存，不在 `0xf93af000` 里；
   只改显存盖不掉它。XNU 阶段不管它（黄字只在 LK 解锁提示时出现），探针 `disp=2` 会把四个 OVL 的图层地址 dump 出来。
3. **fbcon/CPU 拷贝要即时清 cache**：XNU 的 `NativeLegacyDisplay` 把 scanout 映射为 `kIOMapInhibitCache`（非缓存），
   所以 CPU 写直达，不依赖显式 flush；若改成 WB 映射，必须补 `dcache_clean_and_invalidate` / `flush_dcache64`。

## 6. Boot args（显示相关）

| 参数 | 值 | 作用 | 来源 |
| :--- | :--- | :--- | :--- |
| `disp-hz` | `120`（首选）或 `144` | `NativeLegacyDisplay.cpp:114` 的 `native_legacy_refresh_hz()` 优先读它；决定 vsync 定时器频率与发布的刷新属性 | `[TB375FC]` |
| `vsync` | `120` / `144`（`disp-hz` 缺省时回退） | 同上 | `[TB375FC]` |
| `vsync-fixed=1` | 1 | 把可变刷新范围钳成固定速率（面板无 VRR） | `NativeLegacyDisplay.cpp:615` |
| `fb_hz` | `144` | tb375fc 侧的帧率提示参数（与 `disp-hz` 配套出现） | `[TB375FC]` |
| `ca-triple-buffer=1` | 1 | CoreAnimation 三缓冲 | `[TB375FC]` |
| `ca-free-wakeup=1` | 1 | CoreAnimation 空闲唤醒 | `[TB375FC]` |
| `gop-vsync-pll` / `gop-vsync-latch-2stage` / `gop-vsync-timed-present` | 开关 | GOP presenter 的 vsync 策略 | `[TB375FC]` |
| `offline-legacy-phase=<n>` | 1..4 | `LegacyDisplayProbe.cpp:181` 探针分阶段门；`offline-legacy-gop=1` 才真正 `startHardware` | `LegacyDisplayProbe.cpp` |
| `fb-half-res` | 默认 `1`；**`0` = 原生 2800×2000 逻辑分辨率** | `NativeLegacyDisplay.cpp:1119-1123`：`halfRes && 宽高偶数 && 宽≥2048` 时 scale=2 → 逻辑分辨率减半 | 关键，见 §7.3 |
| `disp=1` / `disp=2` | 1 / 2 | **本目录 `Opd2405DispProbe.cpp`** 的只读探针门（1=基础，2=加 OVL/DSC/PWM dump） | 本文件 |
| `tbvsync_us` | 120 Hz → 8333；144 Hz → 6944（tb375fc 实测值 6958 ≈ 143.73 Hz） | 仅诊断/参考；`NativeLegacyDisplay` 用定时器算间隔，不读它 | `[TB375FC]` |
| `mtk_printk_ctrl.disable_uart=1` | 厂商 cmdline 原值 | UART0 接在键盘底座排线上，控制台走 framebuffer/fbcon（`console=tty0`），不是 UART | `[VENDOR-FDT]` `mt6897.dtsi:178-183` |
| `regulator_ignore_unused` | — | 存储必需（见 `../MtkUfs/README.md` §2），与显示无关但同一 cmdline | `[MAINLINE]` |

> EDID 限制：2800×2000@120 的 807.045 MHz 与 144 的 931.104 MHz 都超过 EDID 1.4 DTD 的 655.35 MHz 上限。
> XNU 的 `NativeLegacyDisplay` 本来就不发真实 EDID 时序，而是用 `native_legacy_ioav_timing(timingData, 2, 4)`
> 自造 IOAV Timing Element（`publishDisplayAttributes`，`:1168-1226`），另挂一段 256 B 的假 EDID 只为携带
> DisplayID 2.0 Tag `0x29` Container ID（给触摸的 `displayUUID` 配对用）。所以 **不需要 DisplayID Type I/VII 改写**。

## 7. 映射到 UniXNU 显示栈

### 7.1 数据流

```
LK (预初始化 NT36532W dual-DSI + 扫描 0xf93af000)
  └─ uefi-opd2405: 从 GOP / atag,videolfb 取 fb，缺省硬编码 0xf93af000/11264/2800/2000/32bpp
        ├─ framebuffer/fbcon 控制台（UniXNU 菜单、Advanced Logger 上屏）
        └─ FB_HANDOFF → PE_Video (v_baseAddr, v_rowBytes, v_width=2800, v_height=2000, v_depth=32)
              └─ XNU: GopFramebuffer 组件 (NativeMobileDisplay.cpp / NativeLegacyDisplay.cpp)
                    ├─ PE_current_console(&video) → 映射 scanout（kIOMapInhibitCache）
                    ├─ CPU 拷贝 / 差分拷贝，强制 alpha=0xFF
                    ├─ 发布 IOAV Timing + Color Element + DisplayAttributes + EDID/ContainerID
                    ├─ 发布 IOMFBUUID（= ContainerID 的 UUID 字符串），供触摸 digitizer 的 displayUUID 配对
                    └─ vsync 定时器 (disp-hz / vsync / vsync-fixed)
              └─ Mali-G615 起来后：GPU 渲染 → NativeLegacyDisplay 提交（见 ../MaliG615/README.md）
```

### 7.2 各文件要做的改动

| 组件 / 文件 | 改动 | 说明 |
| :--- | :--- | :--- |
| `uefi-opd2405` GOP | **必须**：fb 基址/stride 以 0xf93af000 / 11264 / 2800×2000 / 32bpp 为硬编码兜底 | OPD2405 LK DTB 没有 framebuffer 节点；`/chosen atag,videolfb` 是否存在 **[VERIFY]**（tb375fc 有，OPD2405 mainline 未见使用记录）。`uefi-platform` 负责。 |
| `GopFramebuffer/NativeLegacyDisplay.cpp`（tb375fc 分支 1360 行） | **无需改代码**即可用于 OPD2405 | 它从 `PE_current_console` 动态读宽/高/stride/depth，不写死 2944×1840 或 `0xfc16f000`；`startHardware()` 只校验 `v_depth==32 && v_rowBytes>=v_width*4`。 |
| `LegacyDisplayProbe.cpp`（321 行） | 可选：`dotPitch = 273`（tb375fc 推算值）→ OPD2405 建议 `296`（11.61" @ 2800×2000 ≈ 296 dpi，`[VERIFY]` 以规格书为准）；其余不变 | 只在 `DisplayAttributes`/EDID 的物理尺寸字段里用到 dot-pitch |
| `Opd2405DispProbe.cpp`（本目录） | 新写；由板级初始化路径在 `disp=1/2` 时调用 `opd2405_disp_probe()` | 只读，不接管显示；见 §7.4 |
| `NativeLegacyDisplay.cpp` 里 `dpu-scanout` 直扫路径（`:318-375`，映射 `0xae01000`） | **不要启用** | 那是 SM8550 DPU 9.0 / Adreno 专用；MT6897 走 GOP 拷贝路径即可 |

`NativeLegacyDisplay.cpp` 不需要复制进本仓库：它是通用后端，与面板无耦合。**没有**任何一行包含
`2944`、`1840`、`0xfc16f000` 之类的 tb375fc 常量（仅注释里提到 tb375fc 的 OVL 现象）。唯一和 MTK 有关的是
`:803-836` 的 alpha=0xFF 强制逻辑，正好对 OPD2405 同样必要。

### 7.3 `fb-half-res` 对逻辑分辨率的影响（容易忽略）

`NativeLegacyDisplay.cpp:1119-1123`：

```cpp
unsigned halfRes=1; PE_parse_boot_argn("fb-half-res",&halfRes,sizeof(halfRes));
uint32_t scale=(halfRes && (video.v_width&1)==0 && (video.v_height&1)==0 && video.v_width>=2048)?2u:1u;
```

OPD2405 的 2800×2000 满足条件 → **默认逻辑分辨率是 1400×1000**（tb375fc 的 2944×1840 同样减半成 1472×920）。
要原生 2800×2000 桌面（或 2800×2000@120Hz 全分辨率）需显式 `fb-half-res=0`，代价是 CPU 合成像素量 ×4。
建议：P0 先用默认 `fb-half-res=1`（1400×1000）求稳，触摸坐标按逻辑分辨率缩放；P4 再试 `0`。

### 7.4 `Opd2405DispProbe.cpp` 说明

- 位置：`drivers/Display/Opd2405DispProbe.cpp`（149 行的 tb375fc 探针扩到约 340 行）。
- 入口：`extern "C" void opd2405_disp_probe(void)`；仅当 boot-arg `disp=<n>`（n≥1）存在时执行，否则直接返回（零开销）。
- **严格只读**：`map_io()` 只用 `kIODirectionInOut` 映射后 `rd32()` 读，全程无任何 `*(volatile ...) = ...`。
- `disp=1` 输出：
  - `Opd2405Disp[PANEL]`：120/60/144 三档 PCLK/Htotal/Vtotal 与复算刷新率；
  - `Opd2405Disp[FB]`：期望几何 + `PE_current_console` 实际值，逐项不符打 `WARN`（GOP 交接是否正确的第一手证据）；
  - `Opd2405Disp[DSI0]/[DSI1]`：START/INTEN/INTSTA/CON/MODE、V/H porch、PHY_TIM、DBG0..8；
  - `Opd2405Disp[RATE]`：180 ms 窗口内用 DSI_DBG2 行计数回绕测物理刷新率（期望 120.000 Hz / 8333 µs 或 144.000 Hz / 6944 µs）；
  - `Opd2405Disp[MUTEX0]`、`[MMSYS0]`、`[FB]` 状态。
- `disp=2` 追加：OVL0..3 的 EN/SRC_CON/ROI + 每个使能图层的 ADDR/SIZE/PITCH（标出哪个图层指向 `0xf93af000`）、
  DSC0/DSC1/disp_pwm0 的原始寄存器 dump（偏移含义尚未映射，仅留现场）。
- `[VERIFY]` 项：DSI `0x168` 行计数偏移/位宽沿用 tb375fc 同代 DSI；若 `d2_line` 的 min..max 不是 0..~2000 的
  锯齿，说明偏移或位宽不同，看 `RATE` 行打印的 `vact` 与 `d2_line` 范围即可判断。
- 与 `Tb375fcDispProbe.cpp` 共用 boot-arg 名 `disp`，**同一内核只能编入其一**（函数名不同：`tb375fc_disp_probe` vs `opd2405_disp_probe`）。
- 集成：放到 `[kernel] archives` 的 late 对象 / 板级初始化调用点（参考 tb375fc 的 `drivers/display/` 接入方式），
  具体接入由 `unixnu-opd2405` 的构建配方负责。

### 7.5 与 tb375fc 的逐项差异

| 项 | tb375fc（参考机） | **OPD2405（本机）** |
| :--- | :--- | :--- |
| 面板 | 天马 NT36532，2944×1840 | **华星 CSOT NT36532W，2800×2000** |
| compatible | `nt36532_dsi_vdo_144hz_tianma_lcm_drv`（`atag,videolfb`） | **`oplus24921_nt36532w_2800_2000_dual_dsi_vdo_144hz_csot`** |
| 120 Hz PCLK | 770472 kHz（H 3132 × V 2050） | **807045 kHz（H 3024 × V 2224）** |
| 120 Hz 其它 porch | 见 tb375fc 笔记 | H 2800/2970/2998/3024（hskew=1）；V 2000/2026/2028/2224 |
| 60 Hz | —（tb375fc 120/144 为主） | 同 PCLK，V total 4448 |
| 144 Hz | 可用（144 Hz 原生档） | PCLK 931104 kHz；需 DVFSRC 抬压，mainline 未稳定点亮 → VERIFY |
| fb 基址 | `0xfc16f000` | **`0xf93af000`** |
| fb 预留区 | `0x3e90000`（65.6 MiB） | **`0x6c50000`**（108.3 MiB） |
| 可见 / 扫描 / stride | 2944×1840 / 2944 / 11776 | **2800×2000 / 2816 / 11264** |
| 像素格式 | a8r8g8b8 (`simple-framebuffer` 节点存在) | a8b8g8r8，实拍 0xAARRGGBB；**LK DTB 无 framebuffer 节点** |
| DSI0 / DSI1 | `0x1400d000` / `0x1420d000` | 相同 |
| disp-mutex0 / dispsys-config / disp_pwm0 | `0x14001000` / `0x14000000` / `0x1100e000` | 相同 |
| disp-ovl0..3 | `0x14402000`..`0x14405000` | 相同 |
| GIC | GICD `0x0c400000` / GICR `0x0c440000`（OPD2405 FDT 也如此） | 相同 |
| 背光 | 双 KTZ8866 + disp_pwm0 | 相同（i2c6@0x11 主 / i2c11@0x11 从） |
| 触摸 | 天马 NT36532（SPI 9.6 MHz DT） | 华星 NT36532W，SPI 夹到 1 MHz（见 `../TouchNT36532/README.md`） |

## 8. 背光（双 KTZ8866 + disp_pwm0）`[MAINLINE]`

| 项 | 值 | 来源 |
| :--- | :--- | :--- |
| 背光 IC | **KTZ8866 ×2**（不是 RT4831A / 不是 aw882xx——后者是音频功放） | `docs/HARDWARE_STATUS.md:17,37` |
| master | i2c6 `0x11280000`（GIC SPI 192），7-bit 地址 **`0x11`** | `mt6897.dtsi:383-394`；`[LIVE]` `collected/OPD2405_live/touch/bus-devices.txt` 有 `6-0011`、`11-0011` |
| slave | i2c11 `0x11b73000`（GIC SPI 197），地址 **`0x11`** | `mt6897.dtsi:396-407` |
| I2C 速率 | 400 kHz | board dts `clock-frequency = <400000>` |
| 驱动终值 | 官方初始化序列终值 **`0x53`**（不是 CG181 曾写的 `0x3B`，勿用） | `docs/HARDWARE_STATUS.md:38` |
| 禁用项 | **不要**给 KTZ 节点加 GPIO 属性（主线会 `EPROBE_DEFER`）；不要写 `skip_ktz8866_i2c_m/s` | board dts 注释 `:613-614` |
| PWM 通路 | `pwm-backlight` via `disp_pwm0` `0x1100e000`；tb375fc：`pwms = <&disp_pwm0 0 39380>`（周期 39380 ns ≈ 25.4 kHz），37 级 `brightness-levels`（0..255），`default-brightness-level = 20` | `[TB375FC]` board dts `:366-377`；OPD2405 的周期/级数 **[VERIFY]** |
| 面板偏压 | 两颗 KTZ 共同驱动背光电流源 + VSP/VSN bias；不写 `0x08/0x09` 等寄存器 → 背光 rail 掉电、黑屏 | board dts `:608-612` |

XNU 侧要点：上游 `AppleARMBacklight.cpp` 的参考实现走 **Qualcomm GENI I2C**（`GeniI2c.h`），MTK 上**不能直接用**；
需要 MTK I2C 控制器（i2c6 `0x11280000` / i2c11 `0x11b73000`，寄存器模型参照 mainline `drivers/i2c/busses/i2c-mt65xx.c`）
的传输后端 + KTZ8866 寄存器序列（写两颗：master 后 slave）。P0–P3 阶段背光由 LK 保持常亮即可；阶段 4 再做调光服务。
OS 侧属性要求（`backlight-control`、`IODisplayParameters.brightness`、`backlight-marketing-table` 等）见上游
`docs/porting/display.md` §3–§5。

## 9. 已知问题与陷阱（来自 OPD2405 mainline 实机，避免重复踩）

| 现象 | 结论 | 对本项目的影响 |
| :--- | :--- | :--- |
| DRM 接管后右半屏高速闪烁/花屏（CG387 未解） | kmsgrab 抓扫描缓冲完好 → 故障在 DSC 之后的 DSI1→面板链路；与 XNU 无关（XNU 不接管 DSI） | 如果将来 XNU 尝试接管 DSI/DSC，先读 `docs/KNOWN_ISSUES.md` |
| 无 DSC 裸跑 → ~48 s 过流断电 | 必须 DSC 8bpp（805–931 Mbps/lane）；裸跑 2421/2793 Mbps/lane 超 PHY 能力 | 不写 DSI 即不受影响；探针只读 |
| 144 Hz → DVFSRC vcore 抬压失败/PMIC 过流 | 需要 `dvfsrc@1c00f000` 调压（SW_REQ bits[6:4]，575–800 mV） | 144 Hz 档标 VERIFY；XNU 先用 120 Hz |
| LK DTB 无 framebuffer 节点 | GOP 交接必须硬编码兜底 | 见 §7.2 |
| 显示控制器非一致性 | CPU 写 fb 后 clean PoC，或映射成非缓存 | 见 §5 |
| OVL 按 alpha 混合 | 强制 alpha=0xFF | 见 §5 |
| CMDQ `default-tokens` vs `default_token`、`disp_dsi0_eof`=0x1c3 vs 0x139、`aperture_remove_all_conflicting_devices()` 时机 | 都是 Linux DRM 侧问题 | XNU 不涉及 |

## 10. 验收清单与未决问题

验收（阶段 3/4）：
- [ ] `uefi-opd2405` GOP 菜单在 2800×2000 下无斜切/漂移（stride 11264，行宽 2816）。
- [ ] XNU `legacy_probe` 日志 `gop=2800x2000 phys=0xf93af000`，`swap_validated=1` 递增，桌面出现。
- [ ] `disp=1` 探针：`[FB]` 无 `WARN`；`[RATE]` 实测 ≈ 120.000 Hz（或 144.000 Hz，若 LK 留的是 144 档）；`[DSI0]/[DSI1]` 的 VACT=2000。
- [ ] `disp=2`：OVL 至少一个使能图层的 ADDR = `0xf93af000`，pitch/尺寸与 2800×2000 自洽。
- [ ] `fb-half-res=0` 时逻辑分辨率 = 2800×2000，`disp-hz=120` 稳定。
- [ ] 触摸 `displayUUID` 与 framebuffer `IOMFBUUID` 配对成功（WindowServer 日志无 "no usable displayUUID"）。
- [ ] 阶段 4：背光调光（双 KTZ8866 + disp_pwm0）与 `backlight=1` 服务。

未决（VERIFY）：
1. OPD2405 的 LK cmdline / DTB 里是否带 `/chosen atag,videolfb`（fb_base/stride）——主线未用，需实机 `fdtget` 或 UEFI 读 `/chosen` 确认；不确定就硬编码。
2. 144 Hz 的实际 porch（Vtotal）与 LK 默认点亮的是 120 还是 144 档（`[RATE]` 实测即知）。
3. DSI_DBG2 行计数在 OPD2405 上的偏移/位宽（`disp=1` 的 `d2_line=[min..max]` 一眼可判）。
4. OVL pitch 寄存器的单位（px 还是 16B 单位）——`disp=2` 实读值对照 2816 确认。
5. 背光 `disp_pwm0` 周期（tb375fc 39380 ns）与亮度级数表在 OPD2405 上是否相同。
6. `dotPitch`（建议 296 dpi）以 OPD2405 规格书为准。
