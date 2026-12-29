# OPD2405 深度技术状态、8 核贡献、GPU 实测与 G2 卡点详报

[![Language: English](https://img.shields.io/badge/Language-English-blue)](DEVELOPMENT_STATUS.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](DEVELOPMENT_STATUS.zh-CN.md)

**语言 / Language：** **[English](DEVELOPMENT_STATUS.md)** | **[简体中文](DEVELOPMENT_STATUS.zh-CN.md)**

> 快照日期：**2026-12-29**（`sec260` / `swcomp98` 之后）。
> **总目标更新**：项目的最终目标是**让 OPD2405 在 macOS 27.3 下的全部硬件外设驱动完善好用**——**绝不止步于点亮屏幕（G3）或触控可用（G4）**。详见第 7 节与 [`PERIPHERAL_ROADMAP.zh-CN.md`](PERIPHERAL_ROADMAP.zh-CN.md)。
> **GPU 进度更正与补录**：内核态 CSF 驱动分层 **L0、L1、L2、L3 已经全部在真机通过**（`L2=300`，`L3 r=300 ok=256 fl=0`），实测详情见第 6 节。GPU 线尚未完成的只是用户态原生 Metal 硬件加速栈。

## 1. 系统架构、构建与测试纪律

- **启动链**：平板 bootloader 读取 `misc` 分区 sector 0 偏移 `0x800` 处的 32 字节 `BCAB` 槽位块选择 `_a` 或 `_b`。实验系统（UniXNU payload + macOS 27.3 `26C5035r` arm64e XNU `12377.121.6`）在 `_b` 槽运行，底层 EL2 由 `xun` hypervisor 提供 GIC/SMC 陷入模拟；`_a` 槽保留 ColorOS（Android 16，`adb` root），作为救援与刷写基座。
- **目录映射**：Windows 宿主 `<LOCAL_WORKSPACE>` ↔ 容器 `opd2405-build` 的 `/work`（`tools` 子目录实时同步）。XNU 源码树在容器 `/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work`。
- **干净基线（`BK=/work/tools/g1_wp141_clean_backup`）**：每轮补丁必须从 `BK/kern_exec.c.swcomp66` 生成 `kern_exec.c`（注意该基线自带 `opd_d57_probe` `iter==85/125` 与 `OPD_TH` 历史钩子，不要误删），`vfs_syscalls.c` 从 `BK/vfs_syscalls.c.unixnu_orig` 生成，`kern_xxx.c` 从 `BK/kern_xxx.c.orig` 生成，同时把 `mach_msg.c` 与 `kern_event.c` 分别恢复为 `BK/mach_msg.c.orig` 与 `BK/kern_event.c.d31_orig`。**严禁在上一代已打补丁源码上继续叠加。**
- **构建门禁**：先前台跑 `_g2_swcompN_patch.py` 与 `_run_syn96.py`（对 `kern_exec`、`kern_xxx`、`vfs_syscalls` 三个 `.c` 跑 `clang -fsyntax-only`），退出码为 0 后再单独 `docker exec -d` 启动纯编译打包脚本。构建脚本写死 `pcb.c`（`5c9a10eb...`）和 `libArmCpu.a`（`741f4b02...`）哈希断言、历史镜像 SHA 防覆盖断言，以及 boot args 与 `patch_unixnu_toml.py` 的一致性检查。
- **运维教训**：Docker Desktop 重启后注意容器内时钟慢于文件 mtime 导致 `make` 睡眠等未来时间戳；PowerShell 多步命令用 `&&` 不用 `;`，不要在 PowerShell 层面对 `/work/...` 做 `>` 重定向，不要用 `sh -c 'A && B & ...'` 配合外层立刻接后续命令造成脱离跟踪的后台孤儿进程。

## 2. 已完成的 8 核驱动与多核贡献（G1 / M1）

### 2.1 “7 核健康 + 1 核随机掉队”的根因定位

WP141 基线快照（`sec136`–`sec144`）显示：每轮先掉队的核心号都在变（`c2/c7/c1/c5/c1/c7`），例如 `sec141` 中 `aff1=5`、`mpidr=0x81000500` 的 C5 比其余 7 核提前 **7.004s** 停止 PPI27 定时器中断和上下文切换——证明不是硬件坏核，而是中断/IPI 与定时器在 `xun` 下的时序竞争。

其余 7 核恰好在约 7.0s 后同步停摆的原因在 `pcb.c` `opd_panic_auto_reset`：进入后 `msr daifset, #0xf` 关全部中断，画进度条并死等 `7 × 1s`（flags=4 时 `pstart=6`），最后执行 `smc #0` `0x84000009`（PSCI `SYSTEM_RESET`）被 `xun` 在 EL2 截获。这也解释了 `cpus=1` 单核模式为何连复位回 ColorOS 都做不到（单核一卡死，负责 `IOSleep` 到点写盘切槽的普通内核线程也跑不了，且 PSCI `smc` 被 hypervisor 截住）。由此定下铁律：**全程 8 核 `smp=1`，永不使用 `cpus=1`**。

### 2.2 ArmCpu 中断/IPI 四项关键改动

见 `scripts/bringup/_patch_m1_ipifix.py` 与 `drivers/ArmCpu/ArmCpu.cpp`：
1. `OPD_ICPENDR_M1_FIX`：收到 `kIpiSpiBase` 范围的 SPI IPI 时，在调 `ipi_handler()` **之前**先写 GICD `ICPENDR`（`0x280 + (spiid/32)*4`）清除软件 pending 锁存，并执行 `dsb sy; isb`，防止 `xun` GICD 模拟下挂起位残留反复触发 IPI。
2. IRQ 排空循环上限 **64 个/次进入**，且判断放在 **`msr icc_eoir1_el1`（EOI）之后**，既防止中断风暴饿死调度又绝不漏 EOI。
3. IPI 发送目标核编号统一用 `ml_get_cpu_number(peer->signalTarget())`（越界时回退 `logicalId & 7`），与 `IROUTER` 的 SPI 路由配置保持一致，并一次性打印 `OPD_IPI_MAP` 映射日志。
4. 定时器回调瘦身：`opd_sec60_tcall_cb` 第一时间在本地队列重排 `timer_call`（flags `0x40`），中断上下文内**不做 UFS 写、不做栈扫描**，监控循环恢复 `IOSleep(500)`。

### 2.3 G1 `fix2`：用 macOS 原生 `_od_installer_mode` 救活 OD

- `fix1` 在 `el≈46s` 整机复位：OD 成功打开 `/Local/Default` 后在 stage 7 打开 `/Search` 返回 NULL，触发 `_od_panic("Failed to open /Search")` → `_reboot_np(0xc00)` 真内核 panic。
- OD `_main` 在 `0x1000476a8..0x1000476dc` 连续 `lstat("/etc/rc.cdrom")` 和 `lstat("/System/Installation")`：两者都返回 0 时向 `OD_base+0x9417c` 写入 `1`（`_od_installer_mode`/`gBaseSystem`）。`_daemon_startup` 在 `0x10004807c` 读到该标志非零后跳过 `/Search`、跳过 `__od_watchdog_register`、跳过 kauth/libinfo 监听。
- `fix2` 不改 OD 二进制，而是在可写 RAM Data 盘准备 `/private/etc/rc.cdrom` 和 `/private/opd_sys_inst/Installation`，在 `WindowServer` 启动前由 `opd_gui_launcher_prep_now` 同步执行 `opd_desktop_bindfs_mount(..., "/private/opd_sys_inst", "/System", MNT_UNION)`（实测 `sys_bind_rc=0`）。
- `bindfs` 的 `MNT_UNION` 在查找遇到 `ENOENT` 时走 `lookup_traverse_union` 回退下层原始 `/System`，因此 `/System/Library` 不受影响而 `/System/Installation` 命中上层挂载目录。OD 原生进入主循环 `_dispatch_main`，不再 panic。`fix1`/`fix2` 过程中 `pcb.c` 与 `libArmCpu.a` 哈希均未改变。

### 2.4 两轮正式验收结果（`OPDG1M01` 实证）

指标取自 `boot_b` 尾部 256KB `OPDLOG01` 拉取文件中第 60 页 `S60+1536` 的 64 个 u64 字。解析脚本 `scripts/testing/_g1_parse_fix1.py`，原始结果见 `evidence/`：

- **`sec158_g1_fix2`**：窗口 `119.505s`，8 个 MPIDR `0x81000000..0x81000700` 全部在线，8 核 `max_irq_ms=0`、`max_cs_ms=0`、`>0.5s` 停滞次数全 0；`launchd` pid 1 首次出现于 `24.654s`、存活至 `119.505s`；`WindowServer` pid 169 于 `35.973s` exec、存活至 `119.505s`、`miss_after_seen_ticks=0`；`max_mon_gap_ms=557`（监控线程自身调度间隔，单核 IRQ/CS 间隔仍为 0）；宿主侧 `rc=0`、`ok=true`，自动回 ColorOS `_a`（`uid=0`、`boot_completed=1`）。
- **`sec159_g1_fix2`**：窗口 `119.860s`，其余指标同样全绿，`WindowServer` pid 168 于 `36.389s` exec、存活至 `119.860s`、`miss=0`，同样干净回 `_a`。
- **口径提醒**：G1 的 `WindowServer` 存活指 `proc` 表中该 pid 持续存在且未退出——即便其主线程阻塞在 Mach IPC 上进程依然“活着”。因此 G1 PASS 证明的是**8 核多核调度/中断稳定 + launchd/WindowServer 生命周期不被打断**，不代表桌面 UI 已初始化或已上屏。

### 2.5 一次回退（只试 `_b` 一次）的 `misc` 字节格式

`misc` sector 0：`[0:2048]` 为 BCB 命令区（绝不动）；`0x800` 起 32B 为 `BCAB`：`bc[0:4]` 为槽位字符串 `"_a\0\0"`/`"_b\0\0"`（bootloader 直接据此选槽，**进 fastboot 前绝不能写 `_b`**），`bc[4:8]="BCAB"`，`bc[8]=1, bc[9]=2`，`bc[12:14]`/`bc[14:16]` 为 `_a`/`_b` 的 LE16 元数据（bit0–3 priority，bit4–6 tries_remaining，bit7 success），`bc[28:32]` 为小端 `crc32(bc[:28])`。

原厂内核 `opd_bootslot_switch_to_a()` 给 `_b` 写的是 tries=7（`0x7e`），一旦内核在切槽代码前卡死就会连试 7 次 `_b`。改为写 **`0x1F`（priority=15、tries=1、success=0）** 后，bootloader 最多只启动一次 `_b`，随后必回 `_a`。实测 `sec206` 一次 171.3s 回到 ColorOS `_a`，无 fastbootd 中转。脚本见 `scripts/testing/_run_dd_once.py` 与 `unixnu_shell.py`。

---

## 3. G2 当前卡点完整演进与证据链

1. **M2 机制本身曾验证可用**：早期 `swcomp3/4` 已把 SkyLight `WaitMetal` 入口补丁（`mov w0, #0; b 0x182836bd8`）和软件合成标志 `fb0=1` 真机写入并回读成功，且当时 G1 指标全 PASS 无退化。
2. **早期 WS IPC 卡点（sec163–sec206）**：`WindowServer` 仅 1 个线程，阻塞在 `_ipc_mqueue_send_locked` / `_ipc_mqueue_receive_continue`（在自己 SRP 上等 RPC 回信），走不到 SkyLight `WaitMetal`。launchd 的 `IOT_SERVICE_PORT` 上积压大量 68B 的 XPC `'w00t'`（`0x77303074`）握手消息（带 `MOVE_RECEIVE`/`MOVE_SEND` 描述符），部分连接端口停在 `IN_TRANSIT(5)`；同时有约 54 个单线程 `xpcproxy` 卡在 `_mach_msg2_trap` 的同步 check-in，而 launchd 自身 6 个线程总体健康/空闲。当时高度怀疑“xpcproxy check-in ↔ launchd 服务端口未纳入接收循环 ↔ WS RPC 无回信”链条。
3. **D77 / D80 修正方向（sec250 / sec253）**：
   - 证明 OD 主线程**没有**卡在 `_daemon_startup`：`_main` 在 `0x1000479a0` 同步调 `_daemon_startup` 后早已返回并在 `0x100047a90` 调 `_dispatch_main`。之前看到卡在 `IOPMConnectionCreate`（MIG `_io_pm_connection_create`）的线程只是 `power_queue` 上的异步 block（`0x100026130`），不是主线程。
   - 实证 OD 掉进了**安装盘 base-system 误判**：`gBaseSystem=1`、`startup_stage=13`（在 `0x1000481e8` 直接把 stage 设为 10，跳过了 stage 8 `_augmentation_initialize` 和 stage 9 `_odcache_module_load`）。`vnode_lookup` 证实 `/etc/rc.cdrom` 是 `/private` 挂载层真实 `VREG` 文件、`/System/Installation` 是 `/System` 挂载层真实 `VDIR` 目录——**正是 G1 `fix2` 留下的标记让 OD 跳过了 `libinfo`**。而 `cache_mod`（`0x100094190`）和 `bundle` 指针其实已经非空、解析出的模块函数指针也在，说明只是没走到调用 `_odcache_module_load` 那一步。
4. **VFS `lstat` 守卫（`swcomp92` 起）**：在 `fstatat_internal` 的 `int needsrealdev = 0;` 前对 `segflg == UIO_USERSPACE` 且 `p_comm=="opendirectoryd"` 的请求 `copyinstr` 检查路径，若为 `/etc/rc.cdrom`、`/System/Installation`、`/private/etc/rc.cdrom` 则返回 `ENOENT`（打 `OPD_BSHIDE`）。自 `sec255` 起稳定生效：`gBaseSystem=0`、走正常分支 `0x1000480f0`、stage 6 在 `0x100048020` 成功打开 `/Local/Default`。
5. **stage 7 `/Search` 真 panic 与 `RB_PANIC` 护航（`swcomp95`–`swcomp98`）**：
   - `_daemon_startup` 在 `0x100048160` 写 `startup_stage=7`（`OD_base+0x93f00`），`0x100048170` 调 `__open_node_or_panic` 打开 `/Search`。
   - `_od_panic`（`0x10005f0d0`）先调 `_reboot_np(0xc00, msg)` 再 `brk #0x1`。UFS 持久页 page 62 的 `OPDPEV02` 记录证明此前 ~180s 提前复位就是 OD 的 `Failed to open /Search` panic 触发真内核 panic 后复位，**不是外部看门狗**。
   - 在 `kern_xxx.c` `reboot()` 中对 `p_comm=="opendirectoryd"` 且 `(g_opd_cmd_flags & 4U)` 的 `RB_PANIC` 返回 `EPERM` 并打印 `OPD_RB_PANIC_BLOCK` 后：OD 收到 `EPERM` 执行 `brk #0x1` 以 `status 0x5` 退出，内核**不再 panic**；`sec257`/`sec260` 均 0 内核 panic 跑满 `WP72 LAUNCHD window end el=120s`、日志落盘校验通过并自动回 ColorOS `_a`。

### 3.1 `/Search` 是亚秒级失败，~10s 间隔是 launchd 节流

`sec260` 日志行序直接证实：`s=5`（`pid=135, stg=6`）后仅隔 12 行日志就打印 `pid=135` 的 `OPD_RB_PANIC_BLOCK msg=Failed to open /Search`，随后连续 24 个采样循环找不到 OD 进程，隔 ~10s 后才拉起新 pid（`135→201→222→249→274`）。

结论：
- `stg=6` → `/Search` 失败耗时**远小于 1 秒（约 0.1–0.5s）**，不是 10s `dispatch_group_wait` 超时；
- ~10s 间隔是 **launchd 对快速退出 daemon 的默认 `ThrottleInterval` 重启节流**；
- 粗采样几乎抓不到 `stg=7`（11 个样本全是 `stg=0/4/6`）正是因为 stage 7 窗口极短且失败后进程立刻消失。

### 3.2 下游连锁：为什么 WS 到不了 `WaitMetal`

OD 反复秒退重启 → 永远走不到 stage 9 `_odcache_module_load`（`0x10004828c`）→ `libinfo` 模块未加载/注册 → launchd 的 `com.apple.system.opendirectoryd.libinfo` 端口消息积压（`mc≈32`）→ `WindowServer`、`cfprefsd`、`powerd` 在 `libinfo` 链路上的 RPC 等不到服务 → WS 进程虽活着（G1 指标 PASS）但永远走不到 SkyLight `WaitMetal`，M2 的 `g_m2_diag`（`OPDG2M01`）与 `native_legacy_swapstat` 帧计数都无法增长，G2 三项硬标准全部未达成。

---

## 4. `/Search` 返回 NULL 的静态逆向与 RB 树精确布局

以下 VA 全部为未加 slide 的 OD 地址（`od_arm64.macho` / `od_cf.dis`）。PLT 符号名一律查 `_od_stub_map.py` 的 `STUB_MAP`——objdump 会把 PLT 标成 `_xpc_uuid_get_bytes+0x...` 等误导性最近符号（本 session 靠 `STUB_MAP` 才确认 `_dispatch_barrier_sync`/`_dispatch_group_wait`/`_dispatch_walltime`/`_rb_tree_iterate` 真名）。

### 4.1 打开节点调用链与失败出口

1. `__open_node_or_panic`（`0x1000487a4`）：
   - `0x100048830 bl 0x1000197bc` 调 `_odnode_open_name_with_options(0, 0, 0, name, 0)`；
   - `0x100048834 cbz x0, 0x1000488b4`：返回 NULL 时在 `0x1000488c0` 调 `_od_panic(CFSTR "Failed to open %@")`（CFString 位于 `0x100088570`）。
2. `_odpidinfo_copy_node_internal`（`0x10002fde4`）：
   - `0x10002fe64` 调 `_odnodeconfig_find_and_retain(NULL, name, ...)`（`0x100041f60`），结果 config 在 `x25`。
   - **出口 A（无超时，立即返回 NULL）**：若 `config==NULL`，在 `0x10002ffd4` 用 `CFStringFindWithOptions` 找 `/` 尝试父/子路径映射（`0x100030040`）；仍不行则 `0x10003009c` 置 `x25=0` → `0x1000300ec` 释放返回 NULL。
   - `0x10002fe78` 调 `_odnodeconfig_is_online(config, x26)`（`0x10003faf4`）。
   - **出口 B（无 10s 等待，立即返回 NULL）**：`0x10002fe7c cbz w0, 0x1000300ec`——`is_online` 一旦返回 0，根本不会进入后面的 barrier/group 等待逻辑！
3. `_odnodeconfig_is_online` 内部细节：
   - 先调 `__odnodeconfig_start_statecheck(config, 0, 0)`（`0x10003cb58`）；
   - 仅当 `config+0x150` 的 flags 满足 `(flags & 9) == 9`（bit0 和 bit3 同时置位，`0x10003fb34 bics`）才在 `config+0xd0` 的 statecheck `dispatch_group` 上 `_dispatch_group_wait`，walltime 超时来自 `_odproplist_get_int64(options, key=[0x1000845c0], 默认=5秒)`；超时且日志开启时会打 `"nodestate - check was in progress '%{public}@' - timed out after %lld seconds"`；
   - 最终返回值（`0x10003fc18`–`0x10003fc2c`）为 **`(ldar [config+0x150] & 5) == 4`**。若 flags 已经落成非 online 状态，**直接返回 0 不等 5s**，完美吻合亚秒失败。
4. `is_online` 返回 1 之后才会走的路径（低概率③）：
   - `config+0xa8` 队列外层 `_dispatch_barrier_sync`（块 `0x100030140`）+ 内层队列 barrier（块 `0x10003032c`）；用 `_rb_tree_iterate(config+0xf8, cur, 1)` 查已有 `nodeopen` 复用，找不到则 `calloc` 56B 结构（`+0x28` group，`+0x20` name，`+0x18` options，`+0x10`=1 新建标记）。
   - 仅新建标记为 1 时构造 `CFSTR "ODNodeCreateWithNameAndOptions"` 请求提交异步管线；复用已有 nodeopen 只等原 group。
   - barrier 返回后按 `"connection setup timeout"`（key 字符串已核实，默认 10）× 1e9 计算 `_dispatch_walltime` 并 `_dispatch_group_wait`（PLT `0x100063864`），随后 `_odnode_copy_connection` 和 `_odconnection_connect_if_necessary`（`0x1000227f8`）。因默认 10s，普通 group 超时解释不了亚秒失败。

### 4.2 `_rb_tree` 精确布局（今日从 `libsystem_c` 导出表与反汇编核准）

在 `dyld_shared_cache_arm64e` 导出 trie 中定位到 `_rb_tree_iterate` 位于 `/usr/lib/system/libsystem_c.dylib` 的 **`0x18061b868`**（设备共享缓存 slide=0），交叉核对 `_rb_tree_init`（`0x1805d0708`）、`_rb_tree_insert_node`（`0x1805d0784`）、`_rb_tree_find_node`（`0x1805d0718`）：

- session `S` 内嵌的 RB 树结构体地址为 **`S + 0x88`**（`___odsession_copy_nodenames_block_invoke` `0x100056cd0` 中 `add x0, x21, #0x88` 传给 `_rb_tree_iterate`，`x1` 传上一轮返回的 `cur`，`w2=1` 正向迭代）：
  - `tree + 0x00`：根 `node_link` 指针（空树为 NULL）
  - `tree + 0x08`：`info` 指针；**`[info + 0x10]` 存偏移 `koff`**（`ldr x8, [x8, #0x10]`）
  - `tree + 0x10` / `tree + 0x18`：缓存的最左 / 最右 `node_link`
- `node_link` 子指针布局：
  - `node_link + 0x00`：左孩子 `node_link`（索引 0）
  - `node_link + 0x08`：右孩子 `node_link`（索引 1）
  - 叶子用 `NULL` 结尾（无 sentinel 指针，只判 `cbnz`）
- **`config = node_link - koff`**：`_rb_tree_iterate` 返回的是 `node_ptr - [info+0x10]`，调用者直接拿返回值当 config 用（`ldr x1, [x20, #0x48]` 取名字）。
- 默认 session 单例：`_odsession_default`（`0x100056c98`）检查 `[OD_base+0x94070]` once token 为 `-1` 后返回 **`[OD_base + 0x94078]`**（未滑移 VA `0x100094078`）。
- `ODNodeConfig` 已交叉确认字段：
  - `+0x48`：node name 的 `CFStringRef`
  - `+0x150`：`u32` 状态 flags（`ldar` 读，online 判据 `(flags & 5) == 4`）
  - `+0x154`：相邻 `u32` flags（`copy_nodenames` 遇到 bit0=1 跳过该 config；`find_and_retain` 内部 `0x10004227c` 也检查 bit10）
  - `+0xd0` statecheck group，`+0xa8` config queue，`+0x178/+0x180` 打开节点链表相关，`+0xf8` 复用查找 RB 树。

### 4.3 假设排序与 D89 实施方案

**假设排序**：
- **① 最可能——出口 B（`is_online` 返回 0）**：`/Search` config 在树里，但 `flags & 5 != 4`（statecheck 未完成/失败，或 `search.bundle` 模块、`requiredNodes` 依赖未上线，flags 已落定非 online 直接秒回 0）。
- **② 次可能——出口 A（`find_and_retain` 返回 NULL）**：`/System/Library/OpenDirectory/Configurations/Search.plist` 文件虽存在，但 `__scan_config_folder` 未把 `/Search` 注册为有效顶层 config（权限/`enabled`/`requiredNodes`/解析过滤等），在 `0x10003009c` 无超时返回 NULL。
- **③ 低概率——出口 C（内层 barrier/连接失败）**：与亚秒失败较难吻合。

**D89 纯只读探针设计要点（供接手者实现）：**
1. **降开销**：找到 OD 后缓存 `cached_pid`，每轮只调一次 `proc_find(cached_pid)` 并核对 `p_comm=="opendirectoryd"`、`p_stat != SZOMB`；只在 OD 不在时扫 `1..900`。解决 D88 每轮 900 次 `proc_find` 导致 120s 只采到 11 个 OD 样本的问题。
2. **slide 计算**：复用 D88 已验证的 map 遍历 + `0xfeedfacf` + `vs+0x4726c` 处 `0xd503237f`/`0xd105c3ff` 指令字校验得 `od_slide = vs - 0x100000000`。OD text 区间 `[od_slide+0x100000000, od_slide+0x1000c0000)`，不要拿 OD slide 去减共享缓存地址。
3. **高频轮询 + 树遍历**：找到 OD 后 ~20ms 读一次 `startup_stage`（单点 `opd_m2_read_user` 极轻）；当 `stg >= 5` 时读 once token 与 `S`，读 `[S+0x90]` 得 info 再读 `info+0x10` 得 `koff`（校验 `< 0x1000`），用显式栈数组 + visited 去重数组（预算 64 节点）做非递归 DFS。对每个节点读 `cfg+0x48` CFString，用多个安全候选地址试读 `+0x10` chars 指针（`raw & 0x0000ffffffffffff`、`raw & 0xffffffff`、`(raw & 0xffffffff) + 0x100000000` 等）并只接受可打印 ASCII 结尾为 NUL 的结果；打印所有 config 的名字、`f150`、`f154`、`online=(f150&5)==4` 和 `cfg` 地址，明确对比 `/Search` 与 `/Local`（或 `/Local/Default`）。这一份输出即可直接判死是①还是②。
4. **抓失败调用栈（D89-B）**：当 `stg==6 || stg==7` 时连采若干次 `ts.fp` 链（校验 `prev_fp > fp`、16B 对齐、`prev_fp - fp < 0x100000`），打印 8–10 层 `lr-4`（OD text 内减 slide，共享缓存原值保留），离线用 `_dsc_va.py` 还原共享缓存函数，专门抓 `_odpidinfo_copy_node_internal` / `_odnodeconfig_is_online` 栈帧。

### 4.4 指针安全与工具链铁律（sec259 教训 + 新工具方法）

- **内核指针绝不掩高位字节**：UniXNU 内核指针形如 `0xfffffff5dee12e80`（顶字节 `0xff`）。sec259 用 `& 0x00ffffffffffffffULL` “去 PAC” 把它变成 `0x00fffff5dee12e80`，传给 `get_machthread` → `_get_threadtask` 读 `[x0+0xe8]` 触发 data abort（page 62 实测 `FAR=0x00fffff5dee12f68` 正好等于坏地址 `+0xe8`）。
  - 铁律：内核结构体指针（`uth`、`tqe_next`、`thread_t`、`wmp`）保留完整 64 位原值，只判 `>= 0xffff000000000000ULL` 合法性；`& 0x0000ffffffffffffULL` **只能用于用户态地址**（`ts.pc/lr/sp/fp`、用户堆指针）。sec260 按此修正后零 data abort 跑满 120s。
- **禁止在探针里调用 OD 用户态函数**：只用 `opd_m2_read_user`（底层 `copyinmap`）纯读用户内存；读无效用户地址只返回失败，不会 panic。`opd_d6_kread_safe` 要求内核地址且 8 字节对齐。
- **KASLR 对齐**：内核 `.nm` 含 `S` 类型伪绝对符号，匹配必须过滤 `(__TEXT_EXEC` 并核对 `0xfffffff008b40000..0xfffffff00c3f...` 区间；跨轮比地址先求当轮 slide（page 62 `+2232` 的 `fmt_va` 或 Mach-O 头 slide）。`opendirectoryd` Mach-O slide 验证点：`mh[0]==0xfeedfacf` 且 `vs+0x4726c` 处两个 32 位字为 `0xd503237f` 与 `0xd105c3ff`。
- **共享缓存离线符号查找新方法（今日验证可用）**：DMG 里没有 `dyld_shared_cache_arm64e.symbols`。新格式缓存头的 image 数组在偏移 `0x88` 的 u64 `imagesTextOffset`（如 `0x28568`）和 `0x90` 的 u32 `imagesTextCount`（如 `0x102e`），每项 32B 为 `{uuid[16], loadAddress Q, textSize I, pathOffset I}`（路径字符串地址为 `0x180000000 + pathOffset`）。解析 Mach-O `LC_DYLD_EXPORTS_TRIE`（`0x80000033`）时，`dataoff` 落在 **`dyld_shared_cache_arm64e.81.dyldlinkedit`** 映射里（`va=0x2e6a98000, size=0x656cc000, fileoff=0x4000`），构建映射表时**必须把 `.81.dyldlinkedit` 加进去**，否则会报 `KeyError` 找不到 trie VA。
- `log show` 在本桥接环境固定退出码 65（`0x4100`）全空，彻底不要再用。

---

## 5. 用户红线与禁止方案（完整继承）

1. **刷机红线**：只刷 `boot_b`；绝不改 `libShengUfs.a`、`MtkUfsDriver.cpp`（`swcomp47` 的失败 UFS 改动已回滚，禁止复用）；恢复 SHNGROOT 只走原装稀疏分片脚本；绝不整包 `dd userdata`、绝不清 `/data`。`pcb.c` 与 `libArmCpu.a` 哈希锁死。
2. **系统完整性红线**：禁全局关 AMFI/CS（禁 `cs_enforcement_disable`，会 panic）；**不改 Apple 二进制代码页**（磁盘或内存都不行）；不 bindfs `/usr`；不替换 `posix_spawn` job 可执行文件；不改磁盘上的 plist/数据文件伪造成功；全程 `smp=1` 禁 `cpus=1`。
3. **显示与 UI 红线**：G2 通过前绝不强开 GOP 切屏（`kPEDisableScreen`），不画假图标/假壁纸冒充桌面。
4. **已证失败 / 禁止重做清单**：
   - 跨服务端口队列搬 `'w00t'` 消息（D64b 致 OD `exit 0x5` SIGTRAP）；
   - 手工摘改 `ipc_kmsg`/`ipc_mqueue` 链表指针；
   - 注入 `MACH_RCV_TIMED_OUT` 或伪造 RPC 回包/超时（libdispatch 忽略或放大重试）；
   - 在 `mach_msg_trap_receive` 入口无差别改 `PORT_DIED`；
   - 全局/频繁唤醒 `iot=0/2/5/10` 端口（崩 daemon）；
   - 在桥接子 shell 里跑 `launchctl`、动 `watchdogd`；
   - 探针内百万次慢速单 qword 页表读；
   - PAC/线程注入伪造用户线程；
   - `log show` 路线、D57 端口扫描判服务有无、把掩码后的坏指针传给 `get_machthread`/`machine_thread_get_state`；
   - **G2 未到时把 `RB_PANIC` 拦截或 VFS `lstat` 守卫当成最终修复交付**——G2 验收前必须原生修好 `/Search`，去掉诊断拦截回归干净镜像后连续跑 2 轮全过。
---

## 6. GPU 驱动内核态 CSF L0–L3 真机通过实测（补录更正）

> **命名口径澄清**：本节的 L0/L1/L2/L3 是 **OpdMali 驱动内部的 CSF 硬件执行分层**（对应 `libOpdMali`、`libOpdMaliL2Fix`、`libOpdMaliL3Fix` 三个模块）。早期 2026-12-25 的 `ROADMAP_OPD2405_SHELL_FIRST_MALI_GPU` 文档曾把“用户态 Metal API 层”称为 L2——那是另一套高层图形 API 口径。按驱动内部分层，**L2 已在真机通过（`L2=300`），L3 压测也已在真机通过（`L3 r=300`、`ok=256`、`fl=0`、`f=0`）**。

### 6.1 各层内容与实测结果

| 驱动层 | 实现内容 | 真机结果 |
|---|---|---|
| **L0 — GPUEB 上电与时钟** | GPR13 握手 magic `0x02812969`；GPUEB mbox 依次执行 `INIT_SHARED_MEM`（cmd=0）、`POWER_CONTROL(1)`（cmd=6，绝不碰陷阱命令 cmd=7）、`CMD_COMMIT`（cmd=8，硬编码 `target=1` 即 `TARGET_GPU`、工作表 `idx=5` = 350MHz 安全档；`dual-buck=0` 绝不发 `TARGET_STACK`）；用 `CLR(0x08)` 正确打开 BG3D 时钟门；`GPU_ID` 读回 `0xb8a3xxxx` 前缀。 | **通过** |
| **L1 — LPAE AS0 与 CSF MCU** | 4 级 LPAE 4K 页表；装载 CSF v2.5.0 固件段到 MCU 的 GPU 虚拟地址空间（跳过带 `PROT` bit5 的段，`0x04000000` 共享窗口映射为非缓存 NC）；`MCU_CONTROL` AUTO 启动；MCU 正确应答 **`GLB_PING`**。 | **通过**（`P2M r=300`，`p=1`） |
| **L2 — CSG 环形队列 + BO/LPAE 映射 + CS 作业流** | CSG0 的 `START` 与 `ENDPOINT_CONFIG` 均收到 ACK；配置 16 KiB CS 环形队列；通过门铃提交 5 条指令的 CS 流（MOVE48 / MOVE32 / STORE_MULTIPLE / WAIT），**GPU 真把测试 magic（`0xc0ffee01`、`0x600dcafe`）写进目标 BO 内存，CPU 回读逐字节核对一致**。 | **通过**（`L2=300`） |
| **L3 — 多 BO 隔离与连续作业压测** | 分配 16 块独立 BO 做不同 cookie 数据隔离验证（内存/地址空间隔离），并做 **256 次连续作业提交**压测。 | **通过**（`L3 r=300 bo=16 iso=16`，`S ok=256 fl=0 f=0`） |

- **实测通过的库与源码组合**：`drivers/MaliG615_main` 编出的 `libOpdMali.a`（仓库归档在 `drivers/MaliG615/core/`），加上 `drivers/MaliG615/L3/ring_fix/src/` 编出的 `libOpdMaliL2Fix.a`（SHA-256 `ad57d0a1ca7c5d3b989e64e006347d4bbb9cd4f89b2a497ffed282273709ee77`）与 `libOpdMaliL3Fix.a`（SHA-256 `1c98df3dacce97a6249862fc36db5c321171660fec9276f32aa5bded7e5086bf`）。链接时用 `-force_load` 强链 `L2Fix`/`L3Fix` **替换**（绝不能同时链接新旧两套 L2/L3 `.a`，会产生重复符号）旧归档。
- **真机触发方式**：`python tools/unixnu_shell.py --mali --timeout 90 "echo START_GPU"`（把 `cflags` 设为 `2`，使 `opd_log_flush_thread` 不走 `flags` bit0 短路跳过 Mali，而是在 WP60 Phase B 依次调 `opd_mali_probe_entry()` → `opd_mali_l2_start_after_l1()` → `opd_mali_l3_start_after_l2()` 并打印 `P2M`/`L3`/`S` 汇总行）。汇总元数据已存到 `evidence/gpu_l2_l3_summary.json`。

### 6.2 `ring_fix` 修掉的三个真实根因

1. **CSG 重启清零宿主 `insert` 而硬件 `extract` 不归零**：初版 L2 `ensureCsgStarted()` 在 `run_test` 结束 terminate CSG0 后，把私有 `sRingInsert` 重置为 0，但固件 `qout->extract` 仍是 40。下一次 UAPI 提交在环偏移 0 写新指令后把 `insert` 写成 40，出现 `insert(40) == extract(40)`，CS 前端判定队列空**完全不取指**（这就是单次 `run_test` 能过、紧接着 UAPI 提交必超时的原因）。修复：像 panthor 一样保持跨重启单调递增的 64 位 `insert`/`extract` 计数。
2. **40B 指令块与未写完作业共享 64B 预取缓存行**：5×8=40 字节块落在字节偏移 0、40、80…，下一个未写完的块可能落在 CS 前端**已经预取进内部缓冲的同一个 64B 缓存行**里。CPU 执行 `dc cvac` 只能把脏数据刷到 PoC，**无法清掉 CS 前端内部的预取缓冲**，导致前端执行了旧数据/NOP 且无 fault、但 `extract` 每次照加 40 的诡异现象。修复：每个作业块按 **64B 缓存行对齐**并用 NOP 填充（对齐 panthor 的 `NUM_INSTRS_PER_CACHE_LINE=8` 规则）。
3. **线性不回绕队列与多写者竞争**：把 16 KiB 环当线性缓冲区写到 409 个作业（409×40B）就永久返回 `-924`；L3 又在 L2 私有计数器之外私自写环位置造成计数失步。修复：物理写位置改为 `insert & (ringSize - 1)` 取模回绕，可用空间按 `ringSize - (insert - extract)` 计算，L3 所有作业统一走加锁的 L2Fix UAPI 单写者入口提交。

### 6.3 硬件极性、结构偏移与供电铁律（不可回退）

- **BG3D 时钟门极性**：MT6897 的 `GATE_MFGCFG` 使用非反相 `setclr` 操作——**写 `CLR`（偏移 `0x08`）才是开门/解除门控（STA bit0 变为 0）**；写 `SET`（偏移 `0x04`）是**关时钟**。2026-12-25 旧版笔记把方向写反，导致在时钟关闭状态下读 `GPU_ID` 触发 AXI 外部中止（`SError esr=0xbe000011`）。仓库里 `drivers/MaliG615/core/OpdMaliGpueb.cpp`（`holdBg3dGateOn`）已是正确的 `CLR` 实现（成功时 `opd_mali_bg3d_rc=0`），且在 STA bit0 仍为 1 时会拒绝继续访问 GPU MMIO 防止 SError。**切勿照旧文档改回 SET。**
- **全局接口定时器偏移修正**：panthor `panthor_fw.h` 的 `CsfGlobalInputIface` 里因为前面有 `perfcnt_csf_enable` 字段，`idle_timer` 真实偏移是 **`0x80`**（总大小含尾部填充为 136B）。早期 `OpdMaliRegs.h` 漏了这个字段把 `idle_timer` 算成 `0x7c`；L2 已改为直接用 `0x80` 偏移写定时器字段，绕开旧头文件误差。
- **GPUEB 高危禁区**：绝不写 MFG RPC `0x30` 附近的睡眠控制区、绝不写 GPUEB 启动控制寄存器、不执行 GHPM 复位序列。
- **GPU 后续未完成的工作**：内核态 CSF L0–L3 打通**不等于** macOS 应用能用 Metal。剩余四层工作是：① IOKit GPU provider（`IOGPUFamily`/`IOAccelerator` 兼容与用户态 user client）；② 与 `IOSurface` 共享 backing store（合成器缓冲和 GPU 缓冲共用同一批物理页）；③ 用户态 Metal 插件 bundle（`MetalPluginName` 查找规则、实现 `_MTLDevice`/`IOGPUMetalDevice` 子类 `-initWithAcceleratorPort:` 与命令队列/编码器、插件和 dylib CDHash 进 `trustcache.bin`、`/Library/GPUBundles` 的 rootless xattr）；④ 着色器编译链走 **MSL/AIR → SPIR-V → Mesa PanVK**（Valhall 后端；社区同型号 G615 MC6 参考 `SuperProgramer64/iPocOS`，只支持 Adreno 740 的 `NativeMetal` 不能直接套用）。

---

## 7. 总目标扩展——全部外围硬件驱动完善（不只是点亮和触控）

**内屏点亮（G3）和触控可用（G4）只是第一阶段。** 本项目的最终目标是在 OPD2405 上打造一台**所有硬件外设驱动都完善好用**的 macOS 平板：

- **第二阶段（GPU 加速）**：在 L0–L3 内核态 CSF 已通的基础上做原生 Mali-G615 Metal 硬件加速（第 6 节与 [`ROADMAP.zh-CN.md`](ROADMAP.zh-CN.md)）。
- **第三阶段（全外围驱动）**：
  - 原生面板 DSI/DPU 时序（默认 120Hz，144Hz 需核对 DVFSRC 电压）与双 KTZ8866 背光亮度调节；
  - 手指触控 + **主动手写笔**（压力 0–16383、倾角 ±60°、侧键、悬停）+ **Pogo 接口外接键盘与唤醒**（`pogo_wakeup`）；
  - **完整音频链路**：`mt6897-mt6368` 声卡、3 颗 `aw882xx` 智能功放四扬声器播放（带喇叭保护）、内置麦克风录音、耳机插拔/线控检测、`fsa4480` Type-C 音频切换、音频 DSP 协同；
  - **Wi-Fi 6（2×2 160MHz）+ 蓝牙 5.4**（CONSYS 在 `18000000` 一带，固件从独立 `connsys_wifi` 分区合法提取）以及 GNSS/FM 调研；
  - **电池与充电**：MT6375 电量计/PMIC 接入 macOS 电源源（电量/电压/电流/温度准确上报），先稳 USB/PD 充电再在严格热保护下实现 SC8547A 主从分压 **67W SuperVOOC**（结合 VOOC 固件 `oplus_vooc_fw_op10.bin` 与充电热配置）；
  - **热管理、DVFS 与休眠唤醒**：热区与冷却设备（`cpu-power-throttling`/`gpu-power-throttling` 等）、CPU/GPU OPP 安全动态调频（防 PMIC 硬掉电）、休眠/唤醒（先查清 `xun` 对 PSCI SMC 的截获与转发边界）与待机功耗；
  - **USB-C 数据与 USB host**：`11201000.usb0` 下的键鼠/U 盘/网卡、CC 正反插与角色切换；
  - **实体按键与震动**（`mtk-pmic-keys`、电源键息屏）、**前后摄像头与闪光灯**（`camisp-l13/l14`、`flashlights_dunhuang`——“camera-free”只是调试不用拍照 OCR，硬件上确实有摄像头）、**运动/光线/霍尔等传感器**（IC 型号和地址一律从原厂完整 DTB 核准，不猜地址）。
- **第四阶段（整机成熟化）**：稳定休眠唤醒（≥50 次循环）、续航与热平衡达标、干净的 ColorOS ↔ macOS 双系统切换流程，以及 ≥10 次完整冷启动进桌面操作所有已启用外设且数据无损。

全部 19 类外设的精确硬件参数、地址、固件位置和逐外设硬验收标准见 **[`PERIPHERAL_ROADMAP.zh-CN.md`](PERIPHERAL_ROADMAP.zh-CN.md)**。
