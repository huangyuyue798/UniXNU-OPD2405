# drivers/ — OPD2405 (OPPO Pad 3 / MT6897) 驱动适配索引

XNU 侧需要自建/适配的四个驱动全部在这里定规格。每个目录一份 `README.md`（规格 + 精确值 + 实现清单 + 验收门），
有代码的目录额外放源码。**只写规格与板级胶水；`repos/**` 只读参考，不在这里改上游代码。**

## 目录与状态

| 驱动 | 目录 | 阶段 | 优先级 | 状态 | 是否需要新写 XNU 代码 | 阻塞点 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Display** | [`Display/`](Display/README.zh-CN.md) + [`Opd2405DispProbe.cpp`](Display/Opd2405DispProbe.cpp) | P0（GOP 桌面）/ P4（120 Hz） | **P0** | 规格完成；**只读探针代码已写**（未编译）；显示后端复用上游 `GopFramebuffer` | 否（复用 `GopFramebuffer`/`NativeLegacyDisplay`；只新增只读探针 + 改 UEFI GOP 交接参数） | UEFI GOP 要按 `0xf93af000/11264/2800×2000` 兜底；`disp=1` 实机验证 |
| **TouchNT36532** | [`TouchNT36532/`](../device/package/TouchNT36532/README.md) | P4（P1 验收：触摸可用） | P1 | 规格完成；无代码 | **是**：MTK SPI2 后端（替 `QcomGeniSpi`）+ `TouchProbe`（4 阶段）+ 固件剥壳/下载；协议与 HID 复用 `ShengNovatekTouch` / `ShengHidInput` | 固件必须来自本机（`FW_NT36532_HUAXING.img`）；触摸分辨率等 `[VERIFY]`；VTP 3.3 V 供电 |
| **MtkUfs** | [`MtkUfs/`](../device/package/MtkUfs/README.md) | P4（存储/持久化） | P1（与触摸并列，属"能装系统"前提） | 规格完成；无代码 | **是**：UFSHCI 标准核心可复用 `ShengUfs` 结构；需新写 MTK glue + 遵守四个不变量（禁 MCQ / 禁 Hibern8 / `regulator_ignore_unused` / 清 WDT） | HCE 关闭后的链路状态未知；SMMU 归属未知；GPT 窗口待本机数据 |
| **MaliG615** | [`MaliG615/`](README.md) | P5（GPU/Metal） | P3（长坡，非桌面必需） | 规格完成；无代码 | **是**：GPUEB/IPI 层 + CSF 启动 + Panthor 式 IOUserClient；同 SoC tb375fc 有可复现 XNU 先例 | GPU_ID（MC6）待实机读；`0x04000000–0x08000000` 在 12 GiB 内存图中的空闲性；固件鉴权 |

优先级说明：**P0 = 能出桌面**（显示，经 UEFI GOP + XNU legacy display），**P1 = 能装/能用**（触摸 + 存储），
**P3 = 体验/加速**（GPU）。触摸与存储互不依赖，可并行；GPU 依赖显示后端先稳定（提交/退休篱笆要和显示同步）。

## 关键硬件值速查（跨驱动）

| 子系统 | 值 | 详见 |
| :--- | :--- | :--- |
| **GIC** | GICD `0x0c400000`（0x40000），GICR `0x0c440000`（0x200000），4-cell interrupts；INTID = SPI + 32 | `UniXNU-mt6897-common/dts/mt6897.dtsi` |
| **显示** | 面板 NT36532W 2800×2000 dual-DSI VDO + DSC 8bpp；120 Hz PCLK 807045 kHz（H 3024 / V 2224）；60 Hz V 4448；144 Hz PCLK 931104 kHz | `Display/README.md` §1–§3 |
| 显示寄存器 | dispsys `0x14000000/0x14200000/0x14400000/0x14600000`；dsi0 `0x1400d000`（INTID 400）；dsi1 `0x1420d000`（INTID 444）；ovl0..3 `0x14402000..0x14405000`；disp_pwm0 `0x1100e000` | `Display/README.md` §4 |
| **framebuffer** | `0xf93af000`，预留 `0x6c50000`，2800×2000，scan 2816，stride 11264，32bpp（0xAARRGGBB）；LK DTB 无 framebuffer 节点 | `Display/README.md` §5 |
| **背光** | 双 KTZ8866：i2c6 `0x11280000`@`0x11`（主）+ i2c11 `0x11b73000`@`0x11`（从）；终值 `0x53`；不要加 GPIO 属性 | `Display/README.md` §8 |
| **触摸** | NT36532W（no-flash）；SPI2 `0x11012000`（GIC SPI 244 → INTID 276）；GPIO11–14 SPI、GPIO9 INT、GPIO60 RESET；SPI 1 MHz 起；固件 `/odm/firmware/tp/24921/FW_NT36532_HUAXING.img`（FwUp 80 B 头 + 249,984 B bin） | `TouchNT36532/README.md` §1–§3 |
| **UFS** | `ufshci@112b0000`（`0x3000`，GIC SPI 168 → INTID 200，`mediatek,mt8183-ufshci`）；`ufsphy@112a0000`（`0x10000`）；IP_VER `0x2240`=`0x01440000`→`0x10440000`；LUN2 misc @ 绝对 LBA 8、4 KiB 块；HCE 交棒时关闭 | `MtkUfs/README.md` §1 |
| **GPU** | GPU `0x13000000`（`0x480000`）；JOB SPI 586 → INTID 618（MMU 617 / GPU 616）；GPUEB `0x13c00000`（`0x30000`），mbox0 `0x13c2fd80`，SPI 588 → 620；GPR13 magic `0x02812969`，CMD_COMMIT=8，`dual-buck=<0>`；`mali_csffw.bin` 290,816 B v2.5.0 | `MaliG615/README.md` §2 |

## 所有阶段共用的前置条件（不归任何单一驱动，但缺了四个驱动全都白搭）

| 项 | 值 / 做法 | 说明 |
| :--- | :--- | :--- |
| **清 LK 看门狗** | `0x1c00a000`：检测 `WDT_MODE.EN`，置位则清 EN 并写 **KEY `0x22000000`** | 否则 **31 s 硬复位**；`[MAINLINE]` `docs/HARDWARE_STATUS.md:25`。UEFI 早期完成 |
| **`regulator_ignore_unused`** | UEFI / XNU / Linux 共用 cmdline 都必须带 | 否则 `vemc`（UFS VCC）在 ~34 s 被关 → 掉盘（`[MAINLINE]` CG192） |
| **12 GiB RAM** | `patches/xnu/0010-opd2405-ram12g-start-s.patch`（MPIDR 掩码 `0xFFFF`、bootstrap 页表钳到 `0x1C000000`）+ `patches/xnu/0011-opd2405-kmem-io-128m.patch`（kmem_io 128 MiB） | 沿用 tb375fc 的 8 GiB 思路；已在 `unixnu-opd2405/patches/xnu/` |
| **控制台** | `console=tty0`（framebuffer/fbcon），**不是 UART**（厂商 `mtk_printk_ctrl.disable_uart=1`，UART0 `0x11001000` 接键盘底座） | 日志靠屏幕 / Advanced Logger |
| **cmdline 汇总** | `regulator_ignore_unused`、`disp-hz=120`（或 144）、`fb_hz=144`、`ca-triple-buffer=1`、`ca-free-wakeup=1`、`fb-half-res=0|1`、`mali=3`、`mtkgpu=1`、`dual-buck=0`、`disp=1`（探针）、`touch=1..4` / `touch-hid=1`（触摸探针）、`native-ufs-root=1` | 逐项见各驱动 README 的 boot args 表 |

## 来源标签（全目录统一）

| 标签 | 含义 | 具体来源 |
| :--- | :--- | :--- |
| `[VENDOR-FDT]` | OPD2405 厂商 boot FDT 派生值 | `repos/opd2405-mainline-src/opd2405-mainline/kernel/arch/arm64/boot/dts/mediatek/mt6897.dtsi`（注释声明取自设备 bootloader 传入的 FDT `board.dtb`） |
| `[MAINLINE]` | 同机 OPD2405 上主线 Linux 7.2 实机验证 | `repos/opd2405-mainline-src/opd2405-mainline/`（`docs/HARDWARE_STATUS.md`、`docs/KNOWN_ISSUES.md`、`tools/…`、`panel-opd2405-nt36532.c`、`nt36xxx.c`、`ufs-mediatek.c`、`spi-mt65xx.c`） |
| `[TB375FC]` | 同 SoC MT6897 参考机 tb375fc 的 XNU/Linux 实测 | `repos/UniXNU-tb375fc-feat-display-120hz/`、`hakios-tb375fc`、`reports/technical-findings.md` |
| `[LIVE]` | 本机 OPD2405 adb 只读采集（2026-12-22） | `collected/OPD2405_live/` |
| `[VERIFY]` | 尚未在 OPD2405 上实测确认 | 各 README 的未决清单 |

## 本次（2026-12-22）整理时发现并修正的旧假设

1. **显示不是 tb375fc 的 2944×1840@770472 kHz / fb `0xfc16f000`**：OPD2405 是 2800×2000@807045 kHz、fb `0xf93af000`、stride 11264。
   旧 `UniXNU-mt6897-common` 里的 `0xfc16f000` 是 tb375fc 值。
2. **UFS 不是"必须新写一整套 MTK 私有控制器驱动"**：厂商 FDT 用的就是主线通用 `mediatek,mt8183-ufshci`；
   UFSHCI 标准部分可复用 `ShengUfs` 结构，MTK 私有动作比旧规格列的少（**MT6897 不执行 DDR_EN 分支**；MCQ 要禁用而不是实现）。
3. **UFS 在 OPD2405 上禁用 MCQ、禁用链路电源切换（Hibern8/Sleep）** —— 旧规格完全没提，这两条是同机实机踩出来的。
4. **面板必须走 DSC 8bpp**（每链路 1108 或 900 Mbps/lane）；旧说法"纯 VDO 非压缩 / 2.79 Gbps 裸跑"是 mainline 阶段 1 注释的已废弃结论，
   裸跑会让双 DSI PHY 过流断电。
5. **NT36532 是 no-flash 变体**：每次上电主机必须下载固件；缺 `nvt_stop_crc_reboot()` 会进 CRC 自重启死循环。旧规格只写了"读 ID/读帧"。
6. **触摸分辨率 `18400×29440`（0.1 px）是 tb375fc 的值**（对应 1840×2944 天马屏），与 OPD2405 的 2800×2000 不匹配 → 已标 `[VERIFY]`。
7. **GPU 的 `dual-buck=<0>` 不是可选项**：single-buck 下必须发 `TARGET_GPU(1)`，发 `TARGET_STACK(2)` 会被固件拒绝（`ack=-1`）导致 GPU_ID=0；
   COMMIT 是 `CMD_COMMIT=8`、32 B 结构、8 字 mbox 新格式；GPR13 magic `0x02812969`。
8. **OPD2405 LK DTB 没有 framebuffer / simple-framebuffer 节点**：GOP 交接必须硬编码 fb 参数兜底（不能只靠 DT）。

## 还没解决的事（全局视角）

| # | 事项 | 影响驱动 | 下一步 |
| :--- | :--- | :--- | :--- |
| 1 | UEFI GOP 是否拿到 `atag,videolfb`、PE_Video 是否 = `0xf93af000/11264/2800×2000` | Display | 实机 `disp=1` 探针 `[FB]` 行 |
| 2 | LK 默认点亮的是 120 Hz 还是 144 Hz 档 | Display | `disp=1` 探针 `[RATE]` 行 |
| 3 | 触摸报告分辨率与 IRQ 极性 | Touch | `touch=1/2/3` 探针；`getevent -p` |
| 4 | HCE 关闭后链路是否仍 Active；UFS 是否过 SMMU | MtkUfs | UFS 只读探针（HCE/HCS/UTRLBA/IS/IE + DME_GET） |
| 5 | OPD2405 的 GPU_ID / OPP 表 / CSF 固件鉴权 | MaliG615 | GPUEB 探针（读 GPR13、GPU_ID） |
| 6 | `0x04000000–0x08000000` 在 12 GiB 图上是否空闲、可作为 CSF 队列区 | MaliG615 | 对照 UEFI memory map 与内核保留区 |
| 7 | `board.toml` 的 `[userdata]` GPT 窗口 / `root_match_volume_uuid` | MtkUfs | 本机分区表 + Data 卷 |
| 8 | 所有 `Opd2405DispProbe.cpp` 编译验证 | Display | 在 macOS runner / Linux 交叉工具链编入 late archive |

## 文件清单

```
drivers/
├── README.md                      # 本文件：索引 + 速查 + 共用前置条件 + 旧假设修正
├── Display/
│   ├── README.md                  # 显示适配规格（面板/时序/DSC/寄存器/FB/boot args/UniXNU 映射/背光/与 tb375fc 差异）
│   └── Opd2405DispProbe.cpp       # 只读显示探针（disp=1/2），由 tb375fc Tb375fcDispProbe.cpp 移植
├── TouchNT36532/
│   └── README.md                  # NT36532W 触控规格（SPI2/GPIO/固件/no-flash/协议/HID displayUUID/XNU 清单）
├── MtkUfs/
│   └── README.md                  # MTK UFSHCI 规格（精确值 + mt8183 兼容结论 + 四不变量 + XNU 清单 + 未知项）
└── MaliG615/
    └── README.md                  # Mali-G615 CSF 规格（GPU/GPUEB 值 + GPR13/COMMIT/dual-buck/固件 + 七步使能）
```

（`NativeLegacyDisplay.cpp` / `LegacyDisplayProbe.cpp` 属于上游 `GopFramebuffer` 侧，本目录**不复制**，只在 `Display/README.md` §7 记录
需要改的常量与 boot args。）
