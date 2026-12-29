# AGENTS.md - OPPO Pad 3 (OPD2405) UniXNU port

## Purpose
Native macOS 27.3 (XNU arm64e) port to OPPO Pad 3. XNU drives hardware directly;
no VM, no remote desktop. First acceptance: 8-core SMP + serial log + software-rendered desktop.

## Repository layout
- `board.toml` - format 2 board config. `example = true` until REQUIRED values are filled.
  `[firmware]` points at the sibling `uefi-opd2405` checkout; `[bootimg] dtb` is the DTB compiled by the payload step.
- `feeds.toml` - points to the local `../UniXNU-mt6897-common` SoC layer.
- `configs/opd2405_defconfig` - bootstrap kernel config (pairs with the six bootstrap components in board.toml: ArmDTPlatform, ArmCpu, SoftwareAES, AppleKeyStoreState, XnuPrelink, DarwinBoot).
- `dts/opd2405.dts` - board DTS; skeleton with vendor-FDT corrected values, not yet the measured FDT.
- `scripts/` - read-only collectors + checker + `package.sh` (byte-identical copy of the UniXNU template).
- `porting.toml` - real UniXNU porting record (`schema_version = 1`, `[device]`, 13 `[[area]]`);
  checked by `python3 <UniXNU>/scripts/porting-record.py check --device <this repo>`.
- `docs/` - hardware inventory, boot args, diff vs tb375fc, Windows quickstart.
- `.github/workflows/package.yml` - Linux `validate` job + macOS `package` job (private artifacts, 1-day retention).

## Sibling checkouts (outside this repository)
- `../UniXNU-mt6897-common` - MT6897 SoC layer (feeds.toml local source).
- `../uefi-opd2405` - Mu-Silicium UEFI platform (`--uefi ../uefi-opd2405`); code-ready, not compiled.
- `../drivers` - XNU driver specifications (Display, TouchNT36532, MtkUfs, MaliG615); design-only.

## Hard rules
1. **Never commit Apple binaries** (IPSW, kernelcache, XNU source). Patches/scripts/config only.
2. **Never commit vendor firmware** - extract from owner's stock firmware, git-ignore it.
3. **Private repo only** - CI artifacts contain Apple binaries; delete after download.
4. **Read-only on device** - collectors never write; flashing is the owner's explicit action.
5. **example = true** until all REQUIRED values are resolved from a collection kit.
6. **No direct fork of tb375fc** - hardcoded paths + bound panel; reference only.

## Build hosts
- Device: Windows native (adb/fastboot/serial). Bootloader reports `unlocked: yes` (fastbootd);
  fastbootd cannot dump partitions, so firmware images come from the stock firmware package.
- Build A: WSL2 Ubuntu - EDK II firmware (needs uefi-opd2405 submodules), kernel, package, boot image.
- Build B: GitHub Actions `macos-26` (Xcode 26.6) - kernel, Data seed, `--skip-setup`, `seed-data-grow`, payload, boot image.
- Do NOT flash from WSL2; download images to Windows and use native fastboot (`fastboot boot` first).

## Milestones (see docs/hardware-inventory.md and reports/swarm-progress.md)
P0 UEFI + 8-core SMP + serial + software desktop -> P4 storage/display/touch -> P5 GPU/wireless/audio/power/dual-boot.

## Before any build
1. Run `scripts/collect-opd2405.ps1` on Windows with the device connected.
2. Run `scripts/check-collected.ps1 -KitDir <kit>` - all REQUIRED must be OK.
3. Replace every REQUIRED/VERIFY in board.toml + DTS + SoC layer.
4. Set `example = false` only then.
