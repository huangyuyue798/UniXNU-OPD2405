# Detailed Technical Status, 8-Core Contribution, GPU Verification, and G2 Blocker Analysis

[![Language: English](https://img.shields.io/badge/Language-English-blue)](DEVELOPMENT_STATUS.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](DEVELOPMENT_STATUS.zh-CN.md)

**Language / 语言：** [English](DEVELOPMENT_STATUS.md) | **[简体中文](DEVELOPMENT_STATUS.zh-CN.md)**

> Snapshot date: **2026-12-29** (after `sec260` / `swcomp98`).
> **Ultimate goal update**: The project's end goal is **complete, polished drivers for ALL hardware peripherals on OPD2405 under macOS 27.3** — **not** merely lighting the screen (G3) or enabling touch (G4). See Section 7 and [`PERIPHERAL_ROADMAP.md`](PERIPHERAL_ROADMAP.md).
> **GPU status update**: Kernel CSF bring-up stages **L0, L1, L2 and L3 have all passed on real hardware** (`L2=300`, `L3 r=300 ok=256 fl=0`); see Section 6. Only user-space Metal hardware acceleration remains unfinished on the GPU track.



## 1. System architecture and build/test environment

- **Boot chain**: Device boots slot `_b` via bootloader slot metadata in the `misc` partition (`BCAB` block at sector 0 offset `0x800`). UniXNU's UEFI/payload chain launches `kernel.macho` inside the `xun` hypervisor (EL2). Slot `_a` retains ColorOS (Android 16) with root adb for recovery and diagnostics.
- **Kernel**: macOS 27.3 (`26C5035r`) arm64e XNU (`12377.121.6`) built from UniXNU's pinned XNU tree, plus native kernel extensions compiled and force-linked into the kernel Mach-O (no external kext loading required for `MtkUfs` or `OpdGopDisplay`).
- **Local workspace layout** (sanitized paths used here):
  - Windows host workspace `<LOCAL_WORKSPACE>` maps 1:1 to container `/work` of Docker container `opd2405-build` (`<LOCAL_WORKSPACE>/tools` ↔ `/work/tools`).
  - Kernel source tree inside the container:
    `/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work`
  - Clean source backups directory (`BK` = `/work/tools/g1_wp141_clean_backup`):
    - `kern_exec.c.swcomp66`: clean historical baseline for G2 `kern_exec.c` patches (it intentionally includes older diagnostic hooks such as `opd_d57_probe` `iter==85/125` and `OPD_TH` sampling — keep those intact).
    - `vfs_syscalls.c.unixnu_orig`: original VFS syscall file.
    - `kern_xxx.c.orig`: original `kern_xxx.c` (contains upstream PID1 `RB_PANIC` guard, not OD guard).
    - `mach_msg.c.orig`, `kern_event.c.d31_orig`: clean IPC/event files restored at the start of every G2 patch round.
  - **Golden G1 image**: `boot-p0-g1-fix2.img` (40,878,080 bytes, SHA-256 `4f72016842a6470769b4c67dd141de9b35be3fd2802e801ba1f1ec4c1d1bb58a`) — keep untouched as rollback reference.

### Build pipeline discipline (hard-won lessons)

1. Every patch script **rebuilds from `BK` clean baselines**, never stacks patches on top of the previous round's modified source files.
2. Run Python syntax gates (`scripts/build/_run_syn96.py` which runs `clang -fsyntax-only` on `kern_exec.c`, `kern_xxx.c`, and `vfs_syscalls.c` using compile_commands JSON entries) and confirm exit code 0 **before** launching a detached container build (`docker exec -d ...`).
3. Build scripts assert:
   - `pcb.c` SHA-256 = `5c9a10ebb00c8efff041f18a33ff1263cf708ece0e4ecf4f9c3c7f88b35a04aa`
   - `libArmCpu.a` SHA-256 prefix = `741f4b028e592ec2`
   - `boot args` consistency with `patch_unixnu_toml.py` (`smp=1`, `opd-ws-swcomp=1` during G2), and that the new image's SHA differs from all historical `old_shas`.
4. If Docker Desktop restarts on Windows, check container clock skew vs build `.o` mtimes — a slow container clock previously caused `make` to sleep waiting for future timestamps (cleanup script removed future mtimes and stale `kern_exec.o`).
5. PowerShell 7 rules: chain multi-step commands with `&&` (not `;`), never redirect `/work/...` from PowerShell itself, and never background a compound `A && B &` inside `sh -c` while chaining further outer commands.

## 2. Completed 8-core contribution (Milestone M1 / Gate G1)

### 2.1 Why earlier SMP attempts failed ("7 healthy cores + 1 random silent core")

On baseline WP141 (`sec141`, `sec136`–`sec144`), six snapshots showed the same pattern with a **different** core stalling first (`c2, c7, c1, c5, c1, c7`): e.g. C5 (`aff1=5`, `mpidr=0x81000500`) stopped taking PPI27 timer IRQs and context switches **~7.004 s** before the other seven cores froze. Because the stalled core index varied per run, the root cause was interrupt/IPI race and timer delivery under `xun`, not a physically bad CPU core.

The ~7.0 s synchronized halt of the remaining 7 cores was traced in `pcb.c` to `opd_panic_auto_reset`: it masks all interrupts (`msr daifset, #0xf`), draws a progress bar, busy-waits 7 × 1 s (`pstart=6` when flags bit 2 is set), then calls `smc #0` with `0x84000009` (PSCI `SYSTEM_RESET`) which `xun` traps at EL2. This also explained why `cpus=1` single-core mode could never reset itself reliably (its reset relied on a normal `IOSleep` kernel thread surviving on the single stuck CPU, plus PSCI `smc` being trapped by `xun`). That led to the **hard rule: 8-core SMP only, never `cpus=1`**.

### 2.2 ArmCpu GIC / IPI fixes (`m1_ipifix`)

Applied by `scripts/bringup/_patch_m1_ipifix.py` into `drivers/ArmCpu/ArmCpu.cpp`:

1. **Clear software-pended SPI IPI in GICD `ICPENDR` before dispatch**:
   ```cpp
   const uint32_t spiid = static_cast<uint32_t>(id & 0xffffff);
   write32(gDist, 0x280 + (spiid / 32) * 4, 1U << (spiid % 32));
   __asm__ volatile("dsb sy\n\tisb" ::: "memory");
   ```
   This prevents a latched `ISPENDR` bit from re-delivering or blocking IPIs after handler return under `xun` GICD emulation.
2. **Bounded IRQ drain loop after EOIR**: cap at 64 IRQs per interrupt entry (`if (drained >= 64) { armcpu_irq_phase = 0; break; }`), placed **after** `msr icc_eoir1_el1, id` so EOI is never skipped.
3. **Target CPU ID consistency with `IROUTER`**: `spiIpiSend` now maps `peer->signalTarget()` through `ml_get_cpu_number(...)` (with bounds check fallback to `logicalId & 7`) so SPI IPI routing matches IROUTER affinity configuration, and logs `OPD_IPI_MAP` once at configuration time.
4. **Timer callback hygiene**: `opd_sec60_tcall_cb` re-arms the timer on its local queue (`timer_call_enter(..., 0x40U)`) first and only increments an atomic counter — no UFS writes or stack walking in IRQ context.

### 2.3 G1 `fix2`: native OpenDirectory installer mode via `MNT_UNION` bindfs

Even after IRQ/exec stabilization (`fix1`), `opendirectoryd` deterministically triggered a machine reset around `el ≈ 46 s`. Disassembly and on-device tracing proved:

- In `_main`, OD checks `lstat("/etc/rc.cdrom")` and `lstat("/System/Installation")` at unslid OD VA `0x1000476a8`–`0x1000476dc`. If both succeed it writes `1` to global `_od_installer_mode` / `gBaseSystem` (`0x10009417c`).
- In `_daemon_startup` (`0x10004807c`), `gBaseSystem != 0` skips `_od_search` and its `__open_node_or_panic` failure path, skips `__od_watchdog_register`, and skips kauth/libinfo event registration.

`fix2` (patches in `patches/xnu/`, generator in `scripts/bringup/_g1_apply_fix2_patch.py`) implemented this **using OD's own native logic and filesystem semantics**:

1. On the RAM-backed writable Data volume (`/private`), seed `dslocal` templates, create `/private/etc/rc.cdrom` and directory `/private/opd_sys_inst/Installation` (commands run in the early bridge script stage `p2_disk`).
2. In `opd_gui_launcher_prep_now` (executed synchronously before WindowServer spawns and before OD loads its config), call:
   `opd_desktop_bindfs_mount(p, scratch, "/private/opd_sys_inst", "/System", MNT_UNION)` and log `sys_bind_rc` (`sys_bind_rc=0` confirmed).
3. Because bindfs supports `MNT_UNION` (`lookup_traverse_union` in `vfs_lookup.c` traverses the lower mount on `ENOENT`), `/System/Installation` resolves to the upper mount while `/System/Library` continues resolving from the original lower `/System` mount.

Result: OD natively set `gBaseSystem = 1` and entered its main dispatch loop (`_dispatch_main` at `_main+...`) without panicking or being watchdog-rebooted. `pcb.c` and `libArmCpu.a` were not modified during `fix1`/`fix2`.

### 2.4 Formal acceptance data (`OPDG1M01` block)

Metrics come from the `OPDG1M01` 512-byte block at `S60 + 1536` (page 60 of the 262,144-byte `OPDLOG01` tail pull from `boot_b`). Per-core entries are indexed by MPIDR affinity (`mpidr` list at `w[7..14]`). Reference parser: `scripts/testing/_g1_parse_fix1.py`.

| Metric | `sec158_g1_fix2` | `sec159_g1_fix2` |
|---|---|---|
| Window elapsed (`w[5]/1000`) | `119.505 s` | `119.860 s` |
| Distinct `aff0..aff7` MPIDRs | `0x81000000` … `0x81000700` (8/8) | `0x81000000` … `0x81000700` (8/8) |
| `max_irq_ms` (`w[15..22]`) | `0` on every core | `0` on every core |
| `max_cs_ms` (`w[31..38]`) | `0` on every core | `0` on every core |
| `irq_ep` / `cs_ep` > 0.5 s | `0` / `0` on every core | `0` / `0` on every core |
| `launchd` (`w[55..58]`) | first `24654 ms`, last alive `119505 ms`, pid 1 | first `25149 ms`, last alive `119860 ms`, pid 1 |
| `WindowServer` (`w[59..63]`) | first `35973 ms`, pid 169, last alive `119505 ms`, `miss=0` | first `36389 ms`, pid 168, last alive `119860 ms`, `miss=0` |
| `max_mon_gap_ms` (`w[6]`) | 557 ms (monitor thread wakeup gap; per-core IRQ/CS gaps are 0) | 544 ms |
| Host `.done.json` | `rc=0`, `wall_s=253.05`, `ok=true`, `post_state: _a, uid=0, boot_completed=1` | `rc=0`, `wall_s=255.69`, `ok=true`, `post_state: _a, uid=0, boot_completed=1` |

### 2.5 One-shot slot rollback safety

The on-disk `misc` partition sector 0 holds the BCB (`[0:2048]`, never touched) and at `0x800` the 32-byte `BCAB` block:
- `bc[0:4]`: `"_a\0\0"` or `"_b\0\0"` (bootloader's actual active slot selector).
- `bc[4:8]`: `"BCAB"`, `bc[8]=1`, `bc[9]=2`.
- `bc[12:14]` / `bc[14:16]`: LE16 slot metadata (`bit[3:0]` priority, `bit[6:4]` `tries_remaining`, `bit[7]` `successful_boot`).
- `bc[28:32]`: LE32 `crc32(bc[:28])`.

Stock kernel `opd_bootslot_switch_to_a()` wrote `_b` tries=7 (`0x7e`), causing up to 7 retries if `_b` hung before its slot switch code. Setting `_b` metadata to **`0x1F`** (`priority=15, tries=1, success=0`) guarantees the bootloader boots `_b` at most once and then falls back to `_a`. The recommended host runner (`scripts/testing/_run_dd_once.py` + `unixnu_shell.py`) writes `boot_b` via root `dd` in ColorOS `_a`, verifies partition SHA-256 by readback, writes the `cmd slot` block and `tries=1` `BCAB`, and performs a normal `adb reboot` (no fastbootd hop, clean BCB command area).

---

## 3. G2 work and the current blocker chain (sec206 → sec260)

### 3.1 What worked in M2 (`WindowServer` software composition mechanism)

- SkyLight's `WaitMetal` entry point was offline-verified in the dyld shared cache (`SystemOS.raw.dmg` subcache `.01` `__TEXT` at `0x180400000`). Note: subcache `__TEXT` mapping size (`0x7c68000`) is smaller than its uncompressed file size (`0x7ca8000`, due to trailing `__LINKEDIT`) — never use file size as `vm_map` region size when computing slides.
- In early G2 iterations (`swcomp3`/`swcomp4`), the `WaitMetal` entry patch (`mov w0, #0; b 0x182836bd8`) and software-composition flag `fb0=1` were **successfully written on real hardware and verified by readback** without regressing G1 metrics (all 8 cores stayed at `max_irq_ms=max_cs_ms=0`).

### 3.2 How the blocker moved from generic IPC backlog to OD `/Search`

1. **sec163–sec206 phase**: `WindowServer` had only 1 thread in early traces, blocked in Mach IPC (`_ipc_mqueue_send_locked` / `_ipc_mqueue_receive_continue` waiting for a reply on its SRP) before reaching SkyLight chooser/`WaitMetal`. launchd service ports (`IOT_SERVICE_PORT`) held backlogs of 68-byte XPC `'w00t'` (`0x77303074`) pipe handshakes with `MOVE_RECEIVE`/`MOVE_SEND` descriptors. Some ports remained `IN_TRANSIT(5)` with `sls=0` and `wql=0`; ~54 single-threaded `xpcproxy` processes sat in `_mach_msg2_trap` check-in. Meanwhile launchd's own 6 threads were mostly idle/healthy (workq `wq_fulfilled` increasing).
2. **sec250 / sec253 (`D77` / `D80`)**:
   - Disproved the theory that OD's main thread was stuck in `_daemon_startup` waiting on `powerd`. `_daemon_startup` (`0x100047c74`) is called synchronously by `_main` at `0x1000479a0` and **had already returned** (`_dispatch_main` called at `0x100047a90`). The thread stuck in `IOPMConnectionCreate` (`_io_pm_connection_create` MIG) was an asynchronous `power_queue` block (`____power_queue_block_invoke_2` at `0x100026130`), not OD's main thread.
   - Proved OD was in **base-system (installer) mode**: `gBaseSystem = 1`, `startup_stage = 13` (jumped straight from `0x1000481e8` to stage 10 instead of running stage 8 `_augmentation_initialize` and stage 9 `_odcache_module_load`). `vnode_lookup` showed `/etc/rc.cdrom` really existed as `VREG` on the `/private` mount and `/System/Installation` as `VDIR` on the `/System` mount — i.e., **G1 `fix2`'s own marker files** caused OD to skip `libinfo`. `SystemCache` bundle/module pointers (`0x100094190` and `[cache_mod+0x78]`) were already non-NULL and resolved function pointers were present, meaning skipping happened before `_odcache_module_load` could register `libinfo`.
3. **VFS `lstat` guard (`swcomp92`+)**:
   - In `fstatat_internal` (`bsd/vfs/vfs_syscalls.c`), before `int needsrealdev = 0;`, when `segflg == UIO_USERSPACE` and `cproc->p_comm == "opendirectoryd"`, copy the user path and return `ENOENT` (printing `OPD_BSHIDE`) for `/etc/rc.cdrom`, `/System/Installation`, or `/private/etc/rc.cdrom`.
   - Verified from `sec255` onward: guard fires once on `/etc/rc.cdrom`, OD sets `gBaseSystem=0` (`OD_base+0x9417c`), takes normal branch `0x1000480f0`, and stage 6 `/Local/Default` opens successfully at `0x100048020`.
4. **Stage 7 `/Search` panic and diagnostic shield (`swcomp95`–`swcomp98`, `sec257`–`sec260`)**:
   - At `0x100048160`, OD sets `startup_stage = 7` (`OD_base+0x93f00`) and calls `__open_node_or_panic` at `0x100048170` for `/Search` (CFString pointer loaded from `[0x10007e7d8]`). On failure it hits `_od_panic` and never reaches stage 8 (`0x1000481d4`).
   - `_od_panic` (`0x10005f0d0`) calls `_reboot_np(0xc00, msg)` then `brk #0x1` (`0xc00 = RB_QUICK | RB_PANIC`). Page 62 (`OPDPEV02`) persistent panic records proved the earlier ~180 s resets were caused by this exact OD panic (`MSG=[Failed to open /Search]`), **not** an external hardware watchdog.
   - Adding an OD-specific `RB_PANIC` guard in `reboot()` (`bsd/kern/kern_xxx.c`, when `g_opd_cmd_flags & 4U` and `p->p_comm == "opendirectoryd"`, print `OPD_RB_PANIC_BLOCK` and return `EPERM`) keeps the kernel alive. OD receives `EPERM` and traps via `brk #0x1` (exit status `0x5`).
   - Result in `sec257` and `sec260`: **zero kernel panics, zero data aborts (in swcomp98), full `WP72 LAUNCHD window end el=120s`, log flush checksum OK, and automatic return to ColorOS `_a`**. In `sec260`, 10 `OPD_RB_PANIC_BLOCK` events were recorded for `Failed to open /Search`.

### 3.3 Timing proof: `/Search` fails in <1 s, and the ~10 s gap is launchd throttling

D88 (`swcomp98`) sampled `startup_stage` and per-thread state. From `log_sec260_d88_swcomp98.txt`:

```text
line 1216: OPD_D88S s=4 ... pid=135 stg=6 bs=0 ...
line 1238: OPD_D88S s=5 ... pid=135 stg=6 bs=0 ...
line 1260: OPD_RB_PANIC_BLOCK pid=135 opt=c00 msg=Failed to open /Search
lines ... : loop=131..154 (24 loops) find no OD process
line 1440: OPD_D88S s=6 ... pid=201 stg=4 bs=0 ...
line 1444: OPD_RB_PANIC_BLOCK pid=201 opt=c00 msg=Failed to open /Search
```

- `pid=135` fails at `/Search` within ~12 log lines of a `stg=6` sample — far less than a second (subsecond, roughly ~0.1–0.5 s).
- OD process disappears immediately (`brk #0x1` exit), and launchd respawns a new pid (`135 → 201 → 222 → 249 → 274...`) after **~10 s**. That ~10 s is **launchd's default `ThrottleInterval` for fast-exiting daemons**, not OD's internal wait.
- Coarse sampling missed `stg=7` entirely (`11` samples: `stg=0`×5, `stg=4`×3, `stg=6`×3) because stage 7 lives only briefly before failure/restart.

### 3.4 Downstream impact: why `WindowServer` never reaches `WaitMetal`

OD restarts endlessly without reaching stage 9 `_odcache_module_load` (`0x10004828c`). Consequently:
- `libinfo` cache module never loads/registers.
- launchd's `com.apple.system.opendirectoryd.libinfo` Mach service port backs up (`mc=32`/`33` queued messages).
- `WindowServer`, `cfprefsd`, and `powerd` block on `libinfo`-dependent RPCs during early startup.
- `WindowServer` stays alive as a process (satisfying G1's process-presence check) but never gets far enough to execute SkyLight's `WaitMetal`, so M2's `g_m2_diag` readback/switch and `native_legacy_swapstat` swap growth remain unachieved.

---

## 4. Static reverse-engineering of the `/Search` failure path

All unslid VAs below are in `opendirectoryd` (`od_arm64.macho` / `od_cf.dis`). Verify PLT symbol names via `scripts`/tools `_od_stub_map.py` (`STUB_MAP`), **not** objdump's nearest-label output (objdump frequently labels PLT targets as `_xpc_uuid_get_bytes+0x...`).

### 4.1 Call chain and branch offsets

1. `__open_node_or_panic` (`0x1000487a4`):
   - Calls `_odnode_open_name_with_options(0, 0, 0, name_CFString, 0)` (`0x100048830 bl 0x1000197bc`).
   - `0x100048834 cbz x0, 0x1000488b4` — if return value `x0 == NULL`, branches to `0x1000488b4` and calls `_od_panic` at `0x1000488c0` with `CFSTR("Failed to open %@")` (CFString at `0x100088570`).
2. `_odpidinfo_copy_node_internal` (`0x10002fde4`):
   - `0x10002fe64`: `_odnodeconfig_find_and_retain(NULL, name, ...)` (`0x100041f60`), result config in `x25`.
   - **Exit A — immediate NULL if `config == NULL`**: `0x10002ffd4` fallback uses `CFStringFindWithOptions` to split on `/` and try parent/child mapping (`0x100030040`). If still unresolved, `0x10003009c` sets `x25=0` → `0x1000300ec` releases and returns NULL. **No timeout involved.**
   - `0x10002fe78`: `_odnodeconfig_is_online(config, x26)` (`0x10003faf4`).
   - **Exit B — immediate NULL if `is_online` returns 0**: `0x10002fe7c cbz w0, 0x1000300ec`. **No subsequent 10 s group wait executes.**
   - Inside `_odnodeconfig_is_online` (`0x10003faf4`):
     - Calls `__odnodeconfig_start_statecheck(config, 0, 0)` (`0x10003cb58`).
     - Only enters a `dispatch_group_wait` on statecheck group `[config+0xd0]` if `(flags_at_0x150 & 9) == 9` (`0x10003fb34 bics` check: both bit 0 and bit 3 set). Walltime timeout comes from `_odproplist_get_int64(options, key=[0x1000845c0], default=5s)`.
     - Timeout log string: `"nodestate - check was in progress '%{public}@' - timed out after %lld seconds"`.
     - Final return value at `0x10003fc18`–`0x10003fc2c` is **`(ldar [config+0x150] & 5) == 4`**. So if flags are already settled non-online, `is_online` returns 0 **immediately without waiting 5 s** — matching subsecond failure.
   - Only if `is_online == 1`:
     - Outer `_dispatch_barrier_sync` on `[config+0xa8]` queue (block `0x100030140`) with inner barrier on `[[blk+0x38]+0x28]` (block `0x10003032c`).
     - Uses `_rb_tree_iterate(config+0xf8, cur, 1)` to reuse an existing `nodeopen` entry, else `calloc`s a 56-byte `nodeopen`: `+0x28` `_dispatch_group_create`, `+0x20` name copy, `+0x18` options copy, `+0x10` = 1 (new flag), sets outer out-flag byte to 1.
     - Only when new flag == 1 (`0x1000301d8`) does it construct `_schema_construct_request(CFSTR "ODNodeCreateWithNameAndOptions", ...)` → `_odrequest_create_api` (type CFString slot `0x10007eed8`) → `_dispatch_group_enter` → `_odrequest_submit`. Reused `nodeopen` entries only wait on the existing request group.
     - After barrier return (`0x10002ff0c`), `_odnodeconfig_get_option_int32(config, 0, 0, "connection setup timeout", default=10)` × 1e9 → `_dispatch_walltime` → `_dispatch_group_wait` (PLT `0x100063864`, symbol verified via `STUB_MAP`).
     - Then `_odnode_copy_connection` and `_odconnection_connect_if_necessary` (`0x1000227f8`); `0x10002ff88 cbz w0` also leads to NULL return.

### 4.2 Verified `_rb_tree` and session layout (from libsystem_c disassembly today)

`_rb_tree_iterate` PLT is `0x100064444` in OD (`STUB_MAP` name `_rb_tree_iterate`). Export trie lookup in `dyld_shared_cache_arm64e` located it in `/usr/lib/system/libsystem_c.dylib` at shared-cache VA **`0x18061b868`** (cache slide = 0 on device). Cross-checked `_rb_tree_init` (`0x1805d0708`), `_rb_tree_insert_node` (`0x1805d0784`), `_rb_tree_find_node` (`0x1805d0718`), `_rb_tree_find_node_geq` (`0x18061b758`).

- `struct rb_tree` (embedded at `S + 0x88` in session object `S`):
  - `tree + 0x00`: root `node_link` pointer (NULL if empty)
  - `tree + 0x08`: `info` struct pointer
  - `tree + 0x10`: cached leftmost `node_link`
  - `tree + 0x18`: cached rightmost `node_link`
  - `[info + 0x10]` (`ldr x8, [x8, #0x10]`): **`koff`** — byte offset from `config` object base to embedded link node.
- Node links (`node_link` pointer, **not** `config` base directly):
  - `node_link + 0x00`: left child `node_link` (index 0)
  - `node_link + 0x08`: right child `node_link` (index 1)
  - Leaves are NULL-terminated (no sentinel node pointer check needed, just `cbnz`).
- `config = node_link - koff`: proven by `_rb_tree_iterate` returning `x10 - x8` where `x8 = [info+0x10]`, and callers immediately treating the return as `config` (`ldr x1, [x20, #0x48]`).
- `___odsession_copy_nodenames_block_invoke` (`0x100056cd0`) confirms usage:
  - `x21 = [block+0x20]` (session `S`), `x0 = x21 + 0x88`, `x1 = cur_config`, `w2 = 1` for forward iteration; checks `ldar w8, [cfg+0x154]` and skips configs with **bit 0** set (`tbnz w8, #0`); adds `[cfg+0x48]` CFString to output array.
- Default session singleton:
  - `_odsession_default` function at `0x100056c98` returns `[OD_base + 0x94078]` once token at `[OD_base + 0x94070]` equals `-1`.
- `ODNodeConfig` verified fields:
  - `+0x48`: node name `CFStringRef`
  - `+0x150`: u32 state flags (`ldar`); online iff `(flags & 5) == 4`
  - `+0x154`: u32 adjacent flags; bit 0 = hidden/unloaded for `copy_nodenames`, bit 10 also checked in `find_and_retain` (`0x10004227c`)
  - `+0xd0`: statecheck `dispatch_group`; `+0xa8`: config queue; `+0x178`/`+0x180`: open-node list fields; `+0xf8`: open-node RB tree for reuse.

### 4.3 Ranked hypotheses for `/Search` fast NULL

1. **Hypothesis ① — Exit B (`is_online` returns 0)**: `/Search` config exists in tree, but flags fail `(flags & 5) == 4` (statecheck failed or already settled offline, or `search.bundle` module / `requiredNodes` dependency never came online). Explains subsecond immediate return at `0x10002fe7c`.
2. **Hypothesis ② — Exit A (`find_and_retain` returns NULL)**: `/Search` is absent from the session config RB tree (filtered out or failed load during `__scan_config_folder`, or registered under a different node name/alias). Explains zero-wait return.
3. **Hypothesis ③ — inner barrier / connection failure**: possible only if flags passed, but default connection timeout is 10 s so plain group timeout cannot explain subsecond failure unless an earlier empty/NULL field path returns early.

### 4.4 Planned D89 probe design and probe safety rules

- **D89 design**:
  1. Cache discovered OD pid (`cached_pid`); each iteration call `proc_find(cached_pid)` once and verify `p_comm=="opendirectoryd"` and `p_stat != SZOMB`. Only rescan `1..900` when cached OD is absent/dead. This eliminates D88's 900 `proc_find` calls per sample (which limited D88 to 11 OD samples in 120 s).
  2. Compute `od_slide` once per pid using verified Mach-O check (`mh[0] == 0xfeedfacf` and `vs+0x4726c` qword low/high words `0xd503237f` / `0xd105c3ff`). OD text range for slide normalization: `[od_slide+0x100000000, od_slide+0x1000c0000)`. Never subtract OD slide from dyld shared-cache addresses.
  3. Poll `startup_stage` (`OD_base+0x93f00`) every ~20 ms when OD is found. On `stg >= 5`, read `S` from `OD_base+0x94078` (after checking once token `-1`), read `koff` from `[[S+0x90] + 0x10]` (validate `< 0x1000`), and do a bounded DFS over `node_link`s with an explicit stack and a visited-set array (max 64 nodes) to prevent loops on concurrent tree mutation.
  4. Decode CFString `name` at `cfg+0x48` via `opd_m2_read_user` by trying candidate character pointers derived from `[cf+0x10]` (`raw & 0x0000ffffffffffffULL`, `raw & 0xffffffffULL`, `(raw & 0xffffffffULL) + 0x100000000ULL`, etc.) and accepting only buffers of printable ASCII (`32..126`) with NUL termination. Print `cfg`, `f150`, `f154`, `(f150&5)==4`, and decoded name; explicitly log `/Local` (or `/Local/Default`) and `/Search` presence/flags.
  5. During `stg == 6 || stg == 7`, take a small bounded `ts.fp` backtrace (validate `prev_fp > fp`, `(prev_fp & 0xf) == 0`, `prev_fp - fp < 0x100000`) and print `lr - 4` addresses formatted by OD slide to catch `_odpidinfo_copy_node_internal` frames.
- **Pointer safety iron law (sec259 crash root cause)**:
  - Kernel pointers (`uth`, `tqe_next`, `thread_t`, `map`, `wmp`) have top bytes `0xff`. **NEVER** mask kernel pointers with `0x00ffffffffffffffULL` or `0x0000ffffffffffffULL` — in sec259 that turned `0xfffffff5dee12e80` into `0x00fffff5dee12e80` and crashed `get_machthread` reading `[x0+0xe8]` (`FAR=0x00fffff5dee12f68`, `ELR` inside `_get_threadtask`). Kernel pointers must remain full 64-bit values and pass `>= 0xffff000000000000ULL` before use with `opd_d6_kread_safe`.
  - `& 0x0000ffffffffffffULL` (PAC/tag strip) is **only** for **user-space** addresses (`ts.pc`, `ts.lr`, `ts.sp`, `ts.fp`, user heap pointers).
  - Never execute user functions inside OD from a kernel probe. `opd_m2_read_user` (`copyinmap`) is pure read and returns failure safely on invalid user pages.

### 4.5 Reverse-engineering tooling notes

- `dyld_shared_cache_arm64e.symbols` is **not** present in the DMG. To locate shared-cache functions by name, parse the cache header `imagesTextOffset` (u64 at header offset `0x88`) and `imagesTextCount` (u32 at `0x90`), walk 32-byte `dyld_cache_image_text_info` records (`uuid[16]`, `loadAddress` Q, `textSize` I, `pathOffset` I; strings relative to `0x180000000`), then parse each image's `LC_DYLD_EXPORTS_TRIE` (`0x80000033`). Its `dataoff` maps into the `__LINKEDIT` mapping hosted in **`dyld_shared_cache_arm64e.81.dyldlinkedit`** (which maps `va=0x2e6a98000, size=0x656cc000, fileoff=0x4000`) — include that file in the subcache mapping list.
- Kernel `.nm` files contain synthetic `S` absolute/pseudo symbol entries; filter for `(__TEXT_EXEC` and check against `__TEXT_EXEC` VA bounds (`0xfffffff008b40000`–`0xfffffff00c3f...`). KASLR changes every boot: convert addresses using current slide (`fmt_va` at page 62 `+2232` or OD Mach-O slide).
- `log show` exits with code 65 (`0x4100`) in this environment — do not use it.

---

## 5. Red lines and already-disproven approaches (do not repeat)

1. Flash **only `boot_b`**. Never `dd` an entire `userdata` image or wipe `/data`. Restore SHNGROOT only with original sparse chunks. Keep `libShengUfs.a`, `MtkUfsDriver.cpp`, `pcb.c`, and `libArmCpu.a` locked (note: `swcomp47` UFS `tries=0` change was rolled back and must not be reused).
2. Never pass `cpus=1` / reduced cores, never disable AMFI/CS globally (`cs_enforcement_disable` panics), never modify Apple binary code pages on disk or in memory, never bindfs `/usr`, never replace `posix_spawn` job executables, never edit disk plists/data files to fake success.
3. Never force GOP screen mode switch or draw fake wallpaper/icons before G2 passes.
4. Disproven / forbidden techniques:
   - Moving `'w00t'` messages across service port queues (D64b caused OD `exit 0x5` SIGTRAP).
   - Hand-editing `ipc_kmsg` / `ipc_mqueue` list links.
   - Injecting `MACH_RCV_TIMED_OUT` or forging RPC replies/timeouts (libdispatch ignores or amplifies retries).
   - Changing `mach_msg_trap_receive` to unconditionally return `PORT_DIED`.
   - Global/frequent wakeups on `iot=0/2/5/10` ports (crashes daemons).
   - Running `launchctl` from bridge subshells or touching `watchdogd`.
   - Millions of single-qword page-table reads inside probes (causes watchdog/timing freezes).
   - Modifying thread PAC / injecting threads to forge user execution.
   - `log show`, D57 port-scan inference of service presence, passing masked kernel pointers to `get_machthread` / `machine_thread_get_state`.
   - Treating the diagnostic `RB_PANIC` shield or VFS `lstat` guard as the final G2 deliverable — G2 requires a **clean image** regression once `/Search` is natively fixed.
---

## 6. GPU Driver Bring-Up — Mali-G615 MC6 CSF L0–L3 All Passed on Hardware

> **Terminology clarification**: L0/L1/L2/L3 in this section are the **OpdMali driver-internal CSF execution stages** (`libOpdMali`, `libOpdMaliL2Fix`, `libOpdMaliL3Fix`). An older Dec 25 roadmap (`ROADMAP_OPD2405_SHELL_FIRST_MALI_GPU_2026-12-25.md`) used "L2" to mean the user-space Metal API layer — that is a different naming scheme. Under the driver-internal scheme, **L2 has passed on hardware (`L2=300`) and L3 stress has also passed (`L3 r=300`, `ok=256`, `fl=0`, `f=0`)**.

### 6.1 Stage definitions and real-device results

| Driver stage | Scope | On-device result |
|---|---|---|
| **L0 — GPUEB power and clock** | GPR13 handshake magic `0x02812969`; GPUEB mbox `INIT_SHARED_MEM` (`cmd=0`), `POWER_CONTROL(1)` (`cmd=6`, never trap `cmd=7`), `CMD_COMMIT` (`cmd=8`) with hardcoded `target=1` (`TARGET_GPU`) at `idx=5` = 350 MHz safe working-table entry (`dual-buck=0`, never `TARGET_STACK`); BG3D clock gate opened via `CLR(0x08)`; `GPU_ID` verified `0xb8a3xxxx`. | **PASS** |
| **L1 — LPAE AS0 and CSF MCU** | 4-level LPAE 4 KiB page tables; CSF v2.5.0 firmware sections loaded into MCU GPU VA space (`0x04000000` shared window non-cacheable, `PROT` bit-5 segment skipped); MCU AUTO start; **`GLB_PING` acknowledged** by MCU. | **PASS** (`P2M r=300`, `p=1`) |
| **L2 — CSG ring + BO/LPAE mapping + CS job** | CSG0 `START` + `ENDPOINT_CONFIG` acked; CS slot configured with 16 KiB ring; 5-instruction CS stream (MOVE48 / MOVE32 / STORE_MULTIPLE / WAIT) submitted via doorbell and **GPU writes the test magic values (`0xc0ffee01`, `0x600dcafe`) into target BO memory, verified by CPU readback**. | **PASS** (`L2=300`) |
| **L3 — Multi-BO isolation and stress** | 16 independently allocated BOs with distinct cookie checks (memory/address-space isolation) and **256 consecutive job submissions** under stress. | **PASS** (`L3 r=300 bo=16 iso=16`, `S ok=256 fl=0 f=0`) |

- **Passing binary/source combination**: `libOpdMali.a` from `drivers/MaliG615_main` (archived in `drivers/MaliG615/core/`), plus `libOpdMaliL2Fix.a` (SHA-256 `ad57d0a1ca7c5d3b989e64e006347d4bbb9cd4f89b2a497ffed282273709ee77`) and `libOpdMaliL3Fix.a` (SHA-256 `1c98df3dacce97a6249862fc36db5c321171660fec9276f32aa5bded7e5086bf`) from `drivers/MaliG615/L3/ring_fix/src/`. Linked with `-force_load`, replacing (never co-linking with) the old `libOpdMaliL2.a`/`libOpdMaliL3.a`.
- **On-device trigger**: `python tools/unixnu_shell.py --mali --timeout 90 "echo START_GPU"` (sets `cflags=2` so Phase B runs instead of skipping Mali; inside `opd_log_flush_thread` kernel calls `opd_mali_probe_entry()` → `opd_mali_l2_start_after_l1()` → `opd_mali_l3_start_after_l2()` and formats the `P2M`/`L3`/`S` summary strings). Full metadata in `evidence/gpu_l2_l3_summary.json`.

### 6.2 Why `ring_fix` was needed (root causes proven offline and verified by passing run)

1. **Host insert reset on CSG restart**: original L2 `ensureCsgStarted()` reset private `sRingInsert = 0` after `run_test` terminated CSG0, while firmware `qout->extract` stayed 40. The first subsequent UAPI submit wrote at ring byte 0 and published `insert = 40` when `extract = 40` — the CS frontend saw an empty ring and never executed. Fixed by keeping monotonic 64-bit `insert`/`extract` across restarts (matching panthor).
2. **40-byte jobs sharing 64-byte prefetch cache lines**: 5×8=40-byte blocks landed at byte offsets 0, 40, 80... and could sit inside a 64-byte cache line already prefetched by the CS frontend before the block was written. `dc cvac` cleans CPU caches to PoC but cannot flush the CS frontend's internal prefetch buffer. Fixed by aligning every block to 64 bytes with NOP padding (`NUM_INSTRS_PER_CACHE_LINE = 8`).
3. **Linear non-wrapping ring and multiple writers**: treating 16 KiB ring as linear stopped at 409 jobs (`-924`); L3 also wrote its own stream positions behind L2's private counter. Fixed with circular physical offset (`insert & (ringSize - 1)`), free-space calculation from `ringSize - (insert - extract)`, and routing all L3 jobs through the locked L2Fix UAPI engine.

### 6.3 Critical hardware polarity and power rules (must not regress)

- **BG3D clock gate polarity**: MT6897 `GATE_MFGCFG` uses non-inverted `setclr` — **writing `CLR` at offset `0x08` opens the clock** (STA bit0 becomes 0); writing `SET` at `0x04` **gates the clock OFF**. Earlier Dec 25 notes had this backwards, which caused reading `GPU_ID` on a gated clock to raise AXI external abort (`SError esr=0xbe000011`). `drivers/MaliG615/core/OpdMaliGpueb.cpp` (`holdBg3dGateOn`) has the correct `CLR` implementation (`opd_mali_bg3d_rc = 0` on verified gate open) and aborts before GPU MMIO access if STA bit0 stays 1.
- **GPUEB register discipline**: never write MFG RPC `0x30` sleep-control regions or GPUEB boot-control registers; never run GHPM reset writes.
- **Global CSF interface struct offset correction**: in `CsfGlobalInputIface` (panthor `panthor_fw.h`), `idle_timer` is at offset **`0x80`** (because of `perfcnt_csf_enable` field before it; total size 136 with tail padding). Early `OpdMaliRegs.h` had a 0x7c offset omission; L2 explicitly writes timer offsets at `0x80` using verified offsets.
- **Remaining GPU work**: kernel CSF L0–L3 is **not** user-space Metal. Remaining steps are IOKit GPU provider (`IOGPUFamily`/`IOAccelerator`), IOSurface backing store sharing, user-space Metal plugin bundle (`MetalPluginName`, CDHash in `trustcache.bin`, rootless xattr for `/Library/GPUBundles`), and shader compilation via MSL/AIR → SPIR-V → **Mesa PanVK** for Valhall (community reference: `SuperProgramer64/iPocOS` on G615 MC6; Adreno-only `NativeMetal` cannot be reused directly).

---

## 7. Expanded Ultimate Goal — All Hardware Peripherals Must Work

**Screen display (G3) and touch (G4) are only Phase I.** The project's end goal is a complete macOS tablet experience on OPD2405 with **every hardware driver brought up and polished**:

- **Phase II**: Native Mali-G615 Metal hardware acceleration (Section 6 + [`ROADMAP.md`](ROADMAP.md)).
- **Phase III**: All peripheral hardware — native panel/DSI timing and **dual KTZ8866 backlight**, touch **and stylus** (pressure/tilt/buttons/hover) plus **Pogo keyboard/wakeup**, **audio** (`mt6897-mt6368` codec + 3× `aw882xx` smart amps 4-speaker output, microphone capture, headset jack/buttons, `fsa4480` Type-C audio), **Wi-Fi 6 and Bluetooth 5.4** (CONSYS at `18000000`, firmware from dedicated `connsys_wifi` partition) and GNSS/FM investigation, **battery gauge and charging** (MT6375 gauge/PMIC, SC8547A dividers, 67W SuperVOOC with mandatory thermal protection and VOOC firmware `oplus_vooc_fw_op10.bin`), **thermal management, CPU/GPU DVFS, suspend/resume and power efficiency** (auditing `xun` PSCI trap behavior first), **USB-C data / USB host** (`11201000.usb0`), **physical keys** (`mtk-pmic-keys`, `mtk-kpd`), **cameras and flash** (`camisp-l13/l14`, `flashlights_dunhuang`), and **motion/ALS/proximity sensors** (exact IC models to be extracted from stock DTB — never guessed).
- **Phase IV**: System-level maturity — reliable sleep/wake, thermal comfort and battery life, clean ColorOS ↔ macOS dual-boot switching, and ≥10 cold-boot cycles with all enabled peripherals working and zero data corruption.

The full hardware parameter and acceptance-criteria matrix for all 19 peripheral categories is in **[`PERIPHERAL_ROADMAP.md`](PERIPHERAL_ROADMAP.md)** (Chinese: [`PERIPHERAL_ROADMAP.zh-CN.md`](PERIPHERAL_ROADMAP.zh-CN.md)).
