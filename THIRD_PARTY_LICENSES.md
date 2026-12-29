# Third-Party Licenses and Provenance

[![License](https://img.shields.io/badge/license-BSD--2--Clause--Patent-blue.svg)](LICENSE)

This repository's **original** code, patches, scripts, and documentation are released under the **BSD 2-Clause + Patent License** (`BSD-2-Clause-Patent`, see [`LICENSE`](LICENSE)) — the same license family used by UniXNU/ArmCpu and Project Mu.

Bundled or adapted third-party components retain their own licenses and copyright notices:

| Component | Location | License / Provenance |
|---|---|---|
| **ArmCpu** driver source (modified) | `drivers/ArmCpu/` | `BSD-2-Clause-Patent`, see `drivers/ArmCpu/LICENSE`. Upstream: UniXNU `ArmCpu` project. |
| **MtkUfs QR generator** (`qrcodegen.c/.h`, `host_test_qr.c`) | `device/package/MtkUfs/qr/` | **MIT License**, Copyright (c) Project Nayuki (full notice preserved in file headers). |
| **UEFI platform & silicon files** | `uefi/` | Derived from Project Mu / Mu-Silicium ecosystem files (`BSD-2-Clause-Patent`); requires upstream `Mu_Basecore` and submodule dependencies which are not vendored here. |
| **XNU patches and build scripts** | `patches/`, `device/patches/`, `soc-mt6897/patches/` | Patches apply against UniXNU / Apple XNU (`APSL-2.0` for XNU source). XNU source files themselves are **not** redistributed here — apply patches to your own checked-out tree. |
| **Mali bring-up references** | Referenced in docs (`panthor` Linux DRM driver, `redwood_mtkgpu.c`, `iPocOS`) | Referenced for register/protocol layout only; external reference repositories are not vendored into `reference/` here. |

## Proprietary artifacts — explicitly not redistributed

- **Apple proprietary binaries** (macOS IPSW contents, dyld shared caches, SkyLight, OpenDirectory, Metal/IOAccelerator frameworks, etc.) remain the property of Apple Inc. This project is an interoperability / bring-up effort: you must supply your own legally obtained firmware/IPSW.
- **MediaTek / OPPO / Arm proprietary firmware** (`mali_csffw.bin`, NT36532 touch firmware `FW_NT36532_HUAXING.img`, VOOC `oplus_vooc_fw_op10.bin`, `connsys_wifi` firmware partitions) is **not** uploaded to this repository. Extract firmware locally from your own device (`convert_firmware.py` regenerates `mali_csffw_blob.h` locally and verifies its SHA-256).
- **Compiled boot images and kernel Mach-O binaries** are intentionally excluded to keep the repository clean of proprietary binary blobs.

SPDX short identifiers used in this project: `BSD-2-Clause-Patent` (project default), `MIT` (Nayuki QR library), `APSL-2.0` (upstream XNU, applied via patches only).
