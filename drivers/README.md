# Drivers Overview (English + 中文)

## English

This directory collects the device driver code used or developed for OPD2405. For kernel-package integration, `device/package/` (from `unixnu-opd2405/package`) is the canonical tree linked by UniXNU's device build (`kits/opd2405`).

| Driver | Path | Linkage / verification status |
|---|---|---|
| **ArmCpu** (CPU SMP, PSCI, GIC/IPI) | `ArmCpu/ArmCpu.cpp` | Built into `libArmCpu.a` (SHA-256 prefix `741f4b028e592ec2` locked by build scripts). Includes `OPD_ICPENDR_M1_FIX`, 64-IRQ post-EOI drain cap, `ml_get_cpu_number` IPI target fix, and PPI20 IPI path. Validated by G1 two-run 8-core acceptance. |
| **MtkUfs** (MediaTek UFS HCI 4.0) | `../device/package/MtkUfs/` | Compiled into kernel via the device package. Provides root/Data UFS access and dedicated raw UFS log pages (S60, S61, panic page 62 `OPDPEV02`). `libShengUfs.a` and `MtkUfsDriver.cpp` are frozen on the verified build. |
| **TouchNT36532** (SPI2 Novatek touch) | `../device/package/TouchNT36532/` | Built in the device package; `MtkSpi2.cpp` and board probe sources included with host tests (`tests/MtkSpi2HostTest.cpp`). Touch IRQ/UI validation is deferred to Gate G4. |
| **GopDisplay** (legacy GOP framebuffer interface) | `GopDisplay/` | `libOpdGopDisplay.a` is force-loaded into the kernel (`-Wl,-force_load`); symbols such as `OpdGopDisplay::directSlot` and `vsyncFired` are present in the tested kernel symbol table. Screen switching (`kPEDisableScreen`) is deliberately **not** enabled before G2/G3 passes. |
| **Mali-G615** (Valhall CSF GPU probe & bring-up) | `MaliG615/` | Core probe entry (`_opd_mali_probe_entry`, `_opd_mali_bringup_sync`) is linked in the tested kernel image (66 `OpdMali`/`opd_mali` symbol matches in `swcomp98` nm). Idle unless `-opd_mali_probe` is supplied. Full Metal acceleration is **not** working yet. |
| **SwiftShaderPrep** (software IOAccelerator experiment) | `SwiftShaderPrep/` | Offline source and ABI headers only; not part of the active display path. Current GUI path uses SkyLight's built-in software composition (`opd-ws-swcomp`). |

### Mali-G615 source layout and firmware note

- `MaliG615/core/`: L0 GPUEB power/OPP (`CMD_COMMIT` restricted to `target=1` (`TARGET_GPU`) at `idx=5` = 350 MHz safe working-table entry — never `TARGET_STACK`), BG3D gate hold, LPAE AS0 page-table construction (4 KiB pages, 3-level LPAE with L3 tables covering `<0x08200000`), CSF firmware section loader (skips `PROT` bit-5 sections and maps the `0x04000000` shared interface window non-cacheable), CSF MCU AUTO start and `GLB_PING` round-trip. Uses non-cacheable MMIO mappings and bounded timeouts (zero infinite loops, zero `panic` calls).
- `MaliG615/L2/`: experimental CSG ring buffer, buffer object (BO) LPAE mapping and command-stream job submission modules (`libOpdMaliL2.a` compiled offline with `-Wall -Wextra -Werror`, zero errors).
- `MaliG615/L3/` and `MaliG615/L3/ring_fix/`: CS job submission layer plus the later ring-buffer layout fix iteration (compiled into `.a` archives offline; hardware execution remains unverified).
- **Proprietary firmware intentionally omitted**: `mali_csffw_blob.h` is **not** published here. Extract `mali_csffw.bin` from your own device (`/vendor/firmware/mali_csffw.bin`) and run `python3 tools/convert_firmware.py` to generate the header and verify its SHA-256 and byte-for-byte round-trip. Expect length `290816` (`0x47000`) and SHA-256 `81bef7649fc3c056fae347c4511dd9d2f80f081dc07ac6c4ad9c8fbb7c302f56` for the reference firmware.
- Detailed Chinese bring-up notes: `MaliG615/STATUS.zh-CN.md`.

---

## 中文

本目录汇总 OPD2405 移植中使用或自研的驱动源码。内核构建实际打包时，设备包目录以 `device/package/`（即原 `unixnu-opd2405/package`，映射为源码树的 `kits/opd2405`）为准。

- **8 核 CPU 驱动（`ArmCpu`）**：已编入 `libArmCpu.a` 并通过 G1 连续两轮 8 核全在线验收。核心修复包括 SPI IPI 先清 `ICPENDR` 再分发、EOI 后最多排空 64 个中断、按 `ml_get_cpu_number` 对齐 `IROUTER` 目标编号、定时器 IRQ 回调内不做 UFS I/O。
- **UFS（`device/package/MtkUfs`）**：已编入内核并承担启动盘/数据盘读写以及 UFS 日志页落盘。红线：当前验收态锁死 `libShengUfs.a` 与 `MtkUfsDriver.cpp`，禁止用失败轮次的旧方案改动它们。
- **显示（`GopDisplay`）**：已作为 `libOpdGopDisplay.a` 强链进内核（`nm` 可查），用于 legacy 显示接口/帧计数观测；按门禁规定在 G2 通过前不强开 GOP 切屏。
- **GPU（`MaliG615`）**：G615 **MC6**（6 GPU 核，CSF v2.5.0）。L0/L1（GPUEB 上电、OPP 安全档、LPAE AS0 页表、CSF 固件装载、`GLB_PING`）代码完整且离线编译/解析测试通过，入口符号已链入当前测试内核（默认不传 `-opd_mali_probe` 时只打印一行并退出，不做 MMIO 写入）；L2（CSG 环与 BO 映射）、L3（作业提交）及 `ring_fix` 版本完成离线交叉编译。**硬件 L2/L3 执行与 Metal 加速尚未打通**，所以 G2 阶段采用 SkyLight 软件合成路线。
  - 合规说明：仓库不分发 GPU 固件二进制数组 `mali_csffw_blob.h`。请从自己设备的 `/vendor/firmware/mali_csffw.bin` 用 `tools/convert_firmware.py` 本地生成并核对哈希。详细中文说明见 `MaliG615/STATUS.zh-CN.md`。
