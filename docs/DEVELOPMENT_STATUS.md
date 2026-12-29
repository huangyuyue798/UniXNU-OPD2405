# OPD2405 macOS Port — Detailed Technical Status, 8-Core Contribution, and G2 Blocker Analysis

> Snapshot date: **2026-12-29** (after `sec260` / `swcomp98`).
> **Part I is in English; 完整中文技术报告见 [Part II](#part-ii-中文技术详报).**

---

# Part I — English Technical Report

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
---

# Part II — 中文技术详报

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
