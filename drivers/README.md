# Drivers Overview — OPD2405 macOS Port

[![Language: English](https://img.shields.io/badge/Language-English-blue)](README.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](README.zh-CN.md)

**Language / 语言：** [English](README.md) | **[简体中文](README.zh-CN.md)**

> Overall goal: **complete, working drivers for every peripheral on OPD2405 under macOS 27.3**. See [`docs/PERIPHERAL_ROADMAP.md`](../docs/PERIPHERAL_ROADMAP.md) for the full peripheral matrix and per-device acceptance gates.

For kernel packaging, `device/package/` (originally `unixnu-opd2405/package`, linked into the tree as `kits/opd2405`) is the device package compiled by UniXNU.

| Driver | Path | Linkage / verification status |
|---|---|---|
| **ArmCpu** (CPU SMP, PSCI, GIC/IPI) | `ArmCpu/ArmCpu.cpp` | Built into `libArmCpu.a` (SHA-256 prefix `741f4b028e592ec2` locked by build scripts). Includes `OPD_ICPENDR_M1_FIX`, 64-IRQ post-EOI drain cap, `ml_get_cpu_number` IPI target fix, and PPI20 IPI path. Validated by G1 two-run 8-core acceptance. |
| **MtkUfs** (MediaTek UFS HCI 4.0) | `../device/package/MtkUfs/` | Compiled into kernel via device package. Provides storage access and raw UFS log pages (S60, S61, panic page 62 `OPDPEV02`). System/UFS partitions are **write-protected by design** (`reportWriteProtection`) while RAM-mode `MtkUfsBlock` is writable. `libShengUfs.a` and `MtkUfsDriver.cpp` are frozen on the verified build. |
| **TouchNT36532** (SPI2 touch + pen) | `../device/package/TouchNT36532/` | In device package (`MtkSpi2.cpp`, probe and board headers + host tests). SPI clock must stay **1 MHz** on OPD2405. Gate G4 finger + stylus validation is pending after GUI desktop. |
| **GopDisplay** (legacy GOP framebuffer interface) | `GopDisplay/` | `libOpdGopDisplay.a` is force-loaded into the kernel (`-Wl,-force_load`); `OpdGopDisplay` symbols appear in the tested kernel `nm` table. GOP mode switch (`kPEDisableScreen`) is deliberately disabled until G2/G3 gates allow it. |
| **Mali-G615** (Valhall CSF GPU) | `MaliG615/` | Kernel CSF stages **L0, L1, L2 and L3 have ALL passed on real hardware** (see below). User-space Metal hardware acceleration is the next major stage. |
| **SwiftShaderPrep** (software Metal experiment) | `SwiftShaderPrep/` | Offline source and ABI headers. Prototype `IOAccelSwiftShader` matches `IOAccelerator` vtable slots (272/272) for smoke testing, **but lacks an AIR/Metal render backend** in the local version — it is not a complete software Metal implementation. |

## Mali-G615 MC6 verified results and source layout

> Driver-internal **L0/L1/L2/L3** stages refer to CSF hardware bring-up stages, **not** the older high-level planning label where "L2" meant the user-space Metal API layer.

- **Real-device pass record (WP60 Phase B, `--mali`, `flags=2`)**:
  - Library set: `libOpdMali.a` from `drivers/MaliG615_main` (stored here in **`MaliG615/core/`**) + `libOpdMaliL2Fix.a` and `libOpdMaliL3Fix.a` built from `MaliG615/L3/ring_fix/src/`.
  - Measured results: `P2M r=300` (L1 `GLB_PING` OK), **`L2=300`** (CSG0 start/config acked, CS ring job executed and GPU wrote test magic values into the target BO, CPU verified them), and **`L3 r=300 bo=16 iso=16`, `S ok=256 fl=0 f=0`** (16 isolated BOs all pass + 256 consecutive job submissions all pass with zero faults).
  - Build hashes for `L2Fix`/`L3Fix` are recorded in `evidence/gpu_l2_l3_summary.json` and `MaliG615/L3/ring_fix/build_result.json`.
- **Critical BG3D clock-gate polarity (MT6897)**: gate uses non-inverted `setclr` — **write `CLR` at offset `0x08` to open/ungate the clock (STA bit0 → 0)**; write `SET` at `0x04` to **turn clock OFF**. Older notes had this reversed and reading `GPU_ID` with a gated clock caused SError `esr=0xbe000011`. The source in **`MaliG615/core/OpdMaliGpueb.cpp`** (`MaliG615_main`) already has this WP57 fix. **Do not revert it** from the older `MaliG615/STATUS.zh-CN.md` text.
- **What `ring_fix` fixes** (compared to original `L2/src`):
  1. Keeps `insert`/`extract` monotonic across CSG restarts (stops `insert == extract` empty-ring deadlock after terminate/restart).
  2. Pads jobs to 64-byte cache-line boundaries so the CS prefetcher never prefetches stale unwritten instructions.
  3. Wraps physical write positions modulo `ringSize` and serializes all job submissions through one L2Fix engine (`OpdMaliL3` delegates to L2Fix instead of writing ring pointers behind its back).
- **Directory map**:
  - `MaliG615/core/` — **the L1/L0 version actually used in the passing tests** (`drivers/MaliG615_main`).
  - `MaliG615/L2/` — earlier original L2 module sources (kept for diff reference; prefer `ring_fix` for actual runs).
  - `MaliG615/L3/src/` — original L3 sources before `ring_fix`.
  - `MaliG615/L3/ring_fix/` — **the verified L2Fix/L3Fix sources and build script (`build_fix.py`)**.
- **Proprietary firmware not included**: `mali_csffw_blob.h` is **not** published. Extract `mali_csffw.bin` from your own device (`/vendor/firmware/mali_csffw.bin`) and run `python3 tools/convert_firmware.py` to generate the header and verify byte-for-byte round-trip. Reference firmware length is `290816` (`0x47000`) with SHA-256 `81bef7649fc3c056fae347c4511dd9d2f80f081dc07ac6c4ad9c8fbb7c302f56`.

## Remaining GPU path toward native Metal

1. Run the verified L1+L2Fix+L3Fix engine cleanly inside a `launchd`/`WindowServer` session without G1/G2 regression.
2. Implement an IOKit GPU provider (`IOGPUFamily`/`IOAccelerator`-compatible) and user client methods, with IOSurface backing-store sharing.
3. Implement user-space Metal plugin bundle (`MetalPluginName`, `_MTLDevice`/`IOGPUMetalDevice` subclass, command queues/encoders), with plugin and dylib CDHashes added to `trustcache.bin` (code signing stays enabled).
4. Shader compiler stack: MSL/AIR → SPIR-V → **Mesa PanVK/Panfrost** (Valhall). Reference `SuperProgramer64/iPocOS` (G615 MC6) for community progress; `NativeMetal` targets Adreno 740 only and cannot be dropped in unchanged.
