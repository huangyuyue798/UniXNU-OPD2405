//
// Copyright (c) 2012-2013, ARM Limited. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MT6897 / OPD2405: unchanged from MT6835Pkg - no early platform assembly
// work is required for this SoC. (Anything that must run before SEC C code,
// e.g. MMU/cache setup, is handled by SiliciumPkg Sec/AArch64.)
//

#include <AsmMacroLib.h>

ASM_FUNC (PlatformAssemblyInitialize)
  // Nothing to do Here.
  ret
