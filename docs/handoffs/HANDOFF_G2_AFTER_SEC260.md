# HANDOFF_G2_AFTER_SEC260 — UniXNU macOS 27.3 (26C5035r) / OPPO OPD2405 G2 移植交接

> 本文件接续 `HANDOFF_G2_AFTER_SEC254.md`（原文件保持未动），完整覆盖 sec255–sec260（`swcomp93`–`swcomp98`）的工作与离线逆向结论。
> **本 session 最大的三项成果**：
> 1. **VFS `lstat` 守卫稳定生效**：`opendirectoryd` 的 `gBaseSystem=0`、走原生正常分支、stage 6 `/Local/Default` 打开成功（不再误判安装盘跳过 `libinfo`）。
> 2. **查明 OD 反复 panic/复位的真凶，并用 `kern_xxx.c` 的 OD `RB_PANIC` 拦截把系统救成“零内核 panic、干净跑满 120s 窗口、自动回 ColorOS `_a`”**。OD 当前唯一剩余的 `_od_panic` 是 stage 7 **`Failed to open /Search`**。
> 3. **推翻两个旧误判**：
>    - sec254/255/256 的 ~180s 提前复位**不是外部看门狗**，而是 OD `_od_panic("Failed to open /Search")` 调 `_reboot_np(0xc00)` 触发真内核 panic、写入 UFS page 62（`OPDPEV02`）后复位。
>    - `/Search` 失败**不是之前推测的“10 秒 `dispatch_group_wait` 超时”**——sec260 精确日志时序显示 OD 在 `stg=6` 后 **<1 秒**内就 `Failed to open /Search` 退出，随后约 10s 的“无 OD 间隔”是 **launchd 对快速退出 daemon 的默认重启节流（ThrottleInterval≈10s）**。

---

## 0. 环境与操作纪律（必须先读）

- 设备：OPPO OPD2405，serial `YOUR_DEVICE_SERIAL`。
- **本 session 结束时的设备状态**：已完成 sec260 并安全回到 ColorOS `_a`（实测 `uid=0`、`ro.boot.slot_suffix=_a`、`sys.boot_completed=1`，`G1_RUN_DONE` 的 `ok=true`）。**没有任何正在运行的刷机或构建任务**（build98 与 sec260 均已正常结束退出；残留的半成品 `/work/tools/_km97.dis` 可删除或忽略，勿当完整反汇编用）。
- 路径映射：
  - 宿主根 `R = <LOCAL_WORKSPACE>` ↔ 容器 `opd2405-build` 的 `/work`（`R\tools` ↔ `/work/tools` 实时同步）。
  - 干净基线备份目录：`BK = /work/tools/g1_wp141_clean_backup`。
    - 内核 `kern_exec.c` 干净基线：**永远取 `BK/kern_exec.c.swcomp66`**（注意它自带若干历史钩子如 `opd_d57_probe` 的 `iter==85/125` 调用及 `OPD_TH` 采样，属正常基线组成部分，不要误以为是自己新加的）。
    - VFS 原始备份：`BK/vfs_syscalls.c.unixnu_orig`（不要覆盖）。
    - `kern_xxx.c` 原始备份：`BK/kern_xxx.c.orig`（含原厂 PID1 `RB_PANIC` 守卫，不含 OD 守卫）。
  - 内核源码树 `W = /work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work`；build 目录 `.../tree/build/xnu`。源码树内不要遗留临时 offsetof `.c`。
  - 宿主 Python：`<USER_HOME>\AppData\Local\DoubaoWork\User Data\sandbox_runtime\bases\443d029cf52a32ab98529bf54f395ce1\python\python.exe`。
  - `adb.exe` 在 `R\tools\platform-tools\adb.exe`，ColorOS `_a` 下直接 `adb shell` 即为 `uid=0`（不要 `su`）。
- **PowerShell 7 纪律（本 session 又新踩了一个坑）**：
  1. 多步串行用 `&&` 或分开 PowerShell 调用检查退出码，绝不用 `;` 串联易失败步骤。
  2. 绝不在 PowerShell 层面对 `/work/...` 做 `>` 重定向（会变成 `C:\work\...` 报错）；容器内重定向写 `docker exec opd2405-build sh -c '... > /work/tools/x.out 2>&1'`（单引号包裹）。
  3. 不写 `<< 'EOF'` heredoc；用 `Write` 工具写 `.py` 到 `R\tools\...` 再 `docker exec opd2405-build python3 /work/tools/xxx.py`。
  4. 引用容器 `$W` 等变量的外层 PowerShell 字符串用单引号。
  5. **新增教训**：不要用 `docker exec opd2405-build sh -c 'A && B && C & ...'` 再在外层立刻 `;` 接别的命令——`&` 会把整条 `A && B && C` 丢进脱离 docker exec 跟踪的后台子 shell，后续难排查且一旦中间断言失败会静默中断。**标准做法是先用前台命令跑补丁/语法门禁确认退出码 0，再单独 `docker exec -d` 启动纯 build 脚本。**
- 当前源码树文件状态：容器里现在是 `swcomp98` 编译后的状态（`kern_exec.c` 为 `swcomp98` 版、`vfs_syscalls.c` 带守卫、`kern_xxx.c` 带 OD `RB_PANIC` 拦截）。每轮补丁**必须从 `BK` 干净基线重新生成，不要在上代源码上叠加**（swcomp98 的完整干净生成代码在 `R\tools\_g2_swcomp98_patch.py`）。

---

## 1. G2 硬标准（沿用未变）

`ROADMAP_MASTER_2026-12-28.md` 65–77 行口径：
1. **干净镜像**连续 2 轮独立测试，8 核 `max_irq_ms=max_cs_ms=0` 零掉队（G1 不回退），`launchd` 与 `WindowServer` 全程存活并自动回 ColorOS `_a`。
2. `g_m2_diag`（`OPDG2M01` 块）证明 M2 `WaitMetal` patch 在 WS 真机执行且回读一致、软件合成开关 `sw`（`g[11]`）及软合成激活生效。
3. WS 越过 `WaitMetal` 进入软件合成循环，`native_legacy_swapstat` 帧/swap 计数间隔采样单调上升（**G2 前绝不强开 GOP 切屏**，那是 G3）。

当前 G2 状态：**三项硬标准均未达成**。当前阻塞链路：`OD 在 /Search 快速失败` → `OD 走不到 stage 9 _odcache_module_load` → `libinfo` 未激活（sec260 中 launchd 的 `com.apple.system.opendirectoryd.libinfo` 端口 `mc=32` 积压）→ `WindowServer`/`cfprefsd`/`powerd` 仍在等 `libinfo` 链路上。
注意：目前的 `kern_xxx.c` OD `RB_PANIC` 拦截与 `proc_should_trigger_panic` 抑制只是**诊断辅助手段**（防止诊断期 OD 把内核 panic 掉）。**G2 最终要求“干净镜像”**，必须让 OD 原生成功打开 `/Search`、不触发 `_od_panic`、不依赖拦截而正常存活；G2 验收前还需回归干净基线去掉这些诊断补丁。

---

## 2. 已真机实证的内核机制改动（可直接复用代码）

### 2.1 VFS `lstat` 守卫（`bsd/vfs/vfs_syscalls.c`）

- 在 `fstatat_internal` 的 `int needsrealdev = 0;` 行前插入守卫：当 `segflg == UIO_USERSPACE`、`cproc->p_comm == "opendirectoryd"` 时，用 `copyinstr` 读用户路径，若等于 `/etc/rc.cdrom`、`/System/Installation` 或 `/private/etc/rc.cdrom` 则打印 `OPD_BSHIDE n=... path=... ret=ENOENT` 并返回 `ENOENT`。
- 实证（sec255 起每轮）：只命中 `/etc/rc.cdrom` 一次 OD 就不再查第二个路径；OD `gBaseSystem=0`（`OD_base + 0x9417c`），正常走 `_daemon_startup` 的 `0x1000480f0` 分支。完整代码见 `_g2_swcomp98_patch.py` 中 `guard_vs`。

### 2.2 `_od_panic` 与 `kern_xxx.c` 的 OD `RB_PANIC` 拦截

- `__open_node_or_panic`（`OD VA 0x1000487a4`，`od_cf.dis` 75501 行起）：
  - 调 `_odnode_open_name_with_options(0, 0, 0, name_CFString, 0)`（`0x100048830 bl 0x1000197bc`）；
  - `0x100048834 cbz x0, 0x1000488b4`：若返回 NULL，在 `0x1000488c0` 调 `_od_panic(CFSTR "Failed to open %@")`（CFString 位于 OD `0x100088570`，`name` 字符串指针存 `[sp]` 作格式化参数）。
- `_od_panic`（OD `0x10005f0d0`）：先调 `_reboot_np(0xc00, msg)`，再 `brk #0x1`；`0xc00 = RB_QUICK | RB_PANIC`。
- 内核 `reboot()`（`bsd/kern/kern_xxx.c`）原厂已有 PID1 `RB_PANIC` 拦截；我们在 `if (uap->opt & RB_PANIC && uap->msg != USER_ADDR_NULL)` 前加了针对 `opendirectoryd` 的守卫：当 `(g_opd_cmd_flags & 4U)` 且 `p_comm=="opendirectoryd"` 且 `opt & RB_PANIC` 时，`copyinstr` 打印 `OPD_RB_PANIC_BLOCK pid=%d opt=%x msg=%s` 并返回 `EPERM`。完整代码见 `_g2_swcomp98_patch.py` 的 `guard_kx`（基于 `BK/kern_xxx.c.orig`）。
- 效果（sec257/260 实证）：OD 收到 `EPERM` 后执行 `brk #0x1` 以普通异常退出（`status 0x5`），内核不再 panic，launchd 稍后重新拉起 OD，整机 0 data abort、0 panic 跑满 `WP72 LAUNCHD window end el=120s` 后自动 PSCI 复位回 `_a`。

---

## 3. 本 session 各轮摘要（sec255–sec260）

| 轮次 / tag | 镜像 (`swcomp`) | 改动 | 结果与结论 |
|---|---|---|---|
| sec255 | 93 `2aabde53...` | VFS 守卫 + `OPD_BSHIDE` + D82/D57 | `OPD_BSHIDE` 命中、`gBaseSystem=0`、stage 6 成功；但提前复位。事后发现复位原因是 page 62 记录的 `Failed to open /Search` panic。D57 解 `n_svc=0` 不可信。 |
| sec256 | 94 `7084087f...` | VFS 守卫 + D84 | 仍在 `wall=179.1s` 复位；page 62 证实 3 轮都是 `Failed to open /Search` 的 `OPDPEV02` panic 记录。 |
| sec257 | 95 `cd3b0735...` | VFS 守卫 + OD `RB_PANIC` 拦截 + `odLogLoop` + D85 | **重大突破**：零内核 panic，9 次 `OPD_RB_PANIC_BLOCK msg=Failed to open /Search`，OD 循环重启 9 次，`libinfo` 未激活（launchd `libinfo` `mc=33` 积压），跑满 `window end el=120s` 干净回 `_a`。桥接里 `log show` 退出码 `0x4100`(65)，确认不可用。 |
| sec258 | 96 `5263d225...` | D86（`opd_d5_collect` + `proc_lock` + 回溯） | 采样太慢（120s 只出 10 次 tick），未抓到卡点细节；可干净回 `_a`。勿复用 `opd_d5_collect` 做高频采样。 |
| sec259 | 97 `58a4a20c...` | D87（锁-free `p_uthlist` + `get_machthread`） | 双错：(a) 采样预算从 rescue `iter=0` 起算（`iter` 固定 240 轮）在 OD 启动前耗尽，`D87S` 为 0；(b) 发生 `Kernel data abort.`（page 62 `ESR=0x96000004`、`FAR=0x00fffff5dee12f68`、`ELR=0xfffffff00bb45c54`）。本轮已查明根因是探针自身错误指针掩码（见 §5.1）。 |
| sec260 | 98 `a4209286...` | 同 VFS 守卫 + `RB_PANIC` 拦截 + **D88**（去内核指针掩码、`s_idx` 仅找到 OD 后递增） | 零 data abort、零内核 panic，`window end el=120s` 干净回 `_a`（`wall=252.5s`、`ok=true`）。抓到 **11 次 OD 样本 `OPD_D88S`、37 条线程采样 `OPD_D88T`、10 次 `OPD_RB_PANIC_BLOCK`**。产出本交接 §4 的关键时序结论。 |

---

## 4. 当前卡点核心事实：`/Search` 是快速失败，不是 10s 超时

### 4.1 sec260 的关键时序证据

`log_sec260_d88_swcomp98.txt` 中的原始行序（行号见下）：
```
1216: OPD_D88S s=4 loop=129 pid=135 stg=6 bs=0 sl=f78000   (u=0 pc=181693fb8 ...，u=1..7 pc=1816ce9ec lr=18170dfcc)
1238: OPD_D88S s=5 loop=130 pid=135 stg=6 bs=0 sl=f78000   (u=0 pc=181633fa4 lr=181633f58 sp=16ee847f0，u=1..7 同上)
1260: OPD_RB_PANIC_BLOCK pid=135 opt=c00 msg=Failed to open /Search
... 随后 loop=131..154（24 个循环）D88 均找不到 OD ...
1440: OPD_D88S s=6 loop=155 pid=201 stg=4 bs=0 sl=b10000
1444: OPD_RB_PANIC_BLOCK pid=201 opt=c00 msg=Failed to open /Search
```
- `s=5`（`stg=6`，`/Local/Default` 已打开成功）与 `pid=135` 的 `RB_PANIC_BLOCK` 仅隔 12 行日志（远小于下一个采样点），随后 OD 进程消失、launchd 隔 ~10s 才拉起新 pid（`135→201→222→249→274...`）。
- 结论：**从 `stg=6` 到 `Failed to open /Search` 只用了极短的时间（亚秒级，~0.1–0.5s）**，不是卡在 `dispatch_group_wait` 等满 10s。之前粗采样把 launchd 的 ~10s 重启间隔误算成了 OD 内部的 10s 超时。
- 这也是为什么所有粗采样几乎抓不到 `stg=7`（本次 11 个样本的 `stg` 分布为 `stg=0`×5、`stg=4`×3、`stg=6`×3，从未抓到 `stg=7`）。

### 4.2 纠正后的 `/Search` 打开静态逆向流程（全部 VA 已在 `od_cf.dis` / `od_arm64.macho` 核对）

1. **stage 7 入口**：`_daemon_startup` 在 `0x100048160` 写 `startup_stage=7`（`[OD_base+0x93f00]`），从 `[0x10007e7d8]` 取 CFString name 指针（`0x10004816c ldr x0, [x8]`），`0x100048170 bl __open_node_or_panic`。正常成功后会打 `"Initialization: Opened /Search"` 并进入 stage 8（`0x1000481d4`）。stage 6 `/Local/Default` 的调用在 `0x100048020`（同样走 `__open_node_or_panic` 且成功了——说明 `__open_node_or_panic` 与基本打开管线本身工作正常，问题特定于 `/Search` 这个节点）。
2. **`__open_node_or_panic` (`0x1000487a4`)** → `_odnode_open_name_with_options(0,0,0,name,0)` (`0x1000197bc`) → `_odpidinfo_copy_node_internal` (`0x10002fde4`)。
3. **`_odpidinfo_copy_node_internal` (`0x10002fde4`) 的真实结构**（已纠正旧交接里把它说成单纯 async 等待的描述）：
   - `0x10002fe64`：`_odnodeconfig_find_and_retain(NULL, name, ...)` (`0x100041f60`) 查配置 `config`（返回于 `x25`）。
     - **失败出口 A（无任何超时，立即返回 NULL）**：若 `config==NULL`，走 `0x10002ffd4` 用 `CFStringFindWithOptions` 找 `/` 尝试把首段作为父节点再查子节点（`0x100030040`）；对 `/Search` 若无子路径映射则 `0x10003009c` 置 `x25=0` → `0x1000300ec` 释放并返回 NULL。
   - `0x10002fe78`：`_odnodeconfig_is_online(config, x26)` (`0x10003faf4`)（`x26` 在非 `0x400` flags 下为 node name/arg，非零）。
     - **失败出口 B（无后续 10s 等待，直接返回 NULL）**：`0x10002fe7c cbz w0, 0x1000300ec`——只要 `is_online` 返回 0 就立即返回 NULL！
     - `is_online` 内部细节（已反汇编核对）：
       - 先调 `__odnodeconfig_start_statecheck(config, 0, 0)` (`0x10003cb58`)；
       - 满足特定 flags 条件（`0x10003fb34 bics`：当 `config+0x150` 的 flags 同时含 bit0 和 bit3 即 `(flags&9)==9` 时才进入等待分支）时，在 **`config+0xd0` 的 statecheck `dispatch_group`** 上 `_dispatch_group_wait`，walltime 超时来自 `_odproplist_get_int64(options, key=[0x1000845c0], 默认=5秒)`；
       - 若超时（`x0 != 0`）且日志开启，会打 os_log：**`"nodestate - check was in progress '%{public}@' - timed out after %lld seconds"`**；
       - 最终返回值（`0x10003fc18`–`0x10003fc2c`）就是 **`(ldar [config+0x150] & 5) == 4`**（即 `(flags & 5) == 4` 才算 online；bit2 `4` 是 online 态，bit0 `1` 或 bit1 `2` 为其他状态位）。
   - 只有过了 `is_online`（返回 1）才会走下面：
     - 在 `config->queue`（`[config+0xa8]`）上 `_dispatch_barrier_sync`（外层块 `0x100030140`）；块内先对队列 `[[blk+0x38]+0x28]` 做内层 `_dispatch_barrier_sync`（块 `0x10003032c`），用 `_rb_tree_iterate(config+0xf8, cur, 1)` 遍历已有 open 节点找同名/同参数节点复用，找不到则 `calloc` 新建 56B 的 `nodeopen` 结构并链入 `config+0x180` 链表：
       - `nodeopen+0x28` = `_dispatch_group_create()`（`0x1000304e0`）
       - `nodeopen+0x20` = name 字符串 copy（`0x1000304f8`）
       - `nodeopen+0x18` = options/arg copy（`0x100030514`）
       - `nodeopen+0x10` = 1（`w20=1`，新建标记；`0x100030524`）
       - 并设置外层 out-flag 字节 `*(*[blk+0x30]+8) + 0x18` 为 1（`0x100030578`）。
     - 外层块 `0x1000301d8` 检查该标志字节 == 1 时，才构造 `_schema_construct_request(CFSTR "ODNodeCreateWithNameAndOptions", 2, ...)`（字符串已解出，位于 CFString `0x1000879f0`）→ `_odrequest_create_api`（类型 CFString 槽 `0x10007eed8`）→ `dispatch_group_enter` → `_odrequest_submit` 提交到异步管线队列。若已有 nodeopen 被复用（标志 != 1），**不会重复 submit**，只等已有请求完成。
     - barrier_sync 返回后（`0x10002ff0c`）：若 nodeopen 非空，调 `_odnodeconfig_get_option_int32(config,0,0,"connection setup timeout", 默认10)`（key 已从 `[0x1000838e0]` 解出确认是 `"connection setup timeout"`，默认 `w4=0xa`=10）乘 `0x3b9aca00`(1e9) → `_dispatch_walltime` → **`_dispatch_group_wait`（PLT `0x100063864` 已核实符号名）**；之后 `0x10002ff70` 取节点字段调 `_odnode_copy_connection` + `_odconnection_connect_if_necessary`（`0x1000227f8`），`0x10002ff88 cbz w0` 失败则返回节点仍为空。
     - 最终 `0x100030104` 取返回节点指针 `x19` 返回给 `__open_node_or_panic`。

### 4.3 下一步最高优先级的假设排序

结合 sec260“`stg=6` 后 <1s 快速 `Failed to open /Search`”与上述代码路径：
1. **最可能①：`is_online` 返回 0（`config` 已找到但状态位不满足 `(flags&5)==4`）**——例如 `/Search` 的 statecheck 没完成或失败、`Search` 模块因 `requiredNodes`/`odm_initialize` 状态未上线。如果走 statecheck group 等待超时，默认超时是 5s（两次或带其它等待可到 ~1–5s 量级，但 sec260 观察到的失败非常快，甚至可能是 flags 已落定直接返回 0 根本没等）。
2. **最可能②：`find_and_retain("/Search")` 返回 NULL（立即失败）**——虽然 `Search.plist` 文件存在（`/System/Library/OpenDirectory/Configurations/Search.plist`），但 `__scan_config_folder` 注册时可能因某种过滤（如 `enabled`/`requiredNodes`/权限/沙箱/plist 内容键值）没有把 `/Search` 作为有效顶层 config 注册进 session 的配置树。注意：`/Local/Default` 对应的是 `Local.plist`（node name 为 `/Local`，模块 `PlistFile`）的子节点路径，`/Local` config 存在（所以 stage 6 `/Local/Default` 能成功），而 `/Search` 是独立的 `Search.plist` 顶层 config。
3. **较低概率③**：`is_online` 返回 1 后，内层/外层 barrier_sync 因已有 nodeopen 状态异常或 `dispatch_group` 立即返回空而失败。若真是“秒回 NULL”且 `group` 未完成，通常不会无超时——除非 nodeopen 创建分支就没进 submit。

**为什么离线直读 OD 的 `ODNodeConfig` 对象可以一次判死是①还是②（强烈推荐下一轮优先做这个，见 §6）**：
OD 进程内 config 对象上有现成已核实的字段偏移（全部来自上面真实反汇编）：
- 默认 session 单例：`[_odsession_default]` (`0x100056c98`) 直接读 **`[OD_base + 0x94078]`**（未滑移 VA `0x100094078`，运行地址 = `0x100094078 + od_slide`；`[OD_base+0x94070]` 是 once token）。
- session `S` 的 config RB 树：在 **`S + 0x88`**（证据：`___odsession_copy_nodenames_block_invoke` (`0x100056cd0`) 中 `add x0, x21, #0x88; bl _rb_tree_iterate`，遍历返回的每个节点 `x20` 就是 config 对象指针，见 `0x100056cf8`–`0x100056d14`）。
- `config` 关键字段（已从 `_rb_tree_iterate` 循环体、`is_online`、`find_and_retain` 交叉确认）：
  - **`config + 0x48`**：node name 的 **CFStringRef**（`copy_nodenames` 里 `ldr x1, [x20, #0x48]` 直接当 name 加入数组）。
  - **`config + 0x150`**：state flags（`ldar` 读 u32；判 online 用 `(flags & 5) == 4`；`config+0x154` 的 bit0 是“配置未加载/特殊状态”标志——在 `copy_nodenames` 和 `find_and_retain` 块 `0x10004227c` 都检查 `tbnz w8, #0xa` / `bit0`，注意 `0x154` 与 `0x150` 的相邻关系）。
  - **`config + 0xd0`**：statecheck `dispatch_group`；`config+0xa8` = config queue；`config+0x178`/`+0x180` = open-node 链表头。
- CFString 字符串解码方法（此前已验证）：CFString 结构 `+0x10` 处的 chars 指针可能带 PAC/偏移，可用 `(raw & 0xffffffff) + 0x100000000`、`raw & 0xffffffff`、以及 `raw` 原值配合运行时 `od_slide` 候选做 `opd_m2_read_user` 试读，取前几个字符落在 ASCII 可打印范围的候选，就能可靠读出 `"/Search"` 等名字。
- 遍历 RB 树不需要在 OD 内执行任何代码（**严禁调 OD 用户态函数**）：`_rb_tree` 节点一般是含 parent/left/right 指针的结构，可以从 `S+0x88` 起始读 16–32 个 qword，观察哪个指针指向包含若干指针且能再解析到 `config+0x48` CFString 的子结构；**更稳的土办法**：用 `opd_m2_read_user` 在已知堆区候选页或 tree 节点指针邻域做小步只读探测——因为 `opd_m2_read_user` 对用户态无效地址只是返回失败，**绝不会导致内核 panic**，可以安全地批量探测。只要找到 `config+0x48` 解码为 `"/Search"` 的 `config` 地址，同时打印 `/Local`（或 `/Local/Default`）和 `/Search` 两个 config 的 `flags`（`config+0x150`），就能立刻区分：
  - 找不到 `/Search` 的 config → 出口 A（注册问题，查 `__scan_config_folder` / `Search.plist` 解析）；
  - 找到 `/Search` 的 config 但 `flags & 5 != 4`（对比 `/Local` 的 flags）→ 出口 B（`is_online` 返回 0，下一步查 `__odnodeconfig_start_statecheck` 为什么没把 `/Search` 置 online，以及 `search.bundle` 模块加载/`requiredNodes` 依赖）。

---

## 5. 探针与工程经验教训（本 session 新增，务必继承）

### 5.1 内核指针绝对禁止清字节掩码（sec259 data abort 已完全定案）

- UniXNU 内核指针顶字节就是 `0xff`（形如 `0xfffffff5dee12e80`，顶 3 字节都是 `ff`）。
- D87 用 `& 0x00ffffffffffffffULL` 想“去 PAC”结果把 byte0 的 `ff` 清成 `00`，变成 `0x00fffff5dee12e80`。后续 `get_machthread(uth)` → `_get_threadtask`（`nm` 基址 `0xfffffff00bb45c40`，函数体 `+0x14` 处机器码 `f9427413` = `ldr x19, [x0, #0xe8]`）读取坏 `x0+0xe8` 触发 data abort，`FAR = 0x00fffff5dee12f68` 与 `0x00fffff5dee12e80 + 0xe8` 分毫不差。
- **铁律**：内核结构体指针（`uth`、`tqe_next`、`thread_t`、`wmp`）保持完整 64 位原值传递与比较，只判断 `ptr >= 0xffff000000000000ULL` 做合法性过滤；PAC/去高位掩码 `& 0x0000ffffffffffffULL` **只能用于用户态地址**（`ts.pc`、`ts.lr`、`ts.sp`）。sec260 按此修改后零 data abort 跑满 120s。

### 5.2 D88 采样仍存在的局限（下一轮改进方向）

- 每个 OD 快照都调 `for (q=1; q<=900; ++q) proc_find(q)`（900 次 `proc_find` 锁操作）+ map 首建 slide 遍历 + 遍历 8–9 个 `uth`，导致单次循环开销大：整个 120s 窗口 428 个 loop 只产出了 **11 个有效 OD 样本**，平均 ~10s 才采到一次有效 OD 样本——所以抓不到 `<1s` 的 `stg=6→7` 窗口。
- 下一轮若要抓 `stg=6→7` 的主线程调用栈：
  1. **大幅降低找 OD 开销**：找到一次 OD 后缓存其 `proc` 指针（释放时机注意 `proc_rele` 与有效性校验，或直接只在桥接 rescue 循环里按 `p_comm` 单遍扫一次短链表/缓存 pid），不要每轮做 900 次 `proc_find`。
  2. **用 `ts.fp` 回溯帧链**：D88 只打印 `pc/lr` 且 `lr` 常落在非返回点位置（如 `0x181633f58` 是函数序言 `stp` 指令），单看 `pc/lr` 不可靠。应打印 `ts.fp`，并用 `opd_m2_read_user(map, fp, ...)` 读 `[fp]=prev_fp, [fp+8]=lr` 回溯 8–10 层（校验 `prev_fp > fp` 且对齐、间隔合理），打印每层 `lr-4`（调用指令地址），再离线用 OD slide（注意减去 `od_slide` 只对落在 OD text 段的地址）或 `_dsc_va.py` 还原共享缓存函数。
  3. **抓共享缓存函数名的现成工具**：`/work/tools/_dsc_va.py <va1> <va2> ...` 可直接从 `SystemOS.raw.dmg` 的 dyld subcache 反汇编任意用户 `pc` 地址（本 session 已实测可用，`shared cache slide=0`——反汇编出来是对齐 `pacibsp` 序言与正确分支目标即可验证）。`/System/Library/dyld/dyld_shared_cache_arm64e.symbols` 在 DMG 里不存在，不要去找。
- **D88 已验证可用的安全写法**保留在 `_g2_swcomp98_patch.py` 的 `OPD_D88_BEGIN..END` 块中：`s_idx` 仅在找到 OD 后递增（空转 `IOSleep(250)` 不计数）、`opd_d6_kread_safe` 读内核 `uth` 链表（`p_uthlist` 在 `proc+144`、`uu_list.tqe_next` 在 `uth+280`、`uu_wmesg` 在 `uth+384`）、`get_machthread` 返回 `th` 检查 `>= 0xffff000000000000ULL` 后才调 `machine_thread_get_state`。这些部件下一轮可直接复用。

### 5.3 其他已验证结论（不要重复踩坑）

- `log show`（任何参数/谓词）在此桥接环境退出码 65（`0x4100`），抓不到 OD/WS 日志，**禁止再浪费时间**。
- `opd_d57_probe` 的端口解码不可靠；可靠的端口/服务查看方法是 D21 的 `opd_d19_is_table` + `opd_d13_d36` + `opd_d43_sname_of`（D84/D85 的 `scan_ports` 写法）。
- 内核 `.nm`（`llvm-nm -m`）里有类型为 `S` 的伪地址/绝对符号条目（如 `_get_threadtask` 曾显示为 `S 0xfffffff00bb45c40` 却在 `.dis` 里查不到对应 label）；符号匹配务必过滤 `p[1].startswith("(__TEXT_EXEC")` 并用 `__TEXT_EXEC` 段 VA 区间 `0xfffffff008b40000`–`0xfffffff00c3f...` 核对。KASLR 每轮变，跨轮比地址必须先求当轮 slide；page 62 里 `+2232` 的 `fmt_va` 是 panic fmt 格式串运行时地址，可用来对 `__PRELINK_TEXT` 内字符串求 slide。
- OD 自带字符串验证：`od_arm64.macho` 的 `od_cf.dis` 已带大部分 `; STR="..."` 注释，CFString 槽指针在二进制里解引用后可能带高位 tag/PAC，多试几个候选地址即可。

---

## 6. 下一轮（sec261 / swcomp99）建议实施方案

用户偏好：每轮稳一次回 `_a` + 一轮拿决定性数据；避免慢探针和无谓重启。目前有了 `RB_PANIC` 拦截，**每一轮都能安全拿满 120s 窗口并干净回 `_a`**，可以大胆安排高密度只读采样。

### 推荐方案 D89-A（首选，纯只读 OD 内存直查 `/Search` config，单轮定①/②/③）

1. 从 `BK/kern_exec.c.swcomp66` 起打补丁：
   - `mach_msg.c` ← `mach_msg.c.orig`、`kern_event.c` ← `kern_event.c.d31_orig` 恢复干净版（照 `_g2_swcomp98_patch.py` 开头做法）。
   - VFS 守卫与 `kern_xxx.c` OD `RB_PANIC` 守卫直接复用 `_g2_swcomp98_patch.py` 的代码；**在 `OPD_RB_PANIC_BLOCK` 打印里顺手加一个单调时间值**（例如读 `cntpct_el0` 或 `mach_absolute_time()`），这样能与 D89 样本时间精确比对出从 stage 6/7 到失败的毫秒数。
2. D89 独立采样线程（`kernel_thread_start` 挂在 `iter==0` 或首次 `iter` 后均可，预算用“找到 OD 后的采样次数”计，如 `s_idx < 60`）：
   - 找到 OD（`p_comm=="opendirectoryd"`）后算 `od_slide`（复用 D88 中 `cached_slide` 的 map 遍历 + `0xfeedfacf` + `vs+0x4726c` 处 `0xd503237f`/`0xd105c3ff` 校验代码，直接照抄 D88 已验证段）。
   - 在 `stg >= 5` 时执行只读探测：
     - `S = read_u64_user(map, 0x100094078 + od_slide)`，打印 `S`；读 `[S .. S+0xc0]` 观察树/表根指针。
     - 按 `S+0x88` 为 RB 树根尝试离线先确认 `_rb_tree` 布局（离线可做：在 `od_cf.dis` 或 PLT `0x100064444` `_rb_tree_iterate` 指向的实现里读它的节点字段偏移——若 `_rb_tree_iterate` 是 OD 内部实现或 `libSystem` 实现，离线 5 分钟就能确定 left/right 子节点在节点结构里的偏移，然后内核只读 DFS 遍历树，每个节点 `config+0x48` 解 CFString，打印所有节点名、`config` 地址、`config+0x150` flags、`config+0x154` u32！）**建议先离线把 `_rb_tree_iterate` 节点指针偏移查清（10 分钟内搞定），再写树 DFS**，这比盲猜邻域干净得多。
     - 若 `flags` 显示 `/Search` 存在但非 online：顺带只读 `Search.plist` 对应的 config option / 模块字段，或看 `search.bundle` 是否已 `dlopen`（`od_module` 相关字段可在 `_odmodule_find` 里查）。
3. 若 D89-A 顺带还能做一次 D89-B（抓栈验证）：仅当检测到 `stg==6` 且尚未打 `RB_PANIC` 时，以 ~50ms 间隔连采 30 次，打印 `ts.fp` 链上 8 层 `lr-4`（未滑移或带 slide 原值均可，离线统一按 `sl` 还原），专门抓 `_odpidinfo_copy_node_internal` 的栈帧（预期 OD 内地址滑移后 `pc` 落 `od_slide + 0x10002fe00..0x100030140` 或 `_odnodeconfig_is_online` `0x10003faf4` 附近）。

### 构建与刷测命令（已验证模板）

- `_mk_build99.py` 从 `_g2_build98_container.py` 字符串替换文件名/`.nm`/`G2_swcomp99_ALL_VERIFIED_OK` 与 `b"OPD_D88S s="` 断言字节串，往 `old_shas` 追加上一代 SHA，并断言 `swcomp86..98` 都在；删改动对应 `.o`（`kern_exec.o`、`kern_xxx.o`、`vfs_syscalls*.o`）。
- 必须先单独跑 `python3 /work/tools/_g2_swcomp99_patch.py` 与 `python3 /work/tools/_run_syn96.py`（或 `_run_syn95.py` 同款三文件语法门禁），**确认退出码 0** 后再跑 `python3 /work/tools/_mk_build99.py`，最后用 `docker exec -d` 启动 build：
  `docker exec -d opd2405-build sh -c 'rm -f /work/tools/_g2_build99.out; cd /work && python3 -u /work/tools/_g2_build99_container.py > /work/tools/_g2_build99.out 2>&1; echo "EXIT=$?" >> /work/tools/_g2_build99.out'`
- 约 280–300s 完成，确认 `G2_swcomp99_ALL_VERIFIED_OK <sha>` 与 `EXIT=0`。
- 刷测（PowerShell `run_in_background: true`，完成后 `TaskOutput` block 等待）：
  `& $py "$R\tools\_g1_run_launchd.py" "sec261_d89_swcomp99" "$R\tools\boot-p0-g2-swcomp99.img" 120 *> "$R\tools\run_sec261.out"`
  完成后读 `log_sec261_d89_swcomp99.txt` 并确认 `G1_RUN_DONE` 的 `post_state` 为 `slot=_a, uid=0, boot_completed=1`、`ok=true`（若出现新 panic，查 `_pull_sec261_d89_swcomp99.bin` 的 `62*4096` page 62 `OPDPEV02`）。

---

## 7. 镜像 SHA、脚本与产物清单

### 已构建验证且实测过的镜像（`R\tools\` 与容器 `/work/tools\` 都有）

- `swcomp93`：`2aabde53e0acc2f02fd1840d95538d353c6182d34d773f035e00ed79ef32ac39`（VFS 守卫 + `OPD_BSHIDE` + D82）
- `swcomp94`：`7084087f1c853bb4eeb075b40f5ec369ccab5738a4e5d1add1891131204f47e7`（VFS 守卫 + D84）
- `swcomp95`：`cd3b07356a4147d0dfe87ee13c91bcfa3749e16120f54d1423eafe81b071ba6d`（VFS 守卫 + `RB_PANIC` 拦截 + `odLogLoop` + D85）
- `swcomp96`：`5263d22525547e2344a000ccc963ee1d360078d492512a3e111890804fc25ba0`（D86 慢采样，勿重刷复用慢探针）
- `swcomp97`：`58a4a20c70b63367c9fdafca3d7166b816c5df16cf4c54d6145a97f2b3e64fde`（D87 有内核指针误掩码 bug，**禁止再刷**）
- `swcomp98`：`a4209286d98f23d07f8f4e2a8f70fdade92e9dc9c3ddf18e277e5bc1ab2f2208`（D88 修复版，本轮 sec260 实测干净回 `_a`；镜像本身 `boot-p0-g2-swcomp98.img` 仍可作已知稳定对照重刷，不含任何 `swcomp97` 的坏指针代码）
- 旧黑名单（`swcomp84/85/81/73/74`）继续禁止刷。
- 更新 `_mk_build99.py` 的 `old_shas` 时把 `swcomp86..98` 已收录的保留，再补上 `swcomp98`（`a4209286...`）即可（注意 `_mk_build98.py` 只往 `old_shas` 加到 `swcomp97`，检查 `swcomp98` 键是否已存在避免重复键语法错误——Python dict 字面量重复键虽不报错会覆盖，但最好断言唯一）。

### 关键脚本与文件（均在 `/work/tools` ↔ `R\tools`）

- 本 session 补丁/构建/门禁：
  - `_g2_swcomp93_patch.py` ～ `_g2_swcomp98_patch.py`（**最新最干净的 VFS 守卫 + OD `RB_PANIC` 守卫 + 安全 D88 代码都在 `_g2_swcomp98_patch.py`**）
  - `_mk_build93.py` ～ `_mk_build98.py`、`_g2_build93_container.py` ～ `_g2_build98_container.py`
  - `_run_syn93.py`、`_run_syn95.py`、`_run_syn96.py`（检查 `kern_exec` + `kern_xxx` + `vfs_syscalls` 三文件 `-fsyntax-only`，成功输出 `ALL_SYN96_OK`）
- 逆向与符号工具（容器 `/work/tools`）：
  - `_od_stub_map.py`：`STUB_MAP` dict（PLT stub VA → 符号名，525 个，本 session 验证多次准确；注意 PLT 跳转到 `___xpc_uuid_get_bytes+offset` 之类的 objdump label 只是最近符号标注误差，**一律查 `STUB_MAP` 拿真实 PLT 函数名**，本 session 用 `od_cf.dis` 直读 label 会被 `_xpc_uuid_get_bytes+0x...` 误导，查 `STUB_MAP` 后才确认出 `_dispatch_barrier_sync`/`_dispatch_group_wait`/`_dispatch_walltime` 等真名！）。
  - `_dsc_va.py <addr...>`：直接反汇编 `SystemOS.raw.dmg` dyld 共享缓存中的用户地址（本轮验证共享缓存 slide=0 可用）。
  - `od_cf.dis`（OD 全量带字符串注释反汇编）、`od_arm64.macho`（arm64 slice）、`_open_node_or_panic.dis`、`_copy_node_internal.txt`、`_inner_open_block.txt`、`_search_funcs.txt`、`search_mod.macho` / `search_mod.dis`。
  - 分析脚本：`_an_sec260.py`（解析 D88/D88S/D88T/RB_PANIC 并统计热点）。
- 刷测原始记录（`R\tools\`）：
  - `sec255_d82_swcomp93`、`sec256_d84_swcomp94`（对应 `log_*.txt`、`_pull_*.bin`）
  - `sec257_d85_swcomp95`（`log_sec257_d85_swcomp95.txt`：首次验证 0 panic + 9 次 `/Search` 重启 + `window end el=120s`）
  - `sec258_d86_swcomp96`、`sec259_d87_swcomp97`（`_pull_sec259_d87_swcomp97.bin` page 62 含 data abort 现场）
  - `sec260_d88_swcomp98`（`log_sec260_d88_swcomp98.txt`、`_pull_sec260_d88_swcomp98.bin`、`run_sec260.out`）

### 已核实的结构/全局偏移速查

- `proc`：`p_pid` 在 `+96`、`p_uthlist`（`tqh_first`）在 `+144`；`uthread`：`uu_list.tqe_next` 在 `+280`、`uu_wmesg` 在 `+384`。
- OD 全局（未滑移 VA，用前加 `od_slide`）：
  - `startup_stage`：`0x100093f00`（u32）
  - `gBaseSystem`：`0x10009417c`（u32）
  - `cache_mod`：`0x100094190`（u64；`bundle` 在 `[cache_mod+0x78]`）
  - **`_odsession_default` 单例指针槽**：`0x100094078`（u64；once token 在 `0x100094070`）
  - session `S` 内 config RB 树入口：`S + 0x88`（`_rb_tree_iterate` 第一个参数地址）
  - `ODNodeConfig`：`name CFString` 在 `+0x48`、`is_online` 读的 flags u32 在 `+0x150`（online 判据 `(flags&5)==4`）、`statecheck group` 在 `+0xd0`、`config queue` 在 `+0xa8`、open 节点链表在 `+0x178`/`+0x180`、`config+0x154` 为相邻 flags 字段（`find_and_retain` 块检查 bit10，置位时会走 `_od_release` 并放弃该 config）。
- OD 关键函数 VA（未滑移）：
  - `_daemon_startup` stage 6 写点 `0x100048010` → `/Local/Default` `__open_node_or_panic` 调用 `0x100048020` → `gBaseSystem` 读 `0x10004807c` → 正常分支 `0x1000480f0` → stage 7 写 `0x100048160` → `/Search` `__open_node_or_panic` 调用 `0x100048170` → stage 8 `0x1000481d4` → `_augmentation_initialize` `0x100048238` → stage 9 `0x100048240` → `_odcache_module_load` 调用 `0x10004828c` → stage 10 `0x100048298`。
  - `__open_node_or_panic`：`0x1000487a4`（NULL 出口 panic 调用在 `0x1000488c0`）
  - `_odnode_open_name_with_options`：`0x1000197bc`
  - `_odpidinfo_copy_node_internal`：`0x10002fde4`（`find_and_retain` `0x10002fe64`、`is_online` `0x10002fe78`、外层 barrier_sync `0x10002ff08`、`connection setup timeout` group_wait `0x10002ff60`、返回节点 `0x100030104`）
  - 外层 barrier 块：`0x100030140`；内层 RB 树复用/新建块：`0x10003032c`；request 完成 block 之一：`0x100030588` / `0x1000305ec`
  - `_odnodeconfig_find_and_retain`：`0x100041f60`（内部查找块 `0x1000421d8`、`_rb_tree` 查值块 `0x1000422d4`、其中 `_odnodeconfig_load_if_necessary` 在 `0x10003db38`）
  - `_odnodeconfig_is_online`：`0x10003faf4`（`__odnodeconfig_start_statecheck` 在 `0x10003cb58`）
  - `_odsession_default`：`0x100056c98`
  - `_od_panic`：`0x10005f0d0`
  - PLT（查 `_od_stub_map.py` 核实）：`_dispatch_barrier_sync` `0x1000637c4`、`_dispatch_walltime` `0x1000639e4`、`_dispatch_group_wait` `0x100063864`、`_dispatch_group_create` `0x100063824`、`_dispatch_group_enter` `0x100063834`、`_dispatch_sync` `0x1000639b4`、`_rb_tree_iterate` `0x100064444`、`_CFEqual` `0x100062e34`、`_lstat` `0x100063f54`、`_reboot_np` `0x1000644a4`。
- OD Mach-O slide 验证（内核 `opd_m2_read_user` 读）：候选 `vs` 满足 `mh[0]==0xfeedfacf` 且 `vs+0x4726c` 处 8 字节为 `0xd503237f`/`0xd105c3ff`（低字 `mb[0]==0xd503237f`、高字 `mb[1]==0xd105c3ff`），则 `od_slide = vs - 0x100000000`。用户态地址减 slide 要确认落在 OD text 区间 `[od_slide+0x100000000, od_slide+0x1000c0000)`，不要对共享缓存地址乱减 OD slide。
- page 62（`_pull` 偏移 `62*4096 = 253952`）`OPDPEV02` 布局：`+0` magic；`+8` 起 8 个 qword meta（`[2]=esr, [3]=far, [4]=elr`）；`+256` 可读摘要 `MSG=[...] BEST_COMM=[...]`；`+1280` fmt 缓冲；`+1536` 原始栈 64 qword；`+2232` `fmt_va`；`+2304` msg；`+3968` best caller `{p,pid,instk,comm}`。注意 page 62 是持久页，只在 panic 时写入、不清除，判读前先看本轮 log 是否真有 panic 以及 `opdlog_seq`/内容新旧。

---

## 8. 用户红线与禁止方案（完整继承，不得违反）

- 只刷 `boot_b`；绝不改 `libShengUfs.a`、`MtkUfsDriver.cpp`；恢复 SHNGROOT 只走原装稀疏分片脚本，绝不整包 dd `userdata`、绝不清 `/data`。
- 禁全局关 AMFI/CS；**不改 Apple 二进制代码页**（包括 OD/库函数的代码页）；不 bindfs `/usr`；不替换 `posix_spawn` job 可执行文件；不改磁盘上的 plist/数据文件来伪造成功。
- `boot args` 与 `patch_unixnu_toml.py` 保持一致（含 `smp=1`、`opd-ws-swcomp=1`）；`pcb.c` 与 `libArmCpu.a` 锁死（只读源码查偏移可以，绝不编辑）。
- G2 通过前绝不强开 GOP 切屏、不画假图标/假壁纸。
- 已验证失败/禁止重做：
  1. 跨服务端口队列搬 `w00t`（D64b 致 OD `exit 0x5` SIGTRAP）；
  2. 手工摘改 `ipc_kmsg` 链表指针；
  3. 注入 `MACH_RCV_TIMED_OUT`；
  4. 在 `mach_msg_trap_receive` 入口无差别改 `PORT_DIED`；
  5. 全局/频繁唤醒 `iot=0/2/5/10` 端口（崩 daemon）；
  6. 桥子 shell 跑 `launchctl`、动 `watchdogd`；
  7. 探针内百万次慢速单 qword 页表读；
  8. 伪造 RPC 回包/超时（libdispatch 忽略或放大重试）；
  9. PAC/线程注入伪造用户线程、强改 Apple 代码页、`pcb.c`/`libArmCpu.a` 编辑、跨端口搬 `w00t`、改 `ipc_kmsg` 链表、伪造 RPC 回包/超时；
  10. `log show` 路线（退出码 65 全空，已验证无用）、D57 端口扫描判服务有无、不带保护地把错误掩码后的指针传给 `get_machthread`/`machine_thread_get_state`、G2 未到时把 `RB_PANIC` 拦截当成最终修复交付。
- 用户偏好：每轮稳一次回 `_a` + 一轮拿决定性数据；不喜欢慢探针触发看门狗、不喜欢无谓多轮重启。当前有 OD `RB_PANIC` 拦截护航时单轮 ~252s 稳定回 `_a`，但仍应保证探针轻量、只读优先。
