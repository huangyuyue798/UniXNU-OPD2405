# UniXNU on OPPO OPD2405（OPPO Pad 3）— 原生 macOS 27.3 移植

[![Language: English](https://img.shields.io/badge/Language-English-blue)](README.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](README.zh-CN.md)
[![License](https://img.shields.io/badge/License-BSD--2--Clause--Patent-green)](LICENSE)
[![G1 8-Core SMP](https://img.shields.io/badge/G1_8--Core_SMP-PASS_2%2F2-brightgreen)](#4-已完成的-8-核驱动与多核贡献m1--g1)
[![GPU CSF](https://img.shields.io/badge/GPU_CSF_L2%2FL3_HW-PASS-blueviolet)](#5-gpu-驱动进展mali-g615-mc6)

**语言 / Language：** **[English](README.md)** | **[简体中文](README.zh-CN.md)**（点击上方按钮或此处一键切换）

> **当前快照（2026-12-29，截至 `sec260` / `swcomp98`）**
> **项目仍在进行中。** CPU 8 核 SMP 稳定性（G1 / M1 门禁）已连续两轮通过 120 秒真机验收；**Mali-G615 内核态 CSF 命令流驱动已在真机通过 L2 和 L3**（`L2=300`，`L3 r=300 ok=256 fl=0`）。当前 G2 卡在正常模式下 OpenDirectory 打开 `/Search` 亚秒级失败，导致 `libinfo` 无法注册、`WindowServer` 到不了 SkyLight `WaitMetal`。

---

## 1. 总目标——完善全部硬件驱动，不只是“点亮屏幕 + 能触控”

**本项目的最终目标，是让 OPPO OPD2405 上的所有硬件子系统和外围设备在原生 macOS 27.3 下都能正常工作、打磨完善——成为一台真正可日常使用的 macOS 平板，而不是只点亮屏幕、能用触控就收工。**

让真正的 `WindowServer` 桌面上屏（G3）和触控可用（G4）只是 **第一阶段（Phase I：核心图形界面基础）**。在此之上，总目标明确包含：

- **第二阶段（Phase II：原生 GPU / Metal 硬件加速）**：在 Mali-G615 MC6 上打通 IOKit GPU provider、IOSurface 显存共享、Metal 插件/ICD 和着色器编译链路。
- **第三阶段（Phase III：全部外围硬件驱动补齐）**：
  - 原生显示管线与背光亮度调节（双 DSI 高刷屏 + 双 KTZ8866 背光驱动）；
  - 手指触控 **与手写笔（压感、倾角、侧键、悬停）**；
  - 音频播放（`mt6368` 声卡 + 3 颗 `aw882xx` 智能功放四扬声器）、麦克风录音、耳机接口检测与 Type-C 音频切换；
  - **Wi-Fi 6 + 蓝牙 5.4**（CONSYS，固件在独立 `connsys_wifi` 分区）以及 GNSS 定位 / FM 节点研究；
  - **电池电量计、PMIC 与 67W SuperVOOC 快充**（充电温控保护必须保留）；
  - **热管理、CPU/GPU 动态调频（DVFS）、休眠唤醒（suspend/resume）与续航功耗**；
  - USB-C 数据、外设连接与角色切换；
  - 电源/音量实体键、Pogo 接口与外接键盘（含唤醒）；
  - **前后摄像头与闪光灯**、加速度计/陀螺仪/光感等传感器（具体型号从原厂完整 DTB 核准后逐项立项）。
- **第四阶段（Phase IV：系统级打磨与长测）**：ColorOS 与 macOS 双系统干净切换、睡眠唤醒稳定、温控与续航达标、≥10 次完整冷启动进桌面并操作全部已启用外设而不损坏数据。

每个外设的实机硬件参数、地址/固件位置和分项验收标准详见 **[`docs/PERIPHERAL_ROADMAP.zh-CN.md`](docs/PERIPHERAL_ROADMAP.zh-CN.md)**。

### 目标硬件规格（实机核实）

| 项目 | 已核实规格 |
|---|---|
| 设备 | OPPO Pad 3（型号 `OPD2405`，内部代号 `OP6159L1` / `k6897v1_64`） |
| SoC | 联发科天玑 8350（**MT6897**） |
| CPU | **8 核**：1× Cortex-A715 3.35GHz + 3× Cortex-A715 3.20GHz + 4× Cortex-A510 2.20GHz |
| GPU | Arm Mali-**G615 MC6**（Valhall CSF，固件接口 v2.5.0）——**6 个 GPU 核，与“8 核 CPU”不是一回事** |
| 内存 / 存储 | 12 GB LPDDR5X（DRAM 基址 `0x40000000`），UFS 4.0（SKhynix HN8T 系列固件，LUN2 ≈ 238.4 GiB 存 Android `sdc`） |
| 屏幕 / 触控 / 手写笔 | 11.61 英寸 2800×2000 华星光电（CSOT）LTPS LCD（双 DSI、DSC 8bpp、120/144Hz），Novatek NT36532 触控+手写笔（SPI 限 1MHz），双 KTZ8866 背光芯片 |
| 音频 / 无线 | `mt6897-mt6368` 声卡 + 3 颗 `aw882xx` 智能功放（四扬声器、反向声道配置）+ `fsa4480` Type-C 音频切换；联发科 CONSYS Wi-Fi 6 2×2 160MHz + 蓝牙 5.4（另有 GNSS/FM 相关 DT 节点与分区） |
| 电源 / 其他外设 | MT6375 PMIC + `mtk-gauge` 电量计、SC8547A 电荷泵分压快充 / 67W SuperVOOC（独立 VOOC 固件 `oplus_vooc_fw_op10.bin`）、约 9230–9520mAh 电池；摄像头与闪光灯（`camisp-l13/l14`、`flashlights_dunhuang`）、USB 控制器 `11201000.usb0`、Pogo 外设唤醒（`pogo_wakeup`） |
| 运行环境 | `xun` hypervisor（EL2 截获 GIC 与 SMC），arm64e 硬件 PAC；`_b` 槽跑实验 macOS，`_a` 槽保留 ColorOS 兜底 |

## 2. 总体里程碑路线图（门禁制，但门禁只是阶段验收不是终点）

坚持不可跳步与防退化纪律（禁止 `cpus=1`、一次只改一个可证伪变量、指标退化立即回滚）。G0–G4 只是第一阶段基础门禁。

| 阶段 / 门禁 | 范围 | 当前状态 |
|---|---|---|
| **P1-G0** — 可信基线 | 精确回滚 WP141 干净基线、`misc` 一次回退兜底回 ColorOS `_a` | **通过**（`sec151`、`sec152`） |
| **P1-G1 (M1)** — 8 核 CPU SMP 稳定 | 8/8 核在线、IRQ/CS 零掉队、`launchd` 与 `WindowServer` 存活满 120s、自动回 `_a` | **通过（连续两轮 `sec158`、`sec159`）** |
| **P1-G2 (M2)** — WindowServer 软件合成 | 解开早期 IPC 阻塞、真机执行 `WaitMetal` 绕过（`g_m2_diag` 验证）、swap/帧计数单调上升 | **进行中——卡在 OD `/Search` → `libinfo` 链** |
| **P1-G3** — 真桌面上内屏 | `WindowServer` 真帧通过 `OpdGopDisplay`/原生显示链上屏（G2 未过不强开 GOP） | 未开始 |
| **P1-G4** — 触控与手写笔输入 | NT36532 多点触控与手写笔事件进入 macOS HID 并驱动真实 UI | 源码在设备包内，门禁验证未开始 |
| **P2-GPU** — 原生 GPU 加速 | 内核 CSF 阶段 **L0/L1/L2/L3 均已通过** → 下一步：IOKit GPU provider、IOSurface 共享、Metal 插件/ICD（PanVK/Mesa 编译路线） | 内核 CSF 阶段已完成；用户态 Metal 待做 |
| **P3-PERIPH** — 全外围驱动补齐 | 原生显示/背光、手写笔、扬声器/功放/麦克风、Wi-Fi/BT/GNSS、电池/快充、热管理/DVFS/休眠、USB-C、按键/Pogo、摄像头/闪光灯、传感器 | 已按外设拆成独立门禁，详见 [`docs/PERIPHERAL_ROADMAP.zh-CN.md`](docs/PERIPHERAL_ROADMAP.zh-CN.md) |
| **P4-SOAK** — 整机成熟化 | 休眠唤醒可靠、续航与温控达标、≥10 次冷启动进桌面并运行全部已启用外设且不损坏 `/data` | 未开始 |

门禁标准全文见 [`docs/ROADMAP.zh-CN.md`](docs/ROADMAP.zh-CN.md)；历史 2026-12-28 原版路线图保留在 [`docs/ROADMAP_MASTER.zh-CN.md`](docs/ROADMAP_MASTER.zh-CN.md)。

## 3. 已打通的基础设施与底层能力

- **远程 shell 与观测通道**：免拍照远程 shell（`unixnu_shell.py` 通过 UFS `OPDCMD01`/`OPDLOG01` 槽位收发命令与输出，屏幕二维码状态报告兜底）、KASLR 离线符号化与共享缓存反汇编工具链。
- **用户态基础执行环境**：自定义 Mach-O 通过正路 CDHash 加入 `trustcache.bin` 运行（不破坏 AMFI/代码签名上下文）；可写 RAM APFS（IOKit RAM 盘 + `newfs_apfs` + `mount_apfs`）挂载成功；dyld 共享缓存映射、`ioreg` 和常用命令行工具可用。
- **UFS 存储驱动（`MtkUfs`）**：已链入内核承担存储访问与 S60/S61/page 62 直写日志；按保护设计 UFS 原厂分区只读（`reportWriteProtection` 写保护），只有 RAM 模式块设备可写。
- **显示驱动（`OpdGopDisplay`）**：`libOpdGopDisplay.a` 已强链进测试内核，legacy framebuffer 接口符号在 `nm` 表中（切屏开关按门禁留到 G3 后）。

## 4. 已完成的 8 核驱动与多核贡献（M1 / G1）

> **“8 核”指 CPU 8 核 SMP**（`mpidr=0x81000000..0x81000700`，含 C5），不是 GPU 核数。

1. **ArmCpu GIC/IPI 与中断排空修复**（[`drivers/ArmCpu/ArmCpu.cpp`](drivers/ArmCpu/ArmCpu.cpp)、[`scripts/bringup/_patch_m1_ipifix.py`](scripts/bringup/_patch_m1_ipifix.py)）：
   - `OPD_ICPENDR_M1_FIX`：SPI IPI 先写 GICD `ICPENDR` 清软件 pending 锁存（`dsb sy; isb`）再调 `ipi_handler()`；
   - 中断排空循环上限 **64 个/次进入**，放在 **EOI 之后**（绝不漏 EOI）；
   - IPI 目标核编号用 `ml_get_cpu_number(peer->signalTarget())` 与 `IROUTER` 一致；
   - 定时器 IRQ 回调只做本地 `timer_call` 重排 + 原子计数（中断内零 UFS I/O）。
2. **多核 exec 与 launchd 拉起基线**：WP141 `kern_exec.c` + `exec-stand-in=/private/apfs_noop`（保持 `smp=1`），提前准备 RAM 可写 Data 盘 `dslocal` 模板、`/private/etc` 与 launchd 状态目录。
3. **G1 `fix2`：OD 安装盘模式 `MNT_UNION` 联合挂载**（[补丁](patches/xnu/g1-fix1-to-fix2-od-installer-mode.patch)）：
   - 在 RAM Data 盘创建 `/private/etc/rc.cdrom` 与 `/private/opd_sys_inst/Installation`，在 OD 加载配置前 `MNT_UNION` bindfs 到 `/System`；`ENOENT` 自动回退下层保证 `/System/Library` 完整可见。
   - 不改 OD 二进制一个代码字节，使其原生进入 `_od_installer_mode`、跳过 `/Search` panic 和看门狗并在主循环存活。

**两轮正式验收结果**（镜像 `boot-p0-g1-fix2.img` SHA-256 `4f72016842a6470769b4c67dd141de9b35be3fd2802e801ba1f1ec4c1d1bb58a`，原始文件见 [`evidence/`](evidence/)）：

| 指标 | `sec158_g1_fix2` | `sec159_g1_fix2` |
|---|---|---|
| 在线核数 / 停滞 | 8/8 核，`max_irq_ms=max_cs_ms=0`，>0.5s 停滞次数全 0 | 同样全部归零 |
| `launchd` / `WindowServer` 存活 | pid 1 / pid 169 存活至 `119.505s`（`miss=0`） | pid 1 / pid 168 存活至 `119.860s`（`miss=0`） |
| 收尾 | `window end el=120s`、校验和通过、自动回 `_a`（`uid=0`、`ok=true`） | 同样通过 |

*诚实边界*：G1 证明多核稳定与 `WindowServer` 进程生命周期不断，**不代表 GUI 初始化或桌面已经上屏**。

## 5. GPU 驱动进展 —— Mali-G615 MC6（内核 CSF L0–L3 均已真机通过）

> **注意命名口径**：这里说的 **L0/L1/L2/L3 是驱动内部的 CSF 硬件执行分层**（对应 `libOpdMali`、`L2Fix`、`L3Fix` 模块），不是早期规划文档里把“L2 用户态图形 API”叫做 L2 的旧分层。早期旧规划里 L2 指用户态 Metal API，而我们说的 L2/L3 已过指的是 **CSG 环、BO 映射、CS 命令流真机执行与多 BO 压测已通过**。

| 驱动分层 | 内容 | 真机状态 |
|---|---|---|
| **L0** — GPUEB 上电与时钟 | GPR13 magic `0x02812969`、GPUEB mbox `INIT_SHARED_MEM` / `POWER_CONTROL(1)` / `COMMIT(target=1, idx=5=350MHz)`（只发 `target=1` 因 `dual-buck=0`）、BG3D 时钟门用 `CLR(+0x08)` 正确打开、`GPU_ID` 读回 `0xb8a3xxxx` | **已通过** |
| **L1** — LPAE AS0 与 CSF MCU | 4 级 LPAE 4K 页表、装载 CSF v2.5.0 固件（跳过 `PROT` 段、`0x04000000` 共享窗口非缓存映射）、MCU AUTO 启动、**`GLB_PING` 收到 ACK**（汇总 `P2M r=300`、`p=1`） | **已通过** |
| **L2** — CSG 环 + BO/LPAE 映射 + 首个 CS 作业 | CSG0 START 与 `ENDPOINT_CONFIG` 握手成功、16 KiB CS 环形队列提交、5 条 CS 指令流（MOVE48/MOVE32/STORE 等）在 GPU 执行并**把测试 magic 写入目标 BO，CPU 回读核对一致** | **已通过（`L2=300`）** |
| **L3** — 多 BO 隔离与连续压力 | **16 块独立 BO cookie 隔离测试全过** + **256 次连续作业提交全部成功、0 fault** | **已通过（`L3 r=300 bo=16 iso=16`，`S ok=256 fl=0 f=0`）** |

- **实测通过的库组合与运行方式**：L1 用 `drivers/MaliG615_main`（仓库内归档在 [`drivers/MaliG615/core/`](drivers/MaliG615/core/)）编出的 `libOpdMali.a` + [`drivers/MaliG615/L3/ring_fix/src/`](drivers/MaliG615/L3/ring_fix/src/) 编出的 `libOpdMaliL2Fix.a`、`libOpdMaliL3Fix.a`，通过 `python tools/unixnu_shell.py --mali --timeout 90`（`flags=2` 走 WP60 Phase B）实机跑出上述数值。汇总证据见 [`evidence/gpu_l2_l3_summary.json`](evidence/gpu_l2_l3_summary.json)。
- **`ring_fix` 修掉的三个根因**（此前初版 L2 `run_test` 单次能通，但后续 UAPI 提交容易超时的原因）：
  1. **重启 CSG 把宿主 `insert` 清零而硬件 `extract` 不归零**：变成 `insert=40, extract=40` 相等，CS 前端以为队列为空不取指 → 修复为跨重启保持单调递增的 64 位 `insert`/`extract`；
  2. **40B（5 条指令）指令块不按 64B 缓存行对齐**：下一个未写完的作业落在 CS 前端预取缓冲已缓存的旧缓存行里，导致执行旧数据/NOP 而不报错 → 修复为按 64B 缓存行对齐并用 NOP 填充（对齐 panthor `NUM_INSTRS_PER_CACHE_LINE` 规则）；
  3. **把环形队列当线性数组用**（写满 409 个作业就 `-924` 永不回绕）且 L2/L3 多头写指针互相打架 → 修复为物理位置 `insert & (ringSize-1)` 回绕、可用空间按 `ringSize-(insert-extract)` 算，并统一由加锁的 L2Fix 引擎单写者提交。
- **关键硬件极性铁律（写反会总线 SError）**：MT6897 的 BG3D 时钟门 `mtk_clk_gate_ops_setclr` 非反相——**写 `CLR(0x08)` 才是开门（STA bit0 清 0）**，写 `SET(0x04)` 是关门。12 月 25 日旧版 `STATUS.md` 里“SET 开门”的旧描述已作废，`MaliG615_main` 已按 `CLR(+8)` 修正。
- **GPU 后续还剩什么**：**用户态 Metal 硬件加速尚未完成**。接下来是四层工作：① IOKit GPU provider（兼容 `IOGPUFamily`/`IOAccelerator` 属性与 user client）；② `IOSurface` 显存 backing 共享；③ 用户态 Metal 插件 bundle（`MetalPluginName` 查找规则、`/Library/GPUBundles` 需 rootless xattr 且插件和 dylib 的 CDHash 要进 `trustcache.bin`，**绝不全局关 CS**）；④ 着色器编译链走 **Metal/AIR → SPIR-V → Mesa PanVK/Panfrost**（参考同 GPU G615 MC6 已跑通的 `SuperProgramer64/iPocOS`；只支持 Adreno 740 的 `NativeMetal` 不能直接套用）。当前 G2 先用软件合成推进桌面链路，与 Metal 硬件栈并行解耦。

## 6. 当前卡点（G2）——OD `/Search` 亚秒级失败与 `libinfo` 未激活

G2 三项硬标准目前均未达成。已实锤的因果链：

```text
G1 fix2 留下的 /etc/rc.cdrom + /System/Installation 标记
  → OD 原生判 gBaseSystem=1（安装盘模式），跳过 stage 9 _odcache_module_load，libinfo 没加载

VFS lstat 守卫（对 OD 的这三个标记路径返回 ENOENT）
  → OD 回到正常分支（gBaseSystem=0），stage 6 /Local/Default 打开成功
  → stage 7 打开 /Search 在 < 1 秒内返回 NULL
  → _od_panic("Failed to open /Search") → reboot(RB_PANIC)
  → 【仅诊断用】kern_xxx.c 的 RB_PANIC 拦截返回 EPERM → OD 走 brk #0x1 退出（status 0x5）
  → launchd 隔 ~10s（ThrottleInterval）重新拉起 OD；OD 永远走不到 stage 9
  → libinfo 不注册，launchd 的 libinfo 端口消息积压（mc≈32）
  → WindowServer / cfprefsd / powerd 卡在等 libinfo RPC，到不了 SkyLight WaitMetal
```

- **已推翻的旧误判**：早先 ~180s 复位是 OD 自己的 panic 写 UFS page 62 后复位，不是外部看门狗；`/Search` 不是等满 10s 超时（~10s 间隔是 launchd 对秒退 daemon 的重启节流）。本桥接环境 `log show` 固定退出码 65，不可用。
- **假设排序**：① `is_online` 返回 0（`config+0x150` 满足 `(flags&5)==4` 才算 online，若已落定非 online 状态直接返回 0 不等 5s，指向 `search.bundle`/`requiredNodes`/statecheck 未就绪）；② `find_and_retain("/Search")` 返回 NULL（config 未注册进默认 session 的 RB 树 `S+0x88`）；③ 内层 barrier/连接失败（概率较低）。
- **下一步（D89 纯只读探针）**：直接在内核里遍历 OD 默认 session 的 RB 树（`[OD_base+0x94078]` 读 session、`S+0x88` 树、`info+0x10` 的 `koff`、`config+0x48` 的 CFString 名字、`config+0x150` 的 flags），缓存 pid 降低采样开销、~20ms 轮询 `startup_stage`，并在 `stg=6/7` 用 `ts.fp` 回溯抓 `_odpidinfo_copy_node_internal` 栈帧。**`RB_PANIC` 拦截和 VFS 守卫只是诊断脚手架**，G2 验收前必须原生修好 `/Search` 并回归不依赖拦截的干净镜像连跑 2 轮。

完整地址、反汇编流程和 RB 树偏移见 [`docs/DEVELOPMENT_STATUS.zh-CN.md`](docs/DEVELOPMENT_STATUS.zh-CN.md)。

## 7. 目录结构、编译与安全红线

```text
README.md / README.zh-CN.md             # 一键切换的英文 / 中文 README
LICENSE                                 # 项目原创部分 BSD-2-Clause-Patent 协议
THIRD_PARTY_LICENSES.md                 # 第三方许可与专有文件不分发政策
docs/
  DEVELOPMENT_STATUS.md (+ .zh-CN.md)   # 深度技术报告（EN / ZH 独立文件）
  ROADMAP.md (+ .zh-CN.md)              # 更新后的全目标门禁路线图（EN / ZH）
  PERIPHERAL_ROADMAP.md (+ .zh-CN.md)   # 全部外围硬件参数、接口与分项验收标准（EN / ZH）
  ROADMAP_MASTER.zh-CN.md               # 历史 2026-12-28 版路线图（存档保留）
  handoffs/                             # 最近交接记录（sec255–sec260）
device/                                 # UniXNU 设备包（board.toml、DTS、MtkUfs、TouchNT36532、补丁）
soc-mt6897/                             # MT6897 SoC 公共包
uefi/                                   # OPD2405 UEFI 平台与 MT6897Pkg 源码
drivers/                                # ArmCpu、Mali-G615（L1 核心、L2/L3 ring_fix）、GopDisplay 等
patches/                                # G1 fix2 unified diff 与 G2 诊断守卫生成脚本
scripts/                                # 补丁脚本、构建与语法门禁、跑测和指标解析脚本
evidence/                               # G1 两轮验收与 GPU L2/L3 实测元数据
```

**安全与工程红线：**
- 只刷 `boot_b`；测试前预写 `misc->_a`，给 `_b` 写 `BCAB` `tries=1`（`0x1F`）；绝不整包 `dd userdata`、绝不清 `/data`；UFS 原厂系统/数据分区保持驱动写保护。
- 绝不传 `cpus=1` 或 `cs_enforcement_disable`（会触发 AMFI panic 或破坏签名上下文）；不改 Apple 二进制代码页；自定义程序走 CDHash 进 `trustcache.bin` 正路。
- 未经批准不改 `libShengUfs.a`、`MtkUfsDriver.cpp`、`pcb.c`、`libArmCpu.a`（构建脚本有哈希断言）。
- 不画假壁纸、不伪造 RPC 回包/超时、不跨端口搬 `w00t`、不手改 `ipc_kmsg` 链表、不用 `log show`。
- 宿主测试脚本通过环境变量 `OPD_WORKSPACE` 和 `OPD_SERIAL` 配置本地路径与设备序列号，不硬编码个人信息。

## 开源协议

项目原创代码、补丁、脚本与文档采用 **[BSD-2-Clause-Patent](LICENSE)** 开源（与 UniXNU/ArmCpu 及 Project Mu 同系列，含明确专利授权条款）。仓库内第三方文件（如 MIT 协议的 Nayuki QR 库、改自上游 BSD-2-Clause-Patent 的 ArmCpu）保留其原许可证，详见 [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md)。Apple 系统二进制与各厂商固件 blob 一律不分发，使用者需自行合法提取。
