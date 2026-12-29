# Mali-G615 (OPD2405 / MT6897) 并行驱动集成指南与状态报告

> 并行开发边界声明：本次全部新建与修改均严格限制在 `drivers/MaliG615/` 目录内。未运行任何 `adb` / `fastboot` 命令，未修改 `board.toml`、`opd2405_defconfig`、`xnu-work`、主线构建脚本或 `patches/xnu/series`，未运行全量构建或链接内核（`xnu-work/bsd/kern/bsd_init.c` 钩子补丁仅在 `build_check/patch_dryrun/` 隔离副本上验证 `git apply` 通过，原文件逐字节未变，验证结果见 `build_check/patch_dryrun_result.json`）。

---

## 1. 完成状态与第 1/2/3 批交付结论

| 批次 | 任务项 | 状态 | 验证证据 |
|---|---|---|---|
| 第 1 批 | `mali_csffw.bin` -> `src/mali_csffw_blob.h` | 完成 | 长度 `290816` (`0x47000`)、声明变量 `mali_csffw_bin_len = 290816U` 与 `mali_csffw_bin[]`；SHA-256 `81bef7649fc3c056fae347c4511dd9d2f80f081dc07ac6c4ad9c8fbb7c302f56`；头文件解析回字节后与 `.bin` 逐字节 `memcmp` 一致（`build_check/fw_blob_verify.json` + `build_check/offline_parser_test.log`） |
| 第 1 批 | `src/OpdMaliRegs.h`、`OpdMaliGpueb.{h,cpp}`、`OpdMaliCore.{h,cpp}` | 完成 | 纯 C++ 驱动类 + `extern "C"` 入口，不依赖 IOService metaclass 或 `__mod_init_func`；默认不启用，仅 `-opd_mali_probe` / `opd_mali_probe` 开启；全代码 `while` 循环为 **0**、死循环为 **0**、`panic` 调用为 **0** |
| 第 1 批 | GPUEB 上电 L0 + LPAE AS0 + CSF MCU `GLB_PING` L1 | 完成 | 序列与 Boot 62 实测通过的 `Tb375fcMaliProbe.cpp` 对齐，并叠加 OPD2405 本机主线 CG171/CG194 实测约束（`CMD_COMMIT target=1`、6 项 working table `idx=5` 安全档、拒绝 `TARGET_STACK`） |
| 第 2 批 | 单文件交叉编译自查（`-c`，不跑全量构建） | 通过 | 容器 `opd2405-build` 内 `clang-24`（`arm64e-apple-ios27.0`）编译：`OpdMaliGpueb.cpp` -> `.o` 99,296 B（`rc=0`），`OpdMaliCore.cpp` -> `.o` 431,472 B（`rc=0`），开启 `-Wall -Wextra -Werror -Wshorten-64-to-32` 零告警；日志在 `build_check/*.compile.log`、`compile_summary.json` |
| 第 2 批 | 离线固件解析器单元测试 + 归档与链接闭合验证 | 通过 | 本机 `g++` 实跑测试全 PASS（`build_check/offline_parser_test.log`）；`llvm-ar` 打包 `libOpdMali.a` 成功；`ld64.lld` `-force_load` bundle 链接检查：内部符号未解析数 **0**，外部未定义符号恰好 **17** 个且**全部 17 个都在已编译的内核 `.o`/`.cpo` 中找到了定义**（`build_check/link_closure.json`） |
| 第 3 批 | 3 个关键问题核实 + 集成 patch 建议 + `STATUS.md` | 完成 | 见第 3、4、5 节；附带已验证可 `git apply` 的补丁文件 `patches/0001-opd2405-mali-probe-entry.patch` 和参考构建脚本 `tools/build-opd-mali.py` |
| 第 4 批 | 第 2 层 UAPI 设计文档 | 未执行 | 按你的明确指令“现在开始做第 1、2、3 批任务”，第 4 批本轮不做 |

---

## 2. 文件清单（全部位于 `drivers/MaliG615/`）

### 驱动源码（第 1 批核心交付）
- `src/mali_csffw_blob.h` — 自动生成的固件数组（12 字节一行），含长度与 SHA-256 注释；`static_assert` 在 `.cpp` 中锁定长度。
- `src/OpdMaliRegs.h` — 纯 C++ 头（仅依赖 `<stdint.h>`、`<stddef.h>`）：
  - GPUEB GPR/mbox/MFG 物理基址与偏移、32 字节 IPI 消息结构体（`OpdGpuebIpiMsg` 含 `static_assert(sizeof==32)`、`offsetof(u)==16`、`alignof(u)==8`）。
  - GPU/MCU/L2/中断/MMU AS0 寄存器偏移、LPAE 页表属性位、`AS0_MEMATTR = 0x4c4c4c4c8c4c8f4c`、`AS0_TRANSCFG = 0x010001c6`。
  - CSF global/csg/cs/ringbuf 描述符结构体（尺寸与关键字段偏移 `static_assert`）与纯函数固件段解析器 `opdParseCsfFwSections()`（跳过 `PROT` 位 5 段，检查容器 magic、表边界、`esize` 4 字节对齐与上限、VA 4K 对齐与窗口上界、初始数据不越界）。
- `src/OpdMaliGpueb.h` / `src/OpdMaliGpueb.cpp` — `OpdMaliGpueb` 类：
  - `mapRegions()` 非缓存映射 4 个 MMIO/共享窗口（含覆盖 GPR13 与 mbox0 SRAM 的同一 4K 页 `0x13c2f000`）。
  - `probeAndLatchMagic()` 纯只读预检并打印 `GPR13 / LP_STATE / TX_STS / RX_STS / mfgcfg` 原值，拒绝 0 magic（默认也拒绝非 `0x02812969` 的值，`opd_mali_any_magic=1` 可放宽）。
  - `initSharedMem()`、`powerControl()`、`commitGpuOpp()`（无 target 形参，硬编码 `TARGET_GPU(1)`；`sendIpi()` 内部还有第二道防线拒绝任何 `COMMIT` 发往非 `target=1`）。
  - `holdBg3dGateOn()` 通过 BG3D gate SET 寄存器（写 1 使能方向）持有 BG3D 时钟门并回读 STA。
  - `sendIpi()` 8-word mbox 收发：清陈旧 RX 挂起位 -> 有上限 TX 忙等待（50 ms）-> 写 8 word + `dsb sy` -> 写 `IRQ_SET` -> 轮询 `RX_STS`（显式毫秒上限，10–2000 ms 封顶）-> 读 RX 8 word + 写 `IRQ_CLR`。超时返回 `-110` 并打印，绝不死等。
- `src/OpdMaliCore.h` / `src/OpdMaliCore.cpp` — `OpdMaliCore` 类与对外入口：
  - `extern "C" void opd_mali_probe_entry(void)`：默认无参数只打印一行并返回；带 `-opd_mali_probe` 时 `kernel_thread_start` 派生工作线程并立即 `thread_deallocate` 返回（原子 CAS 防重入）。
  - `extern "C" int opd_mali_bringup_sync(void)`：供主线程/诊断同步调用的入口（同样 `stage=3` 安全档）。
  - 诊断导出变量（`opd_mali_diag_result`、`stage`、`gpr13`、`gpuid`、`ping_ok`）：屏幕日志滚屏后仍可用调试器直接读内存查看结果。
  - **MCU 生命周期内存安全**：`OpdMaliCore` 实例通过 `IOMallocData` + placement new 分配一次并永久保留（绝不析构），因此 `fArenaDesc` 固件 arena 描述符与 MMIO 映射永不释放，MCU 运行所需的代码页、栈页与 4K 页表始终物理驻留。

### 工具、补丁与验证产物
- `tools/convert_firmware.py` — 生成 blob 头文件并做字节级 round-trip 校验。
- `tools/make_hook_patch.py` — 生成 `bsd_init.c` 钩子补丁并在隔离副本验证。
- `tools/build-opd-mali.py` — **供主线参考的归档脚本模板**（主线可自行复制到设备包 `scripts/`，本轮未代放）。
- `tools/collect_evidence.py` — 源码行号证据采集脚本，原始输出在 `build_check/evidence_lines.json`。
- `patches/0001-opd2405-mali-probe-entry.patch` — `git apply --check` 已验证通过的 `bsd_init.c` 启动钩子补丁。
- `build_check/` — 交叉编译 `.o`、`libOpdMali.a`、`args.json`、`compile.log`、`compile_summary.json`、`link_closure.json`、`fw_blob_verify.json`、`offline_parser_test.log`、`patch_dryrun_result.json`、测试脚本等自查产物（全部留在本目录，未写入任何主线 `build/` 目录）。
- `reference/UniXNU-tb375fc-mali/` — 浅克隆的 Boot 62 参考实现仓库（只读参考）。

---

## 3. 任务书 3 个关键问题核实结论（附源码与行号证据）

路径简写：
- `XNU` = `repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work/`
- `MAINL` = `repos/opd2405-mainline-src/opd2405-mainline/kernel/`
- `TB` = `drivers/MaliG615/reference/UniXNU-tb375fc-mali/drivers/gpu/Tb375fcMaliProbe.cpp`
- `KIT` = `unixnu-opd2405/package/MtkUfs/MtkUfsDriver.cpp`

### 问题 1：XNU 下 MMIO / Cache 维护 / 固件接口 API 怎么用？

**结论**：用 `IOMemoryDescriptor::withPhysicalAddress` + `map(kIOMapAnywhere | kIOMapInhibitCache)` 做 MMIO 非缓存映射；用 `IOBufferMemoryDescriptor::inTaskWithPhysicalMask` + `prepare()` + `getPhysicalSegment` 取物理页地址；cache 维护用 arm64 内联 `dc cvac` / `dc civac`（EL1 可用，不经过 PAC 鉴权），L0 阶段纯轮询不 attach 中断。所有 API 在 XNU 源码树中均已核实，并通过真实内核交叉编译验证。

具体证据与避坑点：

1. **MMIO 映射**
   - `XNU/iokit/IOKit/IOMemoryDescriptor.h:540` 声明 `static OSPtr<IOMemoryDescriptor> withPhysicalAddress(...)`。
   - `TB:160` 用 `IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut)` + `map(kIOMapInhibitCache)`；`KIT:235-237` 和 `1146-1148` 用 `IODeviceMemory::withRange` / `withPhysicalAddress` + `map(kIOMapAnywhere | kIOMapInhibitCache)`。
   - 我们的代码统一使用 `kIOMapAnywhere | kIOMapInhibitCache`，MMIO 读写用 volatile 指针加 `dsb ld` / `dsb st` 屏障；64 位寄存器用 lo/hi 两次 32 位写（对应 `MAINL/drivers/gpu/drm/panthor/panthor_device.h:650-654` 的 `gpu_write64`）。
   - `kmem_io` 空间足够：设备包已有补丁 `unixnu-opd2405/patches/xnu/0011-opd2405-kmem-io-128m.patch:8` 将 `kmem_io` 扩到 128 MiB，本驱动全部 MMIO 映射合计不到 2 MiB。
   - `IOMemoryMap` 没有独立的 `IOMemoryMap.h` 头文件，完整类定义在 `IOMemoryDescriptor.h:919`（第 949 行 `getVirtualAddress()`）——编译自查时已实测确认。
   - `kern/misc_protos.h` 是私有头、不在 `EXPORT_HDRS/osfmk` 中，因此我们用显式 `extern "C" int printf(const char *, ...)` 声明（`printf` 符号已确认在内核目标文件中存在）。

2. **缓存一致性（Cache Maintenance）与 arm64e**
   - `XNU/osfmk/arm/caches_internal.h:67` 声明 `CleanPoC_DcacheRegion`，`:82` 声明 `FlushPoC_DcacheRegion`（`:76` 还有 `CleanPoC_DcacheRegion_Force`）。这些属于内核内部非导出符号，为避免对私有头/内部符号路径的依赖，我们采用 `TB:203` 同款的内联汇编：
     - 页表与固件段装载后：`dc cvac`（clean 到 PoC，64B cache line 步进，不 invalidate 干净行）+ `dsb sy` + `isb`。
     - 读取 MCU 写入的 `control` / `ack` 字段前：`dc civac`（clean+invalidate 到 PoC）+ `dsb sy` + `isb` + `dsb ld`。
   - `dc cvac` / `dc civac` 是数据缓存维护指令，**不属于指针认证保护对象**，在 arm64e 的 EL1 正常执行。
   - **PTE 层的一致性保证**：CSF 共享接口段（`0x04000000` 段，`cache_mode=3` 但 `flags&0x10` 非 0）按 `TB` 策略映射为 `AttrIndx0`（`0x4c` = Non-Cacheable）+ Outer Shareable，因此 CPU 对该窗口的读写本身就不进 cache，cache 维护指令只是额外保险。
   - `SCTLR_EL1` 的 `UCT`（bit15）与 `UCI`（bit26）在 L0/L1 **不做修改**（共享窗口已走 NC PTE，轮询不需要 EL0 cache 指令）。留到后续第 2 层 EL0 UAPI 时，再由主线在平台级统一确认是否需要打开 `UCT`/`UCI`。

3. **Arena 分配与物理地址获取（32 位接口陷阱）**
   - `XNU/iokit/IOKit/IOBufferMemoryDescriptor.h:261` 文档明确建议 32 位寻址硬件传 `physicalMask = 0x00000000FFFFFFFFULL`（限制物理页落在 4 GiB 以下，本机 1–4 GiB 区间有 3 GiB 内存可用）；`:264` 为 `inTaskWithPhysicalMask` 签名。
   - `getPhysicalSegment` 在 LP64 下的三参数重载位于 `IOMemoryDescriptor.h:433`（参数 `offset, length, options`）。三参数版本语义见 `:425-430` 注释：返回“给定 offset 字节的物理地址”，**不会触发非 LP64 二参数重载里的 >4 GB panic**（本工程 `__LP64__` 下只存在三参数版本）。我们仍主动用 `physicalMask` 限制在 4 GiB 以下，并逐页检查 `pa != 0`、4K 对齐、`segLen >= 4096`。
   - `OSPtr` 行为：当前编译参数未定义 `IOKIT_ENABLE_SHARED_PTR`，返回裸指针（未定义符号列表里没有 `OSPtr` 构造/析构符号，`link_closure.json` 已证明）。

4. **Boot-arg 解析（`-` 前缀不被剥离）**
   - `XNU/pexpert/gen/bootargs.c:92-108`：`PE_parse_boot_argn_internal` 只在 token 首字符是 `-` 时设置 `arg_boolean = TRUE` 并做布尔参数处理（`:111-122`），随后 `strncmp(args, arg_string, i)` 从 `args` **原样比较，不会剥掉前导 `-`**。`PE_parse_boot_argn` 本体在 `:191-198`。
   - 因此代码同时检查 `PE_parse_boot_argn("-opd_mali_probe", ...)` 与 `PE_parse_boot_argn("opd_mali_probe", ...)`，两种写法都能命中。

5. **线程模型（不卡内核启动、不 attach 中断）**
   - `kernel_thread_start` 在工作线程中执行完整上电流程，入口函数立即返回（`TB:619` 同模式）。`bsd_init.c` 主流程继续推进，不会触发 `XNU/osfmk/kern/startup.c:155-156` 的 120 秒 fbcon 进度看门狗 panic。工作线程结束调用 `thread_terminate(current_thread())`。
   - 所有中断（GPU_INT、MMU_INT、JOB_INT）在软复位前全部写 MASK 屏蔽，轮询 `RAWSTAT`（raw 寄存器不受 mask 影响），纯轮询无需 attach 中断。

---

### 问题 2：固件段里的 `0x04000000–0x08000000` 是物理地址还是 GPU/MCU 虚拟地址？

**结论**：**是 CSF MCU 的虚拟地址（GPU VA，运行在 LPAE AS0 地址空间），不是 CPU 物理地址。** 正确实现是用 `IOBufferMemoryDescriptor` 分配真实物理内存页，再通过 4 级 LPAE 4K 页表把 GPU VA 映射到这些物理页，不能直接把 `0x04000000` 当物理内存去 memset 或读写（那落在 DRAM 基址之下，会踩到非法物理地址或触发总线异常）。

源码与二进制证据：

1. **panthor 官方驱动证据**
   - `MAINL/drivers/gpu/drm/panthor/panthor_fw.c:205-206`：`#define CSF_MCU_SHARED_REGION_START 0x04000000ULL`、`CSF_MCU_SHARED_REGION_SIZE 0x04000000ULL`（区间即 `0x04000000–0x08000000`，共 64 MiB，专为 CSF MCU VM 预留的 VA 窗口）。
   - `:594-599`：校验共享段 `hdr.va.start == CSF_MCU_SHARED_REGION_START` 且 `flags` 带 shared 位（我们的第 8 段恰好满足：`vaStart=0x04000000`、`flags=0xc000001b` 含 bit30 shared）。
   - `:588` 与 `TB:364` 附近：遇到 `CSF_FW_BINARY_IFACE_ENTRY_PROT`（bit5，`0x20`）直接跳过该段（`panthor_fw.c:109` 定义此宏）。本固件第 7 段 `[0x03000000, 0x03040000)` `flags=0x2b` 即 PROT 段，且 `data=[0,0)`，我们的解析器与 TB 一致跳过它，最终装载 **7 个非 PROT 段**。
   - `:911,913`、`:964,966`、`:1024,1026`：`cs_iface/csg_iface/glb_iface` 的 `input_va`/`output_va` 都是 MCU 侧 VA，经 `iface_fw_to_cpu_addr` 减去固件映射 `gpuva` 基址后才得到 CPU 指针——再次证明它们是 GPU VA。
   - `:1529`：`fw->vm = panthor_vm_create(...)` 创建专属于 MCU 的 GPU VM（LPAE 页表），CSF 固件代码与数据全部运行在该 VM 的 VA 空间里。

2. **物理内存与地址对比**
   - 本机物理 DRAM 从 `0x40000000` 起步（12 GiB）：
     - `unixnu-opd2405/dts/opd2405.dts:23-25`：`memory@40000000` / `reg = <0x0 0x40000000 ...>`。
     - `MAINL/arch/arm64/boot/dts/mediatek/mt6897-lenovo-tb375fc.dts:74-76`：同样 `0x40000000`。
     - `unixnu-opd2405/board.toml:179-180`：`ram_phys_base = "0x40000000"`。
   - 固件段的 `0x00400000`、`0x00800000`、`0x00000000` 等更是远低于 `0x40000000` 物理内存起点，只可能是虚拟地址。
   - 任务书提到的 `0x1C000000`（`0010-opd2405-ram12g-start-s.patch:21`）只是内核启动早期 bootstrap 页表映射 12 GiB DRAM 的临时长度钳制（448 MiB），与固件里的 VA 无关。

3. **固件段实测布局（离线实跑 `build_check/offline_parser_test.log` 已核对）**

| 段序号 | GPU VA 区间 | 大小 | flags | cache 属性（PTE 映射） | data 文件范围 | 4K 数据页数 |
|---|---|---|---|---|---|---|
| 1 | `0x00400000–0x00401000` | 4 KiB | `0x09` (RD, CACHED) | WB (`AttrIndx1`) | `0x10c0..0x1140` | 1 |
| 2 | `0x00401000–0x00403000` | 8 KiB | `0x09` | WB | `0x1140..0x2604` | 2 |
| 3 | `0x00000000–0x00001000` | 4 KiB | `0x09` | WB（VA 0 启动向量） | `0x10c0..0x1140` | 1 |
| 4 | `0x00800000–0x00820000` | 128 KiB | `0x0d` (RD, EX, CACHED) | WB + 可执行 | `0x2604..0x173a8` | 32 |
| 5 | `0x02000000–0x02040000` | 256 KiB | `0x8000000b` (ZERO 位) | WB | `0x173a8..0x446e0` | 64 |
| 6 | `0x01000000–0x01040000` | 256 KiB | `0x80000009` | WB | `0x173a8..0x446e0` | 64 |
| 跳过 | `0x03000000–0x03040000` | 256 KiB | `0x2b` (含 PROT `0x20`) | — | 无 | 0（跳过） |
| 8（共享接口） | `0x04000000–0x0400c000` | 48 KiB | `0xc000001b` (SHARED, ZERO 等) | NC (`AttrIndx0` + SH_OS) | `0x45000..0x47000` | 12 |

   - **页数预算**：固件数据页共 `1+2+1+32+64+64+12 = 176` 页；页表页共 `68` 页（L0 页 0、L1 页 1、L2 页 2、L3 表页 3..67 共 65 个 L3 表，覆盖 `l2Idx = 0..64` 即全部 `VA < 0x08200000` 的 L2 区间）。总计 `176 + 68 = 244` 页 ≤ 256 页（1 MiB arena），余量充足。每个 L3 项按实际分配到的物理页地址 `fPagePa[pageIdx]` 填写，**不假设物理连续**（arena 物理页来自 VM 逐页分配，物理不连续也能正确映射）。
   - **叶子 PTE 属性**（与 TB Boot 62 一致）：
     - 基础：`pa & kLpaPtePaMask` + Page 描述符 `0x3` + `AF(1<<10)` + `AP_UNPRIV(1<<6)`。
     - `!(flags & WR)` 时加 `AP_RDONLY(1<<7)`；`!(flags & EX)` 时加 `XN(1<<54)`。
     - `cacheable`（仅 `cache_mode==1`）用 `AttrIndx1`（`byte1=0x8f` = WB），其余用 `AttrIndx0`（`byte0=0x4c` = NC）并置 `SH_OS(2<<8)`。
   - **初始零数据**：第 5/6/8 段 flags 带 bit31 `ZERO`（代码段初始数据位于 `dataStart..dataEnd`，其余页/字节在 arena `memset(0)` 后保持 0；装载逻辑按每 4K 页精确截取 `dataStart + pageOffset` 的数据长度并做边界检查，不会多拷到下一页）。

4. **共享接口初始模板实测（解释启动后的数值）**
   - 共享段初始 64 字节模板（文件 `0x45000` 起）解析为：`version=0`（由 MCU 启动后写入真实版本）、`features=0`、初始 `input_va=0x04002000`、初始 `output_va=0x04006000`、`group_num=8`（8 个 group）、`group_stride=0xa0`。
   - 这验证了 `input_va`/`output_va` 落在 `[0x04000000, 0x0400c000)` 共享段内，且我们的 `sharedCpu` CPU 指针与 GPU VA `0x04000000` 一一对应（CPU arena 本身是一段连续的虚拟内存，物理页逐页映射到连续 GPU VA 后，`sharedCpu + (g - 0x04000000)` 精确对应任一共享段 GPU VA `g`）。代码仍做了完整的偏移与结构体尺寸越界检查后才读写 `req`/`ack`。

---

### 问题 3：GPUEB 当前是否在跑？如何确认 `magic = 0x02812969` 与 mbox 状态？

**结论**：上机前无法在不读取设备寄存器的情况下静态断言 GPUEB 当前一定处于运行态（这必须由真机读取 SRAM GPR13 与 mbox 状态寄存器验证）。驱动已实现“先纯只读探测、确认 magic 后再发命令、任何异常安全退出”的流程，且**严格区分 OPD2405 与 TB375fc 在 GPUEB 未就绪时的处理差异**。

1. **GPUEB 就绪的硬件证据链**
   - GPR13 物理地址：
     - GPUEB `gpueb_gpr_base = 0x13c2fd1c`（`mt6897.dtsi:595`：`<0x0 0x13c2fd1c 0x0 0x64>`），GPR13 偏移 `13*4 = 0x34`（`MAINL/drivers/gpu/mediatek/gpueb/gpueb_power.c:36` `GPUEB_GPR13_OFFSET (13*4)`，`:62` 读取该位置）。
     - 因此 GPR13 精确物理地址 = `0x13c2fd1c + 0x34` = **`0x13c2fd50`**（不是 `0x13c2fd1c` 本身；任务书里 `0x13c2fd1c` 是 GPR 区起始基址）。
     - 代码映射页对齐窗口 `0x13c2f000`（4 KiB），在页内偏移 `0xD1C` 为 GPR 基址、`+0x34`（即页内 `0xD50`）读 GPR13；同一窗口内偏移 `0xD80` 起（`0x13c2fd80`）恰好覆盖 mbox0 数据 SRAM（`mt6897.dtsi:597` `<0x0 0x13c2fd80 0x0 0x280>`，末尾正好到 `0x13c30000`，与 4 KiB 页边界严丝合缝）。
   - mbox 控制寄存器：`0x13c62000`（`mt6897.dtsi:600` 起）——`TX_STS` 在 `+0x00`、`IRQ_SET` 在 `+0x04`、`IRQ_CLR` 在 `+0x74`、`RX_STS` 在 `+0x78`。通道 `IPI_ID_GPUFREQ` 对应 `chan_id=1`，掩码 `(1<<1) = 0x2`。
   - mbox TX/RX 字节偏移 `0x10` / `0xE8` 的双重验证：
     - 规则来自 `MAINL/drivers/gpu/mediatek/gpueb/gpueb_ipi.c:282-290` 的槽位累加（`last_ofs += msg_size`）结合 `mt6897.dtsi` 的 send/recv 表，以及 TB375fc 硬编码常量 `TB:66`（`MBOX_GF_TX_OFF = 0x0010`）和 `TB:67`（`MBOX_GF_RX_OFF = 0x00E8`），两边完全一致。

2. **关于 magic `0x02812969` 的重要细节（诚实说明）**
   - 两份参考代码本身都**不是**硬编码比较 `0x02812969`，而是读取并锁存 GPUEB 固件写入 GPR13 的非零值：
     - 主线 `gpueb_power.c:62-66`：`gpueb_ipi_magic = readl(gpr_base + GPUEB_GPR13_OFFSET)` 锁存后把 GPR13 清 0 作为握手确认。
     - TB375fc `TB:522,528,546`：读 `ipiMagic`，检查 `!= 0` 后赋给 `tx.magic`（且它在 magic 为 0 时会去写 `MFG_RPC` GHPM 寄存器尝试唤醒协处理器，`TB:529-536`）。
   - 我们按任务书要求默认严格检查 `GPR13 == 0x02812969`：
     - `GPR13 == 0`：只打印警告日志并安全退出，绝不发任何 IPI、绝不写 GHPM、绝不复位协处理器、绝不 panic。
     - `0 < GPR13 != 0x02812969`：默认同样警告并拒绝（防止误向未握手的固件发命令）；但提供了可选 boot-arg `opd_mali_any_magic=1`，允许采用与两份参考实现相同的“锁存任意非零 GPR13 原值”策略，方便现场对比排查。
   - **不清 GPR13、不默认清零共享 DRAM**：代码全程不写 GPR13；`INIT_SHARED_MEM` 指向厂商预留区 `0x7fe70000`（`mt6897.dtsi:635-636`，`size=0x4000` 对应 MEM_ID_GPUFREQ 块），默认不清零这块 DRAM（保留 LK/GPUEB 原始现场；如需复刻 TB 的清零行为可加 `opd_mali_zero_shmem=1`）。`INIT_SHARED_MEM` 判据为传输成功且 `return_value >= 0`；若 `sh_magic` 非 `0xBABADADA` 只打警告并继续用 `power_control(1)` 实测检验（主线 `gpueb_power.c:153-173` 同样不以 `0xBABADADA` 为硬判据）。

3. **OPD2405 特有风险规避（务必传达给主线，勿照抄其他平台脚本）**
   - 主线在 CG170/CG171/CG194 阶段已经实机验证过 `power_control(1)` 与 `COMMIT` 的正确用法（`gpueb_power.c:231-264` 以及 `gpufreq_ipi.h:16,27,29`）：
     - `CMD_INIT_SHARED_MEM = 0`，`CMD_POWER_CONTROL = 6`，`CMD_COMMIT = 8`（**7 是 ACTIVE_SLEEP_CONTROL 陷阱，绝不用**，见 `gpufreq_ipi.h:23-29`）。
     - `CMD_POWER_CONTROL` 的 `target = 0`（`TB:561` 与主线一致），`u.power_state = 1`；判据为传输成功且 `return_value >= 0`。
     - **`CMD_COMMIT` 必须在 `power_control(1)` 之后、读 `GPU_ID` 之前执行，且 `target` 只能是 `1`（`TARGET_GPU`）**：
       - `panthor_devfreq.c:225-235` 明确记录 OPD2405 是 `dual-buck = <0>` 单降压域，向 `TARGET_STACK(2)` 提交会被固件拒绝并留下错误的电压/复位状态。
       - 首次实测日志（CG171）证明不做这次 `COMMIT` 时读 `GPU_ID` 为 0，做 `COMMIT(target=1, idx=5)` 后读回 `0xb8a3`。
     - **OPP 索引与功率安全（防 PMIC 硬掉电）**：
       - OPD2405 的 GPU working table 只有 6 项：`{950, 880, 800, 610, 430, 350} MHz`（`panthor_devfreq.c:111`），索引是这张 GPU 表的下标，不是 DT 完整 OPP 表的下标。
       - `idx=5` 对应 **350 MHz**（不是 850 MHz），`panthor_devfreq.c:206` 记录“Boot was verified stable at idx=5 (350MHz)”，`:197-204` 记录了高负载电压越界触发 PMIC 无日志硬掉电的风险（`panthor_devfreq.c:225-235` 亦印证 target 约束）。因此默认用 `idx=5`，`opd_mali_opp` 参数只允许 `0..5`，绝不盲目跑高频 OPP。
   - 绝不写两个高危地址（本任务及主线社区记录过误写这些区域会中断 GPUEB 协处理器运行）：
     - MFG RPC 偏移 `0x30` 附近的控制/睡眠控制寄存器（物理上属于 `0x13f91000` 的 MFG_RPC 块）与 GPUEB 启动控制寄存器（`0x13c60000` 块内的启动寄存器）。驱动源码对这两块区域**没有任何写操作**（唯一接近的写是 BG3D `mfgcfg` 块的 SET 寄存器写 `1`，与 GPUEB 协处理器配置区无关）。
     - 绝不执行 TB 在 `lpState != 1` 时的 GHPM 复位写序列（`TB:529-532`）。

---

## 4. 启动序列总览与关键设计决策

### 默认行为（不带任何新 boot-arg）
调用 `opd_mali_probe_entry()` 后：
- 原子 CAS 确保只执行一次入口逻辑，打印唯一一行（串口/控制台/fbcon）：
  `OpdMali: loaded (idle, use -opd_mali_probe to enable)`
- 立即返回，**不做任何 MMIO 映射或寄存器读写**。

### 带 `-opd_mali_probe`（或 `opd_mali_probe`）时
入口在 <1 ms 内 spawn worker 并返回，worker 按以下阶段推进（可用 `opd_mali_stage=1/2/3` 控制停在哪一阶段，默认 `3` 跑完 L0+L1）：

1. **Stage 1（GPUEB 上电）**：
   - 非缓存映射 GPR/mbox 页、`0x13c62000` mbox 控制区、`0x7fe70000`（`0x4000`）GPUFREQ 共享状态页、`0x13fbf000` MFGCFG。
   - 只读打印 GPR13、LP_STATE、TX_STS、RX_STS、mfgcfg 原值 -> 检查 magic -> `INIT_SHARED_MEM` -> `power_control(1)`。
2. **Stage 2（时钟/OPP 提交 + GPU_ID 验证）**：
   - `CMD_COMMIT(target=1, idx=5)`（`target=1` 硬编码） -> `holdBg3dGateOn()`（写 `mfgcfg+4 = 1` SET bit0 持有 BG3D 时钟门，回读 STA；若仍为 0 打警告但不跳过 GPU_ID 检查） -> 映射 GPU MMIO `0x13000000`（映射长度 `0x90000`，覆盖 `0x80000` 的全局 doorbell，远小于 `0x480000` 合法窗口） -> 读 `GPU_ID`、`SHADER_PRESENT`、`L2_FEATURES`、`MMU_FEATURES`、`AS_PRESENT`、`CSF_ID`。
   - 校验 `GPU_ID != 0` 且高 16 位为 `0xb8a3`（`0xb8a3xxxx` 前缀），不符则打印并直接放弃后续 CSF 启动（不软复位、不 panic、不重启）。`stage=1` 可只看 Stage 1，`stage=2` 可停在 `GPU_ID` 验证。
3. **Stage 3（LPAE AS0 + CSF MCU + `GLB_PING`）**：
   - 屏蔽 GPU/MMU/JOB 中断 -> 软复位 `GPU_CMD=0x101` 轮询 `GPU_INT_RAWSTAT` bit8（200 ms 上限） -> 写 `GPU_COHERENCY_PROTOCOL (0x304) = 31`（README 中的 `COHERENCY_ENABLE=31` 即 `GPU_COHERENCY_NONE`） -> `L2_PWRON_LO (0x1A0) = 1` 轮询 `L2_READY_LO (0x160)` bit0（200 ms 上限）。
   - 分配 1 MiB arena（物理地址 `<4 GiB`）-> 构建 4 级 LPAE 页表 -> 装载 7 个非 PROT 固件段 -> `dc cvac` 全量清到 PoC -> 编程 AS0 `TRANSTAB`/`MEMATTR`/`TRANSCFG` 并发 `AS_COMMAND_UPDATE`（前后都等待 `AS_STATUS` bit0 `AS_ACTIVE` 清零，有硬上限；若命令卡死拒绝启动 MCU）。
   - `MCU_CONTROL (0x700) = 2`（AUTO） -> 轮询 `JOB_INT_RAWSTAT (0x1000)` bit31 `GLOBAL_IF`（1000 ms 上限） -> 校验并打印 `version`（解码格式 `(major<<24)|(minor<<16)|patch`，见 `panthor_fw.c:211-215`，期望约 `v2.5.0`）、`features`、`input_va`、`output_va`、`group_num`（期望 8）、`group_stride` 及 CSG0 流数。
   - 发送 `GLB_PING`（`input.req = ack ^ 0x100`、`ack_irq_mask = 0x100`、`doorbell_req = 1`） -> 清 `JOB_INT_GLOBAL_IF` -> 写 `CSF_GLB_DOORBELL (0x80000) = 1` -> 轮询 `output.ack`（200 ms 上限）直到 bit8 与 `req` 一致。

### 关于 `AS0_MEMATTR` 常量细微差异的说明
任务书/README 给的是 `0x4c4c4c4c8c4c8f4c`，TB375fc 代码第 420 行写的是 `0x4C4C4C4C4C4C8F4C`（差在第 3 字节）。本驱动默认使用任务书指定的 `0x4c4c4c4c8c4c8f4cULL`。两者的小端 `byte0` 都是 `0x4c`（`AttrIndx0` = NC），`byte1` 都是 `0x8f`（`AttrIndx1` = WB）；由于 PTE 只引用 `AttrIndx0` 和 `AttrIndx1`，两个字节完全相同，运行效果等价。

### 关于 BG3D gate 在主线生命周期中的持有
- 本驱动在 GPUEB 上电后向 `mfgcfg + 0x4`（SET 寄存器）写 `1` 持有 BG3D gate bit0（对应 `clk-mt6897-mfgcfg.c:167` `writel(0x1, cfg + 0x4)` 的开门方向；`:10` 注释说明 BG3D 是 GPU 的 `coregroup` 时钟，没有它 GPU 核组时钟不通）。
- UniXNU 内核**没有** Linux 的 `clk_disable_unused` 框架，因此一旦 `mfgcfg` 写置位成功，不会被无关内核子系统延迟关闭；同时我们把 `fMfgcfg` 的 MMIO 映射和 `OpdMaliCore` 实例永久保留（不会析构或解映射），也没有其他线程去清该位。
- 如果首次启动发现 `mfgcfg` STA 全为 0（`clk-mt6897-mfgcfg.c` 记录过 APB/时钟未开时读全 0 的现象），驱动只打印警告并继续看 `GPU_ID` 真值，用 `GPU_ID` 是否非 0 且为 `0xb8a3` 作为硬件是否真正就绪的最终裁判。

---

## 5. 给主线的集成方案（全部为文本 patch 建议，本轮未代改任何主线文件）

### 5.1 源码与构建脚本放置约定（与 `MtkUfs` 完全同构）

已核实的 UniXNU 目录映射事实（来源 `scripts/unixnu/kernel.py:212-217`、`scripts/unixnu/tree.py:91-92` 与实测容器路径）：
- `<tree>/kits/opd2405` 是指向 `unixnu-opd2405/package` 的符号链接（`MtkUfs` 就位于 `<tree>/kits/opd2405/MtkUfs`，即 `unixnu-opd2405/package/MtkUfs`）。
- `board.toml` 的 `archives` 中写 `"build-opd-mali.py"` 时，`kernel.py:212` 会到 `<tree>/scripts/build-opd-mali.py` 找脚本，并以 `cwd = <tree>`、`python3 <脚本>` 无额外参数运行（`kernel.py:215-217`）。
- `<tree>/scripts` 下的设备脚本是由 `tree.py:91-92` 从设备仓库/套件目录（即 `unixnu-opd2405/scripts/`）自动复制进去的。

因此主线需要做的文件拷贝（由主线负责人执行）：

1. 新建目录 `unixnu-opd2405/package/OpdMali/src/`，把本仓库以下 6 个文件复制进去（保持文件名不变）：
   - `mali_csffw_blob.h`
   - `OpdMaliRegs.h`
   - `OpdMaliGpueb.h`
   - `OpdMaliGpueb.cpp`
   - `OpdMaliCore.h`
   - `OpdMaliCore.cpp`

   （这样 `<tree>` 视角的路径就是 `kits/opd2405/OpdMali/src/`。）
2. 把本仓库 `drivers/MaliG615/tools/build-opd-mali.py` 复制为 `unixnu-opd2405/scripts/build-opd-mali.py`。
   - 该脚本参照 `build-mtk-ufs.py` 的 `make_command()` 编写，编译 `OpdMaliGpueb.cpp` 与 `OpdMaliCore.cpp`，输出到 `<tree>/build/opd-mali/`（包括 `.o`、编译日志、`libOpdMali.a`），全部放在 `<tree>/build/` 内。
   - 脚本默认 `--tree` 取当前工作目录（`kernel.py:217` 已保证 `cwd = ctx.tree`），也支持 `--tree <路径>` 显式指定；源码查找顺序为 `kits/opd2405/OpdMali/src` -> `package/OpdMali/src` 等。
   - 脚本使用的编译参数与第 2 批自查实测通过的参数完全一致（含 `-Wno-missing-designated-field-initializers`、`-Wno-missing-include-dirs`、`-Wshorten-64-to-32` 等）。

### 5.2 `board.toml` 文本 patch（`unixnu-opd2405/board.toml`）

只改两处（`[kernel].archives` 加一行，可选在 `kernel_args` 加开关）：

```diff
--- a/unixnu-opd2405/board.toml
+++ b/unixnu-opd2405/board.toml
@@ -50,6 +50,7 @@ archives = [
     "component:ArmDTPlatform",
     "component:ArmCpu",
     "build-mtk-ufs.py",
+    "build-opd-mali.py",
     "build-libpthread-kernel.py",
     "component:SoftwareAES",
     "build-software-aes-bindings.py",
```

关于 `[payload].kernel_args`（第 117 行）：
- **默认建议：先不改 `kernel_args`！** 这样默认烧录启动时驱动只打印一行 idle 日志，对现有启动流程零影响（充分满足“默认不启用”安全要求）。
- 需要上机实测 Mali 时，由主线在 `kernel_args` 数组末尾临时追加 `"opd_mali_probe"`（或 `"-opd_mali_probe"`）后重新打包 payload；也可通过现有 loader 附加 boot-arg 而不改 board 文件。
- 可选分阶段/容错 boot-args（都无需改代码）：
  - `opd_mali_stage=1`：只测到 `power_control(1)`（不碰 GPU MMIO，最保守第一步）。
  - `opd_mali_stage=2`：测到 `COMMIT` + BG3D + `GPU_ID`（不软复位、不启动 CSF MCU）。
  - `opd_mali_stage=3`：完整跑 `LPAE AS0` + `CSF MCU` + `GLB_PING`（`-opd_mali_probe` 默认即 3）。
  - `opd_mali_opp=N`：GPU working table 下标 `0..5`（默认 5 = 350 MHz，首次上机不要改更高）。
  - `opd_mali_any_magic=1`：若 GPR13 非零但不是 `0x02812969`，允许锁存原值继续握手。
  - `opd_mali_zero_shmem=1`：发送 `INIT_SHARED_MEM` 前清零 `0x7fe70000` 起始的 16 KiB 状态块（默认不清）。

### 5.3 `opd2405_defconfig` 文本 patch（`unixnu-opd2405/configs/opd2405_defconfig`）

已核实链路：
- `scripts/unixnu/kernel.py:18-26` 的 `xnu_env()` 把 defconfig 中的 `CONFIG_XNU_EXTRA_LD_ARCHIVES` 转成环境变量 `XNU_EXTRA_LD_ARCHIVES`，并把字符串里的 `{tree}` 替换为 `<tree>` 绝对路径。
- `repos/UniXNU-main/scripts/build-xnu-4k-baseline.sh:823-825` 执行 `KERNEL_EXTRA_ARCHIVES="$KERNEL_EXTRA_ARCHIVES ${XNU_EXTRA_LD_ARCHIVES:-}"` 并传给 `LD_KERNEL_ARCHIVES`。
- 已用 `ld64.lld` 验证 `-force_load libOpdMali.a` 可把所有 `OpdMali*` 内部符号闭合，剩余 17 个外部符号均在内核目标文件中存在。纯 C++ 类无 `IOService` metaclass，因此不需要像 `MtkUfsBlock` 那样剥离 `__mod_init_func`（我们的目标文件里根本没有 `__mod_init_func`）。

将第 17 行：
```toml
CONFIG_XNU_EXTRA_LD_ARCHIVES="-Wl,-force_load,{tree}/build/link-stubs/libLinkStubs.a"
```
改为（在一行内追加一个 force_load，用空格分隔）：
```toml
CONFIG_XNU_EXTRA_LD_ARCHIVES="-Wl,-force_load,{tree}/build/link-stubs/libLinkStubs.a -Wl,-force_load,{tree}/build/opd-mali/libOpdMali.a"
```
第 33 行的注释 `# CONFIG_XNU_MALI_G615=y` 可以保留不动（`build-xnu-4k-baseline.sh` 本身没有读取 `CONFIG_XNU_MALI_G615` 的逻辑，直接走上面的通用 `CONFIG_XNU_EXTRA_LD_ARCHIVES` 最干净，不需要改任何 `.sh`）。

### 5.4 XNU 启动钩子 patch（调用 `opd_mali_probe_entry()`）

插入位置：`xnu-work/bsd/kern/bsd_init.c` 原第 824 行 `#endif`（关闭 `#if DEVELOPMENT || DEBUG` 块）之后、`#if CONFIG_PROC_UUID_POLICY`（原第 826 行）之前。
- 此处 `vfsinit()`（第 798 行）、`IOKitInitializeTime()`（第 794 行）、线程调度均已完成，`kernel_thread_start` 和 `IOSleep` 完全可用。
- 放在 `#if DEVELOPMENT || DEBUG` 块**之外**，保证非 DEVELOPMENT 构建同样包含入口（入口自身有 boot-arg 保护）。
- 提供 `extern void opd_mali_probe_entry(void)` 强引用 + `-force_load` 归档，链接闭合已验证。

**可直接 `git apply` 的补丁内容**（与 `patches/0001-opd2405-mali-probe-entry.patch` 完全相同，已在 `xnu-work/bsd/kern/bsd_init.c` 的隔离副本上通过 `git apply --check` 与 `git apply`）：

```diff
diff --git a/bsd/kern/bsd_init.c b/bsd/kern/bsd_init.c
--- a/bsd/kern/bsd_init.c
+++ b/bsd/kern/bsd_init.c
@@ -823,6 +823,12 @@
 #endif
 #endif
 
+	/* OPD Mali-G615 L0/L1 probe: boot-arg gated (-opd_mali_probe), spawns a bounded worker and returns immediately. */
+	{
+		extern void opd_mali_probe_entry(void);
+		opd_mali_probe_entry();
+	}
+
 #if CONFIG_PROC_UUID_POLICY
 	/* Initial proc_uuid_policy subsystem */
 	bsd_init_kprintf("calling proc_uuid_policy_init()\n");
```

主线落地步骤（由主线负责人执行）：
1. 把上述 patch 文件放入 `unixnu-opd2405/patches/xnu/`，例如命名为 `0016-opd2405-mali-probe-entry.patch`（遵循现有 `0010`、`0011`、`0012`、`0013`、`0015` 编号风格）。
2. 在 `unixnu-opd2405/patches/xnu/series` 末尾加一行 `0016-opd2405-mali-probe-entry.patch`。现有 `board.toml:42` 已包含 `"device:patches/xnu/series"`，无需改 `patch_series` 配置。补丁路径前缀 `a/bsd/kern/...` 与现有 `0012` 等补丁一致，作用于 `xnu-work` 根目录。
3. 主线正常执行 UniXNU 构建流程即可（顺序：应用 XNU 补丁 -> bootstrap 编译产生 `IOPlatformExpert.cpo.json` -> 运行 `archives` 列表生成 `libOpdMali.a` -> 链接内核并打包 payload）。

---

## 6. 预期屏幕日志（含判定标准）

当前 `board.toml:117` 已带 `-v`、`serial=3`、`vc-text=1`，内核 `printf` 会输出到串口并显示在屏幕上（`vc-text` 滚动日志）。以下日志统一带 `OpdMali:` 前缀：

### 6.1 不带 `-opd_mali_probe`（默认安全态）
屏幕上只会出现一行：
```text
OpdMali: loaded (idle, use -opd_mali_probe to enable)
```
系统继续正常启动，无任何额外 MMIO 动作。

### 6.2 带 `-opd_mali_probe`（默认 `stage=3`、`opp=5`）

**第 1 组：GPUEB 只读预检与上电**
```text
OpdMali: starting L0/L1 bring-up stage=3 oppIdx=5 arena_blob=290816B
OpdMali: GPUEB RO precheck GPR13(0x13c2fd50)=0x02812969 LP=0x... TX_STS=0x... RX_STS=0x... mfgcfg[0]=0x... mfgcfg[1]=0x...
OpdMali: GPUEB IPI magic latched: 0x02812969
OpdMali: INIT_SHARED_MEM base=0x7fe70000 size=0x4000 transport=0 rv=0 sh_magic=0xbabadada opp_num=6
OpdMali: power_control(1) ret=0 rv=0 pwrCnt=... freqCur=... kHz voltCur=... (raw)
OpdMali: stage1 GPUEB power_control(1) succeeded
```
关键判断点：
- 若 `GPR13(0x13c2fd50)=0x00000000`：随后只打 `WARN GPUEB GPR13 magic is 0 ... Safe exit` 并停止，这是**安全的受控退出**，说明 GPUEB 未运行/未发布握手值（下一步由主线排查 LK/固件是否启动 GPUEB，绝不要让驱动强写）。
- 若 `GPUEB IPI timeout ... -110`：传输超时返回负值，只打印并安全停止，不会死循环或 panic。

**第 2 组：`COMMIT` + BG3D + `GPU_ID`**
```text
OpdMali: COMMIT target=1 idx=5 transport=0 ack=0 freqCur=... kHz
OpdMali: BG3D gate hold mfgcfg sta=0x...->0x... set_reg=0x...
OpdMali: GPU_ID=0xb8a3xxxx SHADER_PRESENT=0x... L2_FEATURES=0x... MMU_FEATURES=0x... AS_PRESENT=0x... CSF_ID=0x...
```
关键判断点：
- 期望 `COMMIT ... target=1 ... ack=0`，随后 `GPU_ID=0xb8a3xxxx`（高 16 位为 `b8a3`）。
- 若 `GPU_ID=0x00000000`：驱动打印 `GPU_ID 0x00000000 invalid ... aborting without soft reset, no panic` 后安全返回。此时绝不会继续软复位或碰 CSF MMU，也不会触发重启。

**第 3 组：软复位、LPAE AS0 与 CSF MCU 启动**
```text
OpdMali: soft reset done=1 RAWSTAT=0x00000100 STATUS=0x...
OpdMali: L2 power-on ready=1 L2_READY_LO=0x... coherency_prot=31
OpdMali: FW section VA [0x00400000,0x00401000) flags=0x00000009 data=128 B pages=1 PT=WB
...（其余 6 个非 PROT 段各一行，不含 0x03000000 PROT 段）...
OpdMali: LPAE AS0 programmed preRdy=1 cmdDone=1 status=0x... transcfg=0x10001c6 fault=0x... fault_addr=0x...
OpdMali: CSF MCU ready=1 (MCU_STATUS=1 JOB_RAW=0x80000000) iface_version=0x02050000 (v2.5.0) features=0x... instr=0x...
OpdMali: CSF global iface input_va=0x04002000 output_va=0x04006000 group_num=8 group_stride=0xa0 (shared window size 0xc000)
OpdMali: CSG0 features=0x... stream_num=8 stream_stride=0x...
OpdMali: GLB_PING doorbell ok=1 req=0x... ack=0x...->0x... job_irq=0x... mcu_status=1
OpdMali: L0+L1 SUCCESS — Mali-G615 powered, CSF v2.5.0 MCU running, GLB_PING ack'd
```
（注：`version`、`input_va`、`output_va`、`features` 等具体数值以 MCU 实际写入为准；`panthor_fw.c:211-215` 定义 `version` 编码为 `(major<<24)|(minor<<16)|patch`，若 MCU 写入 `0x02050000` 则打印 `(v2.5.0)`。`group_num=8` 来自固件模板初值，最终以 MCU 启动后写入值为准。）

### 6.3 调试器兜底读取
若屏幕滚屏太快没看清关键结果，可在内核调试器里直接读导出的 5 个全局变量（无需映射 MMIO）：
- `opd_mali_diag_gpr13`：读到的 GPR13 原值。
- `opd_mali_diag_gpuid`：最后读到的 `GPU_ID`。
- `opd_mali_diag_ping_ok`：`1` 表示 `GLB_PING` 收到 ack，其余为未成功。
- `opd_mali_diag_result`：最终结果码（`300` = L0+L1 全通；`200` = `stage=2` 成功停在 GPU_ID；`100` = `stage=1` 成功停在 GPUEB 上电；负值 = 对应阶段错误码，日志中会打印具体步骤与原因）。

---

## 7. 首次上机安全提醒（给主线和测试同学）

1. **严格先不带 `-opd_mali_probe` 启动一次**：确认集成后的内核本身启动、屏幕显示、桌面/存储路径完全正常（此时应看到一行 idle 日志），再开参数测 GPU。避免把集成问题和硬件上电问题混在一起。
2. **分级打开 stage**：首次建议先用 `opd_mali_stage=1`（只发 GPUEB `INIT_SHARED_MEM` + `power_control(1)`，不碰 GPU MMIO）观察 `power_control(1) ret=0`；再用 `opd_mali_stage=2` 看 `COMMIT` 和 `GPU_ID`；确认 `GPU_ID` 正确为 `0xb8a3xxxx` 后再上完整 `stage=3` 跑 CSF 固件。
3. **第一次跑 `stage=3` 时**：`GLB_PING` 成功后 MCU 会持续从 1 MiB arena 执行代码，本驱动已永久保留 arena 描述符和页表，**不要在别处写代码释放这块内存**。L0/L1 没有加载任何显示驱动或 DOE/GPU 频率调频器，MCU 进入 AUTO 后保持 idle（只响应全局接口心跳），不会驱动显示器（显示路径另走主线现有 fbcon）。
4. **若发生异常**：驱动所有超时均返回负值并停止后续步骤，绝不 `panic`、绝不自动软复位循环、绝不重启。若遇到的是硬件层面的挂死或 PMIC 掉电（例如人为改了 `opd_mali_opp` 到高频率档），按设备正常断电/进恢复流程处理即可；务必保持默认 `oppIdx=5`（350 MHz）。
5. **禁止别人并行修改高风险文件**：本驱动刻意避开了高危协处理器控制地址与 `MFG_RPC` 复位序列，请勿为了让 GPR13 变成非零而在别处手工去写这些寄存器——若 GPR13 为 0，优先检查 LK/ATF/GPUEB 固件链路与设备启动模式。
6. **本目录的清理说明**：`build_check/` 和 `reference/` 都只在 `drivers/MaliG615/` 下，供自查和审阅留证；主线只需要复制 `src/` 下 6 个文件、参考脚本 `tools/build-opd-mali.py` 和补丁 `patches/0001-opd2405-mali-probe-entry.patch`，其余目录不需要并入主线仓库。
