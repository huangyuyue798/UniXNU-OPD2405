# OPD2405 Full-Scope Gated Roadmap (G0–G5+ and Beyond)

[![Language: English](https://img.shields.io/badge/Language-English-blue)](ROADMAP.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](ROADMAP.zh-CN.md)

**Language / 语言：** [English](ROADMAP.md) | **[简体中文](ROADMAP.zh-CN.md)**

> Updated 2026-12-29: **The ultimate goal is full hardware driver completeness — every peripheral on OPD2405 properly supported and polished under macOS 27.3.** Screen bring-up (G3) and touch (G4) are only Phase I. Historical Dec 28 gate text is archived in [`ROADMAP_MASTER.zh-CN.md`](ROADMAP_MASTER.zh-CN.md).

## Overriding engineering rules

1. **Gate discipline, no skipping**: complete a gate's hard criteria before enabling downstream code. Downstream work that is purely offline and side-isolated may be prepared in parallel, but on-device activation must follow order.
2. **Regression = immediate rollback**: if an earlier gate degrades (CPU core stall/drop, freeze, `launchd` or `WindowServer` killed, filesystem corruption), stop downstream changes and return to the last known-good baseline of that gate.
3. **8-core SMP always**: `cpus=1` and any reduced-core boot arguments are permanently forbidden.
4. **One falsifiable variable per run**: change one clear variable, revert immediately if ineffective; do not stack unverified patches and rely on luck.
5. **Locked route**: do not pivot the main route based on a single chat idea; route changes require local data evidence and user approval. Verify user observations against local logs/snapshots first.
6. **Safety fallback is host-backed, not blind PSCI trust**: pre-arm `misc->_a` (`WP64 PRE-ARM`) and keep `_b` `tries_remaining=1` (`BCAB` `0x1F`); host monitors timeouts so power-cycling lands in ColorOS `_a`.
7. **Honest reporting**: always state (1) current and prerequisite gate quantitative metrics, (2) confirmed facts vs unverified hypotheses, (3) the single next action. Never call kernel-drawn text a desktop, manual reboot an auto-reset, or untriggered code "verified".
8. **Boot-arg red lines**: keep `sandbox_enforce=0` and `exec-stand-in=/private/apfs_noop`; **never** pass `cs_enforcement_disable` (triggers AMFI panic); never disable `cs_system_enforcement` / `cs_process_enforcement` globally or break `mac_vnode_check_signature` (breaks `cs_blob` and dyld `vm_shared_region`); add custom binaries via CDHash into `trustcache.bin`.

## Phase I — Core GUI Foundation Gates

| Gate | Hard acceptance criteria | Status |
|---|---|---|
| **G0** — Measurement & clean baseline | Clean WP141 image (no `cpus=`, no M2 flag, no touch args); fresh S61 evidence verified (not stale page); safe auto-return to ColorOS `_a` (`uid=0`, `boot_completed=1`). | **PASS** (`sec151`, `sec152`) |
| **G1 (M1)** — 8-core SMP stability | 8 cores online (`smp=1`); **2 consecutive** 90–120 s runs after stabilization with 0 IRQ/CS stalls > 0.5 s on every core; `launchd` alive throughout; `WindowServer` exec'd and alive at window end; `WP72 LAUNCHD window end` logged and persisted; automatic return to ColorOS `_a`. | **PASS** (`sec158`, `sec159` on `boot-p0-g1-fix2.img`) |
| **G2 (M2)** — Software composition loop | (1) 2 consecutive multi-core runs with 8-core zero-drop and `launchd`/`WindowServer` alive on a **clean image** (no diagnostic `RB_PANIC` shield or VFS `lstat` spoof needed); (2) `g_m2_diag` proves `WaitMetal` patch executed on device and read-back matches, software switch `sw` (`g[11]`) active; (3) `WindowServer` enters software-composition loop and `native_legacy_swapstat` frame/swap counters rise monotonically. | **IN PROGRESS** — blocked on OD `/Search` fast failure → `libinfo` inactive |
| **G3** — Real desktop on panel | Frame chain from `WindowServer` buffers (`IOSurface`/backing store) to display interface verified; `OpdGopDisplay` (`native-legacy-swap` path) receives real `WindowServer` frame physical addresses; controlled `kPEDisableScreen` switch to GOP. Visible `WindowServer`-drawn desktop refreshes as frames submit; 8-core stable ≥10 min without freeze, flicker or fallback to console. | Not started |
| **G4** — Touch (and stylus) input | Validate power/reset/bus/ID/HID report descriptor with GPIO IRQ off first (`touch=4 touch-hid=1 offline-hid-input=1` polling or one-shot trigger; **no `touch-edge-hook`** until IRQ line proven clean); then verify events enter macOS HID and `WindowServer` consumes them; tap/drag icons at center and corners with accurate `0–19999 × 0–27999` → `1400 × 1000` logical-point mapping; ≥5 min continuous touch with zero IRQ storms, core drops or freezes. | Package source ready; gate validation not started |

## Phase II — GPU Driver and Metal Acceleration

> Driver CSF stages L0/L1/L2/L3 are **already proven on hardware** (see `../evidence/gpu_l2_l3_summary.json`). Phase II here is about connecting that proven GPU command-submission engine to macOS graphics frameworks.

| Sub-gate | Scope | Acceptance criteria |
|---|---|---|
| **G-GPU-A — Harden CSF engine in normal OS context** | Package the verified `libOpdMali.a` + `L2Fix` + `L3Fix` cleanly (single writer lock, proper 64B-aligned ring padding, monotonic counters, `CLR(+0x08)` BG3D clock gate discipline, safe OPP policy); make sure it runs alongside `launchd`/`WindowServer` without G1/G2 regression. | L2/L3 diagnostic self-check still passes (`L2=300`, `L3 r=300 ok=256 fl=0`) during an active launchd/WindowServer session with all 8 CPU cores at `max_irq_ms=max_cs_ms=0`. |
| **G-GPU-B — IOKit GPU provider & IOSurface** | Build `IOGPUFamily`/`IOAccelerator` (or `IOMobileGraphicsFamily`-compatible) provider exposing GPU ID/capabilities and user client methods (`s_submit_command_buffers`, shared memory/BO mapping into task map). Share backing store with `IOSurface` so compositor buffers and GPU buffers refer to the same physical pages with coherent cache management. | `ioreg` shows provider and user clients opening cleanly; test app maps a buffer and GPU writes pixels to it; IOSurface wrapping a GPU buffer renders without CPU memcpy corruption. |
| **G-GPU-C — Metal plugin and shader compiler stack** | Implement user-space Metal plugin (`MetalPluginName` bundle implementing `_MTLDevice`/`IOGPUMetalDevice` subclass `-initWithAcceleratorPort:`, command queue, render/compute encoders); shader pipeline via MSL → SPIR-V (`SPIRV-Cross` / metal-shaderconverter) or AIR → SPIR-V → **Mesa PanVK** (Valhall compiler backend). Sign plugin/dylib CDHashes into `trustcache.bin` and satisfy rootless xattr for `/Library/GPUBundles`. | `MTLCreateSystemDefaultDevice()` returns non-null backed by Mali provider; offscreen compute shader and triangle render readback matches reference; plugin passes AMFI with **code signing fully enabled**. |
| **G-GPU-D — WindowServer Metal integration** | Point WindowServer's Metal device discovery at our GPU provider (or hybrid path); keep IOSurfaceAccelerator bridge minimal/fallback-safe until `IOSurfaceAccelerator` transforms are implemented. | WindowServer composites via Metal (or hybrid accelerated composition) without `WaitMetal` stalls; GPU load counters advance and frame rate measurably exceeds CPU-only software rendering. |

## Phase III & IV — Full Peripheral Drivers and System Maturity

**Phase III is a full project pillar, not an optional afterthought.** After core GUI/touch (and in staged parallel research tracks), bring up **every** peripheral subsystem to macOS-native service quality. The authoritative hardware matrix, addresses, firmware locations and per-device gates are maintained in **[`PERIPHERAL_ROADMAP.md`](PERIPHERAL_ROADMAP.md)**:

1. Display controller / panel native timing (120 Hz default, optional 144 Hz DVFS), DSC/DUAL-DSI, and **dual KTZ8866 backlight** brightness control integrated with macOS brightness UI.
2. Active stylus (pressure, tilt, buttons, hover) and pogo-connected keyboard accessory (`pogo_wakeup`, `touchpanel_kpd`) alongside finger multi-touch.
3. **Audio subsystem**: `mt6897-mt6368` codec + 3× `aw882xx` smart amplifiers (4 speakers, thermal/excursion protection, reverse-channel layout), microphone array capture, headset jack detection/buttons, `fsa4480` Type-C audio mux, audio DSP firmware/clocking.
4. **Wireless & positioning**: MediaTek CONSYS Wi-Fi 6 2×2 160 MHz, Bluetooth 5.4 (A2DP/HID/GATT), GNSS positioning, FM research (firmware loaded from dedicated `connsys_wifi` partition, not `/vendor/firmware`).
5. **Power, battery, charging and thermals**: MT6375 PMIC + `mtk-gauge` fuel gauge reporting to `pmset`/IOKit; safe USB/PD charging first, then SC8547A master/slave divider SuperVOOC fast charge using proper VOOC firmware/protocol and mandatory thermal guardrails; CPU/GPU DVFS OPP scaling (safe OPP ramp avoiding PMIC brownout), thermal sensors and throttling/cooling-device policies, suspend/resume (`sleep`/`wake`) and idle power management.
6. **USB-C and USB data**: USB host (XHCI) for HID/storage/Ethernet, USB-C CC/PD role & orientation switching (`11201000.usb0`, `extcon-usb`), device-mode networking where supported.
7. **Cameras, flash and sensors**: camera sensors, CamISP/CCI capture (`camisp-l13/l14`, `camera-camsys-ccu`), LED flash/torch (`flashlights_dunhuang`); accelerometer/gyro for rotation, ALS for auto-brightness, proximity/hall for cover sleep (exact sensor IC models/addresses to be confirmed from stock DTB/sensor HAL — never guessed).
8. **Storage and Data partition maturity**: reliable writable APFS `/System/Volumes/Data` on real UFS (or safe partitioned volume) with full IOMedia block device semantics, health checks and zero interference with ColorOS slots/partitions.

**Phase IV (Maturity / G5-soak)** acceptance:
- Persistent boot configuration; optional hiding of verbose `-v` console after desktop switch is rock-solid; documented ColorOS ↔ macOS switching and slot-protection procedure.
- Suspend/resume cycle test (≥50 cycles without leak/hang), battery-drain comparison vs ColorOS idle, thermal steady-state test under sustained GPU/CPU load.
- **≥10 complete cold boots** into macOS desktop with touch, audio, Wi-Fi/BT, charging reporting and all enabled peripherals working; 30+ minutes interactive daily-use session; repeated boot partition and ColorOS `_a` health checks pass.

## Software Metal Fallback Note (parallel option)

`drivers/SwiftShaderPrep/` holds an ABI-verified prototype `IOAccelSwiftShader` (272/272 vtable slots matching `IOAccelerator`, correct PAC diversity) for `IOServiceOpen`/plugin discovery smoke tests, but **its local prototype lacks an AIR/Metal render backend**. A software Metal fallback requires the full SwiftShader Metal bundle/dylib and `IOAccelSwiftShader` implementation (reference: tb375fc display-120Hz workspace approach using `NativeLegacyDisplay` + SwiftShader). It is a pragmatic bridge option for early desktop UI, **not** a substitute for the end goal of full native Mali GPU acceleration.
