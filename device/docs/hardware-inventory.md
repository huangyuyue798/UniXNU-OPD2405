# OPD2405 硬件清单与采集状态

## ★ 实机采集结果（2026-12-22，device YOUR_DEVICE_SERIAL，已连接 adb）★

### 已由实机确认（本轮采集）
| 项 | 实机值 | 来源 |
| :--- | :--- | :--- |
| SoC | `ro.board.platform=mt6897`, `ro.soc.model=MT6897`, `ro.soc.manufacturer=Mediatek` | getprop |
| 设备/主板 | `ro.product.device=OP6159L1`, `ro.product.board=k6897v1_64` | getprop |
| 系统 | Android 16 / `OPD2405_16.0.5.1301(CN01)` / incremental `V.16a1e05_f5ef11` / 2026-09-21 | getprop |
| 指纹 | `OPPO/OPD2405/OP6159L1:16/UKQ1.231108.001/V.16a1e05_f5ef11:user/release-keys` | getprop |
| RAM | **12 GB SKU**（MemTotal 11944588 kB ≈ 11.4 GiB） | /proc/meminfo |
| 屏幕 | `wm size` = **2000x2800**（竖屏；横屏 2800x2000） | wm size |
| 触控 | **`FW_NT36532_HUAXING.img`** → NT36532 + **HUAXING 华星屏**双重确认 | /odm/firmware/tp/24921/ |
| GPU 固件 | `/vendor/firmware/mali_csffw.bin`, `/system/vendor/firmware/mali_csffw.bin` | find |
| arm64e/PAC | CPU features 含 `paca pacg` → PAC 硬件支持确认 | /proc/cpuinfo |
| 电源节点 | battery, mtk-battery, mtk-gauge, mtk-master/slave-charger, primary_chg, usb（MT6375 i2c@34） | /sys/class/power_supply |
| 分区布局 | 完整 A/B：boot_a/b, vendor_boot_a/b, init_boot_a/b, dtbo_a/b, lk_a/b, gpueb_a/b, connsys_wifi/bt/gnss_a/b, apusys, audio_dsp, ccu, dpm, gz, mcupm, logo, ... | /dev/block/by-name |
| bootloader | **已解锁**：`fastboot getvar unlocked` = `unlocked: yes`（fastbootd），未签名镜像可传输（`Sending boot.img OKAY`）；adb root 仍不可用（production build） | fastboot getvar / adb root |

### 仍未采集（解锁后 fastbootd 不能 dump 分区：`fetch` 不支持、`oem dump` HAL 不可用）
- `/proc/iomem`（LK 内存保留区）、`/proc/partitions`、`/dev/block/by-name` 内容可读但分区镜像不可 pull。
- boot / vendor_boot / init_boot / dtbo / lk / gpueb / connsys_wifi 分区镜像 → 需 root 或 fastboot。
- DTB/dtbo 反编译（panel compatible、DSI lanes、时序、UFS/GPU 节点、CPU reg/MPIDR）→ 需分区镜像。
- 全部 `REQUIRED` 硬件地址值现已由 `shuilimeiyu/opd2405-mainline` 的 OPD2405 boot FDT 补齐（见 `reports/values-progress.md`）；仅 LK 保留区/initrd 精确值仍待实测。

> 采集包：`collected/OPD2405_live/`（summary.json + manifest.csv + 28 项 OK）。采集脚本已修复 fastboot 阻塞与 A/B 分区名问题。

## 0. 身份（已核实）
- SoC = MediaTek **Dimensity 8350 / MT6897**（**不是** 8360/MT6899），平台 `mt6897`，主板 `k6897v1_64`。
- OPPO 内部板号 **OP6159L1**，项目 ID 24921；国行型号 OPD2405。
- 内核 `6.1.134-android14-11-o-gd252f36df142`（Android 16 / API 36）；另有 `6.1.157-android14-11` 实测。
- → `soc.toml` 的 `mt6899` 兼容项可移除；`board.toml` 的 `soc="MT6897"` 已正确。

| 项 | 公开规格 / 调研结论 | 置信度 | 采集字段 | 状态 |
| :--- | :--- | :--- | :--- | :--- |
| SoC | MT6897 / Dimensity 8350 | 已核实 | `props/key-props.txt` `ro.soc.model` | 待采集精确串 |
| CPU | 1×A715 3.35G + 3×A715 3.20G + 4×A510 2.20G；r1p0/r1p1；4MB L3 | 已核实 | `cpu/cpuinfo.txt` | 待采集 MPIDR |
| GPU | Mali-**G615 MC6**，Valhall CSF，1400MHz，OpenCL r1p3 | 已核实 | `firmware/firmware-key.txt` | 待采集 DTS compatible |
| RAM | 8/12GB LPDDR5X 8533Mbps；SKU 8+128/8+256/12+256/12+512 | 已核实 | `memory/meminfo.txt` + `ro.boot.dram_*` | 待采集 SKU |
| 存储 | 128GB=UFS3.1 HS-G5B；256/512GB=UFS4.0 HS-Gear5，均 2-lane；控制器 IP_VER=0x10440000 | 已核实 | `storage/partitions.txt` + DTB | 待采集节点 |
| 屏幕 | 11.61" LTPS LCD 2800×2000 144Hz，TCL **华星 CSOT** 独供，Real-RGB 10bit，700nit HBM | 已核实 | `display/drm-modes.txt` | 待采集 panel IC/时序 |
| 触控 | **novatek,nf_nt36532**（NT36532 TDDI，480Hz 手指/240Hz 笔） | 已核实 | `touch/getevent.txt` | 待采集固件文件名 |
| PMIC | **mt6375**；充电 **sc8547a**；电量计 ps5170；Type-C 音频 fsa4480 | 已核实 | `power/power-supply.txt` | 待采集节点 |
| 音频 | **mt6897mt6368** codec + **aw882xx_smartpa ×3**（四扬声器） | 已核实 | `audio/asound-cards.txt` | 待采集 ACF 文件名 |
| 无线 | **CONSYS_MT6897**（Wi-Fi 6 2×2 160MHz，BT 5.4）；固件在 `connsys_wifi` 分区而非 /vendor/firmware | 已核实 | `firmware/firmware-list.txt` | 待采集实际文件名 |
| 电池 | 9230mAh 额定/9520mAh 典型，3.91V，67W SuperVOOC | 已核实 | `power/power-supply.txt` | — |
| 固件包 | `OPD2405domestic_11_<ver>CN01_<timestamp>.zip`（ColorOS 15/16，约 8–9GB，含 .ofp 加密） | 已核实 | `props/key-props.txt` | 待采集 display.id |
| 分区 | 确切 by-name 未公开；同平台 OnePlus Pad 3 (OPD2415) 有 boot/init_boot/vendor_boot/dtbo/abl/xbl/tz/hyp/modem/dsp/uefi/super/persist/userdata 等 | 推断 | `fastboot getvar all` | 待采集 |

## CPU 拓扑（同 SoC TB375FC FDT，推断，待 DTB 核实）
- A510（little）：reg `0x000/0x100/0x200/0x300`
- A715（big）：reg `0x400/0x500/0x600`（3.20G）+ `0x700`（3.35G）
- `unixnu,cluster-type`："E"=A510，"P"=A715；PSCI method=smc

## 必须实机采集清单
1. 完整 `getprop`（尤其 `ro.soc.model` 精确串、`ro.build.display.id`）。
2. DTB + dtbo 反编译：panel compatible、DSI lanes、时序、backlight、UFS 节点、GPU 节点、CPU reg/MPIDR。
3. `/vendor/firmware` 文件名列表（NT36532 固件、mali_csffw.bin、aw882xx ACF、CONSYS 文件）。
4. `/dev/block/by-name` 或 `fastboot getvar all`。
5. **`fastboot getvar unlock_ability` / `fastboot flashing unlock` / `fastboot boot` 实测**（见下，最大阻塞）。

## 最大阻塞：Bootloader 解锁（已核实反证）
- CVE-2026-98260-OPD2405 明确记录该机为**锁定态**，采用内核漏洞临时 root，"不解锁 Bootloader、不刷 boot 镜像、重启即失效……这是没有解锁 Bootloader 的必然结果"。
- 7to.cn 有 ColorOS 16 特定版本 Magisk root 服务，但要求"先解锁 BL"（付费/授权途径，**无公开 `fastboot flashing unlock` 成功记录**）。
- XDA "Pad 3 root" 提到的 `fastboot boot boot.img` 属另一机型（EX01/海外版），**不可套用到 OPD2405**。
- 结论：能否官方解锁并 `fastboot boot` 未签名镜像，公开证据不足且倾向否定。**这是 P0 之前的先决条件，必须在实机上第一时间验证**；若不可解锁，则本项目在 OPD2405 上不可行（除非机主有授权解锁途径）。

## ★ 补充：来自 shuilimeiyu/opd2405-mainline（主线 Linux 实机验证）★

来源：https://github.com/shuilimeiyu/opd2405-mainline （OPD2405 同机，Linux 7.2 已跑通桌面）
发布包：`opd2405-mainline-cg387.tar.gz`（280MB，含厂商 DTB 改动 + 内核配置），下载中。

| 项 | 实机确认值（修正） | 之前推测 |
| :--- | :--- | :--- |
| 背光 | **双 KTZ8866**（master i2c6@0x11 / slave i2c11@0x11） | aw882xx（错，那是音频功放） |
| SoC | MT6897（天玑 8350，README 写 8300 为笔误） | MT6897 ✓ |
| 触控 | NT36532，compatible `novatek,nf_nt36532`，SPI 1MHz | NT36532 ✓ |
| 音频功放 | aw882xx_smartpa ×3（与背光无关） | — |
| UFS | 厂商 DTB: `vcc-supply=mt6363_vemc`；需 `regulator_ignore_unused` | UFS 4.0 ✓ |
| GPU | panthor CSF v2.5.0，GPR13 magic 0x02812969，`dual-buck=<0>` | G615 ✓ |
| 充电 | MT6375 / MT6685 | MT6375/SC8547A（部分对） |
| WDT | LK 遗留 WDT，31s 硬复位，需清 EN + KEY 0x22000000 | 未知 |
| boot 分区 | /dev/sdc40(A) / /dev/sdc73(B)，镜像 32829440 字节 | boot_a/b ✓ |

### 待办（修复值写入 XNU 移植）
- [ ] UFS 节点加 `vcc-supply` + boot arg `regulator_ignore_unused`
- [ ] UEFI 早期清 LK WDT（0x1c00a000）
- [ ] 触控 compatible 补 `novatek,nf_nt36532` + SPI 1MHz
- [ ] 背光按双 KTZ8866 写（i2c6@0x11 / i2c11@0x11，终值 0x53）
- [ ] GPU `dual-buck=<0>` + GPR13 magic
- [ ] 从 280MB 源码包提取厂商 DTB 改动，反编译填 REQUIRED 值
