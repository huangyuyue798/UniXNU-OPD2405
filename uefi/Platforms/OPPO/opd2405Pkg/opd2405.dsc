##
#  OPPO Pad 3 (OPD2405, MediaTek MT6897 / Dimensity 8350) UEFI platform.
#
#  Ported from the previous-generation MediaTek reference platform DSC. Values tagged
#  [OPD2405] come from the OPD2405 boot FDT (shuilimeiyu/opd2405-mainline) or
#  the live device; anything tagged VERIFY(OPD2405) is still inherited from
#  the template platform (or the same-SoC TB375FC reference) and must be
#  confirmed against the OPD2405 vendor_boot header / /proc/iomem before the
#  first hardware boot.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

################################################################################
#
# Defines Section - statements that will be processed to create a Makefile.
#
################################################################################
[Defines]
  PLATFORM_NAME                  = opd2405
  PLATFORM_GUID                  = 3A7C1E54-9D2B-4F68-8C15-6B0E4A7D2F91
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/opd2405Pkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = opd2405Pkg/opd2405.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0

!ifndef ENABLE_SECUREBOOT
  DEFINE ENABLE_SECUREBOOT       = 0
!endif

#
# MT6897 SoC package (lives in uefi-opd2405/Silicon/MediaTek/MT6897Pkg).
# It supplies PlatformSecLib, Gpio/Clock/PmicWrapper/MsdcImplLib and the
# UartSerialPortLib used below.
#
!include MT6897Pkg/MT6897Pkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # DDR Memory: 12 GiB at 0x40000000..0x340000000 [OPD2405: MemTotal
  # 11944588 kB]. This value only divides the memory map from the register
  # regions in MemoryInitPeiLib; the full 12 GiB span is described in
  # opd2405Pkg/Library/MemoryMapLib/MemoryMapLib.c.
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x40000000

  #
  # ACPI: OPD2405 is MT6897, OEM revision 0x6897 [OPD2405]. Repeated here so
  # the platform value wins over the MT6897Pkg.dsc.inc default.
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x6897

  #
  # GICv3 [OPD2405 FDT]: distributor 0x0C400000, redistributor 0x0C440000.
  # 0x0C000000 / 0x0C040000 (the template values) are occupied by
  # mediatek,gic500 on this SoC and must NOT be used for the GICv3 frames.
  #
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x0C400000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x0C440000

  #
  # UEFI Stack (see MemoryMapLib): above the 16 MiB boot payload window that
  # follows the 4 MiB FD at kernel_addr 0x40000000.
  # VERIFY(OPD2405): FD base/size, payload window, stack and heap addresses are
  # inherited from the template platform. The OPD2405 vendor_boot v4 header has not been
  # measured yet; if its kernel_addr differs from 0x40000000 the FD base,
  # stack and MemoryMapLib must all move together (and BootShim becomes
  # mandatory).
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0x43400000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"OPPO"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"OPD2405"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"opd2405"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"OPD2405"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"OPD2405"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorModel|"MediaTek Dimensity 8350"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorPartNumber|"MT6897"

  #
  # Simple Frame Buffer: LK already scans out 2800x2000x32 from 0xF93AF000
  # (disp_init), so the GOP reuses that surface without a panel driver.
  # [OPD2405 FDT: framebuffer 0xF93AF000 size 0x6C50000, visible 2800x2000,
  # scan/pitch 2816 px = 11264 B stride, 32 bpp; panel CSOT/HUAXING,
  # NT36532 touch, dual DSI 4-lane; 120 Hz preferred PCLK 807045 kHz,
  # 144 Hz PCLK 931104 kHz.]
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|2800
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2000
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferStride|2816

  #
  # Storage: UFS only [OPD2405 FDT]: ufshci@112b0000 (size 0x3000, IRQ SPI
  # 168, compatible "mediatek,mt8183-ufshci"), ufsphy@112a0000. No eMMC.
  #
  gMediaTekPkgTokenSpaceGuid.PcdStorageIsEMMC|FALSE

  #
  # UART0 at 0x11001000 (IRQ SPI 250), 8N1 [OPD2405 FDT]. Not the active debug
  # console for the first bring-up (FrameBufferSerialPortLib is): the vendor
  # cmdline sets mtk_printk_ctrl.disable_uart=1 and the real console is the
  # framebuffer/fbcon. Kept for the serial fallback.
  #
  # NOTE: ClockDxe only installs its protocol and enables no gates; nothing in
  # MT6897Pkg opens the IFRAO_UART0 clock gate, so UartSerialPortLib's
  # bounded-wait path drops every byte silently on real hardware. A SEC-stage
  # ClockSetEnable (IFRAO_UART0) hook is required before UART0 / the Advanced
  # Logger hardware port can carry data; until then the console is the
  # LK-initialized framebuffer (FrameBufferSerialPortLib resolves the
  # "Display Reserved" region, 0xF93AF000 / 0x6C50000).
  #
  gEfiMdePkgTokenSpaceGuid.PcdUartDefaultBaudRate|115200
  gEfiMdePkgTokenSpaceGuid.PcdUartDefaultDataBits|8
  gEfiMdePkgTokenSpaceGuid.PcdUartDefaultParity|0
  gEfiMdePkgTokenSpaceGuid.PcdUartDefaultStopBits|1

  #
  # Device Tree: publish the built-in OPD2405 tree (no ACPI tables).
  #
  gEmbeddedTokenSpaceGuid.PcdDefaultDtPref|TRUE

  #
  # TEMPORARY (bring-up): the stock mask leaves DEBUG_INFO off, which hides
  # every BDS decision ("Booting ...", "Image Return Status = ..."). Turn on
  # ERROR|WARN|LOAD|INFO|VARIABLE|BM so the framebuffer console carries the
  # boot story. Restore 0x8007EE0F when bring-up is done.
  #
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000546

  #
  # Advanced Logger: the in-RAM log that UniXNU's Tools menu exports as QR
  # codes (see UniXNUPkg/Driver/AdvancedLogDxe). The model name is part of the
  # exported file name.
  #
  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDeviceModel|"OPD2405"
  gAdvLoggerPkgTokenSpaceGuid.PcdAdvancedLoggerPages|256

[PcdsFeatureFlag]
  #
  # Keep the newest messages once the 128 KiB ring is full; the boot story that
  # matters is at the end.
  #
  gAdvLoggerPkgTokenSpaceGuid.PcdAdvancedLoggerAutoWrapEnable|TRUE

[LibraryClasses]
  #
  # Memory Libraries
  #
  MemoryMapLib|opd2405Pkg/Library/MemoryMapLib/MemoryMapLib.inf
  UefiDecompressLib|MdePkg/Library/BaseUefiDecompressLib/BaseUefiDecompressLib.inf

  #
  # Keypad Device
  #
  KeypadDeviceLib|opd2405Pkg/Library/KeypadDeviceLib/KeypadDeviceLib.inf

  #
  # UniXNU Libraries
  #
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf

  #
  # Advanced Logger: the log ring is produced in the DXE core and mirrored to a
  # hardware port that resolves through SerialPortLib, so Tools -> Advanced
  # Logger and the serial console both read the same stream
  # (Mu QemuQ35Pkg-style wiring).
  #
  AdvancedLoggerHdwPortLib|AdvLoggerPkg/Library/AdvancedLoggerHdwPortLib/AdvancedLoggerHdwPortLib.inf
  AdvancedLoggerAccessLib|AdvLoggerPkg/Library/AdvancedLoggerAccessLib/AdvancedLoggerAccessLib.inf
  QrEncoderLib|MsGraphicsPkg/Library/QrEncoderLib/QrEncoderLib.inf

#
# DXE-phase debug goes through the Advanced Logger: BaseDebugLibAdvancedLogger
# consumes AdvancedLoggerLib, which is what actually links the DxeCore producer
# into DxeMain. The logger's hardware port is UART0, so the panel is left to
# the UI instead of being overpainted by log text; SEC and PEI still use the
# framebuffer console for the stages before the menu exists.
#
[LibraryClasses.common.DXE_CORE, LibraryClasses.common.DXE_DRIVER, LibraryClasses.common.DXE_RUNTIME_DRIVER, LibraryClasses.common.UEFI_DRIVER, LibraryClasses.common.UEFI_APPLICATION]
  DebugLib|AdvLoggerPkg/Library/BaseDebugLibAdvancedLogger/BaseDebugLibAdvancedLogger.inf
  AssertLib|AdvLoggerPkg/Library/AssertLib/AssertLib.inf
  SerialPortLib|MT6897Pkg/Library/UartSerialPortLib/UartSerialPortLib.inf

[LibraryClasses.common.DXE_DRIVER, LibraryClasses.common.UEFI_DRIVER, LibraryClasses.common.UEFI_APPLICATION]
  AdvancedLoggerLib|AdvLoggerPkg/Library/AdvancedLoggerLib/Dxe/AdvancedLoggerLib.inf

[LibraryClasses.common.DXE_RUNTIME_DRIVER]
  AdvancedLoggerLib|AdvLoggerPkg/Library/AdvancedLoggerLib/Runtime/AdvancedLoggerLib.inf

[LibraryClasses.common.DXE_CORE]
  AdvancedLoggerLib|AdvLoggerPkg/Library/AdvancedLoggerLib/DxeCore/AdvancedLoggerLib.inf

[Components]
  #
  # DRIVERS EXCLUDED FROM THE FIRMWARE VOLUME (OPD2405):
  #   MediaTekPkg.dsc.inc (pulled in by MT6897Pkg.dsc.inc) adds two MediaTek
  #   drivers to [Components] that do not match this board:
  #     - MediaTekPkg/Drivers/MT6358PmicDxe/MT6358PmicDxe.inf: MT6358 PMIC
  #       regulator/key table; OPD2405 uses MT6363 / MT6375 on SPMI
  #       0x1CC04000 (and has a dual KTZ8866 backlight).
  #     - MediaTekPkg/Drivers/MsdcDxe/MsdcDxe.inf: eMMC/MSDC host; OPD2405
  #       storage is UFS only (ufshci@112B0000).
  #   An EDK II DSC cannot delete a component that an included file lists, so
  #   stuart may still compile them. They are deliberately NOT referenced from
  #   Include/APRIORI.inc, Include/DXE.inc or opd2405.fdf: the FV only embeds
  #   modules named there, so neither driver reaches SILICIUM_UEFI.fd and
  #   neither can dispatch (both declare Depex TRUE). Do not add them to the
  #   FV; if the shared MediaTekPkg.dsc.inc is ever cleaned up, drop this note.
  #
  #   Kept in the FV (via Include/APRIORI.inc / Include/DXE.inc):
  #     PmicWrapperDxe (SPMI wrapper at "PMIC Wrapper"), KeypadDeviceDxe,
  #     KeypadDxe, SimpleFbDxe, BootRamdiskDxe, DarwinBoot, UniXNU.
  #   PmicWrapperDxe caveat: MT6897Pkg/Library/PmicWrapperImplLib still carries
  #   the previous-generation pwrap register offsets (WACS2/SWINF2 0x880..0x8A8, slave id
  #   4), which are very unlikely to match the MT6897 SPMI wrapper. The driver
  #   installs its protocol, but PMIC reads/writes (including KeypadDeviceLib's
  #   TOPSTATUS read) are expected to be invalid until those offsets are
  #   re-derived from the mainline MT6897 SPMI driver. Do not gate any bring-up
  #   path on PMIC access; watchdog + GIC + UART/framebuffer console are the
  #   safe early path, and Volume Up is read from the KPD matrix at 0x1C00E000.
  #
  # Serial I/O
  #
  MdeModulePkg/Universal/SerialDxe/SerialDxe.inf

  #
  # Keypad (KPD -> Simple Text Input)
  #
  SiliciumPkg/Drivers/KeypadDeviceDxe/KeypadDeviceDxe.inf
  SiliciumPkg/Drivers/KeypadDxe/KeypadDxe.inf

  #
  # Boot image ramdisk (UniXNU payload volume)
  #
  opd2405Pkg/Drivers/BootRamdiskDxe/BootRamdiskDxe.inf

  #
  # UniXNU
  #
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf

[PcdsDynamicExDefault]
  #
  # Diagnostics: skip the boot logo background fill so the SEC stage
  # beacons stay visible under the logo (see StageBeacon.h).
  #
  gMsGraphicsPkgTokenSpaceGuid.PcdPostBackgroundColoringSkipCount|1
