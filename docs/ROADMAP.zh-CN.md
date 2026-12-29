# OPD2405 全目标门禁路线图（G0–G5+ 及全外设完善计划）

[![Language: English](https://img.shields.io/badge/Language-English-blue)](ROADMAP.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](ROADMAP.zh-CN.md)

**语言 / Language：** **[English](ROADMAP.md)** | **[简体中文](ROADMAP.zh-CN.md)**

> 2026-12-29 更新：**总目标是全部硬件驱动完善好、可日常使用——内屏点亮（G3）和触控可用（G4）只是第一阶段基础门禁，不是终点。** 历史 2026-12-28 门禁原文存档在 [`ROADMAP_MASTER.zh-CN.md`](ROADMAP_MASTER.zh-CN.md)。

## 总铁律（凌驾于所有技术方案之上）

1. **门禁制，禁止跳步**：上一道门的验收标准全部达成并验证通过前，不在真机上开启下一道门的代码与参数（纯离线、隔离副本的准备工作可并行做，但不能拿未验收的地基去冲高层）。
2. **退化即回退**：后续任何阶段只要出现低层指标退化（掉核/死核、整机冻结、`launchd` 或 `WindowServer` 被杀、文件系统损坏），立即回退到出问题那一门的干净代码与镜像重修。
3. **全程 8 核 SMP**：永久禁止 `cpus=1` 或任何减少核数的启动参数。
4. **一次只改一个可证伪变量**：每轮只动一个明确假设点，无效立即回退，不叠加一堆未验证补丁碰运气。
5. **路线锁定**：不因一轮卡死或聊天里的临时想法随意拐道；确需改路线必须拿出本地数据证据并说明。
6. **安全兜底不靠盲信 PSCI 复位**：每轮预写 `misc->_a`（`WP64 PRE-ARM`），`_b` 槽保持 `tries_remaining=1`（`BCAB` 元数据 `0x1F`）；宿主侧监控超时，断电重开必回 ColorOS `_a`。
7. **诚实汇报三件套**：每次写清 ①当前/前置门量化指标；②根因（严格区分【已实锤】与【待验证假设】）；③下一步只动哪一件事。不把自绘当桌面，不把手动重启说成自动复位，不把未触发补丁说成已验证。
8. **启动参数红线**：保留 `sandbox_enforce=0` 与 `exec-stand-in=/private/apfs_noop`；**绝不传 `cs_enforcement_disable`**（AMFI 直接 panic）；不全局关 `cs_system_enforcement`/`cs_process_enforcement`，不把 `mac_vnode_check_signature` 改成 `return 0`（会导致 `cs_blob` 缺失、`dyld` `shared_region` 崩溃）；自定义程序一律走 CDHash 进 `trustcache.bin` 的正路。

## 第一阶段（Phase I）——核心图形界面基础门禁

| 门禁 | 硬验收标准 | 状态 |
|---|---|---|
| **G0** — 可信测量与干净基线 | 干净 WP141 镜像（无 `cpus=`、无 M2 参数、无 touch 参数）；S61 快照带新鲜 `t0` 不是旧页；安全回 ColorOS `_a`（`uid=0`、`boot_completed=1`）。 | **通过**（`sec151`、`sec152`） |
| **G1 (M1)** — 8 核 SMP 稳定 | 8 核在线（`smp=1`）；调稳后连续 **2 轮** 90–120s 窗口内每核 IRQ/CS 停滞 >0.5s 次数为 0；`launchd` 全程存活；`WindowServer` 被 exec 并活到窗口结束；打印 `WP72 LAUNCHD window end` 并落盘；自动回 ColorOS `_a`。 | **通过**（`sec158`、`sec159`） |
| **G2 (M2)** — 软件合成产帧 | (1) **干净镜像**（最终不依赖诊断 `RB_PANIC` 拦截或 VFS `lstat` 伪装）连续 2 轮 8 核零掉队、`launchd`/`WindowServer` 存活；(2) `g_m2_diag` 证明 `WaitMetal` 补丁真机执行且回读一致、软合成开关 `sw`（`g[11]`）生效；(3) `WindowServer` 越过 `WaitMetal` 进入软合成循环，`native_legacy_swapstat` 帧/swap 计数间隔采样单调上升。 | **进行中——卡在 OD `/Search` 快速失败导致 `libinfo` 未注册** |
| **G3** — 内屏真桌面 | 打通 `WindowServer` 像素缓冲（`IOSurface`/backing store）→ 显示接口传递链；`OpdGopDisplay` 收到的 swap 物理地址确实指向 WindowServer 帧；确认首帧来自 WindowServer 后再受控启用 `kPEDisableScreen` 关跑码切屏。内屏肉眼可见真桌面并随新帧刷新，8 核连续 ≥10 分钟不冻结、不闪退回跑码。 | 未开始 |
| **G4** — 触控（及手写笔）可用 | 先不开 GPIO 中断（`touch=4 touch-hid=1 offline-hid-input=1` 或一次性触发，**严禁 `touch-edge-hook`**）验证供电/reset/总线读 ID/HID report descriptor；确认中断线干净后再开 IRQ。逐级验证内核报点 → macOS HID 事件流 → `WindowServer` 消费并实时响应图标/窗口点击滑动（中心四角坐标准确，`0–19999 × 0–27999` 映射到逻辑分辨率）；连续触摸 ≥5 分钟无中断风暴/掉核/死机。 | 设备包源码就绪，门禁验证未开始 |

## 第二阶段（Phase II）——GPU 驱动完善与原生 Metal 硬件加速

> 驱动内核态 CSF 执行层 **L0/L1/L2/L3 已在真机通过**（见 `../evidence/gpu_l2_l3_summary.json`）。第二阶段要把这套已验证的命令流提交引擎真正接入 macOS 图形栈。

| 子门禁 | 范围 | 验收标准 |
|---|---|---|
| **G-GPU-A — 正常系统上下文里的 CSF 引擎稳固** | 将实测通过的 `libOpdMali.a` + `L2Fix` + `L3Fix` 干净集成（单写者加锁、64B 缓存行对齐补 NOP、单调 `insert/extract` 计数、`CLR(+0x08)` BG3D 开时钟纪律、安全 OPP 策略），与 `launchd`/`WindowServer` 并存不引起 G1/G2 退化。 | 在 launchd/WindowServer 活跃会话中 GPU 自检仍 `L2=300`、`L3 r=300 ok=256 fl=0`，同时 8 核 `max_irq_ms=max_cs_ms=0`。 |
| **G-GPU-B — IOKit GPU provider 与 IOSurface** | 实现 `IOGPUFamily`/`IOAccelerator`（或 `IOMobileGraphicsFamily` 兼容）provider 与 user client（提交命令缓冲、把 BO 映射进用户任务地址空间）；与 `IOSurface` 共享 backing store，GPU 与合成器共用同一批物理页并做好缓存一致性维护。 | `ioreg` 可见 provider 且 user client 可正常 open；测试程序分配 BO 后 GPU 写入像素正确；GPU 缓冲包装成 IOSurface 渲染无错位/脏数据。 |
| **G-GPU-C — Metal 插件与着色器编译栈** | 实现用户态 Metal 插件（`MetalPluginName` bundle，实现 `_MTLDevice`/`IOGPUMetalDevice` 子类 `-initWithAcceleratorPort:`、命令队列、渲染/计算编码器）；着色器走 MSL → SPIR-V 或 AIR → SPIR-V → **Mesa PanVK**（Valhall 编译后端）；插件与依赖 dylib 的 CDHash 写入 `trustcache.bin`，`/Library/GPUBundles` 配置合规 rootless xattr。 | 代码签名完全开启下，`MTLCreateSystemDefaultDevice()` 返回非空且指向我们的 Mali 设备；离屏 compute 与三角形渲染像素回读比对正确。 |
| **G-GPU-D — WindowServer 使用 GPU 合成** | 让 WindowServer 的 Metal 设备发现命中我们的 provider（或混合加速路径），在 `IOSurfaceAccelerator` 完整实现前保持安全回退。 | WindowServer 通过 Metal（或混合加速）合成且不再卡 `WaitMetal`；GPU 负载计数推进，帧率相对纯 CPU 软渲染有数量级提升。 |

## 第三阶段（Phase III）——全部外围硬件驱动完善（正式目标，非可选项）

所有外设的详细硬件参数、接口地址、固件位置与逐外设门禁见 **[`PERIPHERAL_ROADMAP.zh-CN.md`](PERIPHERAL_ROADMAP.zh-CN.md)**：

1. **显示控制器与背光**：原生 DSI/DPU 面板时序（默认 120Hz、评估 144Hz DVFSRC 电压需求、DSC 8bpp、双 DSI 链路）与双 KTZ8866 背光驱动亮度调节（对接 macOS 亮度接口与自动亮度）。
2. **手写笔与 Pogo 外设**：NT36532 手写笔压感/倾角/按键/悬停进入 HID 指针体系；Pogo 键盘接口与 `pogo_wakeup` 唤醒支持。
3. **音频子系统**：`mt6897-mt6368` 编解码器 + 3 颗 `aw882xx` 智能功放（四扬声器布局、反向声道、喇叭保护校准）、麦克风阵列录音、耳机插拔检测与按键、`fsa4480` Type-C 音频切换、音频 DSP 时钟/固件协同。
4. **无线与定位**：联发科 CONSYS Wi-Fi 6 2×2 160MHz、蓝牙 5.4（A2DP/HID/GATT/LE Audio 按需）、GNSS 定位、FM 节点研究（固件从独立 `connsys_wifi` 分区提取加载，不假定在 `/vendor/firmware`）。
5. **电池、充电与电源/热管理**：MT6375 PMIC 与 `mtk-gauge` 电量计接入 IOKit 电源源（`pmset -g batt` 显示准确电量/电流/温度）；先稳 USB/PD 充电，再在**严格温控保护**下实现 SC8547A 主从分压 SuperVOOC 67W 快充（核对 `oplus_vooc_fw_op10.bin` 协议与充电热配置）；CPU/GPU DVFS OPP 动态调频（防 PMIC 硬掉电的安全升档流程）、热传感器与节流/散热冷却设备（`cpu-power-throttling`、`gpu-power-throttling`、`charger-cooler` 等）、睡眠唤醒（suspend/resume）与低功耗 idle。
6. **USB-C 与 USB 数据**：USB host（XHCI）支持 U 盘/键鼠/USB 网卡，Type-C CC/PD 角色与正反向插拔识别（`11201000.usb0`、`extcon-usb`），设备模式/网络共享按能力实现。
7. **摄像头、闪光灯与传感器**：摄像头 sensor 与 CamISP/CCI 采集（`camisp-l13/l14`、`camera-camsys-ccu`）、闪光灯/手电（`flashlights_dunhuang`）；加速度计/陀螺仪（自动旋转）、环境光传感器（自动亮度）、霍尔/接近传感器（皮套休眠）——具体 IC 型号与 I2C 地址必须先从原厂完整 DTB/传感器 HAL 核准，绝不瞎猜。
8. **存储与 Data 分区成熟化**：真实 UFS 上可写 APFS `/System/Volumes/Data`（完整 IOMedia 块设备语义）或安全独立分区方案，挂载健康、性能达标，与 ColorOS 分区互不干扰。

## 第四阶段（Phase IV / G5-soak）——整机成熟化与长测

- 固化已验证镜像、`unixnu.toml` 参数与启动配置；桌面切屏稳定后再去掉满屏 `-v` 跑码（保留可一键开启的低负载诊断开关）；整理 ColorOS ↔ macOS 切换与槽位保护文档。
- 休眠/唤醒循环测试（≥50 次不挂死不泄漏）、与 ColorOS 对比待机功耗、CPU+GPU 持续负载下的热平衡温度测试。
- **≥10 次完整冷启动**进入 macOS 桌面，触控、音频、Wi-Fi/BT、充电状态显示及全部已启用外设同步可用；连续 30 分钟以上日常交互使用；多次冷启动后 ColorOS `_a` 与用户数据分区间健康无损。

## 软件 Metal 兜底说明（可选并行路线，不替代 GPU 终局）

`drivers/SwiftShaderPrep/` 中的 `IOAccelSwiftShader` 原型（vtable 272/272 槽匹配 `IOAccelerator`）目前只适合做 `IOServiceOpen`/插件查找冒烟测试，**本地这份原型没有 AIR/Metal 渲染后端**。真正的软件 Metal 兜底需要完整的 SwiftShader Metal bundle/dylib 与完整 `IOAccelSwiftShader` 实现（可参考 tb375fc display-120Hz 工程“`NativeLegacyDisplay` + SwiftShader”路线）。软件 Metal 能用来提前把桌面 UI 跑起来，但**不能替代最终让 Mali-G615 硬件真正跑起 Metal 的目标**。
