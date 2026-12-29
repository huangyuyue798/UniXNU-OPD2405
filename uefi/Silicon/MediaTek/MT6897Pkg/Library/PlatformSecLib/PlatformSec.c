/**
  Copyright (c) 2011-2012, ARM Limited. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

  MT6897 / OPD2405 port of MT6835Pkg PlatformSecLib.

  NOTE(MT6897): the watchdog is located purely by the platform memory-map
  region name "WatchDog Timer". [FDT] OPD2405 WDT is at 0x1c00a000; a region
  covering that address (WDT_MODE is the first word) must exist in the
  platform memory map for this SEC hook to do anything. The MMIO sequence
  itself is unchanged from MT6835Pkg.
**/

#include <Library/IoLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PlatformSecLib.h>

#include "PlatformRegisters.h"

VOID
DisableWatchDogTimer ()
{
  EFI_STATUS                   Status;
  EFI_MEMORY_REGION_DESCRIPTOR WDogRegion;

  // Locate "WatchDog Timer" Memory Region
  Status = LocateMemoryRegionByName ("WatchDog Timer", &WDogRegion);
  if (EFI_ERROR (Status)) {
    return;
  }

  // Disable WatchDog Timer
  // VERIFY(MT6897): MT6835 sequence, WDT_MODE key 0x22000000 (see
  // PlatformRegisters.h); confirm on OPD2405 hardware that the watchdog
  // really stops (WDT at 0x1c00a000).
  MmioWrite32 (WDogRegion.Address, WDT_MODE_KEY);
}

VOID
PlatformInitialize ()
{
  // Disable WatchDog Timer
  DisableWatchDogTimer ();
}
