# OPD2405 启动参数参考（已验证自同 SoC 资料）

## DarwinBoot 命令行
- cmdline ≤1000 B，拷入 1024 B buffer；日志 `DARWINBOOT: command line:`。
- tb365fc 基线：`bootopt=64S3,32N2,64N2`（LK 传给 vendor_boot）。

## 显示 / 刷新率（阶段 4，面板 2800×2000@144Hz）
- `vsync=N`（1..240）— 板级可设 120/144。
- `ca-triple-buffer=1`、`ca-free-wakeup=1`。
- `gop-vsync-pll`、`gop-vsync-latch-2stage`、`gop-vsync-timed-present`。
- 同 SoC TB375FC 实测：`disp-hz=120`、`fb_hz=144`、`tbvsync_us=6958`（≈143.728 Hz）；DSI FRAME_DONE INTID 400/444。
- 面板由 LK 预初始化，GOP 复用 scanout，**不依赖 EDID**；需配置 GOP base/pitch/width/height/depth + `/chosen atag,videolfb`。
- 2800×2000@144 像素时钟约 880 MHz > EDID 1.4 上限 655.35 MHz → 用 DisplayID/IOAV 时序，不走 EDID DTD。

## GPU（阶段 5）
- `mtkgpu=1`（GPUEB 上电 / CSF 固件 / MCU 启动 / 测试队列）。
- `mtkgpu_uc=1`（Panthor UAPI）。

## 预留区
- `/chosen/darwinboot-memory-excluded` — DarwinBoot 内存排除占位。
- memory-map / RAMDisk / TrustCache / RootPolicies 占位由 DarwinBoot 填充。

## 触控（阶段 4）
- NT36532 栈只在 announced edge 读帧，否则 0xfd/0xfe watchdog；无特定 boot arg，但需 HID digitizer 带 displayUUID。

## OPD2405 实机更新（2026-12-22）
- **12GB SKU**：实机 MemTotal 11944588 kB。已加 `0010-opd2405-ram12g-start-s.patch`（MPIDR 掩码 0xFFFF + bootstrap pagetable 钳到 0x1C000000）与 `0011-opd2405-kmem-io-128m.patch`。若 12GiB HeadSize 超过 448MiB 导致启动卡在页表建立，抬高 0010 里的 clamp 但保持 < 0x70000000 (TEE)。
- **面板 2800×2000@144Hz**（华星 CSOT，实机 `FW_NT36532_HUAXING.img`）：active 像素率 806.4MHz，含消隐约 880MHz > EDID 1.4 DTD 655.35MHz → 必须 DisplayID/IOAV 时序。建议 boot args：`disp-hz=144`、`fb_hz=144`、`tbvsync_us=~6944`（1/144≈6.944ms）、`ca-triple-buffer=1`、`ca-free-wakeup=1`。精确 porch/PCLK 待原厂 DTB。
- **GIC**：实机同 SoC GICD_TYPER=0x79051e（最大 SPI 991），硬件 vblank 可用 `armcpu_spi_attach(400,...)`（DSI0 FRAME_DONE）。

## OPD2405 实机修复参数（来自 shuilimeiyu/opd2405-mainline，主线 Linux 实机验证）

> 这些是**另一个 OPD2405 移植项目**在同机上实机验证的板级修复，对 UniXNU 移植有直接参考价值。
> 来源：https://github.com/shuilimeiyu/opd2405-mainline

### 存储（UFS 掉电 —— 关键）
- 厂商 DTB 给 ufshci 配 `vcc-supply = mt6363_vemc`；未使用 30s 后 `regulator_init_complete()` 关掉 → 34s 掉盘。
- 修复：cmdline 加 **`regulator_ignore_unused`**。UFS 节点需带正确的 vcc-supply。

### LK 遗留看门狗（31 秒硬复位 —— 关键）
- `mtk_wdt_init()` 检测 `WDT_MODE.EN`，置位时清 EN 并写 KEY `0x22000000`，否则 31 秒硬复位。
- UEFI/XNU 早期必须处理这个 WDT（WDT 基址 0x1c00a000）。

### GPU（Mali-G615 / panthor）
- panthor GPR13 magic `0x02812969`，CMD_COMMIT=8，struct 32B。
- **`dual-buck=<0>`** 禁 TARGET_STACK 才能点亮。
- UFS 内核参数缺 `regulator_ignore_unused` 会掉盘（同上）。

### 触控（NT36532）
- compatible 必须补 **`novatek,nf_nt36532`**；SPI 时钟夹到 **1MHz**（不是更高的值，否则不稳）。

### 背光（修正之前的推测）
- **双 KTZ8866**（不是 RT4831A，也不是之前的 aw882xx 推测）：
  - master i2c6@0x11 / slave i2c11@0x11
  - 主线无条件写官方终值（CG181 的 0x02=0x3B 是错的，官方终值 0x53）。
  - 不能给 KTZ 节点加 GPIO 属性（会 EPROBE_DEFER）。

### 显示 / DRM
- 开机 DRM 默认不 bind；`opd_bind_delay` 单位是秒。
- vendor `disp_dsi0_eof`=0x1c3（不是主线 mt6895.dtsi 的 0x139）。
- CMDQ 默认 token 属性是 `default-tokens`（厂商 DTB）vs `default_token`（主线驱动）。
- framebuffer 摘取 `aperture_remove_all_conflicting_devices()` 要在 `mtk_drm_bind_real()` 开头。
- 物理屏右半闪烁问题：故障在 DSC 之后的 DSI1→面板链路（与 XNU 移植的 P4 显示阶段相关）。

### 分区 / 刷写
- boot A=`/dev/sdc40`, boot B=`/dev/sdc73`，镜像 32829440 字节。
- 救援：`fastboot flash boot img/boot.img` + flash 三个 vbmeta-disable 镜像。
- root 后可用 `dd` 写两槽（两条 dd 命令，回读 md5 校验）。
