# OPD2405 GopDisplay 移植与离线编译报告（`OpdGopDisplay`）

> 生成时间：2026-12-26（并行开发离线子任务）
> 严格范围：未做任何 `adb` / `fastboot` / USB 设备操作；未修改 `xnu-work`、`unixnu-opd2405/board.toml`、`unixnu-opd2405/package/`、`tools/run_wpfix*`、`tools/unixnu_shell.py`、`tools/build_opd_mali_main.py`、`tools/fast_kernel_rebuild.py`；未在 Docker 中运行整核编译/链接/prelink/`fast_kernel_rebuild.py`/`build-mtk-ufs.py`。
> 所有编译仅在 Docker 容器 `opd2405-build` 中用内核 `clang-24` 单独编译本驱动 `.cpp`/`.S` 并用 `llvm-ar` 打包，输出严格写入 `drivers/GopDisplay/build/`。

---

## 1. 核心结论

1. **离线编译通过**（`-Wall -Wextra -Werror`、`-fapple-kext`、`-fptrauth-function-pointer-type-discrimination`），产物为独立静态库：
   - `drivers/GopDisplay/build/libOpdGopDisplay.a`（**743,864 B**，sha256 `3effeaba028dda07e0d8f495c45ea4a0ef82cde83091392dc094f220a176c5a7`）。
2. **保持真实 `IOMobileFramebufferLegacy` 继承，但不是普通 IOKit 头文件继承**——这是本路线最关键的事实：
   - macOS 27.3 的 `IOMobileFramebufferLegacy` 属于闭源 kext `com.apple.iokit.IOMobileGraphicsFamily`，不在 XNU 开源头文件里；且实例大小 `0x23a0`、**483** 个虚函数槽、各槽 PAC 签名 diversity（尤其纯虚槽 318/320/361/362 等按调用方 `IOMobileFramebuffer` 签名），必须与内核 cache 完全一致。
   - 本移植采用 UniXNU 上游 sheng/tb375fc 验证过的机制：由 fixture 生成 `OriginalLegacyFramebufferABI.h`，用 `#define <原名> opaque<槽位>_<hash>` 宏重命名使 clang 自动以正确 PAC diversity 签发每个虚函数表项；未重写的原 family 槽位与 20 个原始 IOSurface/family 函数通过 `opd-bindings.S`（本地 `bti c; b` 跳板）+ `opd-addresses.S`（`.set 符号, 原VA+slide`）绑定到原集合地址，不修改任何原始指令/vtable。
   - **ABI fixture 与 OPD2405 当前内核 cache 逐字节同源已实证**：
     - fixture：`abi/legacy-display-26C5035r.json`，`kernelcache_sha256 = d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9`，`collection_slide = 0x1f000000000`。
     - OPD2405 实测 `.../out/opd2405/macos-27.3-26C5035r/opd2405/kernel/kernel.json`：`kernelcache = /work/repos/UniXNU-main/out/ipsw/26C5035r/kernelcache.decompressed`，实测 sha256 同为 `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9`；`collection_slide = 0x1f000000000`；`native_link_address / collection_base = 0xfffffff007004000`（与 fixture 生成器 `NATIVE_LINK_ADDRESS` 一致）。
3. **类名改为 `OpdGopDisplay`（C++ 长度前缀 13），实例大小与基类一致（静态断言 `sizeof(IOMobileFramebufferLegacy)==0x23a0` 通过）**，虚表 483 槽逐一校验通过：30 个自有重写槽（含全部 9 个纯虚槽 `318,320,361,362,428,429,462,463,470`）、258 个原生 `IOService` 继承槽（`<272`）、其余绑定到原 family 实现；所有 vtable 项 PAC diversity 与 fixture 100% 匹配。
4. **符号审计全部通过**（`llvm-nm -m` + 自写 Mach-O 符号表解析双重核对，详见 `build/undefined_imports.json`、`build/undefined_symbols.txt`、`build/llvm-nm-all.txt`）：
   - 静态库对外未定义符号共 **335** 个，**全部**能在 OPD2405 当前已链接的原生内核 `mach.development.bcm2837.unstripped.noctf`（只读解析其 69,503 个已定义符号）中找到定义 → **`unresolved_after_native_and_bindings = 0`**。
   - `IOMobileFramebuffer*` / `native_legacy_*` / `native_gpu*` 残留外部未定义符号 = **0**（全部由 `opd-bindings.o`/`opd-addresses.o` 或本库 support 文件解决）。
   - 剩余弱引用（weak undefined）= **0**（参考代码中的 `native_gpu_trace_*`、`native_adreno_fences*`、`native_ufs_dpu_*` 等 weak_import 已在本库给出强定义 stub，避免 arm64e 静态链接产生 XnuPrelink 拒绝的 chained-fixup 弱导入）。
   - 库内 4 个 `.o` 之间无重复全局符号；与原生内核已定义符号冲突 = **0**。

---

## 2. 移植文件清单

### 2.1 `drivers/GopDisplay/`（交付主目录）

| 文件 | 说明 |
| :--- | :--- |
| `OpdGopDisplay.cpp` | 主驱动类 `OpdGopDisplay : public IOMobileFramebufferLegacy`。以 `repos/UniXNU-tb375fc-feat-display-120hz/drivers/display/NativeLegacyDisplay.cpp`（1360 行 macOS 27.3 专版）为蓝本移植（1346 行），保留 IOSurface swap 接收/校验/退帧、vsync work-loop 定时器、BGRA/`&BGA` 与 `RGhA` 半浮点转换、alpha=0xFF 强制、IOAV Timing/Color 属性、EDID ContainerID/`IOMFBUUID`、IODisplay 子对象挂接、SwapInfo 通知、macOS 家族专有 slot 实现。 |
| `OpdGopDisplaySupport.cpp` | ① 全部 `native_legacy_*` 观测回调与 `native_legacy_surface_allocation`、`native_legacy_default_surface_create`（绑定到原 family 的 `native_legacy_surface_create`/`native_legacy_surface_allocate`）；② weak_import 的强 stub；③ `OSMetaClass::preModLoad`/`postModLoad` + `__GLOBAL__sub_I_OpdGopDisplay.cpp` 一次性注册；④ nub provider（`IOService` + `setDeviceMemory` + `dot-pitch` OSData）构建与 `probe/attach/start`；⑤ 导出符号 `opd_gop_display_start`、`native_legacy_display_probe`、`native_legacy_display_late_probe`、`opd_gop_display_allocate` 以及调试计数器（`opd_gop_stage`、`opd_gop_swaps_accepted/rejected`、`opd_gop_transfers_ok/fail`、`opd_gop_copy_ticks_last/max` 等）。 |
| `include/NativeGpuTrace.h`、`NativeGOPWire.h`、`NativeHalfCodes.h`、`NativeLegacyRequest.h` | 从上游 `UniXNU/GopFramebuffer` 固定提交 `46de784793bef981aa94b00751e13c836bb9811a` 原样拷贝的自包含头（`NativeGpuTrace.h` 以 `NATIVE_GPU_TRACE_OPTIONAL` 弱引用方式使用，且本库已给强 stub）。 |
| `abi/legacy-display-26C5035r.json` | macOS 27.3 26C5035r `IOMobileFramebufferLegacy` 类 ABI fixture（源自 `UniXNU/UniXNU-sheng` `scripts/legacy-display-26C5035r.json`，已与 OPD2405 kernelcache sha256 核对一致）。 |
| `build_opd_gop_display.py` | 独立离线构建脚本（支持 Windows 宿主直接调用自动转 `docker exec`，或容器内直接执行；只用 `IOPlatformExpert.cpo.json` 编译参数编译本驱动源，不跑整核/prelink）。 |
| `REPORT.md` | 本中文报告。 |
| `build/` | 离线构建产物目录（见第 4 节）。 |

### 2.2 `tools/display_prep/`（辅助工作目录）

- `ref/GopFramebuffer/`：上游 `GopFramebuffer` 只读克隆（用于核对头文件与 README）。
- `ref/Sheng-ref/`：上游 `UniXNU-sheng` 稀疏参考（`build-gop-legacy-display-27.py`、`legacy-display-26C5035r.json`、`gen-board-abi.py`、`LegacyDisplayProbe.cpp`）。
- `ref/UniXNU-build/`：上游 `UniXNU` 只读克隆引用。
- `work/make_opd_gop_display.py`：从参考 `NativeLegacyDisplay.cpp` 确定性生成 `OpdGopDisplay.cpp` 的转换脚本（每条替换均断言次数）；`OpdGopDisplay.cpp` 本身已独立落盘，编译不依赖该生成器。
- 注：没有采用 `drivers/MaliG615/reference/.../NativeDpuBackend.h` / `dpu-scanout` 路径——那是高通 SM8550/Adreno MDP（`0xae01000`）直扫，`OpdGopDisplay.cpp` 中 `startDirect()` 已硬编码 `return` 关闭（`directOn` 恒 false），确保只走 GOP CPU 拷贝。

---

## 3. GOP 参数取值与来源证据

### 3.1 OPD2405 实测/固件参数

| 参数 | 取值 | 来源证据（文件:行/章节） |
| :--- | :--- | :--- |
| 面板型号 | 华星 CSOT NT36532W，2800×2000 dual-DSI VDO + DSC 8bpp，LK 预初始化点亮 | `drivers/Display/README.md` §0/§1；`unixnu-opd2405/dts/opd2405.dts:53-62`（`panel-compatible="oplus24921_nt36532w_2800_2000_dual_dsi_vdo_144hz_csot"`） |
| 默认物理基址（兜底） | **`0xf93af000`** | `drivers/Display/README.md` §5（v18 实机 DTB `framebuffer@f93af000` + 探针写地址坐实）；`uefi-opd2405/Platforms/OPPO/opd2405Pkg/Drivers/Opd2405BootMemoryDxe/Opd2405BootMemoryDxe.c:108`（`#define FB_FALLBACK_BASE 0xF93AF000ULL`） |
| **运行时实际基址优先来源** | **UEFI GOP → `PE_current_console(&video).v_baseAddr`** | `Opd2405BootMemoryDxe.c:845-852`：UEFI 优先从 `/chosen atag,videolfb-fb_base_l` + `_h` 读取真实 fb 基址（缺失才回退 `0xf93af000`），SimpleFbDxe/GOP 随之把该 base 交给 XNU `PE_Video`。**注意**：如果 `/chosen` 带 `atag,videolfb`，实际 GOP base 可能不是 `0xf93af000`！因此本驱动优先取 `PE_current_console` 的 `v_baseAddr`，并用 `base - mapPhys`（`gopMapOffset`）兼容 16K 页对齐偏移（`0xf93af000` 是 4K 对齐、非 16K 对齐，直接强校验 `mapPhys==base` 在 16K 页下可能失败）。 |
| 扫描行宽 / stride | **2816 px / 11264 B**（2816×4），可见 2800×2000 | `drivers/Display/README.md` §5；`Opd2405BootMemoryDxe.c:29,77-80`（`PANEL_PITCH * PANEL_HEIGHT` = 11264×2000 = **22,528,000 B = 0x157c000**，且 22,528,000 恰为 16K 整数倍：1375 页） |
| 预留 carveout 大小 | `0x6c50000`（113,573,888 B ≈ 108.3 MiB，区间 `0xf93af000..0xfffff000`） | `Opd2405BootMemoryDxe.c:102-103`；`uefi-opd2405/.../MemoryMapLib.c:42`（UEFI 内存图已标为保留 framebuffer，OS 分配器不会占用）；`drivers/Display/README.md` §5 |
| 像素格式 | 32bpp，`a8b8g8r8` 小端即 `0xAARRGGBB`（内存字节序 B,G,R,A），驱动输出强制 `0xFF` alpha | `drivers/Display/README.md` §5（`:101-108`）；`OpdGopDisplay.cpp` 中所有 BGRA 像素对写均 `| 0xFF000000FF000000ULL`，半浮点转换固定 alpha `0xff000000u` |
| 内存属性与 cache | DRAM 内、显示控制器非一致性；映射 `kIOMapInhibitCache` + 写后 `dsb sy`；源 IOSurface 映射 `kIOMapCopybackCache` 后先 `flush_dcache64` 再读 | `drivers/Display/README.md` §5（`:102,111-112`）；`OpdGopDisplay.cpp` `startHardware()`/`kickOnce()` |
| dot-pitch（DPI） | 默认 **296 dpi**（11.61" 对角线 2800×2000 折算 ≈ 294.9 dpi；README 建议 296） | `drivers/Display/README.md` §7.2（建议 296）；参考 `LegacyDisplayProbe.cpp:762-768` 指出若无非零 dot-pitch，WindowServer 可能因 0×0 英寸物理尺寸把未缩放模式设为默认 |
| 刷新率 | 物理首选 120 Hz（PCLK 807045 kHz，H total 3024，V total 2224）；60 Hz 同 PCLK V total 4448；144 Hz 标 VERIFY | `drivers/Display/README.md` §2；`NativeLegacyDisplay.cpp` `native_legacy_refresh_hz()` 默认返回 **120**（可被 `disp-hz`/`vsync` 覆盖，显式 `disp-hz=0` 关闭 tick） |
| DTB 交接注意 | OPD2405 编译出的 `device-tree/hardware.dtb` **无 `/arm-io` 节点**，顶层只有 `display`（`compatible="mediatek,mt6897-display"`） | 实测解析 `.../opd2405/device-tree/hardware.dtb`（`arm-io` 字符串计数 0，`mediatek,mt6897-display` 计数 1）。因此 nub 主挂 `IOService::getResourceService()`（`IOResources`，IOService plane），DT plane 挂接依次尝试 `/arm-io` → `/`（根），且**不将 `dtAttached` 作为 `probe/start` 的前置硬条件** |

### 3.2 参数优先级（分辨率/stride/base 可配置）

`startHardware()` 与 nub `DeviceMemory` 范围统一按以下优先级取值（`OpdGopDisplaySupport.cpp::resolveNubGeometry` 与 `OpdGopDisplay.cpp::startHardware`）：
1. **boot-args 覆盖（最高）**：`gop-base`（uint64，支持十进制/`0x` 十六进制由 `PE_parse_boot_argn` 解析）、`gop-width`、`gop-height`、`gop-stride`。
2. **`PE_current_console`**（有效时）：`v_baseAddr`、`v_width`、`v_height`、`v_rowBytes`（要求 `v_depth==32`、`!v_rotate`、`v_rowBytes>=v_width*4`）。
3. **OPD2405 默认兜底**：base `0xf93af000`、2800×2000、stride 11264。
4. 映射校验放宽为区间包含（`mapPhys <= base` 且 `base-mapPhys + rowBytes*physH <= mapLen`），不再要求 `mapLen == rowBytes*physH` 严格相等；并缓存 `gopPhysW/gopPhysH/gopRowBytes/gopBase` 供帧拷贝使用，避免首帧 `PE_initialize_console(..., kPEDisableScreen)` 后每帧再依赖 `PE_current_console` 返回原值。

### 3.3 逻辑分辨率、半浮点格式与刷新率默认值（对参考行为的改动）

参考版把大量关键路径用 `offline-legacy-*` boot-args 默认 0 关死（漏传任何一个都会黑屏/不校验/不退帧）。OPD2405 版改为**默认开启桌面所需路径**（仍保留原 boot-arg 可显式覆盖关闭）：

| 项 | 参考默认 | OPD2405 移植默认 | 说明/对应 boot-arg |
| :--- | :--- | :--- | :--- |
| `startHardware` GOP 后端 | `offline-legacy-gop` 默认 0 | **默认 1** | `offline-legacy-gop=0` 可关 |
| 逻辑 PM（`logicalPM`） | 需 `offline-legacy-pm=1` 且 `phase=4` | **默认开启**，`phase` 默认 4 | 走真实 `PMinit`/`registerPowerDriver` 两态逻辑电源态，`offline-legacy-pm=0` 可关 |
| `validateSwap` 单图层校验 | `offline-legacy-validate` 默认 0 | **默认 1** | 接受单全屏 `BGRA`/`&BGA`/`RGhA` 或纯黑空白 swap |
| `kickOnce` CPU 拷贝 | `offline-legacy-transfer` 默认 0 | **默认 1** | 同步 CPU 拷贝后立即退帧 |
| `retireSwap` 退帧 | 需 `offline-legacy-retire=1` | **默认 `retire=1`** | 调用基类内联 `activateOnlyPendingSwap`（直接采用基类 fixture 偏移，删掉子类重复定义）后调原家族 `completeCurrentSwap()`，不重复调 `updateDisplayedDataFromPendingSwap`（规避参考注释指出的 autda PAC panic） |
| `registerService` | 无 `offline-legacy-register=1` 时 panic guard | **默认注册**（`opd-gop-register` 或 `offline-legacy-register` 可控制，关闭时仅不注册、不 panic） | 注册前若 `hz>60` 调 `native_legacy_set_refresh_properties` 发布 `IOMFBDisplayRefresh` |
| 发布层数上限 | `IOMFBNumLayers={MaxNumLayers:1}` | **保留** | 防止 backboardd 走不存在的 `IOSurfaceAccelerator` 做图层缩放 |
| 刷新 tick | `disp-hz`/`vsync` 缺省为 0（无 tick，退化为渲染服务自心跳 60Hz） | **默认 120 Hz**（`disp-hz`/`vsync` 可改，`0` 显式关 tick） | `getRefreshAttributes`（slot 423）、IOAV Timing Element（`publishDisplayAttributes`）与 EDID DTD 均同步使用该 `hz`（原参考 EDID 处漏看 `disp-hz`，已修正一致） |
| 逻辑分辨率减半 | `fb-half-res` 默认 1 | **保留默认 1**（2800×2000 → 逻辑 1400×1000，2× 上采样拷贝到物理 GOP） | 追求原生 1:1 像素传 `fb-half-res=0`（CPU 拷贝/转换像素量 ×4） |
| 半浮点编码 | `fb-half` 默认 1（linear） | 保留默认 1，**建议实测 `fb-half=2`** | tb375fc 桌面脚本 `build_desktop_tier3.py:475` 实机加了 `fb-half=2`（若合成器输出已是 sRGB 编码半浮点，设 2 可免二次 gamma 编码导致发灰） |
| 其他推荐 boot-args | — | `vsync-fixed=1`（无 VRR，固定刷新）、`ca-triple-buffer=1`、`ca-free-wakeup=1` | 来自 `drivers/Display/README.md` §6 |

---

## 4. 离线编译产物与符号核对

### 4.1 编译方式与产物路径

编译记录（只读）：`/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json`
- 编译器：`/opt/unixnu-linux/llvm/bin/clang-24`（`--target=arm64e-apple-ios27.0.0`，`-fapple-kext`，`-fptrauth-function-pointer-type-discrimination`，含 `-D XNU_TARGET_OS_OSX` 与 `-D XNU_ARM64_16K_PAGES=1`）。
- 严格剥离 `-MD/-MMD/-MP` 和 `-MF/-MT/-MQ/-MJ` 及原 `-o`，`TMPDIR` 重定向到 `drivers/GopDisplay/build/tmp`，不向共享 build 目录写任何 `.d`/临时文件。
- `OpdGopDisplay.o` 经纯 Python Mach-O 后处理生成 `OpdGopDisplay.late.o`：将 `__DATA,__mod_init_func` section size 置 0、重定位清零（已用 `llvm-objdump -h` 复核 size 为 `0`，避免内核启动早期元类未就绪时自动跑构造函数），并将 `__GLOBAL__sub_I_OpdGopDisplay.cpp` 置 `N_EXT`（供 `preModLoad`/`postModLoad` 显式调用）。support `.cpp` 无非平凡全局构造函数，检查无 `__mod_init_func`。

`drivers/GopDisplay/build/` 下主要文件：
- **`libOpdGopDisplay.a`**（743,864 B）——最终整核链接输入（内部含 4 个对象：`OpdGopDisplay.late.o`、`OpdGopDisplaySupport.o`、`opd-bindings.o`、`opd-addresses.o`）。
- `OpdGopDisplay.o` / `OpdGopDisplay.late.o` / `OpdGopDisplaySupport.o` / `opd-bindings.o` / `opd-addresses.o`。
- `OriginalLegacyFramebufferABI.h`（生成的 483 槽 PAC 名重定义基类声明）。
- `build-report.json`（sha256、owned 槽位列表、slide、kernelcache 核对结果、冲突检查）。
- `undefined_imports.json` / `undefined_symbols.txt` / `llvm-nm-all.txt`（供主线程整核链接核对）。
- 各源 `.compile-command.json` 与 `.compile.log`（日志为空 = 零警告通过 `-Werror`）。

复现命令（宿主或容器内均可，且不会触碰其他构建目录）：
```bash
python3 C:/Users/Qw202/WorkBuddy/2026-12-22-05-50-03/drivers/GopDisplay/build_opd_gop_display.py
# 或容器内：docker exec -w /work/drivers/GopDisplay opd2405-build python3 build_opd_gop_display.py --in-container
```

### 4.2 原 family / IOSurface 绑定统计（共 215 个绝对地址绑定）

- 数据符号（2 个，`.set` 绝对地址，经 GOT 访问）：`__ZN25IOMobileFramebufferLegacy10gMetaClassE` = `0xfffffff00cc2cdf0`（`0xfffffe000cc2cdf0 + 0x1f000000000`）、`__ZTV25IOMobileFramebufferLegacy`（fixture `0xfffffe00086232b8 + slide`）。
- 函数符号：本地 `bti c; b name.original` 跳板，`.set name.original, va+slide`。包含：
  - 基类构造/析构 `C2EPK11OSMetaClass` / `D2Ev` 与非重写基类槽位（共 195 个 vtable 非重写 family 槽自动加入 `bindings`）；
  - IOSurface 原始函数：`native_legacy_surface_descriptor/width/height/stride/format/planes/create/allocate`（指向 collection 中 IOSurface kext 的原始函数地址）；
  - 原 family 内部函数：`_native_legacy_vsync_notify`、`_native_legacy_set_refresh_properties`、`_native_legacy_swap_info_dispatch`、`_native_legacy_ioav_timing`、`_native_legacy_ioav_timing_colors`、`_native_legacy_ioav_color`、`_native_legacy_hotplug_notify`。
- 已用 fixture `discriminator()` 逐一验证 211 个重命名方法名的 SipHash 判别值等于对应槽 diversity（脚本内 assert 通过）；编译后对 `.o` 的 `__ZTV13OpdGopDisplay` 483 项 authenticated relocation 逐一检查 IA/address-diversity 位与 16-bit diversity 完全等于 fixture `slots[i][1]`（含 `gen-board-abi.py` 为纯虚槽预替换的 `IOMobileFramebuffer` 调用方 diversity，因此**无需再做 tb375fc 旧脚本里的二进制 PAC 后补丁**）。

---

## 5. 整核链接与启动注册时主线程需要做什么

### 5.1 整核链接接入（两种做法选一）

**前提**：先跑本目录 `build_opd_gop_display.py` 生成 `libOpdGopDisplay.a`（主线程也可把 `.a` 复制到 `tree/build/opd-gop-display/libOpdGopDisplay.a` 便于 `{tree}` 宏引用）。
- **方案 A（`CONFIG_XNU_EXTRA_LD_ARCHIVES` force-load，推荐）**：
  参考 `unixnu-opd2405/configs/opd2405_defconfig:17` 已有写法，在 `CONFIG_XNU_EXTRA_LD_ARCHIVES` 中追加（不要删现有 `libLinkStubs.a`）：
  `-Wl,-force_load,{tree}/build/opd-gop-display/libOpdGopDisplay.a`（或直接绝对路径 `/work/drivers/GopDisplay/build/libOpdGopDisplay.a`）。
  注意：`OpdGopDisplay.cpp` 编译进 archive 的对象路径与内核编译 cwd 无关（内部引用全为强符号或库内定义），force_load 会把 4 个对象全部拉入。链接顺序上确保 `-force_load` 在原生对象之后/混合列表中均可（本库不定义 `main` 或覆盖原生符号，已验证与当前原生内核 0 冲突）。
  - 若整核链接发生在 **XnuPrelink `emit_prelink.py` 之前**（标准流程）：本库的绑定方式与 sheng `build-gop-legacy-display-27.py` 打包进 `libNativeLegacyDisplay.late.a` 的方式完全一致（`.late.o` 无 mod_init、`original-bindings.o` 跳板、`original-addresses.o` 绝对地址），目标地址 `va+slide` 已指向最终 prelink 布局中的固定 collection 地址（`0xfffffff00...`，距 `0xfffffff007004000` 约 40–85 MB，在 ARM64 `b` ±128 MB 范围内，XnuPrelink 重排 native text 后按既有流程重算 BTI/B 位移）。
- **方案 B**：复制 `build_opd_gop_display.py` 到 `unixnu-opd2405/scripts/` 并在 `board.toml` 的 `[kernel] archives` 末尾追加对应脚本名，由 UniXNU 构建管线在 archive 阶段执行并把输出加入 `KERNEL_EXTRA_ARCHIVES`（sheng 上游做法）。当前因禁止并行改动 board.toml/共享 build 目录，未替主线程执行。

### 5.2 启动调用与注册（不需要 `IOKitPersonalities` 或 `KernelConfigTables` 改动）

本库采用**代码显式创建 nub provider**（`LegacyDisplayProbe.cpp` 同款路线），不走 `IOKitPersonalities` 自动匹配，因此：
- 不需要往 `KernelConfigTables.cpp` 或 prelink kext plist 注入 personality；
- 不需要 DT 里有 `framebuffer`/`gop` compatible 节点（OPD2405 LK DTB 本来就没有；编译后的 `hardware.dtb` 里也没有 `/arm-io`，代码已做 `/arm-io`→`/` 回退且不强依赖 DT 挂接）。

主线程只需在合适时机触发启动，二选一：

1. **方式 1：最小 XNU 改动（推荐先用）——不动 `XNU_NATIVE_LEGACY_DISPLAY`，直接调用 C 入口**
   - 库已导出 `extern "C" int opd_gop_display_start(void);`（幂等，成功返回 0，重复调用直接返回 0）。
   - 在 `IOKitBSDInit()`/`bsd_autoconf` 完成之后（或板级已有 post-IOKit 初始化线程中）调用它。内部会：
     - 注册元类（`preModLoad` → `__GLOBAL__sub_I_OpdGopDisplay.cpp` → `postModLoad`）；
     - `OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface")`，并最多等待 5 秒 `IOSurfaceRoot`/`IOCoreSurfaceRoot`（超时且未传 `opd-gop-ignore-surface-root=1` 时返回 `-5` 安全退出，不 panic，可稍后重调）；
     - 以 `IODeviceMemory::withRange(base, stride*height)` 和 `dot-pitch`（`OSData`，296）创建并 start 挂在 `IOResources` 下的 nub，随后 `probe/attach/start` 驱动。
   - 若过早调用返回 `-5`，可在 `IOBSD` 资源发布后重试一次。逃生开关：boot-arg `opd-gop-disable=1` 时函数立即返回 `-1` 不做任何事。

2. **方式 2：打开 UniXNU 已预置的 `XNU_NATIVE_LEGACY_DISPLAY` 钩子**
   - 实测 OPD2405 的 `xnu-work` **已经打过** `offline-component-load-probes.patch` 和 `offline-legacy-start.patch`，但当前编译参数为 `-D XNU_NATIVE_LEGACY_DISPLAY=0`（见 `bsd_init.o.json` 和 `build-xnu-4k-baseline.sh:401`）。
   - 若主线程以 `XNU_NATIVE_LEGACY_DISPLAY=1` 环境变量重跑内核构建（会重编 `bsd_init.o` 与 `IOUserClient.cpo`；本库已同时导出它们引用的 `native_legacy_display_probe` 与 `native_legacy_display_late_probe` 两个符号，链接闭合无新增未定义符号），则 `bsd_autoconf()` 结束处会自动调用 `native_legacy_display_late_probe()` 启动显示；另外传 `offline-mobile-graphics-load=1 offline-legacy-register=1` 还会在 `vfsinit` 后提前调用 `native_legacy_display_probe()` 预分配对象（可选，非必须，late probe 会补齐早期步骤）。

### 5.3 与其他显示/图形后端的冲突规避

- **不要同时链接**上游 `libGopFramebuffer` / `libNativeLegacyDisplay` / `NativeMobileDisplay`（当前 OPD2405 `board.toml` 和 `drivers/GopFramebuffer` 均为空，未链接，安全）。原因：两者都定义 `_ZTV`/`gMetaClass` 关联的原 `IOMobileFramebufferLegacy` 绑定符号及 `native_legacy_surface_*`/`native_legacy_default_surface_create` 等 C 符号，同链会产生重复定义。`OpdGopDisplay` 类名与 C 工厂 `opd_gop_display_allocate` 虽独立，但基类方法符号绑定（`_ZN25IOMobileFramebufferLegacy...` 跳板）和 support 符号是共享命名，**一个内核只保留一个 Legacy 后端实例**。
- 若现有 XNU 代码中有调用 `opd2405_disp_probe` 的显示探针，保留无冲突（探针函数名 `opd2405_disp_probe` 与驱动不同，但两者不要同时写 fb 做测试；探针本身只读安全，且本驱动首次收到有效 swap 会 `PE_initialize_console(nullptr, kPEDisableScreen)` 停掉内核 fb 文本控制台，防止内核控制台覆盖桌面）。
- `native_legacy_display_static_init` / `__GLOBAL__sub_I_OpdGopDisplay.cpp` 已通过 `preModLoad`/`postModLoad` 包装只调用一次（`gMetaInitDone` 原子守卫），不要在外部再手动调用一次（重复注册同一元类会失败）。

---

## 6. 参考文档中 `IOAccelSwiftShader` / backboardd / `IOSurfaceAccelerator` 要点核查

1. `drivers/MaliG615/reference/UniXNU-tb375fc-mali/docs/TB375FC-MACOS27-DAILY-120HZ-PLAN-2026-11-22.md`：
   - 直接点名的是 `NativeLegacyDisplay`（§6.1/§6.2/§6.3：软件 vsync 定时器通知、退帧表示内存写入完成而非硬件 vblank；120Hz 下 2944×1840 级别的半浮点输入→BGRA 输出带宽压力）以及 **SwiftShader 软件合成**（§7：“先用现有后端抓到真实帧耗时，再分阶段替换渲染器。SwiftShader 可以继续承担兼容和回退”，强调 SwiftShader disk JIT cache 持久化——该节链接的 `build_swiftshader_o1nosroa.py` 不在参考包里，文档内未出现 `IOAccelSwiftShader` 字样；`IOAccelSwiftShader` 字符串实际出现在同包 `scripts/build_desktop_tier3.py:442-443` 的内核符号校验中：`__ZTV18IOAccelSwiftShader`、`__ZTV28IOAccelSwiftShaderUserClient`、`_native_swiftshader_accelerator_probe`、`__GLOBAL__sub_I_IOAccelSwiftShader.cpp`）。
   - **结论**：`IOAccelSwiftShader` 不是 kernelcache 原生 kext（实测 OPD2405 使用的 `26C5035r/kernelcache.decompressed` 中 `IOAccelSwiftShader` 出现次数为 **0**），而是 UniXNU 侧自研、静态链接进 XNU 的软件 Metal/IOAccelerator kext（tb375fc `build_ram8g_kernel.py` / `build_desktop_tier3.py` 将其连同 trustcache、用户态 SwiftShader dylib 一起构建）。OPD2405 当前内核尚未链接它。
   - **对本显示后端的关系**：`OpdGopDisplay.cpp` **不直接依赖 `IOAccelSwiftShader`**（符号审计已证明零相关 import）；它只依赖 `IOSurface` kext 与 WindowServer/CoreAnimation 提交的 `IOSurface`。软件 Metal（`IOAccelSwiftShader` 或后续 Mali 驱动）解决的是 WindowServer 用什么 Metal device 渲染出 `IOSurface`；`OpdGopDisplay` 解决的是把渲染好的 `IOSurface` 拷到 GOP 扫描缓冲。没有 Metal device 时，渲染服务会把设备当虚拟机处理而选用 **`RGhA`（RGBA16F 半浮点）** 表面（`OpdGopDisplay.cpp` 注释 `:74-78,130-132` 明确记录）——本驱动保留了 `RGhA` 查找表转换路径，因此即使半浮点桌面也能出图，但会多一次全屏 CPU 转换（见风险 1/2）。另外 SwiftShader 首次冷启动 JIT 在 tb375fc 实测单次累计 35.777 秒（plan 文档 line 90），OPD2405 首次进桌面若慢属预期现象，可先配持久 JIT cache 或耐心等首轮。

---

## 7. OPD2405 上的潜在风险点（实机验收前必读）

1. **显示控制器非一致性 vs 16K 非缓存映射写性能**：`mapDeviceMemoryWithIndex(0, kIOMapInhibitCache)` 在 ARM64 下通常映射为 Device-nGnRnE（或 Device-nGnRE），CPU 直写绕过 cache 一致性（无需手动 clean dcache，配 `dsb sy` 顺序正确），但**非缓存写带宽低**。参考 tb375fc 实测 143–285 ms/帧（差分拷贝也未能提速，`fb-diff=1` 默认关闭）。OPD2405 每帧物理写 22.53 MB（11264×2000），P0 建议先稳 60 Hz 或确认 `disp-hz` 与实测帧率，避免 `disp-hz=120` 的软件 vsync tick 比 CPU 拷贝快而堆积背压（本驱动用 `transferred` 互斥只允许单帧在途，慢拷贝时自然丢 tick 不堆队列，但渲染帧率会低于 120）。
2. **半浮点 `RGhA` 转换成本与颜色空间**：若 WindowServer 走软件 Metal 后以虚拟机身份呈现 `RGhA`，驱动用 32K 查找表逐像素转换并支持 1×/2× 放大（1400×1000 逻辑→2800×2000 物理 = 280 万次半浮点转换/帧）。建议首测关注 `IOLog` 中 `half blit #...` 的 `px0/mid/nonZero` 值（`rawMid` 为 0.5 对应 sRGB 编码、0.214 对应 linear）来判断该传 `fb-half=2` 还是 `1`，颜色发灰/过曝时调它。`OpdGopDisplay.cpp` 对 format 只接受 `'BGRA'`、`'&BGA'`（单 plane）和 `'RGhA'`；若 WindowServer 提交其它格式或分块压缩格式会被拒（看 `OpdGopDisplay: surface rejected ... fmt=0x...` 日志或全局 `opd_gop_last_reject_reason`）。
3. **alpha=0xFF 必须保留 + LK 残留额外 OVL 图层**：OPD2405 OVL 按 alpha 字节混合，BGRX 的 `alpha=0` 会全透明（参考注释记录过 tb375fc 同样问题），本驱动强制所有输出像素 alpha=0xFF。此外 `drivers/Display/README.md` §5 提到 LK 可能在 `0xf93af000` 之外的内存留额外 OVL 图层（如解锁黄字提示），只写主 fb 盖不住它——若桌面下叠着黄字，需要用 `disp=2` 只读探针确认其 OVL 图层地址，再单独清掉该图层使能（不在本驱动默认行为里，避免乱写 OVL 寄存器）。
4. **`PE_current_console` 的 `v_baseAddr` 与 LK `atag,videolfb` 的一致性**：`drivers/Display/README.md` §10 验收清单第 3 项要求确认 `gop=... phys=0x...` 与 `PE_current_console` 一致。UEFI `Opd2405BootMemoryDxe` 若读到 `atag,videolfb-fb_base_l/h` 会用它作 GOP base；若 LK 的 `atag,videolfb` 与 DSI 实际 OVL 主层扫描地址不同（例如 LK 双缓冲切换了 OVL 地址），屏幕会定格或不同步。验证方法：先用 `disp=1/2` 只读探针看 OVL 图层 ADDR 寄存器实际值，再决定是否传 `gop-base=0x<实读地址>` 强制覆盖（`nub` 的 `DeviceMemory` 范围也会同步用该 base 分配）。`gopMapOffset` 处理了 `0xf93af000` 非 16K 对齐时的映射偏移。
5. **vRAM 映射大小限制**：nub index 0 `DeviceMemory` 只覆盖 `stride*height`（22,528,000 B）而非整个 108 MB carveout，驱动只访问首帧范围所以安全；若以后切双缓冲/直扫到后半帧，需扩大 nub range。
6. **`IOGraphicsFamily` / `IODisplay` 异步挂接**：`publishDisplayContainer` 会启动内核线程调用 `OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily")` 并 `allocClassWithName("IODisplay")` 挂到显示下面以提供 `IODisplayEDID` 和 ContainerID（触摸 `displayUUID` 配对依赖它）。已核实 `IOGraphicsFamily`、`IODisplay`、`AppleDisplay` 都在 OPD2405 的 26C5035r kernelcache 中（字符串计数 19/395/526），且 `IOMobileGraphicsFamily` 同理；但若 `attachDisplayObject` 日志显示 `not attached`（例如 kext 签名/trustcache 或生命周期问题），WindowServer 可能找不到匹配触摸 UUID 的 display。注意我们构造的 EDID DTD 时钟被 16-bit 字段钳到 655.35 MHz（plan 文档 `:109` 同样指出过此限制），但实际 mode 主要靠 IOAV `TimingElements` 表达（`publishDisplayAttributes` 用 `hTotal*vTotal*hz` 写 32-bit pixel clock，120 Hz 下 hTotal/vTotal 是派生的 reduced-blanking 时序而非真实面板 porch 807.045 MHz/3024/2224——面板时序由 LK 硬件定时器固定运行，GOP 不改时序，IOAV 数值只供 macOS mode 列表使用，核心保证 active width/height 和 hz 一致）。
7. **触摸 `displayUUID` 配对算法一致性**：`containerID()` 用 `FNV-1a(/chosen unique-chip-id + "builtin-display-container")`（参考 `NativeLegacyDisplay.cpp:1234-1252`）。OPD2405 触摸驱动（`TouchNT36532`）若发布的是别的 `displayUUID` 或 `kUSBContainerID` 格式，WindowServer 日志会报 `no usable displayUUID`。需主线程确认 OPD2405 触摸 HID 侧使用的 UUID 算法与此处一致（或读触摸侧属性匹配调整 `label`）。
8. **PD/DSI 电源与 DVFSRC**：本驱动完全不碰 DSI/DSC/DVFSRC 寄存器，只复用 LK 保持点亮的状态，因此不会触发“无 DSC 裸跑 48s 过流”或 144 Hz vcore 调压失败问题。但**屏幕睡眠唤醒（DPMS）**：macOS 空闲若触发 display sleep，逻辑 PM `setPowerState` 调原家族方法，原家族无真实 DSI 关闭序列（平台子类不在移植内），可能出现睡眠后唤醒不重绘或卡在 `setPowerState`；建议 bring-up 阶段系统设置里关闭自动显示器睡眠，或传 `vsync` 保活观察 `setPowerState` 日志（`PM obs` 回调日志已开启）。
9. **预链接/加载时序**：本驱动在 `preModLoad`/`postModLoad` 中用 `g_kernel_kmod_info.name` 注册 `OpdGopDisplay` 元类（父元类 `IOMobileFramebufferLegacy` 由 `com.apple.iokit.IOMobileGraphicsFamily` 的静态初始化注册）。`ensureMetaclassRegistered` 内部已先调 `OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily")` 再执行 `preModLoad`→`static_init`→`postModLoad`（原子状态机防并发重入）。为稳妥起见仍建议放在 `bsd_autoconf`/`IOKitBSDInit` 之后调用（不要在内核极早期 pre-IOKit 阶段调用）；若 `postModLoad` 返回非 0 错误，为避免 sheng 注释警告的“重复注册同一 metaclass”，状态会记为 `-3` 不再盲目重试，需看 `opd_gop_last_error` 排查。

---

## 8. 给主线程的最短执行清单（非本次执行）

1. 确认主线程整核编译已完成/处于可加入 archive 阶段（避免与当前并行编译写同一 build 目录冲突）。
2. （可选）把 `libOpdGopDisplay.a` 拷到 `tree/build/opd-gop-display/libOpdGopDisplay.a`，在 `opd2405_defconfig` 的 `CONFIG_XNU_EXTRA_LD_ARCHIVES` 追加 `-Wl,-force_load,{tree}/build/opd-gop-display/libOpdGopDisplay.a`。
3. 启动入口：在 `bsd_autoconf` 完成 `IOKitBSDInit()` 之后（或已有板级 late init 线程中）直接调用：
   ```c
   extern int opd_gop_display_start(void);
   ```
   （内部已自动 `OSKextLoadKextWithIdentifier` 加载 `IOMobileGraphicsFamily` 与 `IOSurface` 并注册元类）；或设 `XNU_NATIVE_LEGACY_DISPLAY=1` 走 `bsd_init.c` 现成钩子（本库 `native_legacy_display_probe` / `native_legacy_display_late_probe` 两个钩子符号均已导出且链接闭合）。
4. 推荐起步 boot-args：`disp-hz=60 vsync=60`（首轮求稳）或直接默认 `120`（本驱动默认 `disp-hz` 缺省即 120），`fb-half-res=1`（默认 1400×1000 逻辑），桌面发灰时加 `fb-half=2`，固定刷新加 `vsync-fixed=1`；出问题用 `opd-gop-disable=1` 一键关闭本驱动。
5. 上电后看串口/IOLog：`OpdGopDisplay: GOP console ...`、`GOP mapped ...`、`default surface ...`、`logical=...`、`service registered`、`frame kind=...`、`opaque blit #... px0=... nonZeroPairs=...`；若未出图按 `opd_gop_stage`（3=已 init，5=start 中，9=已 registerService，10=started）和 `opd_gop_last_error`/`native_legacy_surface_rejected` 日志定位。
