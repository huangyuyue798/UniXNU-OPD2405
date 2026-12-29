# 驱动总览 — OPD2405 macOS 移植

[![Language: English](https://img.shields.io/badge/Language-English-blue)](README.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](README.zh-CN.md)

**语言 / Language：** **[English](README.md)** | **[简体中文](README.zh-CN.md)**

> 总目标：**把 OPD2405 上所有外设的 macOS 驱动做完善、做稳定**。完整外设矩阵与逐设备验收标准见 [`docs/PERIPHERAL_ROADMAP.zh-CN.md`](../docs/PERIPHERAL_ROADMAP.zh-CN.md)。

内核打包时实际编译的设备包目录是 `device/package/`（原 `unixnu-opd2405/package`，链接到源码树的 `kits/opd2405`）。

| 驱动 | 路径 | 链入 / 验证状态 |
|---|---|---|
| **ArmCpu**（CPU SMP、PSCI、GIC/IPI） | `ArmCpu/ArmCpu.cpp` | 编入 `libArmCpu.a`（构建脚本锁定 SHA-256 前 16 位 `741f4b028e592ec2`）。含 `OPD_ICPENDR_M1_FIX`、EOI 后 64 个 IRQ 排空上限、`ml_get_cpu_number` IPI 目标修正与 PPI20 IPI 路径。已通过 G1 两轮 8 核验收。 |
| **MtkUfs**（联发科 UFS HCI 4.0） | `../device/package/MtkUfs/` | 通过设备包编进内核。提供存储访问与 UFS 原始日志页（S60、S61、page 62 panic `OPDPEV02`）。按设计**写保护原厂 UFS 系统分区**（`reportWriteProtection`），仅 RAM 模式 `MtkUfsBlock` 可写。`libShengUfs.a` 与 `MtkUfsDriver.cpp` 锁在已验证版本。 |
| **TouchNT36532**（SPI2 触控 + 手写笔） | `../device/package/TouchNT36532/` | 在设备包内（`MtkSpi2.cpp`、探针与板级头文件 + 宿主测试）。OPD2405 的 SPI 时钟必须保持 **1 MHz**。手指与手写笔的 G4 门禁验证排在真桌面上屏之后。 |
| **GopDisplay**（legacy GOP 帧缓冲接口） | `GopDisplay/` | `libOpdGopDisplay.a` 强链进内核（`-Wl,-force_load`），`OpdGopDisplay` 符号在测试内核 `nm` 表中。GOP 切屏（`kPEDisableScreen`）按门禁故意不提前开启。 |
| **Mali-G615**（Valhall CSF GPU） | `MaliG615/` | 内核 CSF 执行层 **L0、L1、L2、L3 全部已在真机通过**（详见下文）。下一主阶段是用户态原生 Metal 硬件加速。 |
| **SwiftShaderPrep**（软件 Metal 实验） | `SwiftShaderPrep/` | 离线源码与 ABI 头。本地这份 `IOAccelSwiftShader` 原型 vtable 272/272 槽与 `IOAccelerator` 对齐，适合插件查找/`IOServiceOpen` 冒烟测试，**但缺 AIR/Metal 渲染后端**，不是完整软件 Metal 实现。 |

## Mali-G615 MC6 真机实测结果与源码目录说明

> 这里的 **L0/L1/L2/L3** 指驱动内部的 CSF 硬件 bring-up 分层，**不是**旧规划文档里把“用户态 Metal API 层”称为 L2 的口径。

- **真机通过记录（WP60 Phase B，`--mali`，`flags=2`）**：
  - 通过时的库组合：`drivers/MaliG615_main` 编出的 `libOpdMali.a`（已归档在 **`MaliG615/core/`**）+ `MaliG615/L3/ring_fix/src/` 编出的 `libOpdMaliL2Fix.a` 和 `libOpdMaliL3Fix.a`。
  - 实测指标：`P2M r=300`（L1 `GLB_PING` 成功）、**`L2=300`**（CSG0 启动/配置 ACK 成功，CS 环指令流真机执行并**把测试 magic 值写进目标 BO，CPU 回读核对一致**），以及 **`L3 r=300 bo=16 iso=16`、`S ok=256 fl=0 f=0`**（16 块独立 BO 隔离全过 + 256 次连续作业提交全过、0 fault）。
  - `L2Fix`/`L3Fix` 的归档哈希记录在 `evidence/gpu_l2_l3_summary.json` 和 `MaliG615/L3/ring_fix/build_result.json`。
- **BG3D 时钟门极性铁律（MT6897，写反会 SError）**：MTK `GATE_MFGCFG` 使用非反相 `setclr`——**写 `CLR`（偏移 `0x08`）才是开时钟/解除门控（STA bit0 清 0）**；写 `SET`（偏移 `0x04`）是**关时钟**。旧版笔记写反了方向，曾导致关时钟状态下读 `GPU_ID` 触发总线 SError（`esr=0xbe000011`）。本目录 **`MaliG615/core/OpdMaliGpueb.cpp`**（即 `MaliG615_main`）已经带上了 WP57 的正确修复，**千万不要照旧文档改回 SET**。
- **`ring_fix` 相比初版 `L2/src` 修了哪三个根因**：
  1. CSG 重启后保持 `insert`/`extract` 单调递增，不再因重启清零 `insert` 造成 `insert == extract` 被判为空环而不取指；
  2. 每个作业补齐到 **64B 缓存行边界**（用 NOP 填充），杜绝 CS 前端预取器提前把没写完的相邻指令缓存成旧数据；
  3. 物理写位置按 `insert & (ringSize-1)` **回绕**，可用空间按 `ringSize-(insert-extract)` 算，且 L3 的所有作业也统一走加锁的 L2Fix 单写者引擎，不再各写各的指针。
- **目录对应关系（防止拿错版本）**：
  - `MaliG615/core/` — **实测通过时的 L0/L1 源码**（来自 `drivers/MaliG615_main`）。
  - `MaliG615/L2/` — 初版原始 L2 源码（保留用于对照 diff，真机跑请用 `ring_fix`）。
  - `MaliG615/L3/src/` — `ring_fix` 之前的初版 L3 源码。
  - `MaliG615/L3/ring_fix/` — **实测通过的 L2Fix/L3Fix 源码与构建脚本 `build_fix.py`**。
- **固件 blob 不分发**：仓库不含 `mali_csffw_blob.h`。请从自己设备的 `/vendor/firmware/mali_csffw.bin` 提取后用 `python3 tools/convert_firmware.py` 生成头文件并做逐字节 round-trip 校验。参考固件长度 `290816`（`0x47000`），SHA-256 为 `81bef7649fc3c056fae347c4511dd9d2f80f081dc07ac6c4ad9c8fbb7c302f56`。

## 通往原生 Metal 硬件加速的剩余路线

1. 把已验证的 L1+L2Fix+L3Fix 引擎干净集成进 `launchd`/`WindowServer` 正常会话，且不引起 G1/G2 退化。
2. 实现 IOKit GPU provider（兼容 `IOGPUFamily`/`IOAccelerator` 属性与 user client 方法），打通与 `IOSurface` 的 backing store 共享。
3. 实现用户态 Metal 插件 bundle（`MetalPluginName`、`_MTLDevice`/`IOGPUMetalDevice` 子类、命令队列/编码器），插件与依赖 dylib 的 CDHash 加入 `trustcache.bin`（保持代码签名开启）。
4. 着色器编译栈：MSL/AIR → SPIR-V → **Mesa PanVK/Panfrost**（Valhall 后端）。可参考社区同型号 G615 MC6 工程 `SuperProgramer64/iPocOS`；只面向 Adreno 740 的 `NativeMetal` 不能直接套用。
