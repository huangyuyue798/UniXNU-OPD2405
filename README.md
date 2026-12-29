# UniXNU on OPPO OPD2405 (OPPO Pad 3) — Native macOS 27.3 Port

[![Language: English](https://img.shields.io/badge/Language-English-blue)](README.md)
[![语言: 简体中文](https://img.shields.io/badge/语言-简体中文-red)](README.zh-CN.md)
[![License](https://img.shields.io/badge/License-BSD--2--Clause--Patent-green)](LICENSE)
[![G1 8-Core SMP](https://img.shields.io/badge/G1_8--Core_SMP-PASS_2%2F2-brightgreen)](#4-completed-8-core-contribution-m1--g1)
[![GPU CSF](https://img.shields.io/badge/GPU_CSF_L2%2FL3_HW-PASS-blueviolet)](#5-gpu-driver-progress-mali-g615-mc6)

**Language / 语言：** [English](README.md) | **[简体中文](README.zh-CN.md)** *(click to switch)*

> **Status snapshot (2026-12-29, after `sec260` / `swcomp98`)**
> **Work in progress.** 8-core CPU SMP stability (Gate G1 / M1) passed two consecutive 120-second real-device runs; **Mali-G615 CSF kernel command-stream bring-up has passed L2 and L3 on real hardware** (`L2=300`, `L3 r=300 ok=256 fl=0`). Current Gate G2 is blocked by OpenDirectory `/Search` failing fast in normal mode, which stops `libinfo` registration and stalls `WindowServer` before SkyLight `WaitMetal`.

---

## 1. Ultimate Goal — Full Hardware Driver Completeness, Not Just Screen + Touch

**Our goal is to make every hardware subsystem and peripheral on the OPPO OPD2405 work properly under native macOS 27.3 — a genuinely usable macOS tablet, not merely "screen lights up + touch works".**

Lighting up the real `WindowServer` desktop (Gate G3) and enabling touch (Gate G4) are only **Phase I — the core GUI foundation**. On top of that, the project explicitly includes:

- **Phase II — Native GPU / Metal acceleration** on Mali-G615 MC6 (IOKit GPU provider, IOSurface sharing, Metal plugin/ICD, shader compiler pipeline).
- **Phase III — Full peripheral driver bring-up**: native display pipeline and backlight brightness, touch **and active stylus**, audio speakers/amps/microphones/headset jack, **Wi-Fi 6 + Bluetooth 5.4 (+ GNSS/FM)**, **battery gauge, PMIC and SuperVOOC fast charging**, thermal management / CPU & GPU DVFS / suspend-resume and power efficiency, USB-C data & role switching, physical keys and Pogo keyboard connector, cameras and LED flash, motion/ALS/proximity sensors, and storage/APFS Data-volume health.
- **Phase IV — Daily-usability polish and soak testing**: clean ColorOS ↔ macOS dual-boot switching, power efficiency, thermal comfort, multi-day stability and repeated cold-boot health checks (no data corruption).

Full peripheral hardware parameters, verified addresses/firmware paths, and per-subsystem acceptance criteria are in **[`docs/PERIPHERAL_ROADMAP.md`](docs/PERIPHERAL_ROADMAP.md)**.

### Target hardware

| Item | Verified specification |
|---|---|
| Device | OPPO Pad 3 (`OPD2405`, internal `OP6159L1` / `k6897v1_64`) |
| SoC | MediaTek Dimensity 8350 (**MT6897**) |
| CPU | **8 cores**: 1× Cortex-A715 3.35 GHz + 3× Cortex-A715 3.20 GHz + 4× Cortex-A510 2.20 GHz |
| GPU | Arm Mali-**G615 MC6** (Valhall CSF, firmware interface v2.5.0) — *6 GPU shader cores, distinct from the 8 CPU cores* |
| Memory / Storage | 12 GB LPDDR5X (`ram_phys_base = 0x40000000`), UFS 4.0 (SKhynix HN8T…, LUN2 ≈ 238.4 GiB holds Android `sdc`) |
| Display / Touch / Stylus | 11.61" 2800×2000 CSOT LTPS LCD (dual DSI, DSC 8bpp, 120/144 Hz), Novatek NT36532 touch + pen (SPI 1 MHz), dual KTZ8866 backlight drivers |
| Audio / Wireless | `mt6897-mt6368` codec + 3× `aw882xx` smart-amp (4-speaker) + Type-C audio (`fsa4480`); MediaTek CONSYS Wi-Fi 6 2×2 160 MHz + BT 5.4 (+ `connsys_gnss` / FM nodes) |
| Power / Other | MT6375 PMIC + fuel gauge, SC8547A charge pumps / 67W SuperVOOC (VOOC firmware `oplus_vooc_fw_op10.bin`), 67W battery (~9.2–9.5 Ah), cameras + flash (`camisp-l13/l14`, `flashlights_dunhuang`), USB0 `11201000.usb0`, Pogo connector wakeup (`pogo_wakeup`) |
| Runtime environment | `xun` hypervisor (EL2 traps GIC/SMC), arm64e with PAC, slot `_b` for macOS tests, slot `_a` for ColorOS recovery |

## 2. Overall Milestone Roadmap

We follow strict gate discipline (`cpus=1` is forbidden, one falsifiable variable per run, immediate rollback on regression). Phase I gates G0–G4 are the foundation; they do **not** end the project.

| Phase / Gate | Scope | Status |
|---|---|---|
| **P1-G0** — Trusted baseline | Clean WP141 baseline, safe one-shot slot rollback to ColorOS `_a` | **PASS** (`sec151`, `sec152`) |
| **P1-G1 (M1)** — 8-core CPU SMP stability | 8/8 cores online, zero IRQ/CS stalls, `launchd` and `WindowServer` survive full 120 s window, auto-return to `_a` | **PASS (2/2 consecutive runs: `sec158`, `sec159`)** |
| **P1-G2 (M2)** — WindowServer software composition | Clear early IPC blockers, run `WaitMetal` bypass (`g_m2_diag`), get monotonically increasing frame/swap counts | **IN PROGRESS — BLOCKED on OD `/Search` → `libinfo`** |
| **P1-G3** — Real desktop on internal panel | `WindowServer` pixels on internal display via `OpdGopDisplay`/native path (no forced GOP switch before G2) | Not started |
| **P1-G4** — Touch and stylus input | NT36532 finger multi-touch and stylus events into macOS HID driving the real UI | Source built in package; gate validation not started |
| **P2-GPU** — Native GPU acceleration | Kernel CSF stages **L0/L1/L2/L3 already passed** → next: IOKit GPU provider, IOSurface sharing, Metal plugin/ICD (PanVK/Mesa shader route) | Kernel CSF stages done; Metal user stack pending |
| **P3-PERIPH** — All peripheral drivers | Display/backlight, stylus, audio/mic, Wi-Fi/BT/GNSS, battery/charging, thermal/DVFS/sleep, USB-C, keys/Pogo, cameras/flash, sensors | Planned with per-device gates — see [`docs/PERIPHERAL_ROADMAP.md`](docs/PERIPHERAL_ROADMAP.md) |
| **P4-SOAK** — Full-system maturity | Sleep/wake reliability, battery life, sustained performance, ≥10 cold-boot cycles into GUI + all enabled peripherals without `/data` corruption | Not started |

Detailed gated criteria: [`docs/ROADMAP.md`](docs/ROADMAP.md) (original Chinese gate text: [`docs/ROADMAP_MASTER.zh-CN.md`](docs/ROADMAP_MASTER.zh-CN.md)).

## 3. Supporting Infrastructure and Drivers Already Working

Beyond the 8-core kernel bring-up below, the tested kernel image links:
- **`MtkUfs`** (custom MediaTek UFS driver): storage access and raw UFS log pages (S60, S61, panic page 62 `OPDPEV02`). UFS system partitions stay write-protected by design while RAM-mode APFS is writable.
- **`OpdGopDisplay`** (`libOpdGopDisplay.a` force-loaded): legacy framebuffer hooks present in kernel symbol table (screen switch gated to G3).
- **Remote shell and observability**: camera-free remote shell (`unixnu_shell.py`, UFS `OPDCMD01`/`OPDLOG01` slots, QR-on-screen report channel, KASLR offline symbolization tools).
- **Early userspace bring-up**: custom Mach-O execution (CDHash added properly to `trustcache.bin` rather than disabling code signing globally), RAM-backed writable APFS (`md0`/RAM `MtkUfsBlock` + `newfs_apfs` + `mount_apfs`), dyld shared cache mapping, `ioreg` and core utilities working.

## 4. Completed 8-Core Contribution (M1 / G1)

> **“8-core” means 8 CPU cores in SMP** (`mpidr=0x81000000..0x81000700`, including C5). GPU CSF bring-up is separate (Section 5).

1. **ArmCpu GIC/IPI and IRQ fixes** ([`drivers/ArmCpu/ArmCpu.cpp`](drivers/ArmCpu/ArmCpu.cpp), [`scripts/bringup/_patch_m1_ipifix.py`](scripts/bringup/_patch_m1_ipifix.py)):
   - `OPD_ICPENDR_M1_FIX`: clear SPI IPI software-pended latch in GICD `ICPENDR` **before** calling `ipi_handler()` (`dsb sy; isb`).
   - Bounded IRQ drain (max **64** per entry, **after** EOIR so EOI is never skipped).
   - IPI target numbering via `ml_get_cpu_number(peer->signalTarget())` matching `IROUTER` routing.
   - Timer IRQ callback slimmed to local `timer_call` re-arm + atomic counter only (no UFS I/O in IRQ).
2. **Multi-core exec and launchd baseline**: WP141 `kern_exec.c` + `exec-stand-in=/private/apfs_noop` (`smp=1`), RAM-backed writable Data preparation (`dslocal`, `/private/etc`, launchd state dirs).
3. **G1 `fix2` — OD installer-mode `MNT_UNION` bindfs** ([patch](patches/xnu/g1-fix1-to-fix2-od-installer-mode.patch)):
   - Seeded `/private/etc/rc.cdrom` and `/private/opd_sys_inst/Installation` on the RAM Data volume and union-mounted onto `/System` before OD loaded config. Union `ENOENT` fallback keeps `/System/Library` intact while `/System/Installation` resolves.
   - Unmodified OD entered native `_od_installer_mode`, skipped `/Search` panic/watchdog, and stayed in its main loop. No Apple binary modified.

**Formal acceptance results** (image `boot-p0-g1-fix2.img`, SHA-256 `4f72016842a6470769b4c67dd141de9b35be3fd2802e801ba1f1ec4c1d1bb58a`; raw files in [`evidence/`](evidence/)):

| Metric | `sec158_g1_fix2` | `sec159_g1_fix2` |
|---|---|---|
| CPUs online / stalls | 8/8 (`aff0..aff7`), `max_irq_ms=max_cs_ms=0`, 0 stalls > 0.5 s on all cores | Same — all zero |
| `launchd` / `WindowServer` alive | pid 1 / pid 169 alive to `119505 ms` (`miss=0`) | pid 1 / pid 168 alive to `119860 ms` (`miss=0`) |
| Log & rollback | `window end el=120s`, checksum OK, back on `_a` (`uid=0`, `ok=true`) | Same |

*Honest boundary:* G1 proves multi-core survival and `WindowServer` process lifetime, not yet GUI initialization.

## 5. GPU Driver Progress — Mali-G615 MC6

> Driver-internal bring-up stages **L0/L1/L2/L3** (kernel CSF execution) are different from the high-level Metal API roadmap layers in older planning docs.

| Stage | Content | Real-device status |
|---|---|---|
| **L0** — GPUEB power & clock | GPR13 magic `0x02812969`, GPUEB mbox `INIT_SHARED_MEM` / `POWER_CONTROL(1)` / `COMMIT(target=1, idx=5=350MHz)` (`target=1` only; `dual-buck=0`), BG3D clock gate ungated via `CLR(+0x08)`, `GPU_ID` `0xb8a3xxxx` verified | **PASS** |
| **L1** — LPAE AS0 + CSF MCU | 4-level LPAE 4K page tables, CSF v2.5.0 firmware loaded into MCU VA window (skipping `PROT` segment, NC shared window `0x04000000`), MCU AUTO start, **`GLB_PING` acked** (`P2M r=300`, `p=1`) | **PASS** |
| **L2** — CSG ring + BO/LPAE mapping + first CS stream job | CSG0 START + `ENDPOINT_CONFIG` acked, 16 KiB CS ring submitted, 5-instruction CS stream executes and **writes test magic words into target BO verified by CPU** | **PASS (`L2=300`)** |
| **L3** — Multi-BO isolation & stress | **16 independent BO cookie/isolation tests** and **256 back-to-back job submissions** with zero faults | **PASS (`L3 r=300 bo=16 iso=16`, `S ok=256 fl=0 f=0`)** |

- **Verified library combination**: L1 `libOpdMali.a` built from `drivers/MaliG615_main` (archived here at [`drivers/MaliG615/core/`](drivers/MaliG615/core/)) plus L2Fix/L3Fix from [`drivers/MaliG615/L3/ring_fix/src/`](drivers/MaliG615/L3/ring_fix/src/), invoked via `python tools/unixnu_shell.py --mali --timeout 90` (`flags=2`, WP60 Phase B). Summary metadata in [`evidence/gpu_l2_l3_summary.json`](evidence/gpu_l2_l3_summary.json).
- **Three ring bugs fixed by `ring_fix`** (the reason later UAPI submissions used to time out after `run_test`):
  1. CSG restart reset host `sRingInsert=0` while hardware `extract` stayed 40 → `insert == extract` looked like an empty ring; fixed with persistent monotonic counters.
  2. 40-byte jobs drifted across 64-byte cache lines, letting the CS prefetcher cache stale unwritten instructions; fixed by 64-byte cache-line alignment with NOP padding.
  3. Ring was treated as linear (stopped at 409 jobs / `-924`) with multiple writers racing; fixed by circular wrap (`insert & (ringSize-1)`) and routing all jobs through one locked L2Fix engine.
- **Critical hardware polarity rule**: MT6897 BG3D gate uses non-inverted `setclr` — **write `CLR (0x08)` to UNGATE/enable clock (STA→0)**, write `SET (0x04)` to gate OFF. Older notes had this backwards and caused SError `esr=0xbe000011` on `GPU_ID` read; `MaliG615_main` already has the fix.
- **What remains for GPU**: full user-space **Metal acceleration** is **not** complete yet — next steps are IOKit GPU provider (`IOGPUFamily`/`IOAccelerator` compatibility), IOSurface backing-store sharing, Metal plugin bundle (`MetalPluginName`, CDHash in `trustcache.bin` — never global CS disable), and Metal shader → SPIR-V → **Mesa PanVK/Panfrost** for Mali Valhall (reference: `SuperProgramer64/iPocOS` on G615 MC6; Adreno-only `NativeMetal` is not directly reusable). Interim GUI bring-up uses software composition (`opd-ws-swcomp`) to decouple desktop bring-up from Metal stack completion.

## 6. Current Blocker (Gate G2) — OD `/Search` Fast Failure and `libinfo`

All three G2 hard criteria are not yet met. Verified causal chain:

```text
G1 fix2 left /etc/rc.cdrom + /System/Installation markers
  → OD set gBaseSystem=1 (installer mode) and skipped stage 9 _odcache_module_load (libinfo never loaded)

VFS lstat guard (fstatat_internal returns ENOENT to OD for those markers)
  → OD now runs NORMAL branch (gBaseSystem=0) and opens stage 6 /Local/Default OK
  → stage 7: opening /Search returns NULL in < 1 second (subsecond!)
  → _od_panic("Failed to open /Search") → reboot(RB_PANIC)
  → [diagnostic-only] kern_xxx.c RB_PANIC shield returns EPERM → OD exits via brk #0x1 (status 0x5)
  → launchd restarts OD after ~10 s (ThrottleInterval); OD never reaches stage 9
  → libinfo never registers; launchd libinfo port backlogs (mc ≈ 32)
  → WindowServer / cfprefsd / powerd block on libinfo RPC before reaching SkyLight WaitMetal
```

- **Two old myths disproved**: ~180 s resets were OD's own panic records in UFS page 62, not an external watchdog; `/Search` does **not** wait 10 s (the ~10 s gaps are launchd restart throttling). `log show` exits with code 65 here.
- **Ranked hypotheses for `/Search` NULL**: ① `is_online` returns 0 (`(ldar [config+0x150] & 5) != 4` at `0x10002fe7c`, config exists but module/statecheck not online); ② `find_and_retain("/Search")` returns NULL (`0x10002ffd4`/`0x10003009c`, config never registered in session RB tree at `S+0x88`); ③ less likely inner barrier/connection failure.
- **Next step (D89)**: read-only kernel traversal of OD default session RB tree (`[OD_base+0x94078]` session, `S+0x88` tree, `info+0x10` `koff`, `config+0x48` CFString name, `config+0x150` flags), low-overhead cached-pid polling (~20 ms) and `ts.fp` backtraces during `stg=6/7`. `RB_PANIC` shield and VFS guard are **diagnostic scaffolding only** — G2 acceptance requires fixing `/Search` natively and regressing to a clean image.

Full details, addresses, and RB-tree layout: [`docs/DEVELOPMENT_STATUS.md`](docs/DEVELOPMENT_STATUS.md).

## 7. Repository Layout, Build and Safety Rules

```text
README.md / README.zh-CN.md             # One-click switchable EN / ZH overviews
LICENSE                                 # BSD-2-Clause-Patent license for project-original work
THIRD_PARTY_LICENSES.md                 # Third-party license and proprietary-artifact policy
docs/
  DEVELOPMENT_STATUS.md (+ .zh-CN.md)   # Deep technical status (EN / ZH separate files)
  ROADMAP.md (+ .zh-CN.md)              # Updated full-scope gated roadmap (EN / ZH)
  PERIPHERAL_ROADMAP.md (+ .zh-CN.md)   # All-peripheral hardware matrix, parameters & acceptance gates
  ROADMAP_MASTER.zh-CN.md               # Historical Dec 28 G0–G5 roadmap (preserved)
  handoffs/                             # Latest session handoff (sec255–sec260)
device/                                 # UniXNU device package (board.toml, DTS, MtkUfs, TouchNT36532, patches)
soc-mt6897/                             # MT6897 SoC common package
uefi/                                   # OPD2405 UEFI platform and MT6897Pkg sources
drivers/                                # ArmCpu, Mali-G615 (L1 core, L2/L3 ring_fix), GopDisplay, etc.
patches/                                # G1 fix2 unified diffs and G2 diagnostic guard generator
scripts/                                # Patchers, build/syntax gates, host runner and metrics parser
evidence/                               # G1 two-run acceptance and GPU L2/L3 result metadata
```

**Safety and engineering red lines:**
- Only flash `boot_b`; pre-arm `misc->_a` (`BCAB` `tries=1` = `0x1F` for `_b`); never `dd` full `userdata` or wipe `/data`; keep ColorOS UFS root/system write-protected.
- Never pass `cpus=1` or `cs_enforcement_disable`; never modify Apple binary code pages; add custom code CDHashes to `trustcache.bin` via supported trust paths rather than breaking code-signature context setup.
- Do not touch `libShengUfs.a`, `MtkUfsDriver.cpp`, `pcb.c`, or `libArmCpu.a` outside explicit approved changes (verify script SHA assertions).
- No fake UI wallpaper, no forged RPC replies/timeouts, no cross-queue `w00t` port moves, no hand-editing `ipc_kmsg` lists, no `log show`.
- Host scripts use `OPD_WORKSPACE` and `OPD_SERIAL` environment variables instead of hardcoded personal paths or device serial numbers.

## License

Project-original code, patches, scripts, and documentation are licensed under **[BSD-2-Clause-Patent](LICENSE)** (matching UniXNU/ArmCpu and Project Mu). Bundled third-party files (e.g., Nayuki QR library under MIT, modified ArmCpu) keep their original licenses — see [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md). Apple and vendor firmware binaries are not redistributed.
