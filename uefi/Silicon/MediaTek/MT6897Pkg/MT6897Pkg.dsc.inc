##
#  Copyright (c) 2011 - 2022, ARM Limited. All rights reserved.
#  Copyright (c) 2014, Linaro Limited. All rights reserved.
#  Copyright (c) 2015 - 2020, Intel Corporation. All rights reserved.
#  Copyright (c) 2018, Bingxing Wang. All rights reserved.
#  Copyright (c) Microsoft Corporation.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##
#
#  MT6897 (MediaTek Dimensity 8350) SoC package for OPPO Pad 3 (OPD2405).
#  Ported from uefi-tb365fc MT6835Pkg (MT6835 / Dimensity 6300).
#
#  Value provenance:
#    [FDT]      Confirmed from the OPD2405 boot FDT / live device dump.
#    [PORT]     Carried over from MT6835Pkg unchanged, not yet confirmed.
#    VERIFY     Needs an MT6897 datasheet / OPD2405 DTB check before flashing.
##

[Defines]
  #
  # Timer
  #
  USE_PHYSICAL_TIMER                         = 1

!include MediaTekPkg/MediaTekPkg.dsc.inc

[BuildOptions]
  *_*_AARCH64_CC_FLAGS = -march=armv8.2-a+crypto+rcpc

[PcdsFixedAtBuild]
  #
  # ACPI
  #
  # PcdAcpiDefaultOemTableId is a little-endian UINT64 holding 8 ASCII bytes.
  #   0x202037393836544D -> 4D 54 36 38 39 37 20 20 -> "MT6897  "
  #   (MT6835Pkg used 0x202035333836544D -> "MT6835  ")
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemTableId|0x202037393836544D
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x6897

  #
  # CPU
  #
  # MT6897: 4x Cortex-A715 + 4x Cortex-A510, 2 clusters (1+1). [PORT] 8/2 from
  # MT6835Pkg; matches the MT6897 8-core 2-cluster topology.
  gArmPlatformTokenSpaceGuid.PcdCoreCount|8
  gArmPlatformTokenSpaceGuid.PcdClusterCount|2

  #
  # GIC
  #
  # [FDT] OPD2405 boot FDT: GICD @ 0x0C400000, GICR @ 0x0C440000.
  # (MT6835Pkg / family default was 0x0C000000 / 0x0C040000 - DO NOT use.)
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x0C400000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x0C440000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorModel|"MediaTek (TM) Dimensity 8350 @ 3.35 GHz"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorPartNumber|"MT6897"

[LibraryClasses]
  #
  # SEC Libraries
  #
  PlatformSecLib|MT6897Pkg/Library/PlatformSecLib/PlatformSecLib.inf

  #
  # Custom Libraries
  #
  GpioImplLib|MT6897Pkg/Library/GpioImplLib/GpioImplLib.inf
  ClockImplLib|MT6897Pkg/Library/ClockImplLib/ClockImplLib.inf
  PmicWrapperImplLib|MT6897Pkg/Library/PmicWrapperImplLib/PmicWrapperImplLib.inf
  MsdcImplLib|MT6897Pkg/Library/MsdcImplLib/MsdcImplLib.inf
