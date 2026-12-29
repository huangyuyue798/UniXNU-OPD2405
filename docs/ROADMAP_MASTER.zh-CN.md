# OPD2405 真 macOS 桌面 + 内屏触控 — 不可跳步主控开发路线（门禁制）

> 制定日期：2026-12-28
> 最终目标（YY 定义）：在 OPPO OPD2405（MT6897 / UniXNU macOS 27.3 arm64e，运行于 `xun` hypervisor 上）内屏显示**真正的 macOS WindowServer 桌面**，并且**内屏触控可用**。拒绝任何内核自绘假桌面。

## 总铁律（凌驾于所有具体技术方案之上）

1. **门禁制，禁止跳步**：严格按 `G0 → G1(M1) → G2(M2) → G3(内屏真桌面) → G4(内屏触控) → G5(固化与长测)` 顺序推进。上一道门的验收标准**全部达成并连续验证通过**之前，下一道门的代码不写、参数不开、测试不跑。
2. **退化即回退（不倒挂盖楼）**：在任何后续阶段，只要发现低层门指标退化（掉核、死核、整机冻结、launchd/WindowServer 被杀），**立即停止当前层改动，回退到上一道门通过的干净代码与镜像**，回到退化源头那一门重修。绝不在坏地基上继续打补丁。
3. **全程多核，严禁 `cpus=1`**：任何阶段（包括 M2、显示、触控调试）都禁止用 `cpus=1` 或少核参数绕过问题，必须保持多核 SMP（8 核全在线）。
4. **一次只改一个可证伪变量**：每轮只改一个明确假设点；无效立即回退，绝不叠加一堆未验证改动靠运气蒙对。
5. **路线锁定，不临时换道**：主路线不因为某一轮卡死或聊天中的临时想法而临时拐道。若确需变更路线，必须先拿出本地数据证据向 YY 说明，**经 YY 同意后才改**。YY 提出的现场观察，优先用本地已有数据核实，已证实正确的当作硬线索。
6. **安全兜底不靠板子自复位**：不迷信 PSCI `smc` / RGU 自动复位。每轮测试前预写 `misc->_a`（`WP64 PRE-ARM`）并读回核对；Windows 主机侧监控超时，卡死时走明确的人工断电/恢复流程，重启必回 ColorOS `_a`。
7. **诚实汇报三件套**：每次汇报固定写清：① 当前门 / 前置门是否达标（附量化数据）；② 卡点和根因（严格区分【已实锤】与【待验证假设】）；③ 下一步只动哪一件事。不把自绘图说成桌面，不把手动重启说成自动复位，不把未触发补丁说成已验证。
8. **必守内核参数红线**：`sandbox_enforce=0`、`exec-stand-in=/private/apfs_noop` 保持；`deny-exec` 排除 `mobileactivationd`、`cryptexd` 等保持；**绝不传 `cs_enforcement_disable`**（会触发 AMFI panic）；触控未验证前**不传 `touch-edge-hook`**，不挂未验证 GPIO 中断。

---

## G0：测量可信度与安全兜底基线（前置准备门）
**前置条件**：无（当前立即从这里开始）。
**目的**：先保证我们看到的每一行数据都是“这一轮真实发生的”，并且在单核出事时 7 秒内能把证据抢救落盘，杜绝拿旧页/乱序环形缓冲猜案情。

- 做什么：
  1. **查找并审阅 `xun` hypervisor 源码/配置**（本地与容器内）：重点看 GIC 模拟（PPI27 虚拟定时器、PPI20、SPI IPI、GICR SGI 帧 MMIO、ICPENDR/ISPENDR、IROUTER）以及 SMC `0x84000009`（PSCI SYSTEM_RESET）的处理逻辑，确认“7 秒到点 `smc` 是否停掉全部 vCPU”。
  2. **精确回滚到 `sec141`（WP141 clean PPI20，“7 核健康 + 1 核先掉队”那代）的代码与参数**（按本地已核实的文件足迹逐项还原并做锚点比对）：
     - `processor.c`：自 WP141（12-27 20:47:52）后从未被修改，已核实保持 WP141 原样，不动；
     - `ArmCpu.cpp` 与 `sleh.c`：已被 `_revert_p21_p22.py` 恢复为 PPI20-only 清洁版（已核实无 PPI21/PPI22/FIQ 逻辑残留，`OPD_ICPENDR_M1_FIX`、`OPD_PPI27_DEACT_FIX`、`OPD_PPI20_IPI_FIX` 与 WP141 一致），删除仅为链接兼容保留的空 `g_opd_fiq_snap` 数组并在 `kern_exec.c` 回滚后保持无引用；
     - `pcb.c`：移除 WP142 加入的 `opd_scan_thread_ktext` 函数和 `OPD_KTXT_OK` 宏，逐字核对保留 `_patch_wp141_light.py` + `_fix_macro141.py` 定义的 WP141 `machine_switch_context` 原文；
     - `kern_exec.c`：按逆序反解 WP149（`_apply_wp149.py`）、WP148（`_apply_m2_swcomp.py`，反解后与 `kern_exec.c.bak_wp148_pre149` 交叉比对）、WP145/144/143 残留、WP142（`_patch_wp142_stkscan.py` 的 `old` 原文还原），再逐字核对 `_patch_wp141_light.py` + `_fix_ty141.py` 的 WP141 锚点全部命中、WP142 之后的新标记（`OPDS61V3`、`opd_scan_thread_ktext`、`opd_m2_swcomp` 等）全部清零；
     - `unixnu.toml`：恢复 `sec141` 参数——即 `unixnu.toml.bak_wp149` 的完整 args 去掉 WP146/148 才加进去的 `cpus=1` 和 WP148 才加的 `opd-ws-swcomp=1`，保留 `smp=1 armcpu-spi-ipi=1 ... sandbox_enforce=0 exec-stand-in=/private/apfs_noop` 等全部原始参数，确保无 `cpus=`、无 M2 开关、无触控参数。
     - **先原样跑通 WP141 再谈诊断增强**：第一轮验证严格用原样 WP141（确保行为可复现，不改时序）；后续如需标识本轮，只允许在 S60/S61 未使用的保留字节里写 `boot_id`（不碰 `machine_switch_context` 逻辑、不碰 IRQ 路径、不改 UFS 写入时机），绝不在 G0 给 WP141 加重型监控钩子改变现场。
  3. **最小增量观测（只在原样 WP141 复现成功后第二步再加，且绝不碰热路径）**：WP141 原有的 S61V1 `g_opd_last_cs` 已经记录了每核 `ts/new_th/task/old_th/cs_cnt/th_state/mpidr`，原有的 `ibox` 已经记录了中断进入/退出与 `ppi27_cnt`，完全够用。为了知道死核切进去的是哪个进程，只在 `exec` 钩子里顺手记一张小的 `(task指针 -> p_comm[16])` 映射表（exec 频率低，完全不在上下文切换和中断路径上，不扰动时序），写进 S61 页尾保留空间；配合离线 KASLR 精确符号化，就能直接读出死核最后切入的进程名，而不改 `machine_switch_context` 和 IRQ 任何一行代码。
- 过关硬标准（G1 的入场券）：
  - [x] 确认 `xun` 源码是否可得并归档结论（能找到源码读清 GIC/SMC 则更好；找不到也明确记录黑盒验证方法）；
  - [x] 编译出干净基线镜像，boot args 核查无 `cpus=`、无 `opd-ws-swcomp=1`、无任何 touch 参数；
  - [x] 跑通 **1 轮原样 WP141 基线复现测试**（不为这轮加改变时序的重钩子）：复现 `sec141` 的核心特征——多核正常启动、exec 到 `WindowServer`、快照内能看到“7 核健康 + 某 1 核先静默”（死核槽位本轮随机），且确认快照页不是上一轮旧数据（由启动时间戳/S61 `t0` 和 `ibox` 计数范围核对）；如实记录 S60/S61/UFS 日志停止写入的时刻与后续复位回 ColorOS 的间隔。
    - 记录 1：第 1 轮 `sec151_g0_wp141`（纯 WP141 镜像 sha256 `cc3a49c5…`）：跑满 90s 未死核（`WP72 LAUNCHD window end` 触发），WindowServer 未 exec；S61 页因 final dump 先 `memset` 清零第 61 页再立刻 PSCI 复位被覆盖成全 0（机制已实锤，非 S61 未运行）；稳定回 ColorOS `_a`。另注：YY 12-28 指示“没复现到也没关系了，目标还是把多核跑起来”。
    - 记录 2：第 2 轮 `sec152_g0_wp141`（同一纯 WP141 镜像）：完整复现 `sec141`——exec `WindowServer`(pid 151)/`loginwindow`(153)/`runningboardd`(155) 且最后时刻仍存活；S61 `OPDS61V1` 新鲜（`t0=47.294s`、`now=89.414s`，`writer_si=1`），7 核 `[0,1,2,3,5,6,7]` 健康（age ≤3.8ms），`aff1=4` 于 `t=82.339s` 先静默（`hb=7010` vs 其余 `~8420`），其余 7 核继续健康运行 `7.074s` 后整机在 `t≈89.41s` 同步截断（SMC 复位），自动回 ColorOS `_a`（`post_state` `_a`/`uid=0`/`boot_completed=1`）。UFS 全程 `timeout_cnt=0`、`fail_fast_cnt=0`。
  - [x] 本轮结束后能稳定回到 ColorOS `_a`（预写 `misc->_a` 验证有效）。（`sec151` post_state `_a` / `boot_completed=1` / `uid=0` 实测通过）

---

## G1：M1 — 多核 SMP 下 launchd / WindowServer 稳定存活不整机冻结
**前置条件**：**G0 完成精确回滚 WP141 并通过 1 轮基线复现**（先确认干净回到了 `sec141` 那代行为，再动 M1 修复，避免在混杂代码上误诊）。

- 做什么：
  1. **定性诊断（不改系统行为，原则上 1 轮拿到决定性证据，不轻易加轮）**
     - 在干净基线上跑 120s launchd 窗口，直接读取：① 是不是 panic（`in_panic`、panic 原文、`WindowServer` 是否 exec、死核 `mpidr`）；② 若非 panic，死核死前最后在跑哪个进程（`p_comm`）、线程 PC/LR/SP 对应函数（离线精确符号化）、最后收到哪个中断、PPI27 计数是否停止（区分“定时器中断丢失”与“切进线程后关中断自旋/死锁”）；③ 结合 G0 查到的 `xun` 行为核实 `smc` 与 GICR 模拟副作用。
  2. **按实锤根因做单变量 A/B 修复（严格按证据分支，一次只动一个）**
     - 分支 A（证实 panic）：按 panic 原文精准修复对应子系统（IRQ 分发未知中断处理、调度/锁断言、pmap/AMFI 等），修完验证原 panic 字符串归零。
     - 分支 B（非 panic，定时器中断丢失/GIC 状态损坏）：**A/B-1 优先撤掉 `OPD_PPI27_DEACT_FIX`**（`ArmCpu.cpp` 每次 PPI27 退出写 GICR `ICACTIVER`/`ISENABLER` 的 MMIO 操作）→ 跑 2 轮看单核先死是否消失；无效则回退，再做 A/B-2（核实并收窄 IPI `ICPENDR` 清理条件 / PPI20 与 SPI IPI 通道分工，核对 `kIpiSpiBase` 与 PPI20 各自职责）→ 仍无效再查 IPI 路由表（`IROUTER`）在 `xun` 下的模拟。
     - 分支 C（非 panic，卡在 TLB shootdown / 调度锁 / pmap 同步 / 某驱动调用死等）：根据死核精确符号栈，针对对应锁或调用点做最小隔离或修复（例如确认是否是某个 IOKit/显示服务调用在 `xun` 环境下持锁死等拖垮全系统）。
  3. 保证窗口收尾可靠：monitor 线程在窗口正常结束时或救援触发时，**先把 `boot_id` 对应的完整日志与状态落盘并写好 `done_seq`**，不依赖 `smc` 必复位。
- 过关硬标准（M1 正式验收，按 YY 12-28 指示：**先调到稳定，做到稳定后连续跑 2 轮全过就算 G1 完成，不搞多余的多轮空耗**）：
  - [x] 8 核全部在线（无任何 `cpus=` 限制）；
  - [x] 做到稳定后连续 **2 轮**独立测试，每轮跑满 **90–120 秒** launchd 窗口（沿用 `sec141` 窗口时长参数即可），全程 **8 个核心跳与中断计数停滞超过 0.5 秒的次数为 0**（彻底消灭“7 核健康 + 1 核先掉队”）；
  - [x] 2 轮中 `launchd` 均持续存活不退出；`WindowServer` 均被正常 exec（不要求画面已上屏，画面是 G2/G3 的事），且进程**稳定存活至窗口结束**，没有触发内核 panic、没有把某颗 CPU 拖死；
  - [x] 2 轮均正常打出 `WP72 LAUNCHD window end` 并完成本轮日志落盘；
  - [x] 2 轮结束后均可安全回到 ColorOS `_a`。
  - **验收记录（2026-12-28）**：`boot-p0-g1-fix2.img`（sha256 `4f72016842a64707...`）在 `smp=1`、无 `cpus=` 下连续两轮独立测试 `sec158_g1_fix2` 与 `sec159_g1_fix2` 全过：8 核 `max_irq_ms=max_cs_ms=0`、S61 `maxgap_s<=0.02s`；`launchd` (pid 1) 与 `WindowServer` (第1轮 pid 169 / 第2轮 pid 168) 全程存活至 `window_el≈119.5–119.9s`；两轮均打出 `WP72 LAUNCHD window end el=120s` 且落盘校验通过、自动回 ColorOS `_a` (`uid=0`, `boot_completed=1`)。根因修复为 macOS 原生 `_od_installer_mode`（`/etc/rc.cdrom` + `MNT_UNION` bindfs 提供 `/System/Installation`），跳过 `/Search` panic 与 OD 看门狗，未改 `opendirectoryd` 二进制、未屏蔽内核 panic。
  - **注意**：若 G2/G3/G4 中任何时刻 M1 指标退化，立刻作废后续阶段成果，回 G1 重修。

---

## G2：M2 — WindowServer 软件合成绕过 Metal 并持续产出真实帧
**前置条件**：**G1（M1）连续 2 轮验收通过**。M1 未达标前，`opd-ws-swcomp` 保持关闭，M2 代码一行不改。

- 做什么：
  1. **先离线+在线核对 M2 补丁目标（防改错字节）**：在当前使用的 SkyLight 二进制上离线反汇编确认 `WaitMetal` 相关调用点地址、指令长度（跳转覆盖范围）、调用约定与软件合成激活函数签名完全匹配；核对 KASLR slide 计算逻辑，确保不会把跳转写进指令中间。
  2. **打开 M2（`opd-ws-swcomp=1`）受控验证触发与执行**：通过 `g_m2_diag` 检查：
     - `WindowServer` exec 时 M2 内核线程确实启动、找到 SkyLight 映射并执行 patch；patch 前后**回读校验指令字节**（写入不符立即中止并记录错误码，不带病运行）；
     - 软件合成开关字节置 1，软件合成激活函数被 WindowServer 实际调用。
  3. 观察 WindowServer 越过 `WaitMetal` 后的真实行为：是否进入软件合成循环、是否产生新的阻塞或异常。若 WindowServer 崩溃/退出，抓其退出状态与线程栈定位，只修 WindowServer 软件合成调用链本身（不许动内核 IRQ/调度去“掩盖”M2 的问题；若因此暴露新的多核内核 bug，回 G1 补验收）。
- 过关硬标准（G3 入场券）：
  - [ ] 连续 2 轮多核测试，8 核零掉队（G1 指标不回退），`launchd` 与 `WindowServer` 全程存活；
  - [ ] `g_m2_diag` 数据证明 M2 **在真机真实触发并执行完毕**（不是“编进内核但没跑过”）：patch 回读校验成功、软件合成开关已生效；
  - [ ] WindowServer 越过 `WaitMetal` 阻塞点，**合成帧提交/swap 计数在持续稳定增长**（间隔采样的帧数单调上升），不再死等 Metal。

> **G2 交接前进度记录（2026-12-28，复选框均未勾）**：G1 验收后已在 8 核 SMP 下完成 4 轮 G2 单变量迭代（`swcomp1`~`swcomp4`）。`WaitMetal` 入口补丁（`mov w0,#0; b 0x182836bd8`）与 `fb0=1` 在 `swcomp3/4` 均已真机写入并回读校验成功，4 轮 G1 硬指标全部 PASS 无退化。当前卡点（`sec163_g2_swcomp4` 全线程栈实锤）：`WindowServer` 首线程仅 1 个线程即阻塞在同步 Mach 消息发送 `_ipc_mqueue_send_locked`，尚未走到 SkyLight chooser/`WaitMetal`，故 `soft_word=0`、`swap` 计数全 0。详细根因、下一步定位方法、固件迭代流程与注意事项见同目录 `HANDOFF_M1_G2_2026-12-28.md`（已按 YY 指示移交下一个 Agent 继续）。

---

## G3：内屏真 macOS WindowServer 桌面显示（画面真正上内屏）
**前置条件**：**G2 验收通过**（WindowServer 已经在持续产出软件合成帧）。WS 还没产帧之前，绝不去强开 GOP 切屏（切过去只有黑屏/花屏，还会关掉英文控制台掩盖故障）。

- 做什么：
  1. **打通 WindowServer 帧 → 显示缓冲的传递链**：查清 WindowServer 软件合成产出的像素缓冲（`IOSurface`/backing store）在 SkyLight 提交 swap 时走哪个显示接口（`IOMobileFramebuffer` / `IOMFB` user client / GOP 显示接口），核对 `OpdGopDisplay` 收到的 `swap` 缓冲区物理地址确实指向 **WindowServer 的软件合成帧缓冲**，缺少的 user client 显示接口只按真实语义补齐，**严禁在内核里画任何假图标/假壁纸冒充桌面**。
  2. **受控切换内屏显示层**：核对 GOP 参数（`2800x2000`、`stride=11264`、逻辑 `1400x1000 @120Hz`、像素格式 BGRA/ARGB、内存 cache clean 到 PoC 保证显示控制器读到新像素、背光/电源状态）。确认首帧来自 WindowServer 后再启用 `offline-legacy-validate=1` 的 `kPEDisableScreen` 关掉英文跑码，把 GOP 合成画面切上内屏。
  3. 若出现黑屏、颜色反转、拉伸、错位，只针对像素格式、pitch/stride、缩放映射、dirty rect 同步做修正并逐项验证。
- 过关硬标准（G4 入场券）：
  - [ ] 内屏肉眼可见**真正的 macOS WindowServer 绘制出的桌面/窗口 UI**（非内核控制台、非固定静态图）；
  - [ ] 屏幕画面随 WindowServer 的新提交帧真实刷新（连续观测 `swaps_accepted` 增长且屏幕对应区域内容随之更新）；
  - [ ] 多核 8 核持续稳定，连续观察至少 10 分钟桌面不冻结、不闪退回跑码、不黑屏。

---

## G4：内屏触控可用（手指触摸驱动真桌面交互）
**前置条件**：**G3 验收通过**（内屏已经能看到并持续刷新真桌面，这样能当场肉眼验证触摸反馈；不在黑屏时盲调触控）。

- 做什么：
  1. **离线确认触控硬件参数**：从设备树 / Android 驱动资料确认 OPD2405 触控 IC 型号、I2C（或 SPI）总线与从地址、reset GPIO、中断 GPIO、供电状态；核对已链入的 `libOpdInputOffline_wp1.a`（54/54 HID 符号）在当前内核版本下符号绑定完整。
  2. **低风险单次受控启动触控（不开未验证中断）**：参数候选 `touch=4 touch-hid=1 offline-hid-input=1`，配合 `touch-poll=1` 或用户态单次写入 12 字节 `"OPD_TOUCH_GO"`（`sys_generic.c` 钩子）启动 probe；**严禁传 `touch-edge-hook`**。先验证供电、reset、总线读芯片 ID、HID report descriptor 解析与 HID 设备注册。待确认 GPIO 中断线干净无风暴后，才单独一轮测试 GPIO IRQ 模式。
  3. **三级验证链路（内核报点 → macOS HID 事件流 → 桌面真实交互）**：逐层用计数器与实测确认触摸数据真的流进 WindowServer 事件系统，并且屏幕坐标映射（触控原始坐标范围 → `1400x1000` 逻辑点）正确。
- 过关硬标准（最终目标达成）：
  - [ ] 触摸内屏时，触控驱动收到真实报点（原始按下/移动/抬起事件计数随手势增加）；
  - [ ] 触摸事件真实进入 macOS HID 事件系统并被 WindowServer 消费（非仅驱动内部打印）；
  - [ ] **手指点击/滑动内屏桌面上的图标、控件或窗口时，屏幕 UI 产生正确位置的实时响应**（中心及四角触控位置映射准确，无明显偏移）；
  - [ ] 连续触摸操作测试 5 分钟以上无中断风暴、无掉核、无死机，M1/G2/G3 指标全部保持。

---

## G5：固化启动、稳定性长测（后续可选外围另立里程碑）
**前置条件**：**G3 + G4 全部验收通过**（真桌面可见、触控可用均已达成）。在此之前不花时间做启动美化或外围。

- 做什么：
  1. 固化已验证的内核镜像、`unixnu.toml` 参数与启动配置；在确认桌面切屏稳定后去掉 `-v` 满屏滚码和重型临时诊断输出（保留可一键打开的低负载诊断开关）；清理 `boot_b` 实验残留与临时槽位风险。
  2. 与 YY 确认日常使用下 ColorOS ↔ macOS 切换方式及 `misc` 槽位保护策略，既保证能启动实验系统，也保留可靠回 ColorOS 的通道。
  3. 长测：连续多次（≥10 次）完整冷启动进入 WindowServer 桌面 + 触控操作，检查数据分区挂载与文件系统健康度，确认没有因异常断电损坏用户数据。
  4. 外围功能（**须 YY 点名后才启动，且每项单独设前置门**）：如声音、充电/电量、散热功耗、WiFi/BT 等。启动前如实评估在 MT6897 + `xun` + macOS 下的可行性边界，能做才立项，不画饼。
