# UniXNU on OPPO OPD2405 (OPPO Pad 3) — Native macOS 27.3 Port

> **Language**: English first, 中文说明见 [下半部分](#中文说明第二语言).
> **Status (2026-12-29)**: Work in progress. **8-core CPU SMP bring-up (Milestone M1 / Gate G1) passed two consecutive 120-second on-device acceptance runs** with `WindowServer` launched and alive for the full window and clean automatic rollback to ColorOS `_a`. The native GUI desktop is **not yet displayed**: Gate G2 (WindowServer software composition) is currently blocked by `opendirectoryd` failing fast on `/Search` in normal (non-installer) mode, which prevents `libinfo` from registering.

---

## English

### 1. Goal and platform

This project ports **macOS 27.3 (26C5035r, arm64e, XNU 12377.121.6)** natively to the **OPPO OPD2405** tablet through [UniXNU](https://github.com/UniXNU/UniXNU), running under the `xun` hypervisor on an unlocked A/B dual-boot device. The end goal is a **real macOS `WindowServer` desktop on the internal panel with working touch input** — no kernel-drawn fake desktops, no `cpus=1` workarounds, and no global AMFI/code-signing bypass.

| Item | Verified specification |
|---|---|
| Device | OPPO Pad 3 (`OPD2405`, board `OP6159L1` / `k6897v1_64`) |
| SoC | MediaTek Dimensity 8350 (**MT6897**) |
| CPU | **8 cores**: 1× Cortex-A715 3.35 GHz + 3× Cortex-A715 3.20 GHz + 4× Cortex-A510 2.20 GHz |
| GPU | Arm Mali-**G615 MC6** (Valhall CSF, firmware interface v2.5.0) — *6 GPU cores, distinct from the 8 CPU cores* |
| Memory / Storage | 12 GB LPDDR5X (`ram_phys_base = 0x40000000`), UFS 4.0 2-lane |
| Display / Touch | 11.61" 2800×2000 LTPS LCD (CSOT), Novatek NT36532 touch over SPI |
| Runtime environment | `xun` hypervisor (EL2 traps GIC and SMC), arm64e with PAC, slot `_b` for macOS tests, slot `_a` for ColorOS recovery |

### 2. Milestone status (gated roadmap)

We follow a strict gate sequence `G0 → G1 (M1) → G2 (M2) → G3 → G4 → G5`. A downstream gate is never accepted while an upstream gate regresses.

| Gate | Scope | Status |
|---|---|---|
| G0 | Clean WP141 baseline rollback, trustworthy telemetry, safe rollback to ColorOS `_a` | **PASS** |
| G1 / M1 | All **8 CPU cores online** in SMP (`smp=1`, no `cpus=` limit), zero core drop, `launchd` and `WindowServer` survive the full 120 s window, auto-return to ColorOS `_a` | **PASS (2/2 consecutive runs)** |
| G2 / M2 | `WindowServer` gets past early IPC, `WaitMetal` software-composition patch runs and is verified in `g_m2_diag`, frame/swap counters increase monotonically | **IN PROGRESS — BLOCKED** |
| G3 | Real `WindowServer` pixels presented on the internal panel via GOP (no forced GOP switch before G2 passes) | Not started |
| G4 | NT36532 touch events consumed by `WindowServer` and driving the real UI | Not started |
| G5 | Persistence, long-run stability, power/userspace polish (Wi-Fi/BT/audio only after G3+G4) | Not started |

### 3. What has been achieved: the 8-core driver and SMP contribution

> Terminology: **“8-core” means 8 CPU cores in SMP** (MPIDRs `0x81000000`–`0x81000700`, including core C5 at `0x81000500`). The Mali-G615 MC6 GPU bring-up is a separate workstream.

1. **ArmCpu GIC/IPI and IRQ drain fixes** ([`drivers/ArmCpu/ArmCpu.cpp`](drivers/ArmCpu/ArmCpu.cpp), patch generator [`scripts/bringup/_patch_m1_ipifix.py`](scripts/bringup/_patch_m1_ipifix.py)):
   - `OPD_ICPENDR_M1_FIX`: on receiving an SPI IPI, clear the software-pended latch via GICD `ICPENDR` **before** invoking `ipi_handler()`, with `dsb sy; isb`, preventing stale/replayed pending IPIs under the `xun` GIC emulation.
   - Bounded IRQ drain loop (max **64** IRQs per entry, **after** EOIR so EOI is never skipped), preventing IRQ drain starvation of the scheduler.
   - Consistent IPI target numbering using `ml_get_cpu_number(peer->signalTarget())` to match `IROUTER` routing instead of raw `logicalId & 7`.
   - Slim timer IRQ callback: re-arm `timer_call` locally (`0x40` flags) first, **zero UFS I/O and zero stack walking in timer IRQ context**.
2. **Multi-core exec and launchd bring-up**: clean WP141 `kern_exec.c` + `exec-stand-in=/private/apfs_noop` baseline, RAM-backed Data-volume preparation (`dslocal` node templates, `/private/etc`, launchd state directories), and a controlled bridge stage before `WindowServer` exec. Boot arguments keep `smp=1` and never use `cpus=1` or `cs_enforcement_disable`.
3. **G1 `fix2` — OpenDirectory `installer_mode` union-bindfs bridge** ([patch](patches/xnu/g1-fix1-to-fix2-od-installer-mode.patch), [generator](scripts/bringup/_g1_apply_fix2_patch.py)):
   - Root cause of the `fix1` reset at `el ≈ 46 s`: `opendirectoryd` opened `/Local/Default`, then failed stage 7 `/Search` and called `_od_panic("Failed to open /Search")` → `_reboot_np(0xc00)` (a real kernel panic/reset).
   - `fix2` created `/private/etc/rc.cdrom` and `/private/opd_sys_inst/Installation` on the writable RAM Data volume and `MNT_UNION` bindfs-mounted `/private/opd_sys_inst` onto `/System` (`opd_desktop_bindfs_mount`) before OD configuration load. Because union lookups fall back to the lower `/System` on `ENOENT`, `/System/Library` remains fully visible while `/System/Installation` resolves.
   - Unmodified Apple `opendirectoryd` then natively enters `_od_installer_mode` and survives in its main run loop — **no Apple binary code pages modified and no kernel panic suppression**.

**Two-run acceptance evidence** (image `boot-p0-g1-fix2.img`, SHA-256 `4f72016842a6470769b4c67dd141de9b35be3fd2802e801ba1f1ec4c1d1bb58a`; raw summaries in [`evidence/`](evidence/)):

| Metric | `sec158_g1_fix2` | `sec159_g1_fix2` |
|---|---|---|
| Distinct CPUs online | 8/8 (all `aff0`–`aff7`, incl. C5) | 8/8 |
| Per-core `max_irq_ms` / `max_cs_ms` | **0 / 0** on all 8 cores | **0 / 0** on all 8 cores |
| IRQ/CS stalls > 0.5 s | **0 episodes** on all cores | **0 episodes** on all cores |
| `launchd` last alive | `119505 ms` (pid 1) | `119860 ms` (pid 1) |
| `WindowServer` exec & alive | pid 169, `last_alive_el=119505 ms`, `miss_after_seen_ticks=0` | pid 168, `last_alive_el=119860 ms`, `miss_after_seen_ticks=0` |
| Window end & log integrity | `WP72 LAUNCHD window end el=120s`, checksum OK | `WP72 LAUNCHD window end el=120s`, checksum OK |
| Post-run state | ColorOS `_a`, `uid=0`, `boot_completed=1` (`ok=true`) | ColorOS `_a`, `uid=0`, `boot_completed=1` (`ok=true`) |

Supporting drivers linked into the tested kernel image:
- **`MtkUfs`** (custom MediaTek UFS storage driver, direct raw UFS log pages for S60/S61/panic page 62).
- **`OpdGopDisplay`** (`libOpdGopDisplay.a` force-loaded; native legacy framebuffer ABI hooks present in kernel symbol table; GOP screen switch intentionally disabled before G3).
- **`Mali-G615` probe/bring-up module**: `_opd_mali_probe_entry` and `_opd_mali_bringup_sync` are linked into the kernel image (idle by default unless `-opd_mali_probe` is passed). L0 GPUEB power + LPAE AS0 + CSF `GLB_PING` code compiles cleanly and passes offline parser tests; L2 (CSG ring / buffer mapping / command stream) and L3 (CS job) modules and ring-buffer fix variants compile cleanly. **Full Metal acceleration is not operational yet**, which is why G2 targets SkyLight software composition.
- **Safe one-shot testing**: exact `misc` `BCAB` slot-block handling (`_b` `tries_remaining=1`, `0x1F`) guarantees a single `_b` attempt and automatic return to ColorOS `_a` without multi-retry loops.

### 4. Current blocker chain (as of sec260 / swcomp98)

All three G2 hard criteria are **not yet met**. The causal chain is now understood down to specific instructions and structure offsets:

```text
G1 fix2 left /etc/rc.cdrom + /System/Installation markers on disk/mounts
  → OD's native lstat saw both → gBaseSystem (installer mode) = 1
  → OD skipped _odcache_module_load (stage 9) and never registered libinfo   [sec253 proven]

G2 VFS lstat guard (fstatat_internal returns ENOENT to OD for rc.cdrom markers)
  → OD now gets gBaseSystem = 0 and takes the NORMAL startup branch
  → stage 6: opens /Local/Default successfully
  → stage 7: opens /Search → returns NULL in < 1 s (subsecond!)
  → __open_node_or_panic calls _od_panic("Failed to open /Search") → reboot(0xc00)
  → [diagnostic-only] kernel RB_PANIC guard returns EPERM to OD
  → OD exits via brk #0x1 (status 0x5) and launchd restarts it every ~10 s (ThrottleInterval)
  → OD loops in crash/restart and NEVER reaches stage 9 _odcache_module_load
  → libinfo never activates; launchd's libinfo service port backs up (mc ≈ 32)
  → WindowServer / cfprefsd / powerd block on libinfo-dependent Mach RPC
  → WindowServer never reaches SkyLight WaitMetal, so M2 patch cannot run and swap counters stay 0
```

**Key corrections to earlier assumptions (all proven on-device):**
- The ~180 s early resets were **OD's own `_od_panic` panic records (`OPDPEV02` in UFS page 62)**, not an external watchdog.
- `/Search` failure is **not** a 10 s `dispatch_group_wait` timeout. Precise timestamps show stage 6 → `/Search` failure takes **well under 1 second**. The ~10 s gaps are launchd's default restart throttling of a rapidly exiting daemon.
- `log show` is unusable in this bridge environment (always exits with status 65 / `0x4100`).

**Why `/Search` returns NULL — ranked hypotheses:**
1. **`is_online` returns 0 (Exit B — top suspect)**: `find_and_retain("/Search")` finds the config, but `_odnodeconfig_is_online` (`0x10003faf4`, called at `0x10002fe78`) returns 0 and `0x10002fe7c cbz w0, 0x1000300ec` exits immediately with NULL. Online requires `(ldar [config+0x150] & 5) == 4`. This points to `/Search` statecheck or module dependency (`requiredNodes` / `search.bundle` state) failing or settling non-online.
2. **`find_and_retain` returns NULL (Exit A — hypothesis ②)**: `/Search` is never registered as a valid top-level config in the default session's RB tree during config folder scanning, even though `/System/Library/OpenDirectory/Configurations/Search.plist` exists on disk. `find_and_retain` fails via `0x10002ffd4` → `x25 = 0` with no timeout.
3. **Lower probability (hypothesis ③)**: failure after `is_online` inside barrier/nodeopen/group-wait logic (inconsistent with subsecond failure because `connection setup timeout` defaults to 10 s).

**Next planned step (read-only probe D89, prepared offline):**
- Walk the OD default session RB tree from the kernel via `opd_m2_read_user` (`copyinmap` — never executes OD user code and never panics on unmapped user addresses).
- Offline-verified layout: default session pointer slot `OD_base + 0x94078` (unslid VA `0x100094078`); session tree at `S + 0x88`; `_rb_tree` `tree+0` root link, `tree+8` info, `info+0x10` link-to-config offset `koff`; left/right child links at `node_link+0` / `node_link+8`; `config = node_link - koff`.
- `ODNodeConfig` fields: name `CFStringRef` at `+0x48`, state flags u32 at `+0x150` (`(flags & 5) == 4` = online), adjacent flags at `+0x154` (bit 0 skipped by `copy_nodenames`).
- Probe improvements over D88: cache OD pid and use one `proc_find(cached_pid)` per poll (D88's 900 `proc_find` calls per sample limited it to ~11 samples in 120 s), poll `startup_stage` at ~20 ms once OD is found, walk configs when `stg >= 5`, and take `ts.fp` frame backtraces during `stg == 6/7`.
- **Important boundary**: the OD `RB_PANIC` interception and VFS `lstat` guard are **diagnostic scaffolding only**. Before G2 acceptance we must fix `/Search` natively and regress back to a clean image without relying on panic interception.

Full reverse-engineering addresses, evidence, and constraints are in [`docs/DEVELOPMENT_STATUS.md`](docs/DEVELOPMENT_STATUS.md).

### 5. Repository layout and how to build

```text
README.md                         # English + Chinese overview and current blockers
docs/
  DEVELOPMENT_STATUS.md           # Deep technical report (English part I, Chinese part II)
  ROADMAP.md                      # English gate roadmap summary
  ROADMAP_MASTER.zh-CN.md         # Original gated roadmap (Chinese)
  handoffs/                       # Latest engineering handoff log (sec255–sec260)
device/                           # UniXNU format-2 device package (board.toml, DTS, UFS/Touch sources, patches)
soc-mt6897/                       # MT6897 SoC common package (dts, config, XNU patches)
uefi/                             # Custom UEFI platform and MT6897Pkg files (requires Mu-Silicium submodules)
drivers/                          # ArmCpu, Mali-G615 (core/L2/L3), GopDisplay, SwiftShaderPrep, Display probe
patches/                          # Unified XNU G1 fix2 diffs + G2 diagnostic guard generator
scripts/                          # Bring-up patchers, build/syntax gates, one-shot runner and metric parser
evidence/                         # G1 two-run acceptance JSONs, parsed OPDG1M01 metrics, SHA metadata
```

**Build prerequisites:**
- Linux x86_64 build container (`opd2405-build` locally via Docker) with `clang-24` targeting `arm64e-apple-ios27.0`, `llvm-objdump`, `llvm-nm`, `ld64.lld`, and a pinned UniXNU checkout (`UniXNU/UniXNU`) plus a legally obtained macOS 27.3 (26C5035r) IPSW.
- Place `device/` at `/work/unixnu-opd2405` (or adjust the `kits/opd2405` symlink to `device/package`), `soc-mt6897/` as the MT6897 feed, and `drivers/GopDisplay/` at `/work/drivers/GopDisplay`.
- Run the syntax gates in `scripts/build/` before launching a container build; image build scripts enforce SHA-256 locks on `pcb.c` and `libArmCpu.a` and refuse to overwrite historical verified image hashes.
- Host test scripts expect environment variables `OPD_WORKSPACE` (local workspace containing `tools/platform-tools` and `tools/unixnu_shell.py`) and `OPD_SERIAL` (your own device's serial number). Only `boot_b` is ever flashed.

**Legal / compliance:** This repository intentionally contains **no Apple binaries, no extracted Apple shared-cache disassemblies, no compiled boot images, and no proprietary GPU firmware blob**. `mali_csffw_blob.h` is generated locally from firmware extracted from your own device with `drivers/MaliG615/tools/convert_firmware.py`.

### 6. Hard engineering constraints for contributors

- Never pass `cpus=1` (or any reduced-core argument) or `cs_enforcement_disable`; keep `smp=1` and multi-core parity.
- Never modify Apple binary code pages, disable AMFI globally, forge RPC replies/timeouts, or hand-edit `ipc_kmsg`/`ipc_port` linked lists or move `w00t` port rights across queues (already proven to crash OD).
- Only flash `boot_b`; never `dd` a full `userdata` image or wipe `/data`; do not modify `libShengUfs.a`, `MtkUfsDriver.cpp`, `pcb.c`, or `libArmCpu.a` outside an explicit approved change.
- Do not fake UI frames or switch GOP to an early test screen before G2 passes. Keep `launchd` and `WindowServer` alive.

---

## 中文说明（第二语言）

### 1. 项目目标与硬件平台

本项目通过 [UniXNU](https://github.com/UniXNU/UniXNU) 将 **macOS 27.3（26C5035r，arm64e，XNU 12377.121.6）** 原生移植到 **OPPO Pad 3（OPD2405）** 平板，运行在联发科天玑 8350（MT6897）平台上，底层由 `xun` hypervisor 接管 EL2（GIC 与 SMC 陷入模拟）。设备采用 A/B 双槽位：实验系统刷在 `_b` 槽（`boot_b`），原厂 ColorOS 保留在 `_a` 槽作为安全回退。

最终目标是**内屏显示真正的 macOS WindowServer 桌面并实现触控可用**——拒绝内核自绘假桌面、拒绝 `cpus=1` 单核绕过、拒绝全局关闭 AMFI/代码签名。

> **口径澄清**：“8 核驱动 / 8 核稳定”指的是 **CPU 8 核 SMP**（1×A715 3.35GHz + 3×A715 3.20GHz + 4×A510 2.20GHz，MPIDR `0x81000000`–`0x81000700`）；GPU 是 Mali-**G615 MC6**（6 个 GPU 核），属于另一条 GPU 驱动线。

### 2. 门禁进度（G0–G5）

| 门禁 | 目标 | 当前状态 |
|---|---|---|
| G0 | 精确回滚 WP141 干净基线、可信观测、安全回 ColorOS `_a` | **已通过** |
| G1 / M1 | **8 核全在线**（`smp=1`、无 `cpus=` 限制）、零掉核、`launchd` 与 `WindowServer` 存活满 120s 窗口、自动回 ColorOS `_a` | **已通过（连续 2 轮验收）** |
| G2 / M2 | WindowServer 越过早期 IPC，M2 `WaitMetal` 补丁在 `g_m2_diag` 中确认执行，帧/swap 计数单调上升 | **进行中——当前卡点所在** |
| G3 | 内屏 GOP 显示真实 WindowServer 帧缓冲（G2 未过绝不强开 GOP 切屏） | 未开始 |
| G4 | NT36532 触控进入 HID/WindowServer 并驱动真桌面 | 未开始 |
| G5 | 固化启动与长测（外围功能须 G3+G4 后再立项） | 未开始 |

### 3. 已完成的 8 核驱动与多核贡献

1. **ArmCpu 中断/IPI 修复**（`drivers/ArmCpu/ArmCpu.cpp`、`scripts/bringup/_patch_m1_ipifix.py`）：
   - `OPD_ICPENDR_M1_FIX`：收到 SPI IPI 后先写 GICD `ICPENDR` 清掉软件 pending 锁存（带 `dsb sy; isb`）再调 `ipi_handler()`，消除 `xun` GIC 模拟下陈旧 IPI 反复触发；
   - IRQ 排空循环上限 **64** 次/轮，且放在 **EOIR 之后**（绝不漏 EOI），防止中断排空饿死调度；
   - IPI 目标核编号统一改用 `ml_get_cpu_number(peer->signalTarget())`，与 `IROUTER` 路由配置一致；
   - 定时器中断回调瘦身：先本地重排 `timer_call`，中断上下文内**零 UFS I/O、零栈扫描**，监控线程恢复 `IOSleep(500)`。
2. **多核 exec 与 launchd 拉起基线**：WP141 `kern_exec.c` + `exec-stand-in=/private/apfs_noop`，启动前准备 RAM 数据盘 `dslocal` 模板、`/private/etc` 和 launchd 状态目录；`smp=1` 多核全程在线。
3. **G1 `fix2`（原生 `_od_installer_mode` 联合挂载方案）**：
   - `fix1` 在 `el≈46s` 复位的原因：OD 打开 `/Local/Default` 后在 stage 7 打开 `/Search` 失败，走 `_od_panic` → `_reboot_np(0xc00)` 真内核 panic。
   - `fix2` 在可写 RAM Data 盘生成 `/private/etc/rc.cdrom` 与 `/private/opd_sys_inst/Installation`，在 OD 加载配置前用 `MNT_UNION` 把 `/private/opd_sys_inst` 联合 bindfs 挂到 `/System`。`ENOENT` 会自动回退下层 `/System`，因此 `/System/Library` 完整可见。
   - 效果：未改一个 Apple 二进制字节，OD 原生置 `_od_installer_mode=1`、跳过 `/Search` 与看门狗，正常进入主循环存活。
4. **两轮正式验收实测数据**（镜像 SHA-256 `4f720168…`）：
   - 两轮 8/8 核全部在线（含此前掉队的 C5 `0x81000500`），每核 `max_irq_ms=0`、`max_cs_ms=0`，>0.5s 停滞次数全 0；
   - `launchd` pid 1 全程存活，`WindowServer` 均被 exec（pid 169 / 168）并存活到窗口末尾（119.505s / 119.860s）；
   - 两轮均打印 `WP72 LAUNCHD window end el=120s`、日志校验和通过，并自动回到 ColorOS `_a`（`uid=0`、`boot_completed=1`）。
   - **诚实边界**：G1 的 `WindowServer` 存活指进程仍在且未退出，**不等于桌面已经初始化完成或上屏**（其主线程当时仍阻塞在 Mach IPC 上）。
5. **其它已链入内核的驱动与安全兜底**：
   - `MtkUfs` UFS 存储驱动（支撑 UFS 直写日志页 S60/S61/page 62）；`OpdGopDisplay`（`libOpdGopDisplay.a` 强链，符号在内核表内，GOP 切屏留到 G3）；Mali-G615 探针入口 `_opd_mali_probe_entry` / `_opd_mali_bringup_sync` 已链入内核（默认不带 `-opd_mali_probe` 时保持 idle；L0/L1 编译与离线解析测试通过，L2/L3 及 `ring_fix` 源码编译通过；**Metal 加速尚未打通**，所以 G2 走软件合成绕过 Metal）。
   - `misc` `BCAB` 槽位块精确写入 `_b` `tries=1`（`0x1F`），保证只试启动一次 `_b` 后必回 `_a`，避免连着重试 7 次。

### 4. 当前卡点（截至 sec260 / swcomp98）：`libinfo` 未注册 ← OD `/Search` 亚秒级快速失败

因果链已经实锤到指令地址和字段偏移：

1. **G1 `fix2` 的历史副作用**：留在文件系统里的 `/etc/rc.cdrom` + `/System/Installation` 标记让 OD 原生判断 `gBaseSystem=1`（安装盘模式），从而跳过 stage 9 `_odcache_module_load` 和 `libinfo` 注册（sec253 D80 纯读实证：stage=13、`gBaseSystem=1`、`SystemCache` bundle 指针已就绪）。
2. **G2 VFS `lstat` 守卫（`swcomp92` 起）**：在内核 `fstatat_internal` 中仅对 `opendirectoryd` 的 `UIO_USERSPACE` `lstat` 把这 3 个标记路径返回 `ENOENT`。效果立竿见影：`gBaseSystem=0`，OD 走正常分支，stage 6 `/Local/Default` 成功打开。
3. **新暴露的卡点：stage 7 `/Search` 亚秒级失败**：
   - `__open_node_or_panic` 调 `_odnode_open_name_with_options` → `_odpidinfo_copy_node_internal` 返回 NULL，随后调 `_od_panic("Failed to open /Search")` → `_reboot_np(0xc00)`。
   - 推翻两个旧误判：① 早先 ~180s 提前复位**不是外部看门狗**，而是 OD panic 写 UFS page 62（`OPDPEV02`）后复位；② `/Search` **不是 10 秒 `dispatch_group_wait` 超时**——sec260 精确时序证明从 stage 6 到 `/Search` 失败只用了**不到 1 秒**，之后约 10s 的间隔是 launchd 对秒退 daemon 的默认重启节流（`ThrottleInterval≈10s`）。
4. **诊断期 `RB_PANIC` 护航（非最终修复）**：在 `kern_xxx.c` 对 `opendirectoryd` 的 `reboot(RB_PANIC)` 返回 `EPERM`，阻止内核 panic。OD 随后执行 `brk #0x1` 以普通异常退出，由 launchd 隔 ~10s 重启一次；整机在 0 data abort、0 内核 panic 下跑满 120s 并干净回 ColorOS `_a`。
5. **下游连锁阻塞**：OD 反复重启且永远走不到 stage 9 `_odcache_module_load` → `libinfo` 不激活（launchd 的 `com.apple.system.opendirectoryd.libinfo` 端口消息积压 `mc≈32`）→ `WindowServer`/`cfprefsd`/`powerd` 卡在等 `libinfo` 的 Mach RPC 上 → WindowServer 到不了 SkyLight `WaitMetal`，M2 补丁和帧计数无法推进，G2 三项硬标准均未达成。

**`/Search` 返回 NULL 的假设排序：**
- **最可能①（出口 B：`is_online` 返回 0）**：`find_and_retain` 已找到 `/Search` 的 config，但 `_odnodeconfig_is_online`（`0x10003faf4`）返回 0，`0x10002fe7c cbz w0, 0x1000300ec` 立即返回 NULL。online 判据为 `(ldar [config+0x150] & 5) == 4`。怀疑 statecheck 失败或 `Search` 模块 `requiredNodes`/`odm_initialize` 依赖未就绪。
- **最可能②（出口 A：`find_and_retain` 返回 NULL）**：`Search.plist` 虽在 `/System/Library/OpenDirectory/Configurations/` 下存在，但扫描注册时未作为有效顶层 config 进入默认 session 的 RB 树；`find_and_retain` 在 `0x10003009c` 置 `x25=0` 无超时直接返回 NULL。
- **较低概率③**：`is_online` 通过后在 barrier_sync / nodeopen 复用或 connection group 等待分支失败（默认 `connection setup timeout` 为 10s，与亚秒失败不太吻合）。

**下一步 D89 方案（纯只读直读 OD 用户态内存，离线布局已全部核准）：**
- 默认 session 单例指针槽：`OD_base + 0x94078`（未滑移 VA `0x100094078`）；session 的 config RB 树在 `S + 0x88`。
- 已从 `libsystem_c` 的 `_rb_tree_iterate`（共享缓存 `0x18061b868`）等函数反汇编核准 RB 树结构：`tree+0` 根节点 link 指针，`tree+8` info 指针，`info+0x10` 为 link 到 config 的偏移 `koff`；子节点指针在 `node_link+0`（左）与 `node_link+8`（右），`config = node_link - koff`。
- `ODNodeConfig` 字段：`+0x48` 名称 CFStringRef；`+0x150` flags（online：`(flags&5)==4`）；`+0x154` 相邻 flags（`copy_nodenames` 跳过 bit0=1 的 config）。
- 采样优化：找到 OD 后缓存 pid，每次只调一次 `proc_find(cached_pid)`（D88 每次 900 次 `proc_find` 导致 120s 只采到 11 个有效样本），20ms 高频轮询 `startup_stage`，`stg>=5` 时遍历 config 树打印 `/Search` 与 `/Local` 的 flags，并在 `stg=6/7` 用 `ts.fp` 做安全帧回溯抓 `_odpidinfo_copy_node_internal` 调用点。
- **最终验收红线**：`RB_PANIC` 拦截和 VFS `lstat` 守卫只是诊断脚手架；G2 验收前必须原生修好 `/Search` 并回退到不依赖这些拦截的干净镜像，再连续跑 2 轮验收。

详细技术细节见 [`docs/DEVELOPMENT_STATUS.md`](docs/DEVELOPMENT_STATUS.md) 的中文部分，完整原始路线图见 [`docs/ROADMAP_MASTER.zh-CN.md`](docs/ROADMAP_MASTER.zh-CN.md)。
