# OPD2405 与参考机 tb375fc / tb365fc 的板级差异

> **参考对象**
> - **tb375fc** = 联想小新 Pad Pro 12.7 (2025) / P98300DA2，MT6897，8 GB RAM，2944×1840 120 Hz Tianma NT36532，已实机跑通 macOS 27.3 桌面（`repos/UniXNU-tb375fc-feat-display-120hz`）。显示 / 触控 / UFS / GPU 的主要参考。
> - **tb365fc** = 联想小新 Pad 12.1 (2025)，MT6835，8 GiB，1600×2560（`repos/uefi-tb365fc-main`）。只提供 Mu-Silicium UEFI 平台**结构**与 LK 交接思路；SoC 不同，外设地址与面板值**不可沿用**。
> - **同机参考** = `shuilimeiyu/opd2405-mainline`（OPD2405 实机主线 Linux 7.2 桌面），其 `kernel/arch/arm64/boot/dts/mediatek/mt6897.dtsi` 注释声明每个值取自设备 bootloader 实际传入的 FDT（下文记为 **[厂商FDT]**）。
>
> **来源标记**：[实机] OPD2405 YOUR_DEVICE_SERIAL · [厂商FDT] OPD2405 启动 FDT / 厂商面板驱动 · [同SoC] tb375fc 实测 · [模板] tb365fc 继承值（对 OPD2405 不成立）

## 1. 精确值对照表

| 维度 | tb375fc（参考） | opd2405（本项目） | 来源 | 对移植的影响 |
| :--- | :--- | :--- | :--- | :--- |
| 板型 | 小新 Pad Pro 12.7 (2025) / P98300DA2 | OPPO Pad 3 / OPD2405 / OP6159L1 / k6897v1_64 | [实机] getprop | 面板、触控、电源树不同 |
| 结构 | 非 format 2，脚本含作者本机路径 | format 2 标准设备仓库 | — | **只能参考，不能 fork 改名** |
| SoC | MT6897（README 写 "Dimensity 8300 / MT6897"） | **MT6897**（`ro.board.platform=mt6897`、`ro.soc.model=MT6897`）；OPPO 宣传名为天玑 8350，**不是 8360 / MT6899** | [实机] | 同 SoC，mt6897.dtsi 可复用（需按厂商 FDT 校正） |
| CPU | 4×A510 + 4×A715（mt6897.dtsi 共享） | 4×A510 `0x000–0x300` + 4×A715 `0x400–0x700`，PSCI smc，PAC（`paca pacg`） | [实机]+[厂商FDT] | 同拓扑；start.s 需 `0xFFFF` MPIDR 掩码（补丁 0010） |
| GICv3 | 见 §2（仓库内无法证明其运行时基址） | **GICD `0x0C400000` / GICR `0x0C440000`**，厂商 FDT 为 4-cell 中断描述；`0x0C000000` 被 `mediatek,gic500` 占用 | [厂商FDT] | 不可套用 MTK 家族默认 `0x0C000000` |
| Timer | 13 MHz | 13 MHz | [厂商FDT] | 一致 |
| UART0 | —（日志走 framebuffer） | **`0x11001000`，IRQ SPI 250**（厂商 cmdline 有 `disable_uart=1`） | [厂商FDT] | tb365fc 模板的 `0x11002000` / SPI 0x18e 作废 |
| RAM | 8 GB SKU（其 XNU 分支按 8 GB 打 `xnu-start-s-ram8g.patch`）；另有 12 GB 的 tb375fc 在跑 mainline | **12 GB SKU**：`0x40000000` 起，跨度 `0x300000000`（End `0x340000000`），MemTotal 11944588 kB | [实机] | 需 start.s 页表钳制 + kmem_io 128M（`patches/xnu/0010`、`0011`） |
| 屏幕 | 12.7" 2944×1840 @120 Hz，**天马 Tianma**，`nt36532_dsi_vdo_144hz_tianma_lcm_drv` | 11.61" **2800×2000**，LTPS LCD，**TCL 华星 CSOT / HUAXING**，compatible `oplus24921_nt36532w_2800_2000_dual_dsi_vdo_144hz_csot`，120 Hz 首选 + 144 Hz | [实机]+[厂商FDT] | 面板初始化与全部时序必须重写 |
| 面板时序 | 120 Hz：HTotal 3132 × VTotal 2050，**PCLK 770.472 MHz** | 120 Hz（首选）：**807045 kHz**，H 2800/2970/2998/**3024**（hskew=1），V 2000/2026/2028/**2224**；60 Hz：807045 kHz，V 2000/4250/4252/**4448**；144 Hz：**931104 kHz**（VTotal 未复核，按 143.97 Hz 反推 ≈2138，需抬高 DVFSRC vcore，mainline 未稳定点亮 → VERIFY）；双 DSI 4 lane、RGB888 | [厂商FDT] 面板驱动（`panel-opd2405-nt36532.c`） | 两者都超 EDID 1.4 DTD 上限 655.35 MHz → 必须 DisplayID / IOAV 时序 |
| 面板压缩 / 链路速率 | 天马面板模块自带 120 Hz 参数 | **必须开 DSC 1.2 8bpp**：每条链路半屏 1400×2000、slice 700×20、chunk 700、`dsc_cfg=0x22`、`ver=0x12`、`dual_dsc_enable=1`；官方 `data_rate=1108` Mbps/lane，mainline 覆写为 900 Mbps/lane | [厂商FDT] / mainline | 不压缩裸跑需 2421（120 Hz）/ 2793（144 Hz）Mbps/lane → 双 DSI PHY 过流，约 48 s 硬件断电；XNU 阶段只发布时序给 IOAV，不写 DSI/DSC 寄存器 |
| Framebuffer | `0xFC16F000`，vram `0x3E90000`，stride 11776（2944×4） | **`0xF93AF000`**，size `0x6C50000`，可见 2800×2000，scan line 2816 px，**stride 11264 B**，32 bpp（0xAARRGGBB）；**LK DTB 里没有 framebuffer / simple-framebuffer 节点**，`/chosen atag,videolfb` 是否存在未证实 | [厂商FDT] / mainline 实机 | 硬编码 tb375fc 基址会写坏内存；UEFI GOP 必须以 `0xF93AF000 / 11264 / 2800×2000 / 32bpp` 硬编码兜底；`GopFramebuffer/NativeLegacyDisplay.cpp` 从 `PE_current_console` 动态读几何，无需改代码 |
| 显示寄存器 / IRQ | dispsys `0x14000000/0x14200000`，DSI0 `0x1400D000`、DSI1 `0x1420D000`，DSI FRAME_DONE INTID 400 / 444，mutex INTID 386 / 418，disp_pwm0 `0x1100E000` | 同左（mt6897.dtsi 共享）；GICD_TYPER `0x79051e`（max SPI 991）足够挂这些 INTID | [同SoC] | 寄存器块可复用；面板时序不可复用 |
| 背光 | 双路背光 I2C `i2c_lcd_backlight@36` / `i2c_lcd_second_backlight@36` + `disp_pwm0 0x1100E000` | **双 KTZ8866**：i2c6 `0x11280000`@**0x11**（主）/ i2c11 `0x11B73000`@**0x11**（从）+ `disp_pwm0 0x1100E000`；官方终值 `0x02=0x53`（非 `0x3B`）；不可给 KTZ 节点加 GPIO 属性；P0–P3 由 LK 保持常亮 | [厂商FDT] / mainline 实机 | 器件型号、I2C 地址都不同；aw882xx 是音频功放不是背光 |
| 触控 | NT36532（天马），内部 SPI2，已验证（Boot 58，`Tb375fcTouchHid`） | **NT36532W（华星，no-flash 变体）**，compatible `novatek,nf_nt36532`；**SPI2 `0x11012000`（GIC SPI 244 → INTID 276）**，GPIO11–14 SPI、GPIO9 INT、GPIO60 RESET，**SPI 时钟 1 MHz 起**；固件 `/odm/firmware/tp/24921/FW_NT36532_HUAXING.img`（FwUp 80 B 头 + 249,984 B bin），每次上电主机必须下载 | [实机]+[厂商FDT] / mainline 实机 | 同 IC、不同面板/固件；1 MHz 与 GPIO 为 OPD2405 值，不能抄 tb375fc；报告分辨率 18400×29440 是 tb375fc 值，OPD2405 待 VERIFY |
| UFS | UFS 4.0，LUN2 持久化覆盖层已验证（Boot 66/70）；控制器地址参考仓库未记录 | **`mediatek,mt8183-ufshci`**（不是 mt6897-ufshci），reg `0x112B0000` size **`0x3000`**，IRQ SPI **168**（INTID 200）；PHY `0x112A0000`（`0x10000`，`mediatek,mt8183-ufsphy`）；IP_VER `0x10440000`；`vcc-supply=mt6363_vemc`，缺 `regulator_ignore_unused` 约 34 s 掉盘；**禁 MCQ、禁 Hibern8/Sleep**，HCE 交棒时关闭；LUN2 misc 在绝对 LBA 8 | [厂商FDT] / mainline 实机 | XNU 侧复用 ShengUfs 的 UFSHCI 标准部分 + 新写 MTK glue；规格已按精确值修正 |
| GPU | Mali-G615 **5 核**（Boot 62：`GPU_ID=0xb8a31030`，CSF MCU v2.5 `GLB_PING` ok） | Mali-G615 **MC6**，GPU `0x13000000`（`0x480000`）；JOB/MMU/GPU = SPI 586/585/584 → INTID **618**/617/616；GPUEB `0x13C00000`（`0x30000`），mbox0 `0x13C2FD80`，SPI 588 → 620；`mali_csffw.bin` 290,816 B v2.5.0 | [厂商FDT] / [同SoC] | CSF 思路可复用；核数不同；主线修复：GPR13 magic `0x02812969`、`CMD_COMMIT=8`、32 B 结构、`dual-buck=<0>`（发 `TARGET_STACK` 会被固件拒绝） |
| 看门狗 | —（参考仓库未记录） | LK 遗留 WDT：`mediatek,mt6589-wdt` @ **`0x1C00A000`**（0x100），31 s 硬复位，需清 EN + 写 KEY `0x22000000` | [厂商FDT] / mainline 实机 | UEFI 早期与 XNU 都要处理，否则开机 31 s 复位 |
| 启动分区 | — | boot A `/dev/sdc40`、boot B `/dev/sdc73`；原厂 boot.img 32829440 字节；`fastboot boot` 试错后 owner 自行 flash | mainline 实机 | `[package] boot_partition_bytes` 与 verify 需对齐 |
| 引导 | 私有 UEFI（作者板级） | 自建 `uefi-opd2405`（由 tb365fc Mu-Silicium 平台移植，未编译）；`--uefi ../uefi-opd2405` | — | P0 硬门槛 |
| Boot 模板值（**仅 tb365fc 适用**） | — | tb365fc：LFB `0xFCF2B000`/1600×2560、UART `0x11002000`、GIC `0x0C000000`/`0x0C040000`、8 GiB、kernel_addr `0x40000000`、ramdisk `0x66F00000`、tags `0x47C80000` | [模板] | 前三项在 OPD2405 上均为**错值**；交接地址同族但仍是 VERIFY(OPD2405) |

## 2. GIC 基址为什么是 `0x0C400000` / `0x0C440000`

- **OPD2405 [厂商FDT]**：`/interrupt-controller` 为 `0x0c400000`（dist，`0x40000`）+ `0x0c440000`（redist，`0x200000`），`#interrupt-cells = <4>`（`<GIC_SPI n type wakeup>`）；`0x0c000000` 上另有一个 `mediatek,gic500` 节点。mainline 作者据此以厂商 FDT 为准，并注明若内核卡在 `Calibrating` / `no timer`，把两行换成 `0x0c000000`/`0x0c040000` 各出一份 dtb 对比——是**单变量 A/B**，不是已证的备选值。
- **tb375fc**：mainline tb375fc 板级 DTS 头注释写 "GIC `0xc000000` + 重分发 `0xc400000`"（即 MTK 家族默认口径），但该板级 DTS **没有覆盖** `mt6897.dtsi` 的 GIC 节点，仍继承厂商值 `0x0c400000`/`0x0c440000`；其 XNU 侧 `ArmCpu.cpp` 从 live DT 读取 GIC 基址，**不硬编码**。因此仓库内没有可直接引用的 tb375fc 运行时 GIC 基址证据。
- **结论**：OPD2405 的 DTS（`UniXNU-mt6897-common/dts/mt6897.dtsi`）与 UEFI（`MT6897Pkg.dsc.inc` 的 `PcdGicDistributorBase/PcdGicRedistributorsBase`）统一采用厂商 FDT 的 `0x0C400000`/`0x0C440000`，对 ADT 归一化为 3-cell；首次启动若卡在 timer 校准，再按上面的 A/B 回退 `0x0C000000`/`0x0C040000`。

## 3. 早期文档中已废弃的推测（修正记录）

| 项 | 早期推测（已废弃） | 现在的精确值 | 依据 |
| :--- | :--- | :--- | :--- |
| GICv3 | `0x0c000000`/`0x0c040000`，3-cell | `0x0c400000`/`0x0c440000`，厂商 FDT 4-cell | [厂商FDT] |
| UART0 | `0x11002000`，SPI 0x18e | `0x11001000`，SPI 250 | [厂商FDT] |
| UFS | `mt6897-ufshci`，窗口 `0x10000` | `mediatek,mt8183-ufshci`，窗口 `0x3000`，IRQ SPI 168，PHY `0x112a0000` | [厂商FDT] |
| 面板像素时钟 | ~880 MHz 估算 | 120 Hz = 807045 kHz；144 Hz = 931104 kHz | [厂商FDT] 面板驱动 |
| Framebuffer | `0xFC16F000`（tb375fc） | `0xF93AF000`，size `0x6C50000`，stride 11264 | [厂商FDT] |
| 背光 | RT4831A / aw882xx | 双 KTZ8866，i2c6@0x11 / i2c11@0x11 | mainline 实机 |
| 触控 | "待确认" | NT36532（华星），`novatek,nf_nt36532`，SPI2 1 MHz | [实机]+mainline 实机 |
| 刷新率 | "144 Hz（TCL 华星）" 单一模式 | 120 Hz 首选 + 60 Hz + 144 Hz（VERIFY）三组时序；面板 2800×2000 | [厂商FDT] 面板驱动 |
| 面板压缩 | "纯 VDO 非压缩 / 144 Hz 2.79 Gbps 裸跑" | **必须 DSC 1.2 8bpp**（官方 1108 Mbps/lane，mainline 覆写 900）；裸跑 2421/2793 Mbps/lane 会 PHY 过流，约 48 s 断电 | mainline 实机 |
| RAM | "8 / 12 GB" | 本机 12 GB SKU（跨度 `0x300000000`） | [实机] MemTotal |
| GPU 核数 | "MC6（同 tb375fc）" | OPD2405 **MC6**；tb375fc 为 **5 核**（GPU_ID 0xb8a31030） | [同SoC] Boot 62 |

## 4. 可复用 vs 必须重写

- **可复用（按 OPD2405 值校正后）**：`mt6897.dtsi` 的 CPU/GIC/timer/显示寄存器块与 INTID；tb375fc `ArmCpu.cpp`（从 DT 读 GIC 基址的设计）；NT36532 的 HID 协议层（换 SPI2 后端与 1 MHz 时钟）；Mali-G615 CSF bring-up 思路（注意 6 核、`dual-buck=<0>`、GPR13 magic）；start.s 页表钳制的思路（已按 12 GB 改写为 `patches/xnu/0010`、`0011`）；tb365fc 的 Mu-Silicium 平台结构、BootShim/LK 交接与 `Resources/MuPatches` 五件套。
- **必须重写 / 重新测量**：`uefi-opd2405` 的 FB 基址、12 GB 内存图、LK 保留区与 ramdisk 地址；CSOT 面板初始化与 120/144 Hz 时序；背光双 KTZ8866 驱动；`MtkUfs`（mt8183-ufshci + `regulator_ignore_unused`）；触控 GPIO 与 SPI 时钟；LK 遗留看门狗处理。
- **禁止**：直接 fork tb375fc 改名（脚本硬编码作者路径、驱动绑定天马面板与 tb375fc 地址）。
